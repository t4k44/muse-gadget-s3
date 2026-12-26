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

#include "piezo_reaction.h"

#if defined(CONFIG_HOMEHUB_ESP32_S3_N16R8_PIEZO_GPIO) && CONFIG_HOMEHUB_ESP32_S3_N16R8_PIEZO_GPIO >= 0

#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#if CONFIG_HOMEHUB_ESP32_S3_N16R8_BEEP_SPEAKER
#include <math.h>

#include "tts_say.h"
#include "tts_speaker.h"
#endif

static const char *TAG = "piezo";

// A bare piezo disc between this GPIO (red lead) and GND (black lead). LEDC
// timer 3 / channel 7 are unused by this board: the status LED is an RMT
// WS2812, and the microphone/speaker pair is on I2S.
#define PIEZO_GPIO       CONFIG_HOMEHUB_ESP32_S3_N16R8_PIEZO_GPIO
#define PIEZO_MODE       LEDC_LOW_SPEED_MODE
#define PIEZO_TIMER      LEDC_TIMER_3
#define PIEZO_CHANNEL    LEDC_CHANNEL_7
#define PIEZO_RESOLUTION LEDC_TIMER_10_BIT
#define PIEZO_DUTY_50    (1 << 9)  // 512 of 1024

#define PI_HZ 1800
#define PO_HZ 1200
#define BU_HZ 900
#define NOTE_MS       90
#define LAST_NOTE_MS  140
#define ERROR_NOTE_MS 70
#define GAP_MS        70

// beep.time's code: a low "bu" start marker, then minutes as "po"
// (PO_HZ) and seconds as "pi" (PI_HZ), a long note per ten and a
// short note per one. A zero digit is silence; 0:00 sounds the alert.
#define TIME_LONG_MS   260
#define TIME_SHORT_MS  110
#define TIME_GAP_MS    80
#define TIME_GROUP_MS  350  // between the minutes and the seconds
#define TIME_START_MS  250  // after the start marker

typedef enum {
    PATTERN_BOOT_CONNECT,  // pi-po
    PATTERN_REC_START,     // po-po
    PATTERN_REC_END,       // bu-bu
    PATTERN_THINKING,      // pi-po
    PATTERN_DONE,          // bu-bu-bu
    PATTERN_ERROR,         // pi-pi-pi-pi
} piezo_pattern_t;

typedef struct {
    uint16_t freq_hz;
    uint16_t duration_ms;
} piezo_note_t;

typedef struct {
    const piezo_note_t *notes;
    uint8_t count;
} piezo_score_t;

static const piezo_note_t SCORE_PI_PO[] = {
    {PI_HZ, NOTE_MS}, {PO_HZ, LAST_NOTE_MS},
};
static const piezo_note_t SCORE_PO_PO[] = {
    {PO_HZ, NOTE_MS}, {PO_HZ, LAST_NOTE_MS},
};
static const piezo_note_t SCORE_BU_BU[] = {
    {BU_HZ, NOTE_MS}, {BU_HZ, LAST_NOTE_MS},
};
static const piezo_note_t SCORE_BU_BU_BU[] = {
    {BU_HZ, NOTE_MS}, {BU_HZ, NOTE_MS}, {BU_HZ, LAST_NOTE_MS},
};
static const piezo_note_t SCORE_PI_PI_PI_PI[] = {
    {PI_HZ, ERROR_NOTE_MS}, {PI_HZ, ERROR_NOTE_MS},
    {PI_HZ, ERROR_NOTE_MS}, {PI_HZ, ERROR_NOTE_MS},
};

// Speaker mode's recording-start cue: one short pi. It lands in the
// recording, so keep it brief; the full po-po was loud enough to
// disturb transcription.
static const piezo_note_t SCORE_PI_SHORT[] = {
    {PI_HZ, 60},
};

