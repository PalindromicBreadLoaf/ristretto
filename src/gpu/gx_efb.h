// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

// Guest EFB resources and their GX2 state bridge.

#ifndef RISTRETTO_GPU_GX_EFB_H
#define RISTRETTO_GPU_GX_EFB_H

#include <stdbool.h>

#include <gx2/context.h>
#include <gx2/surface.h>

#include "gpu/gx2_bind.h"
#include "gpu/gx_state.h"
#include "gpu/gx_texture.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    GX_EFB_WIDTH = 640,
    GX_EFB_HEIGHT = 528,
};

// Host pixels per EFB pixel each way while a title runs.
#ifndef GX_EFB_SCALE
#define GX_EFB_SCALE 1
#endif

typedef struct {
    GX2ContextState *context;
    GX2ColorBuffer color;
    GX2DepthBuffer depth;
    GX2Texture color_view;
    GX2Texture depth_view;
    GX2Sampler point;
    GX2Sampler linear;
    Gx2BoundShader clear_shader;
    Gx2BoundShader copy_shader;
    Gx2BoundShader depth_shader;
    Gx2BoundShader luma_shader;
    float luma_cfile[GX_TEV_PS_CFILE_COUNT][4];
    bool ready;
} GXEfb;

void gx_efb_set_scale(uint32_t scale);
uint32_t gx_efb_scale(void);

bool gx_efb_init(GXEfb *efb);
void gx_efb_shutdown(GXEfb *efb);

void gx_efb_release_targets(GXEfb *efb);
bool gx_efb_create_targets(GXEfb *efb);

bool gx_efb_bind(GXEfb *efb);
void gx_efb_apply_viewport(const GXViewportState *viewport);
void gx_efb_apply_scissor(const GXScissorState *scissor);
void gx_efb_apply_line_width(uint32_t lpsize);
void gx_efb_apply_color_mask(bool color_enable, bool alpha_enable);
bool gx_efb_clear(GXEfb *efb, const GXClearState *clear);

bool gx_efb_copy(GXEfb *efb, const GXCopyState *copy, bool has_alpha, GXTextureCopy *out);

void gx_efb_patch(GXEfb *efb, const GXTextureCopy *copy, const GX2Texture *texture, uint32_t x,
                  uint32_t y);

#ifdef __cplusplus
}
#endif

#endif  // RISTRETTO_GPU_GX_EFB_H
