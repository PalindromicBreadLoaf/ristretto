// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_GPU_GX_TRANSFORM_H
#define RISTRETTO_GPU_GX_TRANSFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gpu/gx_vertex.h"
#include "gpu/gx_xf.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const GXFifoState  *fifo;
    const GXArrayTable *arrays;
    GXGuestRead         read;
    void               *user;
    const XfConfig     *xf;
    uint8_t             vat;
    uint8_t             pos_mtx;
    const uint8_t      *tex_mtx;
} GXTransformIn;

#define GX_TRANSFORM_ABSENT 0xFF

typedef struct {
    uint8_t stride;
    uint8_t color[2];      // offsets of 4 floats
    uint8_t tex[8];        // offsets of tex_comps floats
    uint8_t tex_comps[8];  // 2, or 3 to keep the projective q
} GXTransformFormat;

// Work out how to turn the current vertex format into `format`.
bool gx_transform_begin(const GXTransformIn *in, const GXTransformFormat *format);

typedef struct {
    bool    normal;
    bool    color[2];
    uint8_t tex;
} GXGatherNeeds;

enum {
    GX_GATHER_F32   = 4,
    GX_GATHER_INDEX = 5,   // four u8 matrix indices
    GX_GATHER_COLOR = 6,
};

typedef struct {
    uint8_t format;
    uint8_t comps;
    uint8_t offset;
} GXGatherAttribute;

typedef struct {
    float   scale[10];
    uint8_t stride;
    uint8_t count;
    uint8_t index_words;
    uint8_t has_normal;
    uint8_t has_color[2];
    uint8_t tex;
    uint8_t zero;
    GXGatherAttribute attr[3 + 2 + 2 + 8];
    uint8_t zero2[3];
} GXGatherFormat;

// Like gx_transform_begin() but only collect the attributes a vertex program needs.
bool gx_transform_begin_gather(const GXTransformIn *in, const GXGatherNeeds *needs,
                               GXGatherFormat *format);

bool gx_transform_add(const uint8_t *src, size_t src_bytes, uint32_t num_vertices, void *out);
void gx_transform_flush(void);

#define GX_TRANSFORM_MAX_SOURCES 14u
typedef struct {
    uint32_t ea;
    uint32_t size;
} GXSourceRange;
void gx_transform_note_sources(const uint8_t *src, uint32_t num_vertices);
uint32_t gx_transform_take_sources(GXSourceRange out[GX_TRANSFORM_MAX_SOURCES]);

bool gx_transform_selftest(void);

#ifdef __cplusplus
}
#endif

#endif  // RISTRETTO_GPU_GX_TRANSFORM_H
