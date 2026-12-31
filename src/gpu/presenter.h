// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_GPU_PRESENTER_H
#define RISTRETTO_GPU_PRESENTER_H

#include <stdbool.h>
#include <stdint.h>

#include "gpu/gx_draw.h"

// Present the EFB on the TV and the GamePad.

typedef struct {
    uint32_t xfb_ea;
    uint32_t lines;         // of picture
    bool     idle_pattern;  // draw the test pattern while there is no framebuffer
    bool     narrow;        // 4:3
} PresenterView;

bool presenter_init(void);
void presenter_shutdown(void);

bool presenter_update(GXDrawPipeline *draw, const PresenterView *view);

uint32_t presenter_take_count(void);

#endif  // RISTRETTO_GPU_PRESENTER_H
