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

#pragma once

#include <stdbool.h>

#include "led_status.h"

// Optional piezo-disc reaction sounds for the ESP32-S3 N16R8 + INMP441
// board. The implementation is compiled only for that board, and a negative
// CONFIG_HOMEHUB_ESP32_S3_N16R8_PIEZO_GPIO disables it. All entry points are
// non-blocking: state changes only queue a pattern for the piezo task.
#if CONFIG_HOMEHUB_VOICE_BOARD_ESP32_S3_N16R8_INMP441
bool piezo_reaction_init(void);
void piezo_reaction_set_state(led_state_t state);
void piezo_reaction_set_voice(led_voice_t voice);
// Muse's beep.time / beep.alert commands: queue a coded time (minutes
// 0-99, seconds 0-59; see piezo_reaction.c) or the alert pattern.
// False when the beeper is off or its queue is full.
bool piezo_beep_time(int minutes, int seconds);
bool piezo_beep_alert(void);
// The error pattern, for a local failure the user should hear about
// (e.g. the TTS service could not be reached).
bool piezo_beep_error(void);
#else
static inline bool piezo_reaction_init(void) { return true; }
static inline void piezo_reaction_set_state(led_state_t state) { (void)state; }
static inline void piezo_reaction_set_voice(led_voice_t voice) { (void)voice; }
static inline bool piezo_beep_time(int minutes, int seconds) {
    (void)minutes; (void)seconds; return false;
}
static inline bool piezo_beep_alert(void) { return false; }
static inline bool piezo_beep_error(void) { return false; }
#endif
