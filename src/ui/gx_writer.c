// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/gx_writer.h"

#include <math.h>
#include <string.h>

#define EFB_WIDTH   640u
#define EFB_HEIGHT  480u
#define ORIGIN      342
#define FAR_Z       16777215.0f
#define PALETTE_AT  0x200u

static void room(GxWriter *w, uint32_t len) {
    if (w->used + len > GXW_BUFFER) gxw_flush(w);
}

static void put8(GxWriter *w, uint32_t v) {
    w->buffer[w->used++] = (uint8_t)v;
}

static void put16(GxWriter *w, uint32_t v) {
    put8(w, v >> 8);
    put8(w, v);
}

static void put32(GxWriter *w, uint32_t v) {
    put16(w, v >> 16);
    put16(w, v);
}

static uint32_t float_bits(float f) {
    uint32_t v;
    memcpy(&v, &f, sizeof v);
    return v;
}

void gxw_init(GxWriter *w, GxwSink sink, void *user) {
    memset(w, 0, sizeof *w);
    w->sink = sink;
    w->user = user;
}

void gxw_flush(GxWriter *w) {
    if (w->used) w->sink(w->user, w->buffer, w->used);
    w->used = 0;
}

void gxw_bp(GxWriter *w, uint8_t reg, uint32_t value) {
    room(w, 5);
    put8(w, 0x61);
    put32(w, (uint32_t)reg << 24 | (value & 0xFFFFFFu));
}

static void put_cp(GxWriter *w, uint8_t reg, uint32_t value) {
    room(w, 6);
    put8(w, 0x08);
    put8(w, reg);
    put32(w, value);
}

void gxw_xf(GxWriter *w, uint16_t address, const uint32_t *values, uint32_t count) {
    room(w, 5u + 4u * count);
    put8(w, 0x10);
    put16(w, count - 1u);
    put16(w, address);
    for (uint32_t i = 0; i < count; ++i) put32(w, values[i]);
}

void gxw_xf_floats(GxWriter *w, uint16_t address, const float *values, uint32_t count) {
    uint32_t bits[16];
    for (uint32_t i = 0; i < count; ++i) bits[i] = float_bits(values[i]);
    gxw_xf(w, address, bits, count);
}

static void put_xf(GxWriter *w, uint16_t address, uint32_t value) {
    gxw_xf(w, address, &value, 1);
}

static void put_matrix_rows(GxWriter *w) {
    uint32_t packed[2] = {0, 0};
    for (uint32_t i = 0; i < 4; ++i) {
        packed[0] |= (uint32_t)w->rows[i] << (6u * (i + 1u));
        packed[1] |= (uint32_t)w->rows[4 + i] << (6u * i);
    }
    put_cp(w, 0x30, packed[0]);
    put_cp(w, 0x40, packed[1]);
    gxw_xf(w, 0x1018, packed, 2);
}

