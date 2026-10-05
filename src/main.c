// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <whb/proc.h>
#include <whb/gfx.h>
#include <whb/log.h>
#include <whb/log_udp.h>
#include <whb/sdcard.h>

#include <gx2/draw.h>
#include <gx2/context.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/sampler.h>
#include <gx2/shaders.h>
#include <gx2/surface.h>
#include <gx2/texture.h>
#include <gx2/utils.h>
#include <gx2r/buffer.h>
#include <gx2r/draw.h>

#include <malloc.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "boot/boot.h"
#include "audio/wii_audio.h"
#include "cpu/cpu_exec.h"
#include "cpu/ppc_decode.h"
#include "cpu/ppc_interp.h"
#include "cpu/ppc_xlate.h"
#include "disc/disc.h"
#include "gpu/gx2_bind.h"
#include "gpu/gx2_shader.h"
#include "gpu/gx_draw.h"
#include "gpu/gx_fifo.h"
#include "gpu/gx_state.h"
#include "gpu/gx_submit.h"
#include "gpu/gx_tev.h"
#include "gpu/gx_texture.h"
#include "gpu/gx_vertex.h"
#include "gpu/gx_xf.h"
#include "gpu/r700_emit.h"
#include "gpu/shader_gen.h"
#include "gpu/tev_shader_gen.h"
#include "gpu/tev_modulate_shader.h"
#include "gpu/xfb_present.h"
#include "ios/es_formats.h"
#include "ios/ios_ipc.h"
#include "mem/wii_memory.h"
#include "mem/wii_mmio.h"
#include "mem/wii_pe.h"
#include "mem/wii_si.h"
#include "mem/wii_vi.h"

// PoC for a fixed-function pipeline via GX2.

#define TEX_SIZE 64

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

// A screen-filling quad with white vertex colours.
static const float sFullscreenPos[] = {
    -1.0f, -1.0f,
     1.0f, -1.0f,
    -1.0f,  1.0f,
     1.0f,  1.0f,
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
            px[0] = light ? 0xFF : 0x30;                 // R
            px[1] = light ? 0xFF : 0x30;                 // G
            px[2] = light ? 0xFF : 0x30;                 // B
            px[3] = 0xFF;                                // A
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

// Draw the modulate quad with the given shader trio.
static void drawQuadPass(GX2FetchShader *fs, GX2VertexShader *vs, GX2PixelShader *ps,
                         uint32_t samplerLoc, GX2Texture *tex, GX2Sampler *sampler,
                         GX2RBuffer *pos, GX2RBuffer *col, GX2RBuffer *tc,
                         const TevConfig *tev) {
    GX2SetFetchShader(fs);
    GX2SetVertexShader(vs);
    GX2SetPixelShader(ps);
    GX2SetVertexUniformReg(0, 16, sIdentity);
    if (tev) gx2_bind_set_tev_uniforms(tev);
    GX2SetPixelTexture(tex, samplerLoc);
    GX2SetPixelSampler(sampler, samplerLoc);
    GX2RSetAttributeBuffer(pos, 0, pos->elemSize, 0);
    GX2RSetAttributeBuffer(col, 1, col->elemSize, 0);
    GX2RSetAttributeBuffer(tc, 2, tc->elemSize, 0);
    GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLE_STRIP, 4, 0, 1);
}

// Verify memory setup worked before relying on it.
static bool selfTestWiiMemory(void) {
    bool ok = true;

    wii_write_u32(0x80000200, 0xC0FFEE00);
    if (wii_read_u32(0xC0000200) != 0xC0FFEE00 || wii_read_u32(0x00000200) != 0xC0FFEE00) {
        WHBLogPrint("wii_mem selftest: MEM1 cached/uncached/physical mirrors disagree");
        ok = false;
    }

    wii_write_u32(0x90001000, 0xABCDEF12);
    if (wii_read_u32(0xD0001000) != 0xABCDEF12) {
        WHBLogPrint("wii_mem selftest: MEM2 cached/uncached mirror disagree");
        ok = false;
    }

    if (wii_mem_ptr(0x81800000) != NULL || wii_mem_ptr(0x94000000) != NULL) {
        WHBLogPrint("wii_mem selftest: out-of-range EA resolved to a pointer");
        ok = false;
    }

    if (wii_mem_range(0x817FFFFC, 8) != NULL) {
        WHBLogPrint("wii_mem selftest: range crossing MEM1 end was accepted");
        ok = false;
    }

    wii_write_u32(0x80000200, 0);
    wii_write_u32(0x90001000, 0);
    return ok;
}

static void putBe32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

// Build a minimal test DOL
#define TEST_DOL_SIZE   0x140u
#define TEST_TEXT_EA    0x80004000u
#define TEST_DATA_EA    0x80004100u
#define TEST_BSS_EA     0x80004200u

static uint32_t buildSyntheticDol(uint8_t *buf) {
    memset(buf, 0, TEST_DOL_SIZE);
    putBe32(buf + 0x00, 0x100);           // text[0] file offset
    putBe32(buf + 0x1C, 0x120);           // data[0] file offset
    putBe32(buf + 0x48, TEST_TEXT_EA);    // text[0] address
    putBe32(buf + 0x64, TEST_DATA_EA);    // data[0] address
    putBe32(buf + 0x90, 0x20);            // text[0] size
    putBe32(buf + 0xAC, 0x20);            // data[0] size
    putBe32(buf + 0xD8, TEST_BSS_EA);     // bss address
    putBe32(buf + 0xDC, 0x40);            // bss size
    putBe32(buf + 0xE0, TEST_TEXT_EA);    // entry point

    putBe32(buf + 0x100, 0x7C13FBA6);     // mtspr HID4, r0
    putBe32(buf + 0x104, 0xDEADBEEF);     // text marker
    putBe32(buf + 0x120, 0xCAFEB0BA);     // data marker
    return TEST_DOL_SIZE;
}

