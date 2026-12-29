// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_AUDIO_ZELDA_MIXER_H
#define RISTRETTO_AUDIO_ZELDA_MIXER_H

#include <stdbool.h>
#include <stdint.h>

// Voice decoding, resampling, and mixing for the Wii revisions of JAudio.

#define ZELDA_FRAME_SAMPLES 0x50u

typedef int16_t ZeldaBuffer[ZELDA_FRAME_SAMPLES];

typedef struct {
    ZeldaBuffer front_left, front_right, back_left, back_right;
    ZeldaBuffer front_left_reverb, front_right_reverb, back_left_reverb, back_right_reverb;
    ZeldaBuffer aux_reverb[2];
    ZeldaBuffer aux[3];
    int16_t  reverb_tail[4][8];
    uint16_t reverb_block[4];

    int16_t  resampling[0x100];
    int16_t  patterns[4][0x40];
    int16_t  sine[0x80];
    int16_t  afc[0x20];
    uint32_t vpb_base;
    uint32_t reverb_pb_base;
    uint32_t aram_base;

    uint16_t volume;
    uint32_t out_left, out_right;
} ZeldaMixer;

void zelda_mixer_reset(ZeldaMixer *m);
void zelda_mixer_setup(ZeldaMixer *m, uint32_t vpb_base, uint32_t tables, uint32_t afc_coeffs,
                       uint32_t reverb_pb_base);

void zelda_mixer_begin_frame(ZeldaMixer *m);
void zelda_mixer_add_voice(ZeldaMixer *m, uint32_t voice);

void zelda_mixer_end_frame(ZeldaMixer *m);

bool zelda_mixer_selftest(void);

#endif  // RISTRETTO_AUDIO_ZELDA_MIXER_H
