// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_UI_FONT_H
#define RISTRETTO_UI_FONT_H

#include <ft2build.h>
#include FT_FREETYPE_H
#include <stdint.h>

// Kindly borrowed from the vWii. Thank you vWii.

FT_Face ui_font(void);

uint32_t ui_next_char(const char **text);

#endif  // RISTRETTO_UI_FONT_H
