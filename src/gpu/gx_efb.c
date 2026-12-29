// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_efb.h"

#include <malloc.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <gx2/context.h>
#include <gx2/clear.h>
#include <gx2/draw.h>
#include <gx2/enum.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/surface.h>
#include <gx2/utils.h>
#include <gx2r/surface.h>
#include <whb/log.h>

#include "gpu/gx_stream.h"
#include "gpu/gx_tev.h"
#include "gpu/shader_gen.h"

static uint32_t s_scale = GX_EFB_SCALE;

static const float kIdentity[16] = {
    1.0f, 0.0f, 0.0f, 0.0f,
    0.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.0f, 1.0f, 0.0f,
    0.0f, 0.0f, 0.0f, 1.0f,
};

static GX2ChannelMask color_mask(bool color_enable, bool alpha_enable) {
    if (color_enable && alpha_enable) return GX2_CHANNEL_MASK_RGBA;
    if (color_enable) return GX2_CHANNEL_MASK_RGB;
    if (alpha_enable) return GX2_CHANNEL_MASK_A;
    return (GX2ChannelMask)0;
}

typedef struct {
    float position[3];
    float color[4];
    float texcoord[2];
} QuadVertex;

static bool build_quad_shader(Gx2BoundShader *out, const TevConfig *tev, bool textured,
                              bool split_depth) {
    const GX2AttribStream attribs[3] = {
        {
            .location = 0, .buffer = 0, .offset = offsetof(QuadVertex, position),
            .format = GX2_ATTRIB_FORMAT_FLOAT_32_32_32,
            .type = GX2_ATTRIB_INDEX_PER_VERTEX, .aluDivisor = 0,
            .mask = GX2_SEL_MASK(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, GX2_SQ_SEL_Z, GX2_SQ_SEL_1),
            .endianSwap = GX2_ENDIAN_SWAP_DEFAULT,
        },
        {
            .location = 1, .buffer = 0, .offset = offsetof(QuadVertex, color),
            .format = GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32,
            .type = GX2_ATTRIB_INDEX_PER_VERTEX, .aluDivisor = 0,
            .mask = GX2_SEL_MASK(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, GX2_SQ_SEL_Z, GX2_SQ_SEL_W),
            .endianSwap = GX2_ENDIAN_SWAP_DEFAULT,
        },
        {
            .location = 2, .buffer = 0, .offset = offsetof(QuadVertex, texcoord),
            .format = GX2_ATTRIB_FORMAT_FLOAT_32_32,
            .type = GX2_ATTRIB_INDEX_PER_VERTEX, .aluDivisor = 0,
            .mask = GX2_SEL_MASK(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, GX2_SQ_SEL_0, GX2_SQ_SEL_1),
            .endianSwap = GX2_ENDIAN_SWAP_DEFAULT,
        },
    };
    if (!tev) return gx2_bind_build_direct(out, false, split_depth, attribs, 3);
    return gx2_bind_build_tev_ex(out, tev, true, NULL, attribs, textured ? 3u : 2u);
}

