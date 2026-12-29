// Heavily adapted from the Wii Banner Player as found in USB Loader GX. All copyright belongs to those
// listed below.
//
// Copyright (c) 2010 - Wii Banner Player Project
// Copyright (c) 2012 - Dimok
//
// This software is provided 'as-is', without any express or implied warranty. In no event will the
// authors be held liable for any damages arising from the use of this software.
//
// Permission is granted to anyone to use this software for any purpose, including commercial
// applications, and to alter it and redistribute it freely, subject to the following restrictions:
//
// 1. The origin of this software must not be misrepresented; you must not claim that you wrote the
// original software. If you use this software in a product, an acknowledgment in the product
// documentation would be appreciated but is not required.
//
// 2. Altered source versions must be plainly marked as such, and must not be misrepresented as being
// the original software.
//
// 3. This notice may not be removed or altered from any source distribution.

#ifndef RISTRETTO_UI_BANNER_LAYOUT_H
#define RISTRETTO_UI_BANNER_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

#include "ui/banner_archive.h"
#include "ui/gx_writer.h"

// Renders and plays the banners shown in the UI.

typedef struct BannerLayout BannerLayout;

BannerLayout *banner_layout_load(BannerSpan archive, uint32_t ea, const char *name, const char *language);
BannerLayout *banner_layout_load_named(BannerSpan archive, uint32_t ea, const char *name,
                                       const char *animation, const char *language);
void banner_layout_free(BannerLayout *layout);

void banner_layout_set_frame(BannerLayout *layout, float frame);

void banner_layout_pose(BannerLayout *layout, const char *object, float frame);
void banner_layout_show(BannerLayout *layout, const char *pane, bool visible);
void banner_layout_move(BannerLayout *layout, const char *pane, float x, float y);
void banner_layout_resize(BannerLayout *layout, const char *pane, float w, float h);
void banner_layout_retexture(BannerLayout *layout, const char *material, const char *texture);

typedef struct {
    float   x, y, w, h;
    uint8_t alpha;
} BannerPlace;

typedef void (*BannerHook)(void *user, const char *pane, BannerPlace place);

void banner_layout_draw(const BannerLayout *layout, GxWriter *w, const float view[3][4], float squeeze,
                        uint8_t alpha);
void banner_layout_draw_with(const BannerLayout *layout, GxWriter *w, const float view[3][4], float squeeze,
                             uint8_t alpha, BannerHook hook, void *user);

#endif  // RISTRETTO_UI_BANNER_LAYOUT_H
