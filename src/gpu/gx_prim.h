// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_GPU_GX_PRIM_H
#define RISTRETTO_GPU_GX_PRIM_H

#include <stdint.h>

#include <gx2/enum.h>

#include "gpu/gx_fifo.h"

// Strips, fans, and quads all become triangle lists so that they can share a (much cheaper) draw.
GX2PrimitiveMode gx_prim_mode(GXPrimitive prim);

uint32_t gx_prim_append_indices(uint16_t *out, uint32_t at, GXPrimitive prim, uint32_t base,
                                uint32_t n);

#endif  // RISTRETTO_GPU_GX_PRIM_H
