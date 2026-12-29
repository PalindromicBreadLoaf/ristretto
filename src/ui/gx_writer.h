// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_UI_GX_WRITER_H
#define RISTRETTO_UI_GX_WRITER_H

#include <stdbool.h>
#include <stdint.h>

// GX command composition for drawing banners via the same GX -> GX2 pipeline games use.

#define GXW_BUFFER 8192u

typedef void (*GxwSink)(void *user, const uint8_t *bytes, uint32_t len);

typedef struct {
    GxwSink  sink;
    void    *user;
    uint32_t used;
    uint32_t ksel[8];    // registers shared by swap tables and constant selections
    uint32_t order;
    uint8_t  rows[8];
    uint8_t  buffer[GXW_BUFFER];
} GxWriter;

typedef struct {
    float x, y, z;
    uint8_t color[4];
    float uv[8][2];
} GxwVertex;

typedef struct {
    uint32_t ea, palette_ea;
    uint16_t width, height, palette_count;
    uint8_t  format, palette_format, max_lod;
} GxwTexture;

typedef struct {
    uint8_t in[4];    // a, b, c, d
    uint8_t op, bias, scale, clamp, dest, konst;
} GxwCombiner;

enum { GXW_NONE = 0xFF, GXW_IDENTITY = 60 };

void gxw_init(GxWriter *w, GxwSink sink, void *user);
void gxw_flush(GxWriter *w);

void gxw_bp(GxWriter *w, uint8_t reg, uint32_t value);
void gxw_xf(GxWriter *w, uint16_t address, const uint32_t *values, uint32_t count);
void gxw_xf_floats(GxWriter *w, uint16_t address, const float *values, uint32_t count);

void gxw_begin_frame(GxWriter *w, float width, float height);
void gxw_end_frame(GxWriter *w, uint32_t xfb_ea, uint32_t rgb);

void gxw_scissor(GxWriter *w, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
void gxw_position_matrix(GxWriter *w, const float m[3][4]);
void gxw_texture_matrix(GxWriter *w, uint32_t row, const float m[2][4]);

void gxw_modes(GxWriter *w, uint32_t texgens, uint32_t coords, uint32_t stages, uint32_t indirect_stages);
void gxw_texgen(GxWriter *w, uint32_t index, bool project, uint32_t source, uint32_t row);
void gxw_channel(GxWriter *w, bool vertex_color, bool vertex_alpha, const uint8_t material[4]);
void gxw_texture(GxWriter *w, uint32_t map, const GxwTexture *texture, uint32_t wrap_s, uint32_t wrap_t);
void gxw_tev_order(GxWriter *w, uint32_t stage, uint32_t coord, uint32_t map, uint32_t color);
void gxw_tev_color(GxWriter *w, uint32_t stage, const GxwCombiner *c);
void gxw_tev_alpha(GxWriter *w, uint32_t stage, const GxwCombiner *c, uint32_t ras_swap, uint32_t tex_swap);
void gxw_tev_konst(GxWriter *w, uint32_t stage, uint32_t color, uint32_t alpha);
void gxw_tev_swap(GxWriter *w, uint32_t table, const uint8_t rgba[4]);
void gxw_tev_register(GxWriter *w, uint32_t reg, bool konst, const int16_t rgba[4]);
void gxw_indirect_matrix(GxWriter *w, uint32_t index, const float m[2][3]);
void gxw_blend(GxWriter *w, uint32_t type, uint32_t src, uint32_t dst, uint32_t logic);
void gxw_alpha_compare(GxWriter *w, uint32_t f0, uint32_t ref0, uint32_t op, uint32_t f1, uint32_t ref1);

void gxw_quad(GxWriter *w, const GxwVertex v[4], uint32_t coords);

#endif  // RISTRETTO_UI_GX_WRITER_H
