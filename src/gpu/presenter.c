// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/presenter.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include <coreinit/time.h>
#include <gx2/clear.h>
#include <gx2/context.h>
#include <gx2/display.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/sampler.h>
#include <gx2/shaders.h>
#include <gx2/state.h>
#include <gx2/surface.h>
#include <gx2/swap.h>
#include <gx2/texture.h>
#include <gx2/utils.h>
#include <gx2r/buffer.h>
#include <gx2r/draw.h>
#include <whb/gfx.h>
#include <whb/log.h>

#include "gpu/gx2_bind.h"
#include "gpu/gx_mem1.h"
#include "gpu/tev_modulate_shader.h"
#include "gpu/xfb_present.h"
#include "mem/wii_memory.h"

#define XFB_WIDTH  640u
#define XFB_HEIGHT 480u
#define TEX_SIZE   64

#define CPU_XFB_INTERVAL_MS 16u

static const float sPositions[] = {
    -0.8f, -0.8f,
     0.8f, -0.8f,
    -0.8f,  0.8f,
     0.8f,  0.8f,
};

static const float sColours[] = {
    1.0f, 0.2f, 0.2f, 1.0f,
    0.2f, 1.0f, 0.2f, 1.0f,
    0.2f, 0.2f, 1.0f, 1.0f,
    1.0f, 1.0f, 1.0f, 1.0f,
};

static const float sTexCoords[] = {
    0.0f, 1.0f,
    1.0f, 1.0f,
    0.0f, 0.0f,
    1.0f, 0.0f,
};

static const float sIdentity[16] = {
    1.0f, 0.0f, 0.0f, 0.0f,
    0.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.0f, 1.0f, 0.0f,
    0.0f, 0.0f, 0.0f, 1.0f,
};

static const float sFullscreenPos[] = {
    -1.0f, -1.0f,
     1.0f, -1.0f,
    -1.0f,  1.0f,
     1.0f,  1.0f,
};

static const float sNarrowPos[] = {
    -0.75f, -1.0f,
     0.75f, -1.0f,
    -0.75f,  1.0f,
     0.75f,  1.0f,
};

static const float sWhite[] = {
    1.0f, 1.0f, 1.0f, 1.0f,
    1.0f, 1.0f, 1.0f, 1.0f,
    1.0f, 1.0f, 1.0f, 1.0f,
    1.0f, 1.0f, 1.0f, 1.0f,
};

static void fillCheckerboard(GX2Texture *texture) {
    uint8_t *image = (uint8_t *)texture->surface.image;
    uint32_t pitch = texture->surface.pitch;

    for (uint32_t y = 0; y < TEX_SIZE; ++y) {
        for (uint32_t x = 0; x < TEX_SIZE; ++x) {
            uint8_t *px = image + (y * pitch + x) * 4;
            bool light = ((x >> 3) ^ (y >> 3)) & 1;
            px[0] = light ? 0xFF : 0x30;
            px[1] = light ? 0xFF : 0x30;
            px[2] = light ? 0xFF : 0x30;
            px[3] = 0xFF;
        }
    }

    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE,
                  texture->surface.image, texture->surface.imageSize);
}

static bool createTexture(GX2Texture *texture) {
    memset(texture, 0, sizeof(*texture));
    texture->surface.dim       = GX2_SURFACE_DIM_TEXTURE_2D;
    texture->surface.width     = TEX_SIZE;
    texture->surface.height    = TEX_SIZE;
    texture->surface.depth     = 1;
    texture->surface.mipLevels = 1;
    texture->surface.format    = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    texture->surface.aa        = GX2_AA_MODE1X;
    texture->surface.use       = GX2_SURFACE_USE_TEXTURE;
    texture->surface.tileMode  = GX2_TILE_MODE_LINEAR_ALIGNED;
    texture->surface.swizzle   = 0;
    texture->viewNumMips       = 1;
    texture->viewNumSlices     = 1;
    texture->compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);

    GX2CalcSurfaceSizeAndAlignment(&texture->surface);
    GX2InitTextureRegs(texture);

    texture->surface.image = memalign(texture->surface.alignment, texture->surface.imageSize);
    if (!texture->surface.image) {
        return false;
    }

    fillCheckerboard(texture);
    return true;
}

