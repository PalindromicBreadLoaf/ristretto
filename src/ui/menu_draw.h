// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_UI_MENU_DRAW_H
#define RISTRETTO_UI_MENU_DRAW_H

#include <stdbool.h>
#include <stdint.h>

#include "ui/gx_writer.h"

// UI drawing things

#define MENU_WIDTH  (640.0f * 4.0f / 3.0f)
#define MENU_HEIGHT 480.0f

typedef struct {
    float x, y, w, h;
} MenuRect;

typedef enum { TEXT_LEFT, TEXT_CENTER, TEXT_RIGHT } MenuAlign;

bool menu_draw_open(void);
void menu_draw_close(void);
bool menu_draw_use_font(uint8_t *file, uint32_t size);

void menu_draw_begin(GxWriter *w);
void menu_draw_end(GxWriter *w, uint32_t background);
void menu_draw_invalidate(void);

void menu_clip(GxWriter *w, MenuRect area);
void menu_rect(GxWriter *w, MenuRect r, uint32_t color);
void menu_panel(GxWriter *w, MenuRect r, float radius, uint32_t color);
void menu_round_off(GxWriter *w, MenuRect r, float radius, uint32_t color);
void menu_glow(GxWriter *w, MenuRect r, float spread, uint32_t color);
void menu_image(GxWriter *w, const GxwTexture *image, MenuRect r, uint32_t color);

float menu_text_width(const char *text, float size);
void menu_text(GxWriter *w, float x, float baseline, float size, float limit, MenuAlign align,
               uint32_t color, const char *text);
void menu_text_zoomed(GxWriter *w, float x, float baseline, float size, float zoom, float limit, MenuAlign align,
                      uint32_t color, const char *text);

#endif  // RISTRETTO_UI_MENU_DRAW_H
