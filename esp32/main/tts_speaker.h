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

#include "esp_err.h"

#include <stddef.h>
#include <stdint.h>

// Local TTS playback on boards with a speaker on the mic's 16 kHz I2S
// bus: write 16 kHz mono int16 PCM. Implemented by the board file
// (voice_board_esp32_s3_n16r8_inmp441.c); boards without it must not call it.
esp_err_t voice_board_speaker_write_16k_mono(const int16_t *pcm, size_t frames);
