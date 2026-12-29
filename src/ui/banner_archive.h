// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_UI_BANNER_ARCHIVE_H
#define RISTRETTO_UI_BANNER_ARCHIVE_H

#include <stdbool.h>
#include <stdint.h>

// The title banner container decoder.

#define BANNER_LANGUAGES  10u
#define BANNER_NAME_CHARS 42u

typedef struct {
    const uint8_t *data;
    uint32_t       size;
} BannerSpan;

bool banner_u8_find(BannerSpan archive, const char *path, BannerSpan *out);

bool banner_u8_find_name(BannerSpan archive, const char *name, BannerSpan *out);

bool banner_open(BannerSpan opening, BannerSpan *archive);

bool banner_title(BannerSpan opening, uint32_t language, char *out, uint32_t out_size);

uint8_t *banner_unpack(BannerSpan member, uint32_t *size);

bool banner_archive_selftest(void);

#endif  // RISTRETTO_UI_BANNER_ARCHIVE_H