void gxw_begin_frame(GxWriter *w, float width, float height) {
    memset(w->rows, GXW_IDENTITY, sizeof w->rows);
    put_matrix_rows(w);
    put_cp(w, 0x70, 1u | 4u << 1 | 1u << 13 | 5u << 14 | 1u << 21 | 4u << 22 | 1u << 30);
    put_cp(w, 0x80, 9u | 9u << 9 | 9u << 18 | 9u << 27 | 1u << 31);
    put_cp(w, 0x90, 9u << 5 | 9u << 14 | 9u << 23);

    const float viewport[6] = {EFB_WIDTH / 2.0f, -(EFB_HEIGHT / 2.0f), FAR_Z,
                               ORIGIN + EFB_WIDTH / 2.0f, ORIGIN + EFB_HEIGHT / 2.0f, FAR_Z};
    gxw_xf_floats(w, 0x101A, viewport, 6);
    const float half_depth = 1.0f / 2000.0f;    // z from -1000 to 1000
    const float projection[6] = {2.0f / width, -1.0f, -2.0f / height, 1.0f, -half_depth, -0.5f};
    gxw_xf_floats(w, 0x1020, projection, 6);
    put_xf(w, 0x1026, 1);
    put_xf(w, 0x1012, 0);
    const float identity[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    gxw_xf_floats(w, GXW_IDENTITY * 4u, identity, 12);
    gxw_scissor(w, 0, 0, EFB_WIDTH, EFB_HEIGHT);
    gxw_bp(w, 0x59, (uint32_t)ORIGIN >> 1 | (uint32_t)(ORIGIN >> 1) << 10);

    gxw_bp(w, 0x40, 0);           // no depth test
    gxw_bp(w, 0x42, 0);
    gxw_bp(w, 0x43, 0);           // RGB8 with 24-bit depth
    gxw_bp(w, 0xEE, 0);           // no fog
    gxw_bp(w, 0xF1, 0);
    gxw_bp(w, 0xF5, 0);           // no depth texture
    gxw_bp(w, 0x0F, 0xFFFFFFu);
    gxw_bp(w, 0x66, 0x001000u);   // forget cached textures
    gxw_bp(w, 0x66, 0x001100u);
}

void gxw_end_frame(GxWriter *w, uint32_t xfb_ea, uint32_t rgb) {
    gxw_blend(w, 0, 1, 0, 0);
    gxw_bp(w, 0x41, 1u << 3 | 1u << 4);    // let the clear reach colour and alpha
    gxw_bp(w, 0x40, 1u | 7u << 1 | 1u << 4);
    gxw_bp(w, 0x4F, 0xFF00u | (rgb >> 16 & 0xFFu));
    gxw_bp(w, 0x50, rgb & 0xFFFFu);
    gxw_bp(w, 0x51, 0xFFFFFFu);
    gxw_bp(w, 0x49, 0);
    gxw_bp(w, 0x4A, (EFB_WIDTH - 1u) | (EFB_HEIGHT - 1u) << 10);
    gxw_bp(w, 0x4B, (xfb_ea & 0x1FFFFFFFu) >> 5);
    gxw_bp(w, 0x4D, EFB_WIDTH * 2u >> 5);
    gxw_bp(w, 0x4E, 0x100);
    gxw_bp(w, 0x53, 21u << 12 | 0u);
    gxw_bp(w, 0x54, 22u | 21u << 6);
    gxw_bp(w, 0x52, 1u << 14 | 1u << 11 | 3u);
    gxw_flush(w);
}

void gxw_scissor(GxWriter *w, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    gxw_bp(w, 0x20, (y + ORIGIN) | (x + ORIGIN) << 12);
    gxw_bp(w, 0x21, (y + height + ORIGIN - 1u) | (x + width + ORIGIN - 1u) << 12);
}

void gxw_position_matrix(GxWriter *w, const float m[3][4]) {
    gxw_xf_floats(w, 0, &m[0][0], 12);
}

void gxw_texture_matrix(GxWriter *w, uint32_t row, const float m[2][4]) {
    gxw_xf_floats(w, (uint16_t)(row * 4u), &m[0][0], 8);
}

void gxw_modes(GxWriter *w, uint32_t texgens, uint32_t coords, uint32_t stages, uint32_t indirect_stages) {
    gxw_bp(w, 0x00, texgens | 1u << 4 | (stages - 1u) << 10 | indirect_stages << 16);
    put_xf(w, 0x103F, texgens);
    put_xf(w, 0x1009, 1);
    put_xf(w, 0x1008, 1u | coords << 4);
    put_cp(w, 0x50, 1u << 9 | 1u << 13);
    put_cp(w, 0x60, 0x5555u & ((1u << 2u * coords) - 1u));
}

void gxw_texgen(GxWriter *w, uint32_t index, bool project, uint32_t source, uint32_t row) {
    const uint32_t input = source < 2u ? source : source + 1u;
    put_xf(w, (uint16_t)(0x1040u + index), (project ? 2u : 0u) | (source < 4u ? 4u : 0u) | input << 7);
    if (w->rows[index] == row) return;
    w->rows[index] = (uint8_t)row;
    put_matrix_rows(w);
}

void gxw_channel(GxWriter *w, bool vertex_color, bool vertex_alpha, const uint8_t material[4]) {
    put_xf(w, 0x100C, (uint32_t)material[0] << 24 | (uint32_t)material[1] << 16 |
                      (uint32_t)material[2] << 8 | material[3]);
    put_xf(w, 0x100E, vertex_color);
    put_xf(w, 0x1010, vertex_alpha);
}

void gxw_texture(GxWriter *w, uint32_t map, const GxwTexture *t, uint32_t wrap_s, uint32_t wrap_t) {
    const uint8_t bank = (uint8_t)((map < 4u ? 0x80u : 0xA0u) + (map & 3u));
    if (t->palette_ea) {
        const uint32_t at = PALETTE_AT + 32u * map;
        gxw_bp(w, 0x64, (t->palette_ea & 0x1FFFFFFFu) >> 5);
        gxw_bp(w, 0x65, at | (((uint32_t)t->palette_count + 15u) >> 4) << 10);
        gxw_bp(w, (uint8_t)(bank + 0x18u), at | (uint32_t)t->palette_format << 10);
    }
    gxw_bp(w, bank, wrap_s | wrap_t << 2 | 1u << 4 | (t->max_lod ? 6u : 4u) << 5);
    gxw_bp(w, (uint8_t)(bank + 0x04u), (uint32_t)t->max_lod * 16u << 8);
    gxw_bp(w, (uint8_t)(bank + 0x08u),
           (t->width - 1u) | (t->height - 1u) << 10 | (uint32_t)t->format << 20);
    gxw_bp(w, (uint8_t)(bank + 0x14u), (t->ea & 0x1FFFFFFFu) >> 5);
}

void gxw_tev_order(GxWriter *w, uint32_t stage, uint32_t coord, uint32_t map, uint32_t color) {
    static const uint8_t channels[9] = {0, 1, 0, 1, 0, 1, 7, 5, 6};
    const uint32_t order = (map < 8u && coord < 8u ? map | coord << 3 | 1u << 6 : 0u) |
                           (uint32_t)(color < 9u ? channels[color] : 7u) << 7;
    w->order = stage & 1u ? w->order | order << 12 : order;
    gxw_bp(w, (uint8_t)(0x28u + stage / 2u), w->order);
}

static uint32_t combine(const GxwCombiner *c) {
    const bool compare = c->op >= 8u;
    return (compare ? 3u : c->bias & 3u) << 16 | (c->op & 1u) << 18 | (c->clamp & 1u) << 19 |
           (compare ? c->op >> 1 & 3u : c->scale & 3u) << 20 | (c->dest & 3u) << 22;
}

void gxw_tev_color(GxWriter *w, uint32_t stage, const GxwCombiner *c) {
    gxw_bp(w, (uint8_t)(0xC0u + 2u * stage), combine(c) | (c->in[0] & 15u) << 12 | (c->in[1] & 15u) << 8 |
                                             (c->in[2] & 15u) << 4 | (c->in[3] & 15u));
}

void gxw_tev_alpha(GxWriter *w, uint32_t stage, const GxwCombiner *c, uint32_t ras_swap, uint32_t tex_swap) {
    gxw_bp(w, (uint8_t)(0xC1u + 2u * stage), combine(c) | (c->in[0] & 7u) << 13 | (c->in[1] & 7u) << 10 |
                                             (c->in[2] & 7u) << 7 | (c->in[3] & 7u) << 4 | tex_swap << 2 |
                                             ras_swap);
}

static void put_ksel(GxWriter *w, uint32_t index, uint32_t shift, uint32_t mask, uint32_t value) {
    w->ksel[index] = (w->ksel[index] & ~(mask << shift)) | (value & mask) << shift;
    gxw_bp(w, (uint8_t)(0xF6u + index), w->ksel[index]);
}

void gxw_tev_konst(GxWriter *w, uint32_t stage, uint32_t color, uint32_t alpha) {
    put_ksel(w, stage / 2u, stage & 1u ? 14 : 4, 0x3FFu, (color & 31u) | (alpha & 31u) << 5);
}

void gxw_tev_swap(GxWriter *w, uint32_t table, const uint8_t rgba[4]) {
    put_ksel(w, 2u * table, 0, 15u, (rgba[0] & 3u) | (rgba[1] & 3u) << 2);
    put_ksel(w, 2u * table + 1u, 0, 15u, (rgba[2] & 3u) | (rgba[3] & 3u) << 2);
}

void gxw_tev_register(GxWriter *w, uint32_t reg, bool konst, const int16_t rgba[4]) {
    const uint32_t type = (uint32_t)konst << 23;
    gxw_bp(w, (uint8_t)(0xE0u + 2u * reg), ((uint32_t)rgba[0] & 0x7FFu) | ((uint32_t)rgba[3] & 0x7FFu) << 12 | type);
    gxw_bp(w, (uint8_t)(0xE1u + 2u * reg), ((uint32_t)rgba[2] & 0x7FFu) | ((uint32_t)rgba[1] & 0x7FFu) << 12 | type);
}

void gxw_indirect_matrix(GxWriter *w, uint32_t index, const float m[2][3]) {
    float largest = 0.0f;
    for (uint32_t i = 0; i < 6; ++i) largest = fmaxf(largest, fabsf(m[i / 3u][i % 3u]));
    int exponent = 0;
    if (largest > 0.0f && isfinite(largest)) frexpf(largest, &exponent);
    if (exponent < -17) exponent = -17;
    if (exponent > 14) exponent = 14;
    const uint32_t scale = (uint32_t)(exponent + 17);
    for (uint32_t col = 0; col < 3; ++col) {
        uint32_t value = (scale >> 2u * col & 3u) << 22;
        for (uint32_t row = 0; row < 2; ++row) {
            const float fixed = fminf(fmaxf(ldexpf(m[row][col], 10 - exponent), -1024.0f), 1023.0f);
            value |= ((uint32_t)(int32_t)fixed & 0x7FFu) << 11u * row;
        }
        gxw_bp(w, (uint8_t)(0x06u + 3u * index + col), value);
    }
}

void gxw_blend(GxWriter *w, uint32_t type, uint32_t src, uint32_t dst, uint32_t logic) {
    gxw_bp(w, 0x41, (type == 1u || type == 3u ? 1u : 0u) | (type == 2u ? 2u : 0u) | 1u << 3 |
                    (dst & 7u) << 5 | (src & 7u) << 8 | (type == 3u ? 1u << 11 : 0u) | (logic & 15u) << 12);
}

void gxw_alpha_compare(GxWriter *w, uint32_t f0, uint32_t ref0, uint32_t op, uint32_t f1, uint32_t ref1) {
    gxw_bp(w, 0xF3, ref0 | ref1 << 8 | (f0 & 7u) << 16 | (f1 & 7u) << 19 | (op & 3u) << 22);
}

void gxw_quad(GxWriter *w, const GxwVertex v[4], uint32_t coords) {
    room(w, 3u + 4u * (16u + 8u * coords));
    put8(w, 0x80);
    put16(w, 4);
    for (uint32_t i = 0; i < 4; ++i) {
        put32(w, float_bits(v[i].x));
        put32(w, float_bits(v[i].y));
        put32(w, float_bits(v[i].z));
        for (uint32_t c = 0; c < 4; ++c) put8(w, v[i].color[c]);
        for (uint32_t t = 0; t < coords; ++t) {
            put32(w, float_bits(v[i].uv[t][0]));
            put32(w, float_bits(v[i].uv[t][1]));
        }
    }
}
