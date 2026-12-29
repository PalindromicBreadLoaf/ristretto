// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_UI_BANNER_SOUND_H
#define RISTRETTO_UI_BANNER_SOUND_H

#include <stdbool.h>
#include <stdint.h>

#include "ui/banner_archive.h"

// Decodes the music of a banner.

typedef struct {
    const uint8_t *data;
    int16_t  coefs[16];
    int32_t  y1, y2;
} BannerVoice;

int16_t banner_voice_next(BannerVoice *voice, uint32_t at);

typedef struct {
    BannerVoice voice[2];
    uint32_t channels, rate;
    uint32_t at, end, loop_start;
    bool     loops;
} BannerSound;

bool banner_sound_open(BannerSound *s, BannerSpan file);

void banner_sound_read(BannerSound *s, int16_t *out, uint32_t frames);

#endif  // RISTRETTO_UI_BANNER_SOUND_H