static bool selfTestBoot(void) {
    uint8_t dol[TEST_DOL_SIZE];
    uint32_t size = buildSyntheticDol(dol);

    memset(wii_mem_ptr(TEST_BSS_EA), 0xA5, 0x40);
    DolLoadResult r;
    if (!boot_dol_from_buffer(dol, size, "RTST01", &r)) {
        WHBLogPrint("boot selftest: dol_load rejected a valid image");
        return false;
    }

    bool ok = true;
    if (r.entry_point != TEST_TEXT_EA || r.section_count != 2 || !r.is_wii) {
        WHBLogPrintf("boot selftest: header wrong (entry=0x%08X sects=%u wii=%d)",
                     r.entry_point, r.section_count, r.is_wii);
        ok = false;
    }
    if (wii_read_u32(TEST_TEXT_EA) != 0x7C13FBA6 ||
        wii_read_u32(TEST_TEXT_EA + 4) != 0xDEADBEEF ||
        wii_read_u32(TEST_DATA_EA) != 0xCAFEB0BA ||
        wii_read_u32(TEST_BSS_EA) != 0 || wii_read_u32(TEST_BSS_EA + 0x3Cu) != 0) {
        WHBLogPrint("boot selftest: section bytes did not land in guest memory");
        ok = false;
    }
    if (wii_read_u32(0x80000030) != (TEST_BSS_EA + 0x40)) {
        WHBLogPrintf("boot selftest: arenaLo wrong (0x%08X)", wii_read_u32(0x80000030));
        ok = false;
    }
    if (memcmp(wii_mem_ptr(0x80000000), "RTST01", 6) != 0) {
        WHBLogPrint("boot selftest: disc ID not written to __OSBootInfo");
        ok = false;
    }
    return ok;
}

static bool selfTestDiscBoot(void) {
    enum {
        DOL_OFFSET = 0x100,
        FST_OFFSET = 0x400,
        FST_SIZE = 0x20,
    };
    static const uint8_t expected_fst[FST_SIZE] = {
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x01, 'f', 'i', 'l', 'e',
        '.', 'b', 'i', 'n', 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    uint8_t plain[DISC_BLOCK_DATA] = {0};
    uint8_t encrypted[DISC_BLOCK_TOTAL] = {0};
    uint8_t iv[AES_BLOCK_SIZE] = {0};
    const uint8_t zero_key[AES_KEY_SIZE] = {0};

    putBe32(plain + 0x420, DOL_OFFSET >> 2);
    putBe32(plain + 0x424, FST_OFFSET >> 2);
    putBe32(plain + 0x428, FST_SIZE >> 2);
    const uint32_t dol_size = buildSyntheticDol(plain + DOL_OFFSET);
    memcpy(plain + FST_OFFSET, expected_fst, sizeof(expected_fst));

    for (uint32_t i = 0; i < sizeof(iv); ++i)
        iv[i] = (uint8_t)(0xA0u + i);
    memcpy(encrypted + 0x3D0, iv, sizeof(iv));

    Disc disc = {
        .mem = encrypted,
        .size = sizeof(encrypted),
        .backing_size = sizeof(encrypted),
        .valid = true,
        .is_wii = true,
        .part_open = true,
        .part_ios_version = 53,
        .part_data = 0,
    };
    memcpy(disc.game_id, "RTST01", 6);
    AesKey key;
    aes128_set_key(&key, zero_key);
    aes128_set_key(&disc.part_key, zero_key);
    aes128_cbc_encrypt(&key, iv, plain, encrypted + DISC_BLOCK_HEADER,
                       DISC_BLOCK_DATA);

    DolLoadResult result;
    if (!boot_dol_from_disc(&disc, &result)) {
        WHBLogPrint("boot disc selftest: rejected a valid encrypted partition");
        return false;
    }

    const uint32_t expected_fst_ea = (result.image_hi + 0x1Fu) & ~0x1Fu;
    const uint32_t expected_arena_lo = (expected_fst_ea + FST_SIZE + 0x1Fu) & ~0x1Fu;
    if (result.entry_point != TEST_TEXT_EA || result.image_hi != TEST_BSS_EA + 0x40 ||
        wii_read_u32(0x80000038) != expected_fst_ea ||
        wii_read_u32(0x8000003C) != FST_SIZE ||
        wii_read_u32(0x80000030) != expected_arena_lo ||
        memcmp(wii_mem_ptr(0x80003180), "RTST", 4) != 0 ||
        wii_read_u32(0x80003140) != 0x0035161Fu || wii_read_u32(0x80003144) != 0x00030110u ||
        wii_read_u32(0x80003118) != WII_MEM2_SIZE ||
        wii_read_u32(0x80003128) != 0x935E0000u ||
        wii_read_u32(0x80003130) != 0x935E0000u ||
        wii_read_u32(0x80003134) != 0x93600000u ||
        wii_read_u32(0x80003188) != 53 ||
        wii_read_u32(0x80003194) != 0 || wii_read_u32(0x80003198) != 0 ||
        memcmp(wii_mem_ptr(expected_fst_ea), expected_fst, sizeof(expected_fst)) != 0 ||
        wii_read_u32(TEST_TEXT_EA) != 0x7C13FBA6 ||
        wii_read_u32(TEST_DATA_EA) != 0xCAFEB0BA) {
        WHBLogPrint("boot disc selftest: DOL/FST handoff state is wrong");
        return false;
    }
    if (dol_size != TEST_DOL_SIZE) {
        WHBLogPrint("boot disc selftest: synthetic DOL length changed unexpectedly");
        return false;
    }
    return true;
}

// A boot.dol read from SD and kept until we run it.
static uint8_t *g_dol_buf = NULL;
static long     g_dol_len = 0;
static Disc g_disc;
static bool g_disc_mounted;
static GXSubmitter g_gx_submit;
static FILE *g_sd_log;
static bool g_sd_mounted;

static bool ensureSdCardMounted(void) {
    if (g_sd_mounted) return true;
    if (!WHBMountSdCard()) return false;
    g_sd_mounted = true;
    return true;
}

static void sdLogHandler(const char *message) {
    if (!g_sd_log || !message) return;
    fputs(message, g_sd_log);
    size_t len = strlen(message);
    if (len == 0 || message[len - 1] != '\n') fputc('\n', g_sd_log);
    fflush(g_sd_log);
}

static bool initSdLog(void) {
    if (!ensureSdCardMounted()) return false;
    char path[256];
    snprintf(path, sizeof(path), "%s/wiiu/apps/ristretto/ristretto-debug.log",
             WHBGetSdCardMountPath());
    g_sd_log = fopen(path, "w");
    if (!g_sd_log) return false;
    if (!WHBAddLogHandler(sdLogHandler)) {
        fclose(g_sd_log);
        g_sd_log = NULL;
        return false;
    }
    WHBLogPrintf("log: writing %s", path);
    return true;
}

static void shutdownSdLog(void) {
    if (g_sd_log) {
        WHBRemoveLogHandler(sdLogHandler);
        fclose(g_sd_log);
        g_sd_log = NULL;
    }
    if (g_sd_mounted) {
        WHBUnmountSdCard();
        g_sd_mounted = false;
    }
}

static const uint8_t *gxReadGuest(void *user, uint32_t ea, uint32_t len) {
    (void)user;
    return wii_mem_range(ea, len);
}

static void gxWriteGuest(void *user, uint32_t ea, const void *src, uint32_t size) {
    (void)user;
    wii_mem_write(ea, src, size);
}

static void gxNotifyBp(void *user, uint8_t command, uint32_t value) {
    (void)user;
    wii_pe_notify_bp(command, value);
}

// Read boot.dol off SD into g_dol_buf.
static void tryLoadDolFromSd(void) {
    if (!ensureSdCardMounted()) {
        WHBLogPrint("boot: SD mount failed. Skipping DOL boot");
        return;
    }

    char path[256];
    snprintf(path, sizeof(path), "%s/wiiu/apps/ristretto/boot.dol",
             WHBGetSdCardMountPath());

    FILE *f = fopen(path, "rb");
    if (!f) {
        WHBLogPrintf("boot: no %s (optional). No DOL to boot", path);
        return;
    }

    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0) {
        WHBLogPrint("boot: boot.dol is empty");
        fclose(f);
        return;
    }

    uint8_t *buf = malloc((size_t)len);
    if (buf && fread(buf, 1, (size_t)len, f) == (size_t)len) {
        g_dol_buf = buf;
        g_dol_len = len;
        WHBLogPrintf("boot: found boot.dol on SD (%ld bytes)", len);
    } else {
        WHBLogPrint("boot: failed to read boot.dol");
        free(buf);
    }
    fclose(f);
}