static bool makeAttributeBuffer(GX2RBuffer *buffer, const void *data,
                                uint32_t elemSize, uint32_t elemCount) {
    memset(buffer, 0, sizeof(*buffer));
    buffer->flags = GX2R_RESOURCE_BIND_VERTEX_BUFFER |
                    GX2R_RESOURCE_USAGE_CPU_READ |
                    GX2R_RESOURCE_USAGE_CPU_WRITE |
                    GX2R_RESOURCE_USAGE_GPU_READ;
    buffer->elemSize  = elemSize;
    buffer->elemCount = elemCount;
    if (!GX2RCreateBuffer(buffer)) {
        return false;
    }

    void *dst = GX2RLockBufferEx(buffer, 0);
    memcpy(dst, data, (size_t)elemSize * elemCount);
    GX2RUnlockBufferEx(buffer, 0);
    return true;
}

static void drawQuadPass(GX2FetchShader *fs, GX2VertexShader *vs, GX2PixelShader *ps,
                         uint32_t samplerLoc, const GX2Texture *tex, GX2Sampler *sampler,
                         GX2RBuffer *pos, GX2RBuffer *col, GX2RBuffer *tc) {
    GX2SetFetchShader(fs);
    GX2SetVertexShader(vs);
    GX2SetPixelShader(ps);
    GX2SetVertexUniformReg(0, 16, sIdentity);
    GX2SetPixelTexture(tex, samplerLoc);
    GX2SetPixelSampler(sampler, samplerLoc);
    GX2RSetAttributeBuffer(pos, 0, pos->elemSize, 0);
    GX2RSetAttributeBuffer(col, 1, col->elemSize, 0);
    GX2RSetAttributeBuffer(tc, 2, tc->elemSize, 0);
    GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLE_STRIP, 4, 0, 1);
}

// A linear RGBA8 texture to receive the converted XFB.
static bool createXfbTexture(GX2Texture *texture) {
    memset(texture, 0, sizeof(*texture));
    texture->surface.dim       = GX2_SURFACE_DIM_TEXTURE_2D;
    texture->surface.width     = XFB_WIDTH;
    texture->surface.height    = XFB_HEIGHT;
    texture->surface.depth     = 1;
    texture->surface.mipLevels = 1;
    texture->surface.format    = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    texture->surface.aa        = GX2_AA_MODE1X;
    texture->surface.use       = GX2_SURFACE_USE_TEXTURE;
    texture->surface.tileMode  = GX2_TILE_MODE_LINEAR_ALIGNED;
    texture->surface.swizzle   = 0;
    texture->viewNumMips       = 1;
    texture->viewNumSlices     = 1;
    texture->compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);

    GX2CalcSurfaceSizeAndAlignment(&texture->surface);
    GX2InitTextureRegs(texture);

    texture->surface.image = memalign(texture->surface.alignment, texture->surface.imageSize);
    return texture->surface.image != NULL;
}

static bool updateXfbTexture(GX2Texture *texture, uint32_t xfb_ea, uint32_t lines) {
    if (lines == 0 || lines > XFB_HEIGHT) lines = XFB_HEIGHT;
    const uint8_t *src = wii_mem_range(xfb_ea, XFB_WIDTH * lines * 2u);
    if (!src) {
        WHBLogPrintf("guest: XFB @0x%08X outside guest memory", xfb_ea);
        return false;
    }
    const uint32_t pitch = texture->surface.pitch * 4u;
    uint8_t *image = texture->surface.image;
    xfb_yuv422_to_rgba(src, XFB_WIDTH, lines, XFB_WIDTH * 2u, image, pitch);
    memset(image + lines * pitch, 0, (XFB_HEIGHT - lines) * pitch);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE,
                  texture->surface.image, texture->surface.imageSize);
    return true;
}

static struct {
    WHBGfxShaderGroup group;
    GX2RBuffer pattern_pos, pattern_color, texcoord, full_pos, narrow_pos, white;
    GX2Texture pattern, xfb;
    GX2Sampler point, linear;
    Gx2BoundShader bound;
    bool       generated;
    bool       shown;
    uint32_t   count;             // frames sent to the screen since last asked
    uint32_t   shown_ea;
    uint32_t   shown_serial;
    OSTime     next_cpu_frame;
} s_present;

static void shrink_depth(GX2DepthBuffer *depth) {
    gx_mem1_free(depth->surface.image);
    depth->surface.width = depth->surface.height = 8;
    GX2CalcSurfaceSizeAndAlignment(&depth->surface);
    depth->surface.image = gx_mem1_alloc(depth->surface.imageSize, depth->surface.alignment);
}

