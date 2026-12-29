// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_UI_PICTURE_H
#define RISTRETTO_UI_PICTURE_H

#include <stdbool.h>
#include <stdint.h>

#include "ui/banner_archive.h"

uint8_t *picture_decode(BannerSpan file, uint32_t *width, uint32_t *height);

bool picture_selftest(void);

#endif  // RISTRETTO_UI_PICTURE_H