static bool init_shaders(GXEfb *efb) {
    TevConfig tev;
    gx_tev_reset(&tev);
    tev.stage[0].color.d = GX_CC_RASC;
    tev.stage[0].alpha.d = GX_CA_RASA;
    if (!build_quad_shader(&efb->clear_shader, &tev, false, false)) return false;

    if (!build_quad_shader(&efb->copy_shader, NULL, true, false)) return false;
    if (!build_quad_shader(&efb->depth_shader, NULL, true, true)) return false;

    static const float weight[3] = {66.0f / 256.0f, 129.0f / 256.0f, 25.0f / 256.0f};
    gx_tev_reset(&tev);
    tev.num_stages = 3;
    for (uint8_t i = 0; i < 3; ++i) {
        TevStage *stage = &tev.stage[i];
        *stage = tev.stage[0];
        stage->tex_enable = true;
        stage->tswap = (uint8_t)(i + 1u);
        stage->kcsel = (uint8_t)(16u + 4u * i);   // K0 red, green, blue
        stage->color = (TevCombiner){.a = GX_CC_ZERO, .b = GX_CC_TEXC, .c = GX_CC_KONST,
                                     .d = i ? GX_CC_CPREV : GX_CC_C0, .clamp = true};
        stage->alpha = (TevCombiner){.a = GX_CA_ZERO, .b = GX_CA_ZERO, .c = GX_CA_ZERO,
                                     .d = GX_CA_TEXA, .clamp = true};
        for (uint8_t c = 0; c < 3; ++c) tev.swap[i + 1u][c] = i;
        tev.swap[i + 1u][3] = 3;
        tev.konst[0][i] = weight[i];
        tev.color[1][i] = 16.0f / 255.0f;
    }
    if (!build_quad_shader(&efb->luma_shader, &tev, true, false)) return false;
    gx_tev_build_ps_cfile(&tev, efb->luma_cfile);
    return true;
}

static bool draw_quad(const float color[4], float z, float s0, float t0, float s1, float t1) {
    QuadVertex *v = gx_stream_alloc(4u * sizeof *v);
    if (!v) return false;
    for (uint32_t i = 0; i < 4; ++i) {
        const bool right = i & 1u, top = i & 2u;
        v[i] = (QuadVertex){
            .position = {right ? 1.0f : -1.0f, top ? 1.0f : -1.0f, z},
            .color = {color[0], color[1], color[2], color[3]},
            // NDC +y is surface row 0.
            .texcoord = {right ? s1 : s0, top ? t0 : t1},
        };
    }
    gx_stream_flush(v, 4u * sizeof *v);
    GX2SetVertexUniformReg(0, 16, (void *)kIdentity);
    GX2SetAttribBuffer(0, 4u * sizeof *v, sizeof *v, v);
    GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLE_STRIP, 4, 0, 1);
    return true;
}

static void apply_overwrite(bool color, bool alpha, bool depth) {
    GX2SetDepthOnlyControl(depth, depth, GX2_COMPARE_FUNC_ALWAYS);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, color || alpha);
    gx_efb_apply_color_mask(color, alpha);
    GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ZERO,
                       GX2_BLEND_COMBINE_MODE_ADD, TRUE, GX2_BLEND_MODE_ONE,
                       GX2_BLEND_MODE_ZERO, GX2_BLEND_COMBINE_MODE_ADD);
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CW, FALSE, FALSE);
}

static void apply_shader(const Gx2BoundShader *shader, const float (*cfile)[4]) {
    GX2SetFetchShader(&shader->fs);
    GX2SetVertexShader(&shader->vs);
    GX2SetPixelShader(&shader->ps);
    if (cfile) GX2SetPixelUniformReg(0, GX_TEV_PS_CFILE_COUNT * 4, (void *)cfile);
}

static void init_view(GX2Texture *view, const GX2Surface *surface, GX2SurfaceFormat format) {
    memset(view, 0, sizeof *view);
    view->surface = *surface;
    view->surface.format = format;
    view->viewNumMips = 1;
    view->viewNumSlices = 1;
}

static bool create_target(GX2Surface *surface, GX2RResourceFlags bind) {
    const GX2RResourceFlags flags = bind | GX2R_RESOURCE_BIND_TEXTURE |
                                    GX2R_RESOURCE_USAGE_GPU_READ | GX2R_RESOURCE_USAGE_GPU_WRITE;
    return GX2RCreateSurface(surface, flags) ||
           GX2RCreateSurface(surface, flags | GX2R_RESOURCE_USAGE_FORCE_MEM2);
}

void gx_efb_release_targets(GXEfb *efb) {
    GX2Surface *const surfaces[] = {&efb->color.surface, &efb->depth.surface};
    for (uint32_t i = 0; i < 2; ++i) {
        if (surfaces[i]->image) GX2RDestroySurfaceEx(surfaces[i], GX2R_RESOURCE_BIND_NONE);
        surfaces[i]->image = NULL;
    }
    efb->ready = false;
}