static const piezo_score_t SCORES[] = {
    [PATTERN_BOOT_CONNECT] = {SCORE_PI_PO, 2},
    [PATTERN_REC_START] = {SCORE_PO_PO, 2},
    [PATTERN_REC_END] = {SCORE_BU_BU, 2},
    [PATTERN_THINKING] = {SCORE_PI_PO, 2},
    [PATTERN_DONE] = {SCORE_BU_BU_BU, 3},
    [PATTERN_ERROR] = {SCORE_PI_PI_PI_PI, 4},
};

// beep.alert: long pi-po twice over, unlike any reaction pattern.
static const piezo_note_t SCORE_ALERT[] = {
    {PI_HZ, TIME_LONG_MS}, {PO_HZ, TIME_LONG_MS},
    {PI_HZ, TIME_LONG_MS}, {PO_HZ, TIME_LONG_MS},
};

typedef enum {
    JOB_PATTERN,
    JOB_TIME,
    JOB_ALERT,
} piezo_job_kind_t;

typedef struct {
    piezo_job_kind_t kind;
    piezo_pattern_t pattern;  // JOB_PATTERN
    uint8_t minutes;          // JOB_TIME
    uint8_t seconds;          // JOB_TIME
} piezo_job_t;

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;
static led_state_t s_prev_state = LED_STATE_BOOT;
static led_voice_t s_prev_voice = LED_VOICE_IDLE;
static bool s_ready;
static bool s_connected_once;
static int64_t s_disconnected_since_us;

// The server cycles the session every hour or two and the gadget
// reconnects within seconds; beeping on every such reconnect is noise.
// Only the first connect after boot, and recovery from a disconnect
// of at least this long, get the pi-po.
#define RECONNECT_BEEP_MIN_US (5LL * 60 * 1000000)

static void piezo_silence(void) {
    ledc_set_duty(PIEZO_MODE, PIEZO_CHANNEL, 0);
    ledc_update_duty(PIEZO_MODE, PIEZO_CHANNEL);
}

