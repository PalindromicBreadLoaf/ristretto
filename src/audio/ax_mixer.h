// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_AUDIO_AX_MIXER_H
#define RISTRETTO_AUDIO_AX_MIXER_H

#include <stdbool.h>
#include <stdint.h>

// Command lists and voices for AX

#define AX_FRAME_SAMPLES  96u
#define AX_REMOTE_SAMPLES 18u

typedef struct {
    // Main, aux A, aux B, and aux C
    int32_t  bus[12][AX_FRAME_SAMPLES];
    int32_t  remote[8][AX_REMOTE_SAMPLES];
    uint32_t crc;
    bool     old_commands;
    bool     filters;
    uint16_t main_volume;
    uint16_t aux_volume[3];
    uint32_t compressor_pos;

    uint32_t unknown_commands;
} AxMixer;

bool ax_mixer_knows(uint32_t crc);
void ax_mixer_reset(AxMixer *m, uint32_t crc);
// Returns the number of frames written so they can be reported to the CPU.
uint32_t ax_mixer_run(AxMixer *m, uint32_t list_ea, uint32_t words);

bool ax_mixer_selftest(void);

#endif  // RISTRETTO_AUDIO_AX_MIXER_H
