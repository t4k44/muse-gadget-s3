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
 * ESP32-S3-WROOM-1 N16R8 dev board (DevKitC-1 style, 16 MB quad flash,
 * 8 MB octal PSRAM) with an INMP441 I2S microphone module and a MAX98357A
 * I2S amplifier module wired on. The BOOT button (GPIO0) is push-to-talk
 * and the onboard WS2812 shows the status; both are handled by the light
 * profile, not here.
 *
 * Wiring (pins are Kconfig options, defaults in parentheses):
 *   INMP441 SCK -> GPIO4  (CONFIG_HOMEHUB_ESP32_S3_N16R8_INMP441_BCLK_GPIO)
 *   INMP441 WS  -> GPIO5  (CONFIG_HOMEHUB_ESP32_S3_N16R8_INMP441_WS_GPIO)
 *   INMP441 SD  -> GPIO6  (CONFIG_HOMEHUB_ESP32_S3_N16R8_INMP441_SD_GPIO)
 *   INMP441 L/R -> GND    (left slot, the one read below)
 *   INMP441 VDD -> 3V3, GND -> GND
 *   MAX98357A BCLK -> GPIO4 and LRC -> GPIO5 (shared with the mic)
 *   MAX98357A DIN -> GPIO8  (CONFIG_HOMEHUB_ESP32_S3_N16R8_SPEAKER_DIN_GPIO)
 *   MAX98357A VIN -> 5V (USB VBUS), GND -> GND, SD and GAIN unconnected
 *     (the module's defaults: (L+R)/2 mono mix at 9 dB), speaker across
 *     OUT+ / OUT- (a bridge output: neither side is GND)
 * GPIO4-6 and GPIO8 are plain header pins: not strapping pins (0, 3, 45, 46), not
 * native USB (19, 20), not the flash/PSRAM lines (26-37 on an R8 module),
 * not UART0 (43, 44, the USB-UART bridge console) and not the status LED
 * (GPIO38, or GPIO48 on some clones; see the overlay).
 *
 * The amplifier shares the microphone's 16 kHz I2S bus: reply audio
 * arrives at 48 kHz and is averaged down 3:1 in
 * voice_board_speaker_write(). Local TTS audio is already 16 kHz mono
 * and goes through voice_board_speaker_write_16k_mono() instead. The
 * MAX98357A takes 16 kHz and needs no MCLK, so the only added wire is
 * DIN.
 *
 * The I2S setup follows the Guition JC3248W535 board's added-INMP441 path
 * (components/muse/boards/board_guition_jc3248w535.c): the ESP32-S3 is the
 * clock master at 16 kHz, Philips slots, 16-bit samples in 32-bit slots
 * (64 clocks a frame, which an INMP441 needs; each sample is the slot's top
 * 16 bits), stereo with the mic in the left slot. The DC-offset removal and
 * the roughly 30 dB of gain are from there too: an INMP441 is about
 * -26 dBFS at 94 dB SPL, and the processed channels the other voice boards
 * hand over are far hotter than the raw mic.
 */
#include "voice_board.h"

#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

#include <math.h>

#define CHUNK 320               /* 20 ms at 16 kHz, one capture chunk */
#define MIC_GAIN 32             /* about 30 dB, as on the JC3248W535 */

static const char *TAG = "link.inmp441";
static i2s_chan_handle_t s_tx, s_rx;
static int s_volume = 50;       /* percent; 9 dB amp gain at 5 V is loud */
static bool s_mic_on;
static int32_t s_dc;            /* the slot's zero level, x256 */

void voice_board_set_volume(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    s_volume = percent;
}

bool voice_board_echo_cancelled(void)
{
    return false;               /* half duplex: no echo cancellation */
}

bool voice_board_muted(void)
{
    return false;               /* no mute switch */
}

int voice_board_dial_steps(void)
{
    return 0;                   /* no dial */
}

void voice_board_amp(bool on)
{
    /* SD is unconnected (module default keeps the amp on); the TX channel
     * feeds silence between replies (auto_clear), so nothing to switch. */
    (void)on;
}

esp_err_t voice_board_speaker_write(const int32_t *frames, size_t count)
{
    /* The player produces 48 kHz stereo; average each three frames down
     * to this bus's 16 kHz, and apply the volume here: the MAX98357A's
     * gain is a strap, not a register. */
    if (!s_tx) return ESP_ERR_INVALID_STATE;
    if (count % 3) return ESP_ERR_INVALID_SIZE;
    /* The channel's data width is 16 bits (in 32-bit slots), so the DMA
     * buffer holds one int16 per slot, like the mic read path. */
    int16_t out[32 * 2];
    while (count) {
        size_t n = count / 3;
        if (n > 32) n = 32;
        for (size_t i = 0; i < n; i++) {
            for (size_t c = 0; c < 2; c++) {
                int64_t sum = (int64_t)frames[6 * i + c] + frames[6 * i + 2 + c] +
                              frames[6 * i + 4 + c];
                int32_t v = (int32_t)(sum / 3 * s_volume / 100) >> 16;
                out[2 * i + c] = v > INT16_MAX ? INT16_MAX
                                 : v < INT16_MIN ? INT16_MIN : (int16_t)v;
            }
        }
        size_t written = 0;
        esp_err_t err = i2s_channel_write(s_tx, out, n * 2 * sizeof(int16_t),
                                          &written, pdMS_TO_TICKS(1000));
        if (err != ESP_OK) return err;
        if (written != n * 2 * sizeof(int16_t)) return ESP_ERR_TIMEOUT;
        frames += 6 * n;
        count -= 3 * n;
    }
    return ESP_OK;
}

/* Local TTS path: 16 kHz mono int16 straight onto the bus, duplicated
 * into both slots (the amp mixes (L+R)/2 by default). Declared in
 * tts_speaker.h; only this board implements it for now. */
esp_err_t voice_board_speaker_write_16k_mono(const int16_t *pcm, size_t frames)
{
    if (!s_tx) return ESP_ERR_INVALID_STATE;
    /* One int16 per slot: the channel's data width is 16 bits. */
    int16_t out[64 * 2];
    while (frames) {
        size_t n = frames > 64 ? 64 : frames;
        for (size_t i = 0; i < n; i++) {
            int16_t v = (int16_t)((int32_t)pcm[i] * s_volume / 100);
            out[2 * i] = v;
            out[2 * i + 1] = v;
        }
        size_t written = 0;
        esp_err_t err = i2s_channel_write(s_tx, out, n * 2 * sizeof(int16_t),
                                          &written, pdMS_TO_TICKS(1000));
        if (err != ESP_OK) return err;
        if (written != n * 2 * sizeof(int16_t)) return ESP_ERR_TIMEOUT;
        pcm += n;
        frames -= n;
    }
    return ESP_OK;
}

esp_err_t voice_board_mic_start(void)
{
    if (!s_rx) return ESP_ERR_INVALID_STATE;
    if (s_mic_on) return ESP_OK;
    esp_err_t err = i2s_channel_enable(s_rx);
    if (err == ESP_OK) s_mic_on = true;
    return err;
}

void voice_board_mic_stop(void)
{
    if (s_mic_on) {
        i2s_channel_disable(s_rx);
        s_mic_on = false;
    }
}

size_t voice_board_mic_read(int16_t *pcm, size_t frames, int *peak)
{
    *peak = 0;
    if (!s_mic_on) return 0;
    if (frames > CHUNK) frames = CHUNK;
    static int16_t raw[CHUNK * 2];      /* stereo slots, left is the mic */
    size_t bytes = 0;
    if (i2s_channel_read(s_rx, raw, frames * 2 * sizeof(int16_t), &bytes,
                         pdMS_TO_TICKS(500)) != ESP_OK) {
        return 0;
    }
    size_t count = bytes / (2 * sizeof(int16_t));
    for (size_t i = 0; i < count; i++) {
        int32_t sample = raw[2 * i];
        /* A MEMS mic's slot has a small DC offset, which the gain would
         * turn into clipping: track the zero level and take it off first.
         * The tracker is fast (>>5, an ~80 Hz high-pass at 16 kHz) on
         * purpose: this mic's quiet-room noise is mostly sub-100 Hz
         * wander, which at >>8 kept the wake-word capture's silence
         * detector (RMS < 512 for 700 ms) from ever firing, so notes
         * ran to the 15 s limit. */
        s_dc += (sample * 256 - s_dc) >> 5;
        int32_t v = (sample - (s_dc >> 8)) * MIC_GAIN;
        pcm[i] = v > INT16_MAX ? INT16_MAX : v < INT16_MIN ? INT16_MIN : (int16_t)v;
        int magnitude = pcm[i] < 0 ? -(int)pcm[i] : pcm[i];
        if (magnitude > *peak) *peak = magnitude;
    }
    return count;
}

esp_err_t voice_board_init(void)
{
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.dma_desc_num = 6;
    chan.dma_frame_num = CHUNK;
    chan.auto_clear = true;     /* silence, not a repeated buffer, when idle */
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan, &s_tx, &s_rx), TAG, "i2s channels");
    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(VOICE_MIC_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = CONFIG_HOMEHUB_ESP32_S3_N16R8_INMP441_BCLK_GPIO,
            .ws = CONFIG_HOMEHUB_ESP32_S3_N16R8_INMP441_WS_GPIO,
            .dout = CONFIG_HOMEHUB_ESP32_S3_N16R8_SPEAKER_DIN_GPIO,
            .din = CONFIG_HOMEHUB_ESP32_S3_N16R8_INMP441_SD_GPIO,
        },
    };
    /* 32-bit slots (64 clocks a frame), which an INMP441 needs. */
    cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT;
    cfg.slot_cfg.ws_width = 32;
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &cfg), TAG, "speaker i2s");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx, &cfg), TAG, "mic i2s");
    /* TX stays enabled: it clocks the shared bus and feeds silence
     * between replies. The mic channel is started and stopped around
     * captures as before. */
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "speaker enable");
    ESP_LOGI(TAG, "INMP441 ready (BCLK GPIO%d, WS GPIO%d, SD GPIO%d, L/R to GND), "
                  "MAX98357A DIN GPIO%d; BOOT is push-to-talk",
             CONFIG_HOMEHUB_ESP32_S3_N16R8_INMP441_BCLK_GPIO,
             CONFIG_HOMEHUB_ESP32_S3_N16R8_INMP441_WS_GPIO,
             CONFIG_HOMEHUB_ESP32_S3_N16R8_INMP441_SD_GPIO,
             CONFIG_HOMEHUB_ESP32_S3_N16R8_SPEAKER_DIN_GPIO);
#if CONFIG_HOMEHUB_ESP32_S3_N16R8_SPEAKER_TEST_TONE
    /* Wiring check: 1 kHz sine, 0.6 s, through the 16 kHz mono path. */
    static int16_t tone[160];   /* 10 ms; 60 writes make 0.6 s */
    for (int i = 0; i < 160; i++) {
        tone[i] = (int16_t)(8000 * sinf(2 * (float)M_PI * 1000 * i / 16000));
    }
    ESP_LOGI(TAG, "MAX98357A test tone: 1 kHz, 0.6 s");
    for (int rep = 0; rep < 60; rep++) {
        voice_board_speaker_write_16k_mono(tone, 160);
    }
#endif
    return ESP_OK;
}