bool gx_efb_create_targets(GXEfb *efb) {
    if (!create_target(&efb->color.surface, GX2R_RESOURCE_BIND_COLOR_BUFFER) ||
        !create_target(&efb->depth.surface, GX2R_RESOURCE_BIND_DEPTH_BUFFER)) {
        gx_efb_release_targets(efb);
        return false;
    }
    GX2InitColorBufferRegs(&efb->color);
    GX2InitDepthBufferRegs(&efb->depth);
    GX2InitDepthBufferHiZEnable(&efb->depth, FALSE);
    init_view(&efb->color_view, &efb->color.surface, GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8);
    init_view(&efb->depth_view, &efb->depth.surface, efb->depth.surface.format);
    WHBLogPrintf("gx_efb: %ux%u colour=%p depth=%p", (unsigned)efb->color.surface.width,
                 (unsigned)efb->color.surface.height, efb->color.surface.image,
                 efb->depth.surface.image);

    efb->ready = true;
    return true;
}

void gx_efb_set_scale(uint32_t scale) {
    s_scale = scale;
}

uint32_t gx_efb_scale(void) {
    return s_scale;
}

bool gx_efb_init(GXEfb *efb) {
    if (!efb) return false;
    memset(efb, 0, sizeof(*efb));

    efb->context = memalign(GX2_CONTEXT_STATE_ALIGNMENT, sizeof(*efb->context));
    if (!efb->context) return false;
    GX2SetupContextStateEx(efb->context, TRUE);

    efb->color.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    efb->color.surface.width = GX_EFB_WIDTH * s_scale;
    efb->color.surface.height = GX_EFB_HEIGHT * s_scale;
    efb->color.surface.depth = 1;
    efb->color.surface.mipLevels = 1;
    efb->color.surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    efb->color.surface.aa = GX2_AA_MODE1X;
    efb->color.surface.use = GX2_SURFACE_USE_COLOR_BUFFER | GX2_SURFACE_USE_TEXTURE;
    efb->color.surface.tileMode = GX2_TILE_MODE_DEFAULT;
    efb->color.viewNumSlices = 1;
    GX2CalcSurfaceSizeAndAlignment(&efb->color.surface);

    efb->depth.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    efb->depth.surface.width = GX_EFB_WIDTH * s_scale;
    efb->depth.surface.height = GX_EFB_HEIGHT * s_scale;
    efb->depth.surface.depth = 1;
    efb->depth.surface.mipLevels = 1;
    efb->depth.surface.format = GX2_SURFACE_FORMAT_FLOAT_R32;
    efb->depth.surface.aa = GX2_AA_MODE1X;
    efb->depth.surface.use = GX2_SURFACE_USE_DEPTH_BUFFER | GX2_SURFACE_USE_TEXTURE;
    efb->depth.surface.tileMode = GX2_TILE_MODE_DEFAULT;
    efb->depth.viewNumSlices = 1;
    efb->depth.depthClear = 1.0f;
    GX2CalcSurfaceSizeAndAlignment(&efb->depth.surface);
    GX2InitSampler(&efb->point, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);
    GX2InitSampler(&efb->linear, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_LINEAR);

    if (!init_shaders(efb) || !gx_efb_create_targets(efb)) goto fail;
    return true;

fail:
    gx_efb_shutdown(efb);
    return false;
}

void gx_efb_shutdown(GXEfb *efb) {
    if (!efb) return;
    gx2_bind_free(&efb->clear_shader);
    gx2_bind_free(&efb->copy_shader);
    gx2_bind_free(&efb->depth_shader);
    gx2_bind_free(&efb->luma_shader);
    gx_efb_release_targets(efb);
    free(efb->context);
    memset(efb, 0, sizeof(*efb));
}