#if CONFIG_HOMEHUB_ESP32_S3_N16R8_BEEP_SPEAKER
// The same notes as 16 kHz sine tones on the MAX98357A, with a short
// fade at both ends so they do not click. Generated on-device: these
// beeps need no network, which is what makes them usable as the
// failure signal when the TTS service is unreachable.
static bool speaker_tone(uint16_t freq_hz, uint16_t duration_ms, int amplitude) {
    // Never interleave with TTS speech on the shared I2S bus.
    for (int waited = 0; tts_say_busy() && waited < 100; waited++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (tts_say_busy()) return false;
    const int total = duration_ms * 16;  // frames at 16 kHz
    const int fade = 80;                 // 5 ms
    int16_t buf[160];
    double phase = 0;
    const double step = 2 * M_PI * freq_hz / 16000.0;
    for (int done = 0; done < total;) {
        int n = total - done < 160 ? total - done : 160;
        for (int i = 0; i < n; i++) {
            int at = done + i;
            double gain = 1.0;
            if (at < fade) gain = (double)at / fade;
            if (total - at < fade) gain = (double)(total - at) / fade;
            buf[i] = (int16_t)(sin(phase) * amplitude * gain);
            phase += step;
        }
        if (voice_board_speaker_write_16k_mono(buf, n) != ESP_OK) {
            return false;
        }
        done += n;
    }
    return true;
}
#endif

static bool piezo_tone(uint16_t freq_hz, uint16_t duration_ms, int amplitude) {
#if CONFIG_HOMEHUB_ESP32_S3_N16R8_BEEP_SPEAKER
    return speaker_tone(freq_hz, duration_ms, amplitude);
#else
    if (ledc_set_freq(PIEZO_MODE, PIEZO_TIMER, freq_hz) != ESP_OK) {
        ESP_LOGW(TAG, "could not set %u Hz", freq_hz);
        piezo_silence();
        return false;
    }
    ledc_set_duty(PIEZO_MODE, PIEZO_CHANNEL, PIEZO_DUTY_50);
    ledc_update_duty(PIEZO_MODE, PIEZO_CHANNEL);
    vTaskDelay(pdMS_TO_TICKS(duration_ms));
    piezo_silence();
    return true;
#endif
}

static void piezo_play_notes(const piezo_note_t *notes, int count, int gap_ms,
                             int amplitude) {
    for (int i = 0; i < count; i++) {
        if (!piezo_tone(notes[i].freq_hz, notes[i].duration_ms, amplitude)) return;
        // Also after the last note, so queued patterns stay separate.
        vTaskDelay(pdMS_TO_TICKS(gap_ms));
    }
}

static void piezo_play(piezo_pattern_t pattern) {
#if CONFIG_HOMEHUB_ESP32_S3_N16R8_BEEP_SPEAKER
    if (pattern == PATTERN_REC_START) {
        // The start cue is short and lands in the recording; make it
        // clearly audible without lengthening it.
        piezo_play_notes(SCORE_PI_SHORT, 1, GAP_MS, 20000);
        return;
    }
#endif
    const piezo_score_t *score = &SCORES[pattern];
    piezo_play_notes(score->notes, score->count, GAP_MS, 7000);
}

static void piezo_play_alert(void) {
    piezo_play_notes(SCORE_ALERT, 4, TIME_GAP_MS, 7000);
    vTaskDelay(pdMS_TO_TICKS(TIME_GROUP_MS));
    piezo_play_notes(SCORE_ALERT, 4, TIME_GAP_MS, 7000);
}

// One unit of beep.time: a long note per ten, a short note per one.
static bool piezo_play_unit(int value, uint16_t freq_hz) {
    for (int i = 0; i < value / 10; i++) {
        if (!piezo_tone(freq_hz, TIME_LONG_MS, 7000)) return false;
        vTaskDelay(pdMS_TO_TICKS(TIME_GAP_MS));
    }
    for (int i = 0; i < value % 10; i++) {
        if (!piezo_tone(freq_hz, TIME_SHORT_MS, 7000)) return false;
        vTaskDelay(pdMS_TO_TICKS(TIME_GAP_MS));
    }
    return true;
}

static void piezo_play_time(int minutes, int seconds) {
    if (minutes == 0 && seconds == 0) {
        piezo_play_alert();
        return;
    }
    if (!piezo_tone(BU_HZ, NOTE_MS, 7000)) return;
    vTaskDelay(pdMS_TO_TICKS(TIME_START_MS));
    if (minutes > 0 && !piezo_play_unit(minutes, PO_HZ)) return;
    if (minutes > 0 && seconds > 0) {
        vTaskDelay(pdMS_TO_TICKS(TIME_GROUP_MS));
    }
    if (seconds > 0) piezo_play_unit(seconds, PI_HZ);
}

static void piezo_task(void *arg) {
    (void)arg;
    piezo_job_t job;
    while (xQueueReceive(s_queue, &job, portMAX_DELAY) == pdTRUE) {
        switch (job.kind) {
            case JOB_TIME:
                piezo_play_time(job.minutes, job.seconds);
                break;
            case JOB_ALERT:
                piezo_play_alert();
                break;
            default:
                piezo_play(job.pattern);
                break;
        }
    }
}

static bool piezo_queue_job(const piezo_job_t *job) {
    if (!s_ready) return false;
    if (xQueueSend(s_queue, job, 0) != pdTRUE) {
        ESP_LOGW(TAG, "pattern queue full; dropping kind %d", (int)job->kind);
        return false;
    }
    return true;
}

static void piezo_queue(piezo_pattern_t pattern) {
    const piezo_job_t job = {.kind = JOB_PATTERN, .pattern = pattern};
    (void)piezo_queue_job(&job);
}

bool piezo_beep_time(int minutes, int seconds) {
    if (minutes < 0 || minutes > 99 || seconds < 0 || seconds > 59) {
        return false;
    }
    const piezo_job_t job = {
        .kind = JOB_TIME,
        .minutes = (uint8_t)minutes,
        .seconds = (uint8_t)seconds,
    };
    return piezo_queue_job(&job);
}

bool piezo_beep_alert(void) {
    const piezo_job_t job = {.kind = JOB_ALERT};
    return piezo_queue_job(&job);
}

bool piezo_beep_error(void) {
    const piezo_job_t job = {.kind = JOB_PATTERN, .pattern = PATTERN_ERROR};
    return piezo_queue_job(&job);
}

bool piezo_reaction_init(void) {
    if (s_ready) return true;

    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(6, sizeof(piezo_job_t));
    if (!s_lock || !s_queue) {
        ESP_LOGW(TAG, "could not allocate piezo task state");
        return false;
    }

    const ledc_timer_config_t timer_cfg = {
        .speed_mode = PIEZO_MODE,
        .duty_resolution = PIEZO_RESOLUTION,
        .timer_num = PIEZO_TIMER,
        .freq_hz = PO_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    if (ledc_timer_config(&timer_cfg) != ESP_OK) {
        ESP_LOGW(TAG, "LEDC timer init failed");
        return false;
    }

    const ledc_channel_config_t channel_cfg = {
        .gpio_num = PIEZO_GPIO,
        .speed_mode = PIEZO_MODE,
        .channel = PIEZO_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = PIEZO_TIMER,
        .duty = 0,
        .hpoint = 0,
        .sleep_mode = LEDC_SLEEP_MODE_NO_ALIVE_NO_PD,
    };
    if (ledc_channel_config(&channel_cfg) != ESP_OK) {
        ESP_LOGW(TAG, "LEDC channel init failed on GPIO%d", PIEZO_GPIO);
        return false;
    }
    piezo_silence();

    if (xTaskCreate(piezo_task, "piezo", 3072, NULL, 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "could not create piezo task");
        return false;
    }

    s_ready = true;
    ESP_LOGI(TAG, "piezo reaction sounds on GPIO%d", PIEZO_GPIO);
    return true;
}

void piezo_reaction_set_state(led_state_t state) {
    if (!s_ready) return;
    bool queue = false;
    int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (state == LED_STATE_WS_CONNECTED &&
        s_prev_state != LED_STATE_WS_CONNECTED) {
        queue = !s_connected_once ||
                (s_disconnected_since_us != 0 &&
                 now_us - s_disconnected_since_us >= RECONNECT_BEEP_MIN_US);
        s_connected_once = true;
        s_disconnected_since_us = 0;
    } else if (state != LED_STATE_WS_CONNECTED &&
               s_prev_state == LED_STATE_WS_CONNECTED) {
        s_disconnected_since_us = now_us;
    }
    s_prev_state = state;
    xSemaphoreGive(s_lock);
    if (queue) piezo_queue(PATTERN_BOOT_CONNECT);
}

void piezo_reaction_set_voice(led_voice_t voice) {
    if (!s_ready) return;
    piezo_pattern_t pattern;
    bool queue = true;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    led_voice_t prev = s_prev_voice;
    s_prev_voice = voice;
    xSemaphoreGive(s_lock);

    if (voice == prev) return;
    switch (voice) {
        case LED_VOICE_LISTENING:
            pattern = PATTERN_REC_START;
            break;
        case LED_VOICE_TRANSCRIBING:
            pattern = PATTERN_REC_END;
            break;
        case LED_VOICE_THINKING:
            pattern = PATTERN_THINKING;
            break;
        case LED_VOICE_ERROR:
            pattern = PATTERN_ERROR;
            break;
        case LED_VOICE_IDLE:
            // Done only after a reply was buffering/speaking. Entering
            // SPEAKING itself would overlap the spoken reply on boards
            // with a speaker; returning to IDLE is the completion edge.
            if (prev == LED_VOICE_BUFFERING || prev == LED_VOICE_SPEAKING) {
                pattern = PATTERN_DONE;
            } else {
                queue = false;
            }
            break;
        default:
            queue = false;
            break;
    }
    if (queue) piezo_queue(pattern);
}

#else  // piezo disabled, or another board

bool piezo_reaction_init(void) { return true; }
void piezo_reaction_set_state(led_state_t state) { (void)state; }
void piezo_reaction_set_voice(led_voice_t voice) { (void)voice; }
bool piezo_beep_time(int minutes, int seconds) {
    (void)minutes; (void)seconds; return false;
}
bool piezo_beep_alert(void) { return false; }
bool piezo_beep_error(void) { return false; }

#endif
