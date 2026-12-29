// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_AUDIO_AUDIO_OUT_H
#define RISTRETTO_AUDIO_AUDIO_OUT_H

#include <stdbool.h>
#include <stdint.h>

// TV and Gamepad stereo audio out

typedef struct {
    uint32_t queued;
    uint32_t restarts;  // times playback caught up with, or fell too far behind, the stream
} AudioOutStats;

bool audio_out_init(void);
void audio_out_shutdown(void);

void audio_out_set_rate(uint32_t hz);
void audio_out_write(const int16_t *src, uint32_t frames);

// Prevent playback from replaying the same bit of audio over and over on failure
void audio_out_silence(void);

AudioOutStats audio_out_stats(void);

#endif  // RISTRETTO_AUDIO_AUDIO_OUT_H
