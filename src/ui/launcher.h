// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

// The list of games on the SD card.

#ifndef RISTRETTO_UI_LAUNCHER_H
#define RISTRETTO_UI_LAUNCHER_H

#include <stdbool.h>
#include <stddef.h>

#define LAUNCHER_XFB_EA 0x93700000u

typedef enum {
    LAUNCHER_PICKED,
    LAUNCHER_NO_GAMES,
    LAUNCHER_CLOSED,
} LauncherResult;

LauncherResult launcher_run(const char *sd, bool (*running)(void), char *path, size_t path_size);

void launcher_message(const char *title, const char *detail);

#endif  // RISTRETTO_UI_LAUNCHER_H
