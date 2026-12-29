// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_UI_WII_FONT_H
#define RISTRETTO_UI_WII_FONT_H

#include <stdbool.h>
#include <stdint.h>

#include "ui/banner_archive.h"

// Use the vWii's font. Thanks again vWii.

#define WII_FONT_SIDE 192u

typedef struct WiiFont WiiFont;

typedef struct {
    uint32_t width, height;
    float    left, top;
    float    advance;
    const uint8_t *coverage;
} WiiGlyph;

WiiFont *wii_font_open(BannerSpan file);
void wii_font_close(WiiFont *font);

bool wii_font_glyph(WiiFont *font, uint32_t character, float size_x, float size_y, WiiGlyph *out);

#endif  // RISTRETTO_UI_WII_FONT_H
