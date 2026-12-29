// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_UI_SETTINGS_H
#define RISTRETTO_UI_SETTINGS_H

#include <stdbool.h>
#include <stdint.h>

#include "ui/banner_archive.h"
#include "ui/gx_writer.h"

// The settings screen with all 0 settings

enum { SETTINGS_NOTHING = -2, SETTINGS_BACK = -1 };

void settings_load(BannerSpan resources);
void settings_unload(void);

void settings_draw(GxWriter *w, float alpha, int32_t focus);

int32_t settings_at(float x, float y);
int32_t settings_next(int32_t from, int32_t step);
void settings_press(int32_t item);

#endif  // RISTRETTO_UI_SETTINGS_H
