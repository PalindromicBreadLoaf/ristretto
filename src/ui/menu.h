// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_UI_MENU_H
#define RISTRETTO_UI_MENU_H

#include <stdbool.h>
#include <stdint.h>

#include "disc/disc.h"

// Pseudo Wii menu replacement
// Still deciding whether I want this to be a full vWii replacement or just
// a game launcher

typedef struct {
    char path[256];
    DiscSummary disc;
} MenuGame;

typedef enum {
    MENU_PICKED,
    MENU_CLOSED,
    MENU_FAILED,
} MenuResult;

MenuResult menu_run(const MenuGame *games, uint32_t count, const char *cache, bool (*running)(void),
                    uint32_t *selected);

#endif  // RISTRETTO_UI_MENU_H