bool gx_efb_bind(GXEfb *efb) {
    if (!efb || !efb->ready) return false;
    GX2SetContextState(efb->context);
    GX2SetColorBuffer(&efb->color, GX2_RENDER_TARGET_0);
    GX2SetDepthBuffer(&efb->depth);
    GX2SetRasterizerClipControl(TRUE, TRUE);
    return true;
}

void gx_efb_apply_viewport(const GXViewportState *viewport) {
    if (!viewport) return;
    GX2SetViewport(viewport->x * s_scale, viewport->y * s_scale,
                   viewport->width * s_scale, viewport->height * s_scale,
                   viewport->near_z, viewport->far_z);
}

void gx_efb_apply_scissor(const GXScissorState *scissor) {
    if (!scissor) return;
    GX2SetScissor(scissor->x * s_scale, scissor->y * s_scale,
                  scissor->width * s_scale, scissor->height * s_scale);
}

void gx_efb_apply_line_width(uint32_t lpsize) {
    const float line = (float)(lpsize & 0xFFu) * (s_scale / 6.0f);
    const float point = (float)((lpsize >> 8) & 0xFFu) * (s_scale / 6.0f);
    GX2SetLineWidth(line);
    GX2SetPointSize(point, point);
}

void gx_efb_apply_color_mask(bool color_enable, bool alpha_enable) {
    const GX2ChannelMask mask = color_mask(color_enable, alpha_enable);
    GX2SetTargetChannelMasks(mask, (GX2ChannelMask)0, (GX2ChannelMask)0, (GX2ChannelMask)0,
                             (GX2ChannelMask)0, (GX2ChannelMask)0, (GX2ChannelMask)0,
                             (GX2ChannelMask)0);
}

