// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_prim.h"

GX2PrimitiveMode gx_prim_mode(GXPrimitive prim) {
    switch (prim) {
    case GX_PRIM_LINES:
    case GX_PRIM_LINE_STRIP: return GX2_PRIMITIVE_MODE_LINES;
    case GX_PRIM_POINTS:     return GX2_PRIMITIVE_MODE_POINTS;
    default:                 return GX2_PRIMITIVE_MODE_TRIANGLES;
    }
}

uint32_t gx_prim_append_indices(uint16_t *out, uint32_t at, GXPrimitive prim, uint32_t base,
                                uint32_t n) {
    uint16_t *o = out + at;
#define TRIANGLE(a, b, c) (o[0] = (uint16_t)(base + (a)), o[1] = (uint16_t)(base + (b)), \
                           o[2] = (uint16_t)(base + (c)), o += 3)
    switch (prim) {
    case GX_PRIM_QUADS:
    case GX_PRIM_QUADS_2:
        for (uint32_t i = 0; i + 3 < n; i += 4) {
            TRIANGLE(i, i + 1, i + 2);
            TRIANGLE(i, i + 2, i + 3);
        }
        break;
    case GX_PRIM_TRIANGLES:
        for (uint32_t i = 0; i + 2 < n; i += 3) TRIANGLE(i, i + 1, i + 2);
        break;
    case GX_PRIM_TRIANGLE_STRIP:
        for (uint32_t i = 0; i + 2 < n; ++i) TRIANGLE(i, i + 1 + (i & 1), i + 2 - (i & 1));
        break;
    case GX_PRIM_TRIANGLE_FAN:
        for (uint32_t i = 1; i + 1 < n; ++i) TRIANGLE(0, i, i + 1);
        break;
    case GX_PRIM_LINE_STRIP:
        for (uint32_t i = 0; i + 1 < n; ++i, o += 2) {
            o[0] = (uint16_t)(base + i);
            o[1] = (uint16_t)(base + i + 1);
        }
        break;
    default:
        for (uint32_t i = 0; i < n; ++i) *o++ = (uint16_t)(base + i);
        break;
    }
#undef TRIANGLE
    return (uint32_t)(o - out);
}
