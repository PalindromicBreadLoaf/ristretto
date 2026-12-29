// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_peek.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include <coreinit/cache.h>
#include <gx2/event.h>
#include <gx2/registers.h>
#include <gx2/state.h>
#include <gx2/surface.h>
#include <whb/log.h>

#include "gpu/gx_thread.h"

#define BP_FINISH     0x45u
#define BP_TOKEN      0x47u
#define BP_TOKEN_INT  0x48u
#define FINISH_EVENT  0x10000u
#define DEPTH_KEY     0x20000u
#define NO_EVENT      0x1FFFFu

#define SITES         6u
#define SHOTS         2u
#define KEEP_ROUNDS   60u         // stop copying after this many rounds without a read

typedef struct {
    GXTextureCopy copy;
    OSTime        stamp;          // GPU timestamp that completes it
    uint32_t      serial;
    GXEfbFormat   format;
    uint32_t      z_format;
} Shot;

// One point in the frame at which the guest reads one plane.
typedef struct {
    uint32_t key;
    bool     used;
    uint32_t unread;
    uint32_t drawn;
    Shot     shot[SHOTS];
} Site;

static struct {
    GXDrawPipeline *draw;
    Site            site[SITES];
    uint32_t        event;
    uint32_t        serial;
} s_peek = {.event = NO_EVENT};

#define LOAD(lvalue)         __atomic_load_n(&(lvalue), __ATOMIC_ACQUIRE)
#define STORE(lvalue, value) __atomic_store_n(&(lvalue), value, __ATOMIC_RELEASE)

static bool allocate(Shot *shot) {
    GX2Surface *surface = &shot->copy.target.surface;
    if (surface->image) return true;
    memset(shot, 0, sizeof *shot);
    surface->dim = GX2_SURFACE_DIM_TEXTURE_2D;
    surface->width = GX_EFB_WIDTH;
    surface->height = GX_EFB_HEIGHT;
    surface->depth = 1;
    surface->mipLevels = 1;
    surface->format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    surface->aa = GX2_AA_MODE1X;
    surface->use = GX2_SURFACE_USE_COLOR_BUFFER | GX2_SURFACE_USE_TEXTURE;
    surface->tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    GX2CalcSurfaceSizeAndAlignment(surface);
    surface->image = memalign(surface->alignment, surface->imageSize);
    if (!surface->image) return false;
    DCFlushRange(surface->image, surface->imageSize);
    for (uint8_t c = 0; c < 4; ++c) shot->copy.source[c] = c;
    shot->copy.target.viewNumSlices = 1;
    GX2InitColorBufferRegs(&shot->copy.target);
    return true;
}

static uint32_t drawn(void) {
    return s_peek.draw->stats.prims + s_peek.draw->stats.clears;
}

static bool finished(const Shot *shot) {
    return shot->stamp <= GX2GetRetiredTimeStamp();
}

static bool take_shot(Site *site) {
    Shot *older = &site->shot[0], *newer = &site->shot[1];
    if (older->serial > newer->serial) {
        Shot *t = older;
        older = newer;
        newer = t;
    }
    if (newer->serial && !finished(newer)) return false;
    STORE(older->serial, 0u);
    if (!allocate(older) ||
        !gx_draw_copy_efb(s_peek.draw, (site->key & DEPTH_KEY) != 0, &older->copy)) return false;
    GX2Flush();
    older->stamp = GX2GetLastSubmittedTimeStamp();
    older->format = gx_state_efb_format(&s_peek.draw->render);
    older->z_format = (s_peek.draw->render.zcompare >> 3) & 7u;
    if (++s_peek.serial == 0) ++s_peek.serial;
    STORE(older->serial, s_peek.serial);
    site->drawn = drawn();
    return true;
}