bool presenter_init(void) {
    shrink_depth(WHBGfxGetTVDepthBuffer());
    shrink_depth(WHBGfxGetDRCDepthBuffer());
    if (!WHBGfxLoadGFDShaderGroup(&s_present.group, 0, g_tevModulateShaderGsh)) return false;
    WHBGfxInitShaderAttribute(&s_present.group, "a_position", 0, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitShaderAttribute(&s_present.group, "a_color", 1, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&s_present.group, "a_texcoord", 2, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitFetchShader(&s_present.group);

    if (!createTexture(&s_present.pattern) || !createXfbTexture(&s_present.xfb) ||
        !makeAttributeBuffer(&s_present.pattern_pos, sPositions, 2 * sizeof(float), 4) ||
        !makeAttributeBuffer(&s_present.pattern_color, sColours, 4 * sizeof(float), 4) ||
        !makeAttributeBuffer(&s_present.texcoord, sTexCoords, 2 * sizeof(float), 4) ||
        !makeAttributeBuffer(&s_present.full_pos, sFullscreenPos, 2 * sizeof(float), 4) ||
        !makeAttributeBuffer(&s_present.narrow_pos, sNarrowPos, 2 * sizeof(float), 4) ||
        !makeAttributeBuffer(&s_present.white, sWhite, 4 * sizeof(float), 4))
        return false;
    GX2InitSampler(&s_present.point, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);
    GX2InitSampler(&s_present.linear, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_LINEAR);

    static const GX2AttribStream attribs[3] = {
        {.location = 0, .buffer = 0, .offset = 0,
         .format = GX2_ATTRIB_FORMAT_FLOAT_32_32,
         .type = GX2_ATTRIB_INDEX_PER_VERTEX, .aluDivisor = 0,
         .mask = GX2_SEL_MASK(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, GX2_SQ_SEL_0, GX2_SQ_SEL_1),
         .endianSwap = GX2_ENDIAN_SWAP_DEFAULT},
        {.location = 1, .buffer = 1, .offset = 0,
         .format = GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32,
         .type = GX2_ATTRIB_INDEX_PER_VERTEX, .aluDivisor = 0,
         .mask = GX2_SEL_MASK(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, GX2_SQ_SEL_Z, GX2_SQ_SEL_W),
         .endianSwap = GX2_ENDIAN_SWAP_DEFAULT},
        {.location = 2, .buffer = 2, .offset = 0,
         .format = GX2_ATTRIB_FORMAT_FLOAT_32_32,
         .type = GX2_ATTRIB_INDEX_PER_VERTEX, .aluDivisor = 0,
         .mask = GX2_SEL_MASK(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, GX2_SQ_SEL_0, GX2_SQ_SEL_1),
         .endianSwap = GX2_ENDIAN_SWAP_DEFAULT},
    };

    s_present.generated = gx2_bind_build_direct(&s_present.bound, false, false, attribs, 3);
    WHBLogPrintf("gx2_bind: screen shader %s",
                 s_present.generated ? "GENERATED" : "FAILED: using built-in .gsh");
    return true;
}

void presenter_shutdown(void) {
    if (s_present.generated) gx2_bind_free(&s_present.bound);
    free(s_present.pattern.surface.image);
    free(s_present.xfb.surface.image);
    GX2RDestroyBufferEx(&s_present.pattern_pos, 0);
    GX2RDestroyBufferEx(&s_present.pattern_color, 0);
    GX2RDestroyBufferEx(&s_present.texcoord, 0);
    GX2RDestroyBufferEx(&s_present.full_pos, 0);
    GX2RDestroyBufferEx(&s_present.narrow_pos, 0);
    GX2RDestroyBufferEx(&s_present.white, 0);
    WHBGfxFreeShaderGroup(&s_present.group);
    memset(&s_present, 0, sizeof s_present);
}

void __real_GX2CalcTVSize(GX2TVRenderMode, GX2SurfaceFormat, GX2BufferingMode, uint32_t *, uint32_t *);
void __real_GX2SetTVBuffer(void *, uint32_t, GX2TVRenderMode, GX2SurfaceFormat, GX2BufferingMode);
void __real_GX2CalcDRCSize(GX2DrcRenderMode, GX2SurfaceFormat, GX2BufferingMode, uint32_t *, uint32_t *);
void __real_GX2SetDRCBuffer(void *, uint32_t, GX2DrcRenderMode, GX2SurfaceFormat, GX2BufferingMode);

void __wrap_GX2CalcTVSize(GX2TVRenderMode mode, GX2SurfaceFormat format, GX2BufferingMode buffering,
                          uint32_t *size, uint32_t *unknown) {
    (void)buffering;
    __real_GX2CalcTVSize(mode, format, GX2_BUFFERING_MODE_TRIPLE, size, unknown);
}

void __wrap_GX2SetTVBuffer(void *buffer, uint32_t size, GX2TVRenderMode mode, GX2SurfaceFormat format,
                           GX2BufferingMode buffering) {
    (void)buffering;
    __real_GX2SetTVBuffer(buffer, size, mode, format, GX2_BUFFERING_MODE_TRIPLE);
}

void __wrap_GX2CalcDRCSize(GX2DrcRenderMode mode, GX2SurfaceFormat format, GX2BufferingMode buffering,
                           uint32_t *size, uint32_t *unknown) {
    (void)buffering;
    __real_GX2CalcDRCSize(mode, format, GX2_BUFFERING_MODE_TRIPLE, size, unknown);
}

void __wrap_GX2SetDRCBuffer(void *buffer, uint32_t size, GX2DrcRenderMode mode, GX2SurfaceFormat format,
                            GX2BufferingMode buffering) {
    (void)buffering;
    __real_GX2SetDRCBuffer(buffer, size, mode, format, GX2_BUFFERING_MODE_TRIPLE);
}

static void clear_screen(bool tv, float r, float g, float b) {
    GX2ClearColor(tv ? WHBGfxGetTVColourBuffer() : WHBGfxGetDRCColourBuffer(), r, g, b, 1.0f);
    GX2SetContextState(tv ? WHBGfxGetTVContextState() : WHBGfxGetDRCContextState());
}

static void draw_screen(bool tv, const GX2Texture *texture, bool pattern, bool narrow) {
    if (!texture || pattern) clear_screen(tv, 0.1f, 0.1f, 0.12f);
    else if (narrow) clear_screen(tv, 0.0f, 0.0f, 0.0f);
    if (!texture) return;
    GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
    const bool generated = s_present.generated && !pattern;
    GX2FetchShader  *fs = generated ? &s_present.bound.fs : &s_present.group.fetchShader;
    GX2VertexShader *vs = generated ? &s_present.bound.vs : s_present.group.vertexShader;
    GX2PixelShader  *ps = generated ? &s_present.bound.ps : s_present.group.pixelShader;
    drawQuadPass(fs, vs, ps, ps->samplerVars[0].location, texture,
                 pattern ? &s_present.point : &s_present.linear,
                 pattern ? &s_present.pattern_pos : narrow ? &s_present.narrow_pos : &s_present.full_pos,
                 pattern ? &s_present.pattern_color : &s_present.white, &s_present.texcoord);
}

bool presenter_update(GXDrawPipeline *draw, const PresenterView *view) {
    uint32_t swaps, flips;
    OSTime last_flip, last_vsync;
    GX2GetSwapStatus(&swaps, &flips, &last_flip, &last_vsync);
    if (swaps - flips > 1u) return false;

    const uint32_t ea = view->xfb_ea;
    const GXTextureCopy *copy = ea && draw ? gx_draw_xfb(draw, ea) : NULL;
    const GX2Texture *texture = copy ? &copy->texture : NULL;
    const uint32_t serial = copy ? copy->serial : 0;
    const bool from_cpu = ea && !texture;
    if (from_cpu) {
        const OSTime now = OSGetTime();
        if (s_present.shown && now < s_present.next_cpu_frame) return false;
        s_present.next_cpu_frame = now + (OSTime)OSMillisecondsToTicks(CPU_XFB_INTERVAL_MS);
        if (updateXfbTexture(&s_present.xfb, ea, view->lines)) texture = &s_present.xfb;
    } else if (s_present.shown && ea == s_present.shown_ea && serial == s_present.shown_serial) {
        return false;
    }
    const bool pattern = !ea && view->idle_pattern;
    if (pattern) texture = &s_present.pattern;
    s_present.shown = true;
    s_present.shown_ea = ea;
    s_present.shown_serial = serial;

    if (draw) gx_draw_release_context(draw);
    WHBGfxBeginRenderTV();
    draw_screen(true, texture, pattern, view->narrow && GX2GetSystemTVAspectRatio() == GX2_ASPECT_RATIO_16_9);
    WHBGfxFinishRenderTV();
    WHBGfxBeginRenderDRC();
    draw_screen(false, texture, pattern, view->narrow);
    WHBGfxFinishRenderDRC();
    GX2SwapScanBuffers();
    __atomic_fetch_add(&s_present.count, 1u, __ATOMIC_RELAXED);
    GX2Flush();
    GX2SetTVEnable(TRUE);
    GX2SetDRCEnable(TRUE);
    return true;
}

uint32_t presenter_take_count(void) {
    return __atomic_exchange_n(&s_present.count, 0u, __ATOMIC_RELAXED);
}
