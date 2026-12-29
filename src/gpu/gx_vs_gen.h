// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_GPU_GX_VS_GEN_H
#define RISTRETTO_GPU_GX_VS_GEN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gpu/gx2_shader.h"
#include "gpu/gx_transform.h"
#include "gpu/gx_xf.h"

#ifdef __cplusplus
extern "C" {
#endif

// Vertex programs that carry out the XF unit.

// Uniform registers.
enum {
    GX_VS_PROJECTION = 0,     // 4 columns
    GX_VS_POSITION   = 4,     // 64 rows
    GX_VS_NORMAL     = 68,    // 32 rows
    GX_VS_POST       = 100,   // 64 rows
    GX_VS_LIGHT      = 164,   // GX_VS_LIGHT_ROWS for each of 8 lights
    GX_VS_COLOR      = 212,   // material 0 and 1 + ambient 0 and 1
    GX_VS_SCALE      = 216,   // position, normal, -, -, then one per texcoord attribute
    GX_VS_INDEX      = 219,   // matrix indices
    GX_VS_REGISTERS  = 222,
};

#define GX_VS_LIGHT_ROWS 6u

// Everything that shapes a program.
typedef struct {
    uint8_t index_words;
    uint8_t has_normal;
    uint8_t has_color[2];
    uint8_t tex_attributes;
    uint8_t num_chans;
    uint8_t dual_tex;
    uint8_t emit_color1;
    uint8_t emit_fog;
    uint8_t num_texcoords;
    uint8_t slot[8];
    uint8_t keep_q;
    uint8_t num_texgens;
    XfLitChannel color[2], alpha[2];
    XfTexMtxInfo texgen[8];
    XfPostMtxInfo post[8];
} GXVsKey;

// Describe the program for the current XF state.
bool gx_vs_gen_key(GXVsKey *key, const XfConfig *xf, GXGatherNeeds *needs);

void gx_vs_gen_set_attributes(GXVsKey *key, const GXGatherFormat *format);

size_t gx_vs_gen(uint8_t *buf, size_t cap, const GXVsKey *key, Gx2VsShape *shape);

void gx_vs_gen_light_rows(const XfLight *light, float out[GX_VS_LIGHT_ROWS][4]);
void gx_vs_gen_color_rows(const XfConfig *xf, float out[4][4]);

#ifdef __cplusplus
}
#endif

#endif  // RISTRETTO_GPU_GX_VS_GEN_H
