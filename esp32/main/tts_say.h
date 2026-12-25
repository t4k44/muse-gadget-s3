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

// Speak text through the local TTS service (CONFIG_HOMEHUB_TTS_URL):
// POST {"text": ...}, play the returned 16 kHz mono WAV on the speaker.
// Runs on its own task; returns false when busy, unconfigured, or the
// task couldn't start. Only boards with
// voice_board_speaker_write_16k_mono() link this in.
bool tts_say(const char *text);
bool tts_say_busy(void);
// Stop the current speech (a button press during a reply).
void tts_say_stop(void);
