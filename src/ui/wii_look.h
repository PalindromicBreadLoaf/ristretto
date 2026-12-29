// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_UI_WII_LOOK_H
#define RISTRETTO_UI_WII_LOOK_H

#include <stdbool.h>
#include <stdint.h>

#include "ui/banner_archive.h"
#include "ui/gx_writer.h"
#include "ui/menu_draw.h"

// Draws the vWii Menu's channel grid, buttons, and banner screen.
// As always plucked from the vWii itself.

#define WII_LOOK_COLUMNS 4u
#define WII_LOOK_ROWS    3u
#define WII_LOOK_PAGE    (WII_LOOK_COLUMNS * WII_LOOK_ROWS)

typedef enum {
    LOOK_NONE,
    LOOK_TILE,
    LOOK_WII,
    LOOK_SD,
    LOOK_MAIL,
    LOOK_LEFT,
    LOOK_RIGHT,
    LOOK_BACK,
    LOOK_START,
    LOOK_PARTS,
} LookPart;

#define WII_LOOK_BACKGROUND 0xD8DAE1FFu

typedef struct {
    float scale_x, scale_y, x, y;
} LookZoom;

typedef bool (*LookIcon)(uint32_t channel, MenuRect r);

uint8_t *wii_look_load(BannerSpan *resources);
uint8_t *wii_look_load_font(uint32_t *size);
bool wii_look_open(BannerSpan resources);
void wii_look_close(void);

void wii_look_update(float now, LookPart focus);

void wii_look_background(GxWriter *w);
void wii_look_grid(GxWriter *w, LookZoom zoom, float page, uint32_t pages, LookIcon icon);
void wii_look_ring(GxWriter *w, MenuRect tile, float age);
void wii_look_name(GxWriter *w, MenuRect tile, float age, const char *name);
void wii_look_buttons(GxWriter *w, LookZoom zoom, bool left, bool right);
void wii_look_channel(GxWriter *w, MenuRect r, float alpha, float edge);
void wii_look_hand(GxWriter *w, float x, float y);

MenuRect wii_look_tile(uint32_t channel, float page);
LookPart wii_look_part_at(float x, float y, bool channel);

#endif  // RISTRETTO_UI_WII_LOOK_H