// Guest XFB to present.
static uint32_t g_guest_xfb = 0;

// Wii NTSC/PAL 640x480 is the common XFB geometry.
#define XFB_WIDTH  640u
#define XFB_HEIGHT 480u
#define GUEST_STARTUP_SLICE_BLOCKS 200000u
#define GUEST_STARTUP_MAX_SLICES   12u
#define GUEST_BOOTSTRAP_PROBE_BLOCKS 2048u
// TODO: throttle back toward one VI field per host frame.
#define GUEST_FRAME_SLICE_BLOCKS   32768u
#define GUEST_PROGRESS_LOG_SLICES  60u
#define WII_BOOT_STACK             0x816FFFF0u
#define WII_BOOT_MSR               0x00002032u
#define WII_BOOT_HID0              0x0011C664u
#define WII_BOOT_HID1              0x80000000u
#define WII_BOOT_HID2              0xE0000000u
#define WII_BOOT_HID4              0x83900000u
#define PPC_RFI                    0x4C000064u
#define PPC_DECREMENTER_VECTOR     0x00000900u
#define PPC_BLR                    0x4E800020u
#define APPLOADER_FUNCTIONS_EA     0x80004000u
#define APPLOADER_REPORT_EA        0x81300000u
#define APPLOADER_COPY_ADDR_EA     (APPLOADER_REPORT_EA + 4u)
#define APPLOADER_COPY_SIZE_EA     (APPLOADER_REPORT_EA + 8u)
#define APPLOADER_COPY_OFFSET_EA   (APPLOADER_REPORT_EA + 12u)
#define APPLOADER_RETURN_EA        0x00000000u
#define APPLOADER_CALL_BLOCKS      200000u
#define APPLOADER_MAX_CALLS        64u

typedef struct {
    PpcContext context;
    uint64_t   blocks_run;
    uint32_t   slices_run;
    bool       active;
    bool       capture_gx;
} GuestRun;

static GuestRun g_guest_run;

static void logGuestTransfers(const char *label, const PpcXlateSession *session) {
    for (uint32_t i = 0; i < session->transfer_count; ++i) {
        const PpcXlateTransfer *transfer = &session->transfers[i];
        if (label[0]) {
            WHBLogPrintf("guest: %s transfer[%u] @0x%08X word=0x%08X -> 0x%08X lr=0x%08X sp=0x%08X r3=0x%08X x%u",
                         label, i, transfer->pc, transfer->word, transfer->target, transfer->lr,
                         transfer->sp, transfer->r3, transfer->repeats);
        } else {
            WHBLogPrintf("guest: transfer[%u] @0x%08X word=0x%08X -> 0x%08X lr=0x%08X sp=0x%08X r3=0x%08X x%u",
                         i, transfer->pc, transfer->word, transfer->target, transfer->lr,
                         transfer->sp, transfer->r3, transfer->repeats);
        }
    }
}

static void logGuestCode(uint32_t ea) {
    WHBLogPrintf("guest: code @0x%08X %08X %08X %08X %08X",
                 ea, wii_read_u32(ea), wii_read_u32(ea + 4u),
                 wii_read_u32(ea + 8u), wii_read_u32(ea + 12u));
}

static void logGuestBlock(uint32_t ea, uint32_t count) {
    if (count > 32u)
        count = 32u;
    for (uint32_t i = 0; i < count; i += 4u) {
        WHBLogPrintf("guest: block @0x%08X %08X %08X %08X %08X",
                     ea + i * 4u, wii_read_u32(ea + i * 4u),
                     wii_read_u32(ea + (i + 1u) * 4u),
                     wii_read_u32(ea + (i + 2u) * 4u),
                     wii_read_u32(ea + (i + 3u) * 4u));
    }
}

