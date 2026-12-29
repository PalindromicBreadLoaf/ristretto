// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_UI_GAME_ART_H
#define RISTRETTO_UI_GAME_ART_H

#include <stdbool.h>
#include <stdint.h>

#include "ui/banner_layout.h"

// Loads banners and covers in the background. Also caches them to the sd card for future use.

typedef enum {
    ART_ICON,
    ART_BANNER,
    ART_COVER,
    ART_KINDS,
} ArtKind;

typedef enum {
    ART_WAITING,
    ART_READY,
    ART_MISSING,
} ArtState;

typedef struct {
    ArtState      state;
    BannerLayout *layout;
    GxwTexture    cover;
    BannerSpan    sound;
} Art;

bool game_art_start(const char *folder, uint32_t num_games);
void game_art_stop(void);

Art game_art_get(ArtKind kind, uint32_t game, const char *path, const char *id);

void game_art_frame(void);

const char *game_art_title(uint32_t game);

#endif  // RISTRETTO_UI_GAME_ART_H