bool gx_efb_clear(GXEfb *efb, const GXClearState *clear) {
    if (!efb || !clear || !gx_efb_bind(efb) || clear->rect.width == 0 ||
        clear->rect.height == 0) {
        return false;
    }

    const bool full_efb = clear->rect.x == 0 && clear->rect.y == 0 &&
                          clear->rect.width == GX_EFB_WIDTH &&
                          clear->rect.height == GX_EFB_HEIGHT;
    if (full_efb) {
        if (clear->color_enable && clear->alpha_enable && clear->depth_enable) {
            GX2ClearBuffersEx(&efb->color, &efb->depth, clear->color[0], clear->color[1],
                              clear->color[2], clear->color[3], clear->depth, 0,
                              GX2_CLEAR_FLAGS_DEPTH);
            return gx_efb_bind(efb);
        }
        if (clear->color_enable && clear->alpha_enable) {
            GX2ClearColor(&efb->color, clear->color[0], clear->color[1], clear->color[2],
                          clear->color[3]);
            return gx_efb_bind(efb);
        }
        if (!clear->color_enable && !clear->alpha_enable && clear->depth_enable) {
            GX2ClearDepthStencilEx(&efb->depth, clear->depth, 0, GX2_CLEAR_FLAGS_DEPTH);
            return gx_efb_bind(efb);
        }
    }

    static const float zero_cfile[GX_TEV_PS_CFILE_COUNT][4] = {{0}};
    const GXViewportState full_viewport = {
        .x = 0.0f, .y = 0.0f, .width = GX_EFB_WIDTH, .height = GX_EFB_HEIGHT,
        .near_z = 0.0f, .far_z = 1.0f,
    };
    apply_shader(&efb->clear_shader, zero_cfile);
    gx_efb_apply_viewport(&full_viewport);
    gx_efb_apply_scissor(&clear->rect);
    apply_overwrite(clear->color_enable, clear->alpha_enable, clear->depth_enable);
    return draw_quad(clear->color, 2.0f * clear->depth - 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
}

bool gx_efb_copy(GXEfb *efb, const GXCopyState *copy, bool has_alpha, GXTextureCopy *out) {
    if (!efb || !efb->ready || !copy || !out) return false;
    GX2Texture *source = copy->from_depth ? &efb->depth_view : &efb->color_view;
    const uint8_t view[4] = {GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B,
                             has_alpha ? GX2_SQ_SEL_A : GX2_SQ_SEL_1};
    const uint8_t *keep = out->source;
    source->compMap = copy->from_depth
                          ? GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_0, GX2_SQ_SEL_0, GX2_SQ_SEL_1)
                          : GX2_COMP_MAP(view[keep[0]], view[keep[1]], view[keep[2]], view[keep[3]]);
    GX2InitTextureRegs(source);
    const GX2Surface *target = &out->target.surface;
    GX2SetContextState(efb->context);
    GX2SetColorBuffer(&out->target, GX2_RENDER_TARGET_0);
    GX2Invalidate((copy->from_depth ? GX2_INVALIDATE_MODE_DEPTH_BUFFER
                                    : GX2_INVALIDATE_MODE_COLOR_BUFFER) |
                      GX2_INVALIDATE_MODE_TEXTURE,
                  source->surface.image, source->surface.imageSize);

    if (copy->from_depth) {
        // Copies treat the high, middle, and low bytes of the depth as rgb.
        float bytes[SHADER_GEN_DEPTH_CFILE_COUNT][4] = {{0}};
        for (uint32_t ch = 0; ch < 4; ++ch)
            bytes[keep[ch] & 3u][ch] = keep[ch] < 3u ? 1.0f / 255.0f : 1.0f;
        apply_shader(&efb->depth_shader, NULL);
        GX2SetPixelUniformReg(0, SHADER_GEN_DEPTH_CFILE_COUNT * 4, bytes);
    } else {
        apply_shader(copy->intensity ? &efb->luma_shader : &efb->copy_shader,
                     copy->intensity ? efb->luma_cfile : NULL);
    }
    GX2SetViewport(0.0f, 0.0f, (float)target->width, (float)target->height, 0.0f, 1.0f);
    GX2SetScissor(0, 0, target->width, target->height);
    apply_overwrite(true, true, false);
    GX2SetPixelTexture(source, 0);
    GX2SetPixelSampler(copy->half_scale ? &efb->linear : &efb->point, 0);
    static const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const bool drawn = draw_quad(white, 0.0f,
                                 (float)copy->src_x / GX_EFB_WIDTH,
                                 (float)copy->src_y / GX_EFB_HEIGHT,
                                 (float)(copy->src_x + copy->width) / GX_EFB_WIDTH,
                                 (float)(copy->src_y + copy->height) / GX_EFB_HEIGHT);
    GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE, target->image,
                  target->imageSize);
    return drawn;
}

void gx_efb_patch(GXEfb *efb, const GXTextureCopy *copy, const GX2Texture *texture, uint32_t x,
                  uint32_t y) {
    if (!efb || !efb->ready) return;
    GX2ColorBuffer target = {.surface = texture->surface, .viewNumSlices = 1};
    target.surface.use |= GX2_SURFACE_USE_COLOR_BUFFER;
    GX2InitColorBufferRegs(&target);
    GX2SetContextState(efb->context);
    GX2SetColorBuffer(&target, GX2_RENDER_TARGET_0);
    apply_shader(&efb->copy_shader, NULL);
    GX2SetViewport((float)x, (float)y, (float)copy->width, (float)copy->height, 0.0f, 1.0f);
    const uint32_t right = x + copy->width, bottom = y + copy->height;
    GX2SetScissor(x, y, (right < target.surface.width ? right : target.surface.width) - x,
                  (bottom < target.surface.height ? bottom : target.surface.height) - y);
    apply_overwrite(true, true, false);
    GX2SetPixelTexture(&copy->texture, 0);
    GX2SetPixelSampler(s_scale > 1 ? &efb->linear : &efb->point, 0);
    static const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    draw_quad(white, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f);
    GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE,
                  target.surface.image, target.surface.imageSize);
}