static bool runGuestFunction(PpcContext *context, uint32_t entry, uint32_t *return_value,
                             const char *name) {
    context->pc = entry;
    context->lr = APPLOADER_RETURN_EA;
    for (uint32_t slice = 0; slice < GUEST_STARTUP_MAX_SLICES; ++slice) {
        uint32_t executed = 0;
        PpcInterpResult result = ppc_interp_run(context, APPLOADER_RETURN_EA,
                                                 APPLOADER_CALL_BLOCKS, &executed);
        if (result == PPC_INTERP_STOP) {
            *return_value = context->gpr[3];
            return true;
        }
        if (result != PPC_INTERP_LIMIT) {
            WHBLogPrintf("boot: apploader %s stopped result=%d pc=0x%08X",
                         name, result, context->pc);
            return false;
        }
    }
    WHBLogPrintf("boot: apploader %s exceeded %u blocks", name,
                 GUEST_STARTUP_MAX_SLICES * APPLOADER_CALL_BLOCKS);
    return false;
}

static bool runGuestCall(PpcContext *context, uint32_t entry, uint32_t r3,
                         uint32_t r4, uint32_t r5, uint32_t *return_value,
                         const char *name) {
    context->gpr[3] = r3;
    context->gpr[4] = r4;
    context->gpr[5] = r5;
    return runGuestFunction(context, entry, return_value, name);
}

static bool runDiscApploader(Disc *disc, PpcContext *context, uint32_t *launch_entry) {
    uint32_t apploader_entry;
    if (!boot_apploader_from_disc(disc, &apploader_entry))
        return false;

    uint32_t result;
    if (!runGuestCall(context, apploader_entry, APPLOADER_FUNCTIONS_EA,
                      APPLOADER_FUNCTIONS_EA + 4u, APPLOADER_FUNCTIONS_EA + 8u,
                      &result, "entry"))
        return false;
    const uint32_t init = wii_read_u32(APPLOADER_FUNCTIONS_EA);
    const uint32_t main_fn = wii_read_u32(APPLOADER_FUNCTIONS_EA + 4u);
    const uint32_t close = wii_read_u32(APPLOADER_FUNCTIONS_EA + 8u);
    if (!init || !main_fn || !close) {
        WHBLogPrintf("boot: invalid apploader callbacks %08X %08X %08X",
                     init, main_fn, close);
        return false;
    }
    WHBLogPrintf("boot: apploader callbacks init=%08X main=%08X close=%08X",
                 init, main_fn, close);

    wii_write_u32(APPLOADER_REPORT_EA, PPC_BLR);
    context->gpr[3] = APPLOADER_REPORT_EA;
    if (!runGuestFunction(context, init, &result, "init"))
        return false;

    bool complete = false;
    for (uint32_t i = 0; i < APPLOADER_MAX_CALLS; ++i) {
        if (!runGuestCall(context, main_fn, APPLOADER_COPY_ADDR_EA, APPLOADER_COPY_SIZE_EA,
                          APPLOADER_COPY_OFFSET_EA, &result, "main"))
            return false;
        if (result == 0) {
            complete = true;
            break;
        }

        const uint32_t destination = wii_read_u32(APPLOADER_COPY_ADDR_EA);
        const uint32_t size = wii_read_u32(APPLOADER_COPY_SIZE_EA);
        const uint64_t offset = (uint64_t)wii_read_u32(APPLOADER_COPY_OFFSET_EA) << 2;
        WHBLogPrintf("boot: apploader copy %u result=%u dst=0x%08X size=0x%X off=0x%llX",
                     i, result, destination, size, (unsigned long long)offset);
        if (size != 0 && (!wii_mem_range(destination, size) ||
                          !disc_read_partition(disc, offset, wii_mem_ptr(destination), size))) {
            WHBLogPrintf("boot: apploader copy %u invalid dst=0x%08X size=0x%X off=0x%llX",
                         i, destination, size, (unsigned long long)offset);
            return false;
        }
        if (size != 0) {
            if (size >= sizeof(uint32_t))
                WHBLogPrintf("boot: apploader copy %u data=0x%08X", i,
                             wii_read_u32(destination));
            ppc_xlate_invalidate_cache();
        }
    }
    if (!complete) {
        WHBLogPrintf("boot: apploader exceeded %u section copies", APPLOADER_MAX_CALLS);
        return false;
    }
    if (!runGuestFunction(context, close, launch_entry, "close"))
        return false;
    if (!*launch_entry) {
        WHBLogPrint("boot: apploader close returned no launch entry");
        return false;
    }

    WHBLogPrintf("boot: apploader selected entry=0x%08X", *launch_entry);
    return true;
}