void gx_peek_notify_bp(uint8_t command, uint32_t value) {
    uint32_t event;
    if (command == BP_TOKEN || command == BP_TOKEN_INT) event = value & 0xFFFFu;
    else if (command == BP_FINISH && (value & 0xFFu) == 2u) event = FINISH_EVENT;
    else return;
    if (!s_peek.draw) return;

    const bool repeated = event == s_peek.event;
    for (uint32_t i = 0; i < SITES; ++i) {
        Site *site = &s_peek.site[i];
        if (!site->used || (site->key & ~DEPTH_KEY) != event) continue;
        if (repeated && site->drawn == drawn()) continue;
        if (LOAD(site->unread) >= KEEP_ROUNDS) {
            for (uint32_t s = 0; s < SHOTS; ++s) STORE(site->shot[s].serial, 0u);
            continue;
        }
        __atomic_fetch_add(&site->unread, 1u, __ATOMIC_ACQ_REL);
        take_shot(site);
    }
    STORE(s_peek.event, event);
}

static Site *find_site(uint32_t key) {
    for (uint32_t i = 0; i < SITES; ++i)
        if (LOAD(s_peek.site[i].used) && s_peek.site[i].key == key) return &s_peek.site[i];
    return NULL;
}

static void take_shot_now(void *user) {
    const uint32_t key = *(const uint32_t *)user;
    if (!s_peek.draw) return;
    Site *site = find_site(key);
    if (!site) {
        site = &s_peek.site[0];
        for (uint32_t i = 0; i < SITES && site->used; ++i)
            if (!s_peek.site[i].used || s_peek.site[i].unread > site->unread) site = &s_peek.site[i];
        site->key = key;
        STORE(site->used, true);
    }
    GX2DrawDone();
    for (uint32_t s = 0; s < SHOTS; ++s) STORE(site->shot[s].serial, 0u);
    STORE(site->unread, 0u);
    if (take_shot(site)) GX2DrawDone();
}

static uint32_t compress_z16(uint32_t z, uint32_t format) {
    static const uint8_t limits[4] = {0, 3, 7, 12};
    const uint32_t limit = limits[format & 3u];
    if (limit == 0) return z >> 8;
    const uint32_t exponent_bits = (format & 3u) + 1u, mantissa_bits = 16u - exponent_bits;
    uint32_t ones = 0;
    while (ones < limit && (z & (0x800000u >> ones))) ++ones;
    const uint32_t skipped = ones < limit ? ones + 1u : ones;
    const uint32_t mantissa = ((z << skipped) & 0xFFFFFFu) >> (24u - mantissa_bits);
    return ones << mantissa_bits | mantissa;
}

static uint32_t convert_color(const uint8_t p[4], GXEfbFormat format) {
    uint32_t c[4] = {p[0], p[1], p[2], 0xFFu};
    if (format == GX_EFB_RGBA6_Z24) {
        c[3] = p[3];
        for (uint32_t i = 0; i < 4; ++i) c[i] = (c[i] & 0xFCu) | c[i] >> 6;
    } else if (format == GX_EFB_RGB565_Z16) {
        c[0] = (c[0] & 0xF8u) | c[0] >> 5;
        c[1] = (c[1] & 0xFCu) | c[1] >> 6;
        c[2] = (c[2] & 0xF8u) | c[2] >> 5;
    }
    return c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2];
}

static uint32_t read_pixel(const Shot *shot, uint32_t x, uint32_t y, bool depth) {
    const GX2Surface *surface = &shot->copy.target.surface;
    uint8_t *at = (uint8_t *)surface->image + (y * surface->pitch + x) * 4u;
    DCInvalidateRange((void *)((uintptr_t)at & ~(uintptr_t)31u), 32u);
    const uint32_t word = *(volatile const uint32_t *)(const void *)at;
    if (!depth) {
        const uint8_t bytes[4] = {(uint8_t)(word >> 24), (uint8_t)(word >> 16), (uint8_t)(word >> 8),
                                  (uint8_t)word};
        return convert_color(bytes, shot->format);
    }
    const uint32_t z = word >> 8;
    return shot->format == GX_EFB_RGB565_Z16 ? compress_z16(z, shot->z_format) : z;
}

static const Shot *newest_finished(Site *site) {
    const Shot *best = NULL;
    uint32_t best_serial = 0;
    for (uint32_t s = 0; s < SHOTS; ++s) {
        const uint32_t serial = LOAD(site->shot[s].serial);
        if (serial > best_serial && finished(&site->shot[s])) {
            best = &site->shot[s];
            best_serial = serial;
        }
    }
    return best;
}

