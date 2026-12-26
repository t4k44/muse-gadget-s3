/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Local TTS playback: POST the text to a LAN TTS service (a VOICEVOX
 * wrapper) and stream the 16 kHz mono WAV it returns straight to the
 * speaker. The service does sentence splitting and synthesis; this side
 * only skips the WAV header and writes PCM as it arrives, so playback
 * starts once the first chunk lands instead of after the whole reply.
 */
#include "tts_say.h"
#include "piezo_reaction.h"
#include "tts_speaker.h"

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>

static const char *TAG = "tts.say";
static atomic_bool s_busy;
static atomic_bool s_stop;

bool tts_say_busy(void)
{
    return atomic_load(&s_busy);
}

void tts_say_stop(void)
{
    atomic_store(&s_stop, true);
}

/* Skip a WAV header: scan for the "data" chunk and return how many of
 * the buffered bytes are header. 0 while the header is incomplete. */
static size_t wav_header_len(const uint8_t *buf, size_t len)
{
    if (len < 44) return 0;
    if (memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) return 0;
    size_t off = 12;
    while (off + 8 <= len) {
        uint32_t size = (uint32_t)buf[off + 4] | ((uint32_t)buf[off + 5] << 8) |
                        ((uint32_t)buf[off + 6] << 16) | ((uint32_t)buf[off + 7] << 24);
        if (memcmp(buf + off, "data", 4) == 0) return off + 8;
        off += 8 + size + (size & 1);
    }
    return 0;
}

static void tts_task(void *arg)
{
    char *text = arg;
    cJSON *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "text", text);
    char *body = cJSON_PrintUnformatted(payload);
    cJSON_Delete(payload);
    free(text);
    if (!body) goto done;

    esp_http_client_config_t cfg = {
        .url = CONFIG_HOMEHUB_TTS_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 30000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        cJSON_free(body);
        goto done;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    if (CONFIG_HOMEHUB_TTS_TOKEN[0]) {
        esp_http_client_set_header(client, "X-TTS-Token", CONFIG_HOMEHUB_TTS_TOKEN);
    }
    esp_err_t err = esp_http_client_open(client, (int)strlen(body));
    if (err == ESP_OK) {
        int written = esp_http_client_write(client, body, (int)strlen(body));
        if (written < 0) err = ESP_FAIL;
    }
    cJSON_free(body);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "connect failed: %s", esp_err_to_name(err));
        piezo_beep_error();
        esp_http_client_cleanup(client);
        goto done;
    }
    int64_t content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGW(TAG, "TTS service returned %d", status);
        piezo_beep_error();
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        goto done;
    }
    ESP_LOGI(TAG, "playing TTS audio (%" PRId64 " bytes)", content_len);

    static uint8_t buf[4096];
    size_t buffered = 0;        /* header bytes held in buf */
    bool header_done = false;
    uint8_t carry = 0;          /* odd PCM byte held for the next chunk */
    bool have_carry = false;
    size_t played = 0;
    for (;;) {
        if (atomic_load(&s_stop)) break;
        int n = esp_http_client_read(client, (char *)buf + buffered,
                                     (int)(sizeof(buf) - buffered));
        if (n < 0) {
            ESP_LOGW(TAG, "read failed");
            break;
        }
        if (n == 0) break;
        size_t len = buffered + (size_t)n;
        size_t off = 0;
        if (!header_done) {
            off = wav_header_len(buf, len);
            if (off == 0) {
                buffered = len;
                if (buffered == sizeof(buf)) {
                    ESP_LOGW(TAG, "no WAV data chunk in first %u bytes",
                             (unsigned)sizeof(buf));
                    break;
                }
                continue;
            }
            header_done = true;
            buffered = 0;
        }
        uint8_t *pcm = buf + off;
        size_t pcm_len = len - off;
        if (have_carry && pcm_len) {
            /* Reassemble one sample split across reads. */
            int16_t sample = (int16_t)(carry | (pcm[0] << 8));
            voice_board_speaker_write_16k_mono(&sample, 1);
            played++;
            pcm++;
            pcm_len--;
            have_carry = false;
        }
        size_t frames = pcm_len / 2;
        if (frames) {
            voice_board_speaker_write_16k_mono((const int16_t *)pcm, frames);
            played += frames;
        }
        if (pcm_len % 2) {
            carry = pcm[pcm_len - 1];
            have_carry = true;
        }
    }
    ESP_LOGI(TAG, "TTS done: %.1f s", (double)played / 16000.0);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
done:
    atomic_store(&s_busy, false);
    vTaskDelete(NULL);
}

bool tts_say(const char *text)
{
    if (!text || !text[0]) return false;
    if (!CONFIG_HOMEHUB_TTS_URL[0]) {
        ESP_LOGW(TAG, "CONFIG_HOMEHUB_TTS_URL is not set");
        return false;
    }
    atomic_store(&s_stop, false);
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_busy, &expected, true)) return false;
    char *copy = strdup(text);
    if (!copy) {
        atomic_store(&s_busy, false);
        return false;
    }
    if (xTaskCreateWithCaps(tts_task, "tts_say", 8192, copy, 4, NULL,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        free(copy);
        atomic_store(&s_busy, false);
        return false;
    }
    return true;
}