static void runGuestSlice(uint32_t block_budget, bool bootstrap_probe) {
    if (!g_guest_run.active)
        return;

    PpcXlateSession session;
    PpcXlateResult result = ppc_xlate_run(&g_guest_run.context,
                                          g_guest_run.context.pc, 1u,
                                          block_budget, &session);
    g_guest_run.blocks_run += session.blocks_run;
    ++g_guest_run.slices_run;
    if (bootstrap_probe) {
        WHBLogPrintf("guest: bootstrap probe blocks=%u stop=%d pc=0x%08X",
                     session.blocks_run, session.stop, g_guest_run.context.pc);
        logGuestTransfers("bootstrap", &session);
    }
    if (!bootstrap_probe && g_guest_run.slices_run % GUEST_PROGRESS_LOG_SLICES == 0) {
        const uint32_t r31 = g_guest_run.context.gpr[31];
        const uint32_t r31_status_ea = r31 + 0x6C08u;
        WHBLogPrintf("guest: progress slices=%u blocks=%llu pc=0x%08X r3=0x%08X r4=0x%08X r1=0x%08X r31=0x%08X r31+6C08[0x%08X]=0x%08X cr=0x%08X",
                     g_guest_run.slices_run, (unsigned long long)g_guest_run.blocks_run,
                     g_guest_run.context.pc, g_guest_run.context.gpr[3],
                     g_guest_run.context.gpr[4], g_guest_run.context.gpr[1], r31,
                     r31_status_ea, wii_read_u32(r31_status_ea),
                     g_guest_run.context.cr);
        const uint32_t pc = g_guest_run.context.pc;
        WHBLogPrintf("guest: progress code @0x%08X %08X %08X %08X %08X %08X",
                     pc - 8u, wii_read_u32(pc - 8u), wii_read_u32(pc - 4u),
                     wii_read_u32(pc), wii_read_u32(pc + 4u), wii_read_u32(pc + 8u));
        const uint32_t hot = session.hot_block_pc;
        WHBLogPrintf("guest: progress hot @0x%08X ran=%u code %08X %08X %08X %08X %08X",
                     hot, session.hot_block_count, wii_read_u32(hot),
                     wii_read_u32(hot + 4u), wii_read_u32(hot + 8u),
                     wii_read_u32(hot + 12u), wii_read_u32(hot + 16u));
        logGuestTransfers("progress", &session);
    }
    if (result != PPC_XLATE_OK) {
        WHBLogPrintf("guest: translator stopped with status %d", result);
        g_guest_run.active = false;
    } else if (session.stop == PPC_XSTOP_FAULT) {
        WHBLogPrintf("guest: faulted @0x%08X word=0x%08X class=%u",
                     session.last_pc, session.last_word, session.last_class);
        if (session.last_transfer_pc)
            WHBLogPrintf("guest: last transfer @0x%08X word=0x%08X -> 0x%08X lr=0x%08X ctr=0x%08X",
                         session.last_transfer_pc, session.last_transfer_word,
                         session.last_transfer_target, g_guest_run.context.lr,
                         g_guest_run.context.ctr);
        if (session.last_transfer_count)
            logGuestBlock(session.last_transfer_start, session.last_transfer_count + 1u);
        logGuestTransfers("", &session);
        WHBLogPrintf("guest: fault state r3=0x%08X r4=0x%08X r1=0x%08X cr=0x%08X msr=0x%08X",
                     g_guest_run.context.gpr[3], g_guest_run.context.gpr[4],
                     g_guest_run.context.gpr[1], g_guest_run.context.cr,
                     g_guest_run.context.msr);
        g_guest_run.active = false;
    } else if (session.stop != PPC_XSTOP_BUDGET) {
        WHBLogPrintf("guest: translator stopped at 0x%08X (stop=%d)",
                     g_guest_run.context.pc, session.stop);
        g_guest_run.active = false;
    }

    uint32_t xfb = wii_vi_current_xfb();
    if (xfb)
        g_guest_xfb = xfb;
}

static void loadAndRunGuestDol(void) {
    const bool disc_boot = g_disc_mounted && g_disc.is_wii && g_disc.part_open;
    DolLoadResult r = {0};
    if (disc_boot) {
        if (!boot_prepare_disc(&g_disc)) {
            WHBLogPrint("boot: could not prepare mounted disc for apploader boot");
            return;
        }
        WHBLogPrint("boot: selected mounted disc apploader");
    } else {
        if (!g_dol_buf) return;
        if (!boot_dol_from_buffer(g_dol_buf, (uint32_t)g_dol_len, NULL, &r)) {
            WHBLogPrint("boot: real DOL failed to load into guest memory");
            return;
        }
    }
    if (!disc_boot) {
        WHBLogPrintf("boot: SD DOL loaded OK entry=0x%08X image=0x%08X..0x%08X (%s)",
                     r.entry_point, r.image_lo, r.image_hi, r.is_wii ? "Wii" : "GC");
    }

    if (!wii_mem_fastmem_window()) {
        WHBLogPrint("guest: fastmem window unavailable, cannot run DOL");
        return;
    }

    // Fresh VI / IPC / write-gather state for the guest run.
    wii_mmio_reset();
    ios_ipc_init();

    gx_submit_shutdown(&g_gx_submit);
    GXDrawCallbacks gx_callbacks = {
        .read_guest = gxReadGuest,
        .write_guest = gxWriteGuest,
        .notify_bp = gxNotifyBp,
    };
    bool capture_gx = gx_submit_init(&g_gx_submit, &gx_callbacks);
    if (capture_gx) {
        if (gx_draw_enable_live_replay(&g_gx_submit.draw))
            WHBLogPrint("gx: live EFB replay enabled");
        else
            WHBLogPrint("gx: live EFB allocation failed");
        gx_submit_begin_frame(&g_gx_submit);
        wii_mmio_set_wgp_sink(gx_submit_wgp_sink, &g_gx_submit);
    } else {
        WHBLogPrint("gx: failed to initialise write-gather submission");
    }

    memset(&g_guest_run, 0, sizeof g_guest_run);
    g_guest_run.context.gpr[1] = WII_BOOT_STACK;
    g_guest_run.context.msr    = WII_BOOT_MSR;
    g_guest_run.context.hid0   = WII_BOOT_HID0;
    g_guest_run.context.hid1   = WII_BOOT_HID1;
    g_guest_run.context.hid2   = WII_BOOT_HID2;
    g_guest_run.context.hid4   = WII_BOOT_HID4;
    wii_write_u32(0x00000300, PPC_RFI);
    wii_write_u32(0x00000800, PPC_RFI);
    wii_write_u32(PPC_DECREMENTER_VECTOR, PPC_RFI);
    wii_write_u32(0x00000C00, PPC_RFI);

    uint32_t launch_entry = r.entry_point;
    if (disc_boot && !runDiscApploader(&g_disc, &g_guest_run.context, &launch_entry)) {
        WHBLogPrint("boot: apploader failed");
        return;
    }
    g_guest_run.context.pc     = launch_entry;
    g_guest_run.active         = true;
    g_guest_run.capture_gx     = capture_gx;
    WHBLogPrintf("guest: boot stack=0x%08X msr=0x%08X hid4=0x%08X",
                 g_guest_run.context.gpr[1], g_guest_run.context.msr,
                 g_guest_run.context.hid4);
    if (disc_boot) {
        logGuestCode(launch_entry);
        logGuestCode(0x80004270u);
        logGuestCode(0x80004600u);
        logGuestCode(0x800046B0u);
        logGuestCode(0x801AA180u);
        logGuestCode(0x801AA300u);
    }

    runGuestSlice(GUEST_BOOTSTRAP_PROBE_BLOCKS, true);
    for (uint32_t slice = 0; slice < GUEST_STARTUP_MAX_SLICES && g_guest_run.active; ++slice)
        runGuestSlice(GUEST_STARTUP_SLICE_BLOCKS, false);

    if (!g_guest_xfb)
        WHBLogPrint("guest: awaiting VI XFB configuration");
    else if (g_guest_run.active)
        WHBLogPrint("guest: frame scheduler armed");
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

// Expand the guest XFB into the texture.
static bool updateXfbTexture(GX2Texture *texture, uint32_t xfb_ea) {
    const uint8_t *src = wii_mem_range(xfb_ea, XFB_WIDTH * XFB_HEIGHT * 2u);
    if (!src) {
        WHBLogPrintf("guest: XFB @0x%08X outside guest memory", xfb_ea);
        return false;
    }
    xfb_yuv422_to_rgba(src, XFB_WIDTH, XFB_HEIGHT, XFB_WIDTH * 2u,
                       (uint8_t *)texture->surface.image, texture->surface.pitch * 4u);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE,
                  texture->surface.image, texture->surface.imageSize);
    return true;
}