uint32_t gx_peek_read(uint32_t ea) {
    const uint32_t x = (ea >> 2) & 0x3FFu, y = (ea >> 12) & 0x3FFu;
    const bool depth = ea & 0x00400000u;
    if (!s_peek.draw || x >= GX_EFB_WIDTH || y >= GX_EFB_HEIGHT) return 0;

    uint32_t key = LOAD(s_peek.event) | (depth ? DEPTH_KEY : 0u);
    Site *site = find_site(key);
    const Shot *shot = NULL;
    if (site) {
        STORE(site->unread, 0u);
        shot = newest_finished(site);
    }
    if (!shot) {
        gx_thread_call(take_shot_now, &key);
        site = find_site(key);
        shot = site ? newest_finished(site) : NULL;
    }
    return shot ? read_pixel(shot, x, y, depth) : 0;
}

static void clear_all(void) {
    const GXClearState blank = {.rect = {.width = GX_EFB_WIDTH, .height = GX_EFB_HEIGHT}, .depth = 1.0f,
                                .color_enable = true, .alpha_enable = true, .depth_enable = true};
    gx_efb_clear(&s_peek.draw->efb, &blank);
    gx_draw_release_context(s_peek.draw);
    for (uint32_t i = 0; i < SITES; ++i) {
        s_peek.site[i].unread = 0;
        s_peek.site[i].used = false;
        for (uint32_t s = 0; s < SHOTS; ++s) s_peek.site[i].shot[s].serial = 0;
    }
}

#ifdef RISTRETTO_DEBUG
// Clear the EFB to known values and read them back.
static bool selftest(void) {
    static const uint32_t z = 0x123456u;
    const GXClearState known = {
        .rect = {.width = GX_EFB_WIDTH, .height = GX_EFB_HEIGHT},
        .color = {0x20 / 255.0f, 0x40 / 255.0f, 0x60 / 255.0f, 0x80 / 255.0f},
        .depth = (float)z / 16777215.0f,
        .color_enable = true, .alpha_enable = true, .depth_enable = true,
    };
    GXEfb *efb = &s_peek.draw->efb;
    uint32_t color = NO_EVENT, depth = NO_EVENT | DEPTH_KEY;
    bool ok = gx_efb_clear(efb, &known);
    take_shot_now(&color);
    take_shot_now(&depth);
    const Site *sites[2] = {find_site(color), find_site(depth)};
    const Shot *shots[2] = {sites[0] ? newest_finished((Site *)sites[0]) : NULL,
                            sites[1] ? newest_finished((Site *)sites[1]) : NULL};
    uint32_t got_color = 0, got_depth = 0;
    if (shots[0] && shots[1]) {
        Shot plain = *shots[0];
        plain.format = GX_EFB_RGB8_Z24;
        got_color = read_pixel(&plain, 321, 123, false);
        plain = *shots[1];
        plain.format = GX_EFB_RGB8_Z24;
        for (uint32_t i = 0; i < 64u && ok; ++i) {
            got_depth = read_pixel(&plain, 632u + i % 8u, 520u + i / 8u, true);
            ok = got_depth + 2u >= z && got_depth <= z + 2u;
        }
    }
    ok = ok && got_color == 0xFF204060u && got_depth != 0 &&
         compress_z16(0x800000u, 1) == 0x4000u && compress_z16(0xFFFFFFu, 1) == 0xFFFFu &&
         compress_z16(0x123456u, 0) == 0x1234u;
    if (!ok) WHBLogPrintf("gx_peek: colour=%08X depth=%06X", got_color, got_depth);

    return ok;
}
#endif

void gx_peek_start(GXDrawPipeline *draw) {
    if (!draw || !draw->live) return;
    s_peek.draw = draw;
#ifdef RISTRETTO_DEBUG
    WHBLogPrintf("gx_peek selftest: %s", selftest() ? "PASS" : "FAIL");
#endif
    clear_all();
}

void gx_peek_shutdown(void) {
    s_peek.draw = NULL;
    for (uint32_t i = 0; i < SITES; ++i)
        for (uint32_t s = 0; s < SHOTS; ++s) free(s_peek.site[i].shot[s].copy.target.surface.image);
    memset(s_peek.site, 0, sizeof s_peek.site);
}
