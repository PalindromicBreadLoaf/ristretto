// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

// Guest draw pipeline

#ifndef RISTRETTO_GPU_GX_DRAW_H
#define RISTRETTO_GPU_GX_DRAW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <coreinit/time.h>
#include <gx2/sampler.h>
#include <gx2/texture.h>
#include <gx2r/buffer.h>

#include "gpu/gx2_bind.h"
#include "gpu/gx_efb.h"
#include "gpu/gx_fifo.h"
#include "gpu/gx_state.h"
#include "gpu/gx_tev.h"
#include "gpu/gx_texture.h"
#include "gpu/gx_transform.h"
#include "gpu/gx_vertex.h"
#include "gpu/gx_vs_bind.h"
#include "gpu/gx_xf.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*GXBPNotify)(void *user, uint8_t command, uint32_t value);

// Host callbacks the pipeline needs.
typedef struct {
    GXGuestRead  read_guest;
    GXBPNotify   notify_bp;
    void        *user;
} GXDrawCallbacks;

// Generated shader trios retained by a draw pipeline.
#define GX_DRAW_SHADER_CACHE_CAP 512

// The shader-structure signature a bound shader was built for.
typedef struct {
    bool     valid;
    bool     has_color1;
    uint8_t  num_stages;
    uint8_t  num_ind_stages;
    uint8_t  projected;
    uint8_t  wide;
    uint16_t rescaled;
    uint32_t num_texcoords;
    TevStage stage[GX_TEV_MAX_STAGES];
    uint8_t  swap[4][4];
    TevPixelState pixel;
    TevIndirectStage indirect_stage[4];
    uint8_t  tex_slot[8];   // distinct sampled texcoord slots
    bool     texgen[8];
} GXDrawShaderSig;

typedef struct {
    Gx2BoundShader bound;
    GXDrawShaderSig sig;
    uint32_t        last_used;
} GXDrawShaderCacheEntry;

typedef struct {
    uint32_t hits;
    uint32_t misses;
    uint32_t evictions;
    uint32_t entries;
} GXDrawShaderCacheStats;

typedef struct {
    uint32_t clears;
    uint32_t prims;
} GXDrawStats;

// Primitives that share all GPU state.
typedef struct {
    bool        open;
    bool        plan_dirty;
    bool        on_gpu;         // the GPU performs transforms over gx_transform
    uint8_t     vat;
    uint8_t     mode;           // GX2PrimitiveMode of the merged draw
    const GXDrawShaderCacheEntry *shader;
    GX2Texture *textures[GX2_BIND_MAX_SAMPLERS];
    GXVsKey     key;            // of `program` along with `gather`
    GXGatherFormat gather;
    const Gx2VertexProgram *program;
    uint32_t    stride;         // of a vertex, in bytes
    uint8_t    *vertices;       // reserved stream memory
    uint32_t    capacity;       // in bytes
    uint32_t    num_vertices;
    uint32_t    num_indices;
} GXDrawBatch;

typedef struct {
    GXDrawCallbacks cb;

    // Accumulated GX state
    GXFifoState   fifo;      // vertex descriptor + VATs
    XfConfig      xf;        // transform-unit registers
    TevConfig     tev;       // TEV combiner pipeline
    uint32_t      bp[256];
    bool          bp_written[256];
    uint32_t      bp_mask;
    GXRenderState render;    // fixed-function render-state BP registers
    GXTextureCache texture;  // BP texture units, TLUT memory, and GX2 resources
    GXArrayTable  arr;       // CP array bases/strides for indexed attributes
    uint32_t      geom_mtx_index;   // MATINDEX_A position/normal matrix index
    uint8_t       tex_mtx_index[8]; // MATINDEX_A/B per-texcoord texture matrix index

    GXDrawShaderCacheEntry shader_cache[GX_DRAW_SHADER_CACHE_CAP];
    uint32_t               shader_cache_hash[GX_DRAW_SHADER_CACHE_CAP];
    uint32_t               shader_cache_count;
    uint32_t               shader_cache_clock;
    uint32_t               shader_cache_hits;
    uint32_t               shader_cache_misses;
    uint32_t               shader_cache_evictions;

    GXDrawBatch batch;
    // Both imply that the batch has been issued.
    bool        state_dirty;
    bool        flat_depth;     // the Z texture stands in for the depth range
    float       flat_depth_value;
    bool        issue_dirty;
    const GX2VertexShader *issued_vs;
    uint8_t     xf_written[XF_REGISTERS_END * 4u];   // transform unit memory as last loaded

    int                    shader;
    bool                   tev_dirty;
    float                  ps_cfile[GX_TEV_PS_CFILE_COUNT][4];
    uint8_t                stale_colors;

    GXEfb efb;
    bool  live;
    bool  efb_bound;

    bool dry_run;

    uint32_t frame;       // counts copies to the external framebuffer
    OSTime   frame_stamp; // GPU time that completes the last of them
    uint32_t prims;
    uint32_t verts;
    GXDrawStats stats;
    bool     ok;
} GXDrawPipeline;

bool gx_draw_init(GXDrawPipeline *p, const GXDrawCallbacks *cb);

void gx_draw_shutdown(GXDrawPipeline *p);

void gx_draw_shutdown_after_gpu_idle(GXDrawPipeline *p);

void gx_draw_reset_state(GXDrawPipeline *p);

void gx_draw_begin_frame(GXDrawPipeline *p);

bool gx_draw_enable_live(GXDrawPipeline *p);

size_t gx_draw_submit(GXDrawPipeline *p, const uint8_t *fifo, size_t len);

// Prepare a GX FIFO command stream.
uint32_t gx_draw_execute(GXDrawPipeline *p, const uint8_t *fifo, size_t len);

bool gx_draw_copy_efb(GXDrawPipeline *p, bool depth, GXTextureCopy *out);

void gx_draw_release_context(GXDrawPipeline *p);

void gx_draw_suspend(GXDrawPipeline *p);
void gx_draw_resume(GXDrawPipeline *p);

const GXTextureCopy *gx_draw_xfb(GXDrawPipeline *p, uint32_t ea);

GXDrawShaderCacheStats gx_draw_shader_cache_stats(const GXDrawPipeline *p);

int gx_draw_selftest(void);

#ifdef __cplusplus
}
#endif

#endif  // RISTRETTO_GPU_GX_DRAW_H