static void tryMountDiscFromSd(void) {
    if (!ensureSdCardMounted()) {
        WHBLogPrint("disc: SD mount failed.");
        return;
    }

    const char *names[] = {"game.wbfs", "game.iso"};
    char path[256] = {0};
    bool opened = false;
    for (uint32_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        snprintf(path, sizeof(path), "%s/wiiu/apps/ristretto/%s",
                 WHBGetSdCardMountPath(), names[i]);
        if (disc_open_file(&g_disc, path)) {
            opened = true;
            break;
        }
    }
    if (!opened) {
        WHBLogPrintf("disc: no game.wbfs or game.iso under %s/wiiu/apps/ristretto",
                     WHBGetSdCardMountPath());
        return;
    }

    g_disc_mounted = true;
    ios_ipc_mount_disc(&g_disc);
    WHBLogPrintf("disc: mounted %s id=%s (%s) size=%llu MiB",
                 disc_is_wbfs(&g_disc) ? "WBFS" : "ISO", g_disc.game_id,
                 g_disc.is_wii ? "Wii" : "GC",
                 (unsigned long long)(g_disc.size >> 20));

    if (!g_disc.is_wii) {
        WHBLogPrint("disc: GC image mounted");
        return;
    }

    uint64_t part;
    if (!disc_find_game_partition(&g_disc, &part)) {
        WHBLogPrint("disc: no data partition found");
        return;
    }
    if (!disc_open_partition(&g_disc, part)) {
        WHBLogPrintf("disc: open partition @0x%llx failed",
                     (unsigned long long)part);
        return;
    }

    uint8_t boot[0x20];
    if (!disc_read_partition(&g_disc, 0, boot, sizeof(boot))) {
        WHBLogPrint("disc: decrypted partition read failed");
        return;
    }
    // Decrypted partition data opens with boot.bin.
    char id[7] = {0};
    memcpy(id, boot, 6);
    WHBLogPrintf("disc: game partition @0x%llx decrypted OK, boot id=%s",
                 (unsigned long long)part, id);
    WHBLogPrint("boot: mounted disc apploader will load the title before guest execution");
}

