// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_GPU_GX_PEEK_H
#define RISTRETTO_GPU_GX_PEEK_H

#include <stdbool.h>
#include <stdint.h>

#include "gpu/gx_draw.h"

// The CPU's view of the EFB.

// Graphics thread only.
void gx_peek_start(GXDrawPipeline *draw);
void gx_peek_shutdown(void);
// Call for every BP command before the pixel engine tells the guest about it.
void gx_peek_notify_bp(uint8_t command, uint32_t value);

uint32_t gx_peek_read(uint32_t ea);

#endif  // RISTRETTO_GPU_GX_PEEK_H