int main(int argc, char **argv) {
    WHBProcInit();
    WHBLogUdpInit();
    if (!initSdLog()) WHBLogPrint("log: SD capture unavailable");
    WHBGfxInit();

    if (!wii_mem_init()) {
        WHBLogPrint("Failed to allocate guest memory map");
        WHBGfxShutdown();
        shutdownSdLog();
        WHBLogUdpDeinit();
        WHBProcShutdown();
        return -1;
    }

    wii_mem_setup_lowmem();
    wii_mem_log_layout();
    wii_audio_reset();
    WHBLogPrintf("wii_mem selftest: %s", selfTestWiiMemory() ? "PASS" : "FAIL");
    WHBLogPrintf("boot selftest: %s", selfTestBoot() ? "PASS" : "FAIL");
    WHBLogPrintf("boot disc selftest: %s", selfTestDiscBoot() ? "PASS" : "FAIL");
    tryLoadDolFromSd();
    switch (cpu_exec_selftest()) {
        case CPU_EXEC_PASS:        WHBLogPrint("cpu_exec selftest: PASS"); break;
        case CPU_EXEC_UNAVAILABLE: WHBLogPrint("cpu_exec selftest: UNAVAILABLE"); break;
        case CPU_EXEC_FAIL:        WHBLogPrint("cpu_exec selftest: FAIL"); break;
    }
    cpu_ps_probe_all();
    cpu_privilege_probe_all();
    WHBLogPrintf("cpu_xlate selftest: decoder %s", ppc_decode_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("cpu_xlate selftest: interp/conditional-branches %s",
                 ppc_interp_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("cpu_xlate selftest: identity-block %s", ppc_xlate_identity_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("cpu_xlate selftest: memblock %s", ppc_xlate_memblock_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("cpu_xlate selftest: branches %s", ppc_xlate_branch_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("cpu_xlate selftest: interrupts %s", ppc_xlate_interrupt_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("cpu_xlate selftest: mmio %s", ppc_xlate_mmio_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("cpu_xlate selftest: entry %s", ppc_xlate_entry_selftest() ? "PASS" : "FAIL");
    switch (ios_ipc_selftest()) {
        case IOS_IPC_SELFTEST_PASS: WHBLogPrint("ios_ipc selftest: PASS"); break;
        case IOS_IPC_SELFTEST_FAIL: WHBLogPrint("ios_ipc selftest: FAIL"); break;
    }
    ios_ipc_vwii_nand_spike();
    if (ios_ipc_vwii_nand_available())
        WHBLogPrintf("vwii nand backing selftest: %s",
                     ios_ipc_vwii_nand_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("es_formats selftest: %s", es_formats_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("disc selftest: %s", disc_selftest() ? "PASS" : "FAIL");
    tryMountDiscFromSd();
    WHBLogPrintf("wii_audio selftest: %s", wii_audio_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("audio: Cafe AX output %s", wii_audio_init() ? "enabled" : "unavailable");
    WHBLogPrintf("wii_mmio selftest: %s", wii_mmio_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_si selftest: %s", wii_si_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_vi selftest: %s", wii_vi_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_fifo selftest: %s", gx_fifo_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_state selftest: %s", gx_state_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_tev selftest: %s", gx_tev_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_texture selftest: %s", gx_texture_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_xf selftest: %s", gx_xf_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_vertex selftest: %s", gx_vertex_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_draw selftest: %s", gx_draw_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_submit selftest: %s", gx_submit_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("r700_emit selftest: %s", r700_emit_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx2_shader selftest: %s", gx2_shader_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("shader_gen selftest: %s", shader_gen_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("tev_shader_gen selftest: %s", tev_shader_gen_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("xfb_present selftest: %s", xfb_present_selftest() ? "PASS" : "FAIL");
    loadAndRunGuestDol();

    int result = 0;
    bool procui_shutdown = false;
    WHBGfxShaderGroup group = {0};
    GX2RBuffer positionBuffer = {0};
    GX2RBuffer colourBuffer   = {0};
    GX2RBuffer texCoordBuffer = {0};
    GX2RBuffer fsPosBuffer    = {0};
    GX2RBuffer whiteBuffer    = {0};
    GX2Texture texture = {0};
    GX2Texture xfbTexture = {0};
    GX2Sampler sampler;
    GX2Sampler linearSampler;

    if (!WHBGfxLoadGFDShaderGroup(&group, 0, g_tevModulateShaderGsh)) {
        WHBLogPrint("Failed to load TEV shader group");
        result = -1;
        goto exit;
    }

    WHBGfxInitShaderAttribute(&group, "a_position", 0, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitShaderAttribute(&group, "a_color",    1, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&group, "a_texcoord", 2, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitFetchShader(&group);

    if (!createTexture(&texture)) {
        WHBLogPrint("Failed to allocate texture");
        result = -1;
        goto exit;
    }
    GX2InitSampler(&sampler, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);

    if (!makeAttributeBuffer(&positionBuffer, sPositions, 2 * sizeof(float), 4) ||
        !makeAttributeBuffer(&colourBuffer,   sColours,   4 * sizeof(float), 4) ||
        !makeAttributeBuffer(&texCoordBuffer, sTexCoords, 2 * sizeof(float), 4)) {
        WHBLogPrint("Failed to allocate vertex buffers");
        result = -1;
        goto exit;
    }

    // Bind the runtime-generated modulate shaders into live GX2 objects.
    const GX2AttribStream attribs[3] = {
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

    // Prefer the multi-stage TEV generator, then the direct modulate generator.
    TevConfig modulateTev;
    gx_tev_reset(&modulateTev);
    modulateTev.num_stages = 1;
    modulateTev.stage[0].color = (TevCombiner){
        .a = GX_CC_ZERO, .b = GX_CC_RASC, .c = GX_CC_TEXC, .d = GX_CC_ZERO,
        .bias = GX_TB_ZERO, .op = GX_TEV_ADD, .clamp = true, .scale = GX_TS_1,
        .dest = GX_TEVOUT_PREV};
    modulateTev.stage[0].alpha = (TevCombiner){
        .a = GX_CA_ZERO, .b = GX_CA_RASA, .c = GX_CA_TEXA, .d = GX_CA_ZERO,
        .bias = GX_TB_ZERO, .op = GX_TEV_ADD, .clamp = true, .scale = GX_TS_1,
        .dest = GX_TEVOUT_PREV};
    modulateTev.stage[0].tex_enable = true;
    modulateTev.stage[0].colorchan  = GX_RAS_COLOR0;

    Gx2BoundShader bound = {0};
    bool useTev = gx2_bind_build_tev(&bound, &modulateTev, attribs, 3);
    bool useGenerated = useTev || gx2_bind_build_modulate(&bound, attribs, 3);
    WHBLogPrintf("gx2_bind: modulate shader %s",
                 useTev ? "GENERATED (multi-stage TEV)"
                        : useGenerated ? "GENERATED (direct modulate)"
                                       : "FAILED, using built-in .gsh");

    const TevConfig *tevUniforms = useTev ? &modulateTev : NULL;
    GX2FetchShader  *fs = useGenerated ? &bound.fs : &group.fetchShader;
    GX2VertexShader *vs = useGenerated ? &bound.vs : group.vertexShader;
    GX2PixelShader  *ps = useGenerated ? &bound.ps : group.pixelShader;
    uint32_t samplerLoc = ps->samplerVars[0].location;

    bool guest_frame_started = false;
    bool guest_replay_submitted = false;
    bool guest_replay_failed = false;

    bool presentGuest = false;
    bool xfb_setup_attempted = false;

    while (WHBProcIsRunning()) {
        wii_audio_tick();

        if (g_guest_run.active) {
            wii_vi_update();
            if (guest_frame_started)
                gx_submit_begin_frame(&g_gx_submit);
            guest_frame_started = true;
            runGuestSlice(GUEST_FRAME_SLICE_BLOCKS, false);
        }

        if (g_guest_xfb && !xfb_setup_attempted) {
            xfb_setup_attempted = true;
            if (makeAttributeBuffer(&fsPosBuffer, sFullscreenPos, 2 * sizeof(float), 4) &&
                makeAttributeBuffer(&whiteBuffer, sWhite,         4 * sizeof(float), 4) &&
                createXfbTexture(&xfbTexture)) {
                GX2InitSampler(&linearSampler, GX2_TEX_CLAMP_MODE_CLAMP,
                               GX2_TEX_XY_FILTER_MODE_LINEAR);
                presentGuest = updateXfbTexture(&xfbTexture, g_guest_xfb);
            }
            WHBLogPrintf("present: %s", presentGuest ? "showing guest XFB"
                                                     : "XFB unavailable");
        }
        if (presentGuest && g_guest_xfb)
            presentGuest = updateXfbTexture(&xfbTexture, g_guest_xfb);

        const bool liveReplayPending = g_guest_run.capture_gx &&
                                       g_gx_submit.draw.live_replay &&
                                       g_gx_submit.draw.nrecords != 0;

        if (liveReplayPending) {
            const bool replayed = gx_draw_replay(&g_gx_submit.draw);
            const bool completed = gx_draw_complete_frame(&g_gx_submit.draw);
            if (replayed && completed && !guest_replay_submitted) {
                WHBLogPrint("gx: live EFB replay submitted");
                guest_replay_submitted = true;
            } else if ((!replayed || !completed) && !guest_replay_failed) {
                WHBLogPrint("gx: live EFB replay failed");
                guest_replay_failed = true;
            }
        }

        WHBGfxBeginRender();

        const bool showFallback = !presentGuest && !g_guest_run.active;

        WHBGfxBeginRenderTV();
        WHBGfxClearColor(0.1f, 0.1f, 0.12f, 1.0f);
        if (presentGuest)
            drawQuadPass(fs, vs, ps, samplerLoc, &xfbTexture, &linearSampler,
                         &fsPosBuffer, &whiteBuffer, &texCoordBuffer, tevUniforms);
        else if (showFallback)
            drawQuadPass(fs, vs, ps, samplerLoc, &texture, &sampler,
                         &positionBuffer, &colourBuffer, &texCoordBuffer, tevUniforms);
        WHBGfxFinishRenderTV();

        WHBGfxBeginRenderDRC();
        WHBGfxClearColor(0.1f, 0.1f, 0.12f, 1.0f);
        if (presentGuest)
            drawQuadPass(fs, vs, ps, samplerLoc, &xfbTexture, &linearSampler,
                         &fsPosBuffer, &whiteBuffer, &texCoordBuffer, tevUniforms);
        else if (showFallback)
            drawQuadPass(fs, vs, ps, samplerLoc, &texture, &sampler,
                         &positionBuffer, &colourBuffer, &texCoordBuffer, tevUniforms);
        WHBGfxFinishRenderDRC();

        WHBGfxFinishRender();
    }

    procui_shutdown = true;
    gx2_bind_free(&bound);

exit:
    WHBLogPrint("Exiting...");
    if (g_guest_run.slices_run) {
        WHBLogPrintf("guest: scheduler slices=%u blocks=%llu active=%u xfb=%08X",
                     g_guest_run.slices_run,
                     (unsigned long long)g_guest_run.blocks_run,
                     g_guest_run.active, g_guest_xfb);
        const uint32_t r31 = g_guest_run.context.gpr[31];
        const uint32_t r31_status_ea = r31 + 0x6C08u;
        WHBLogPrintf("guest: final pc=0x%08X r3=0x%08X r4=0x%08X r1=0x%08X r31=0x%08X r31+6C08[0x%08X]=0x%08X cr=0x%08X",
                     g_guest_run.context.pc, g_guest_run.context.gpr[3],
                     g_guest_run.context.gpr[4], g_guest_run.context.gpr[1],
                     r31, r31_status_ea, wii_read_u32(r31_status_ea),
                     g_guest_run.context.cr);
        logGuestCode(g_guest_run.context.pc);
    }
    if (g_guest_run.capture_gx) {
        GXSubmitStats gx_stats = gx_submit_stats(&g_gx_submit);
        WHBLogPrintf("gx: WGP=%llu decoded=%llu pending=%u prims=%u verts=%u",
                     (unsigned long long)gx_stats.bytes_received,
                     (unsigned long long)gx_stats.bytes_decoded,
                     gx_stats.pending_bytes, gx_stats.primitives, gx_stats.vertices);
        GXSubmitPendingInfo gx_pending = gx_submit_pending_info(&g_gx_submit);
        if (gx_pending.pending_bytes) {
            WHBLogPrintf("gx: pending op=%02X need=%u have=%u vat=%u nverts=%u vsize=%u",
                         gx_pending.opcode, gx_pending.command_bytes,
                         gx_pending.pending_bytes, gx_pending.vat,
                         gx_pending.vertex_count, gx_pending.vertex_size);
        }
        if (gx_stats.failed)
            WHBLogPrintf("gx: submission stopped after %u rejected WGP bytes",
                         gx_stats.rejected_bytes);
        WiiPeStats pe_stats = wii_pe_stats();
        WHBLogPrintf("pe: tokens=%u token-irq=%u finish-irq=%u token=%04X",
                     pe_stats.token_commands, pe_stats.token_interrupts,
                     pe_stats.finish_interrupts, pe_stats.token);
    }
    wii_mmio_set_wgp_sink(NULL, NULL);
    if (!procui_shutdown) {
        gx_submit_shutdown(&g_gx_submit);
        if (texture.surface.image)
            free(texture.surface.image);
        if (xfbTexture.surface.image)
            free(xfbTexture.surface.image);
        GX2RDestroyBufferEx(&positionBuffer, 0);
        GX2RDestroyBufferEx(&colourBuffer, 0);
        GX2RDestroyBufferEx(&texCoordBuffer, 0);
        GX2RDestroyBufferEx(&fsPosBuffer, 0);
        GX2RDestroyBufferEx(&whiteBuffer, 0);
        WHBGfxFreeShaderGroup(&group);
    } else {
        WHBLogPrint("exit: deferring live GX2 resource release to process teardown");
    }
    free(g_dol_buf);

    if (g_disc_mounted) {
        ios_ipc_mount_disc(NULL);
        disc_close(&g_disc);
    }
    ios_ipc_shutdown();
    wii_audio_shutdown();
    wii_mem_shutdown();
    WHBGfxShutdown();
    shutdownSdLog();
    WHBLogUdpDeinit();
    WHBProcShutdown();
    return result;
}
