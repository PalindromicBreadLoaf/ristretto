// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <proc_ui/procui.h>
#include <whb/proc.h>
#include <whb/log.h>
#include <whb/sdcard.h>

#include <coreinit/thread.h>
#include <coreinit/time.h>

#include <malloc.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host_log.h"
#include "boot/boot.h"
#include "audio/audio_out.h"
#include "audio/dsp_hle.h"
#include "audio/wii_audio.h"
#include "cpu/cpu_exec.h"
#include "cpu/guest_clock.h"
#include "cpu/ppc_decode.h"
#include "cpu/ppc_interp.h"
#include "cpu/ppc_xlate.h"
#include "disc/disc.h"
#include "disc/disc_async.h"
#include "gpu/gpu_load.h"
#include "gpu/gx2_bind.h"
#include "gpu/gx2_shader.h"
#include "gpu/gx_draw.h"
#include "gpu/gx_guest_sum.h"
#include "gpu/gx_fifo.h"
#include "gpu/gx_state.h"
#include "gpu/gx_submit.h"
#include "gpu/gx_tev.h"
#include "gpu/gx_texture.h"
#include "gpu/gx_peek.h"
#include "gpu/gx_thread.h"
#include "gpu/presenter.h"
#include "gpu/gx_transform.h"
#include "gpu/gx_vertex.h"
#include "gpu/gx_xf.h"
#include "gpu/r700_emit.h"
#include "gpu/shader_gen.h"
#include "gpu/tev_shader_gen.h"
#include "gpu/xfb_present.h"
#include "input/gamepad.h"
#include "input/wiimote.h"
#include "ios/es_formats.h"
#include "ios/ios_ipc.h"
#include "ios/netkd.h"
#include "mem/wii_dirty.h"
#include "mem/wii_memory.h"
#include "mem/wii_cp.h"
#include "mem/wii_mmio.h"
#include "mem/wii_pe.h"
#include "ios/region.h"
#include "mem/wii_exi.h"
#include "mem/wii_si.h"
#include "mem/wii_vi.h"
#include "ui/banner_archive.h"
#include "ui/picture.h"
#include "ui/launcher.h"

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
    if (!wii_mem_strays_fault())
        ok = false;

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
static bool g_sd_mounted;

static bool ensureSdCardMounted(void) {
    if (g_sd_mounted) return true;
    if (!WHBMountSdCard()) return false;
    g_sd_mounted = true;
    return true;
}

static bool startLog(void) {
    if (!ensureSdCardMounted()) {
        host_log_start(NULL);
        return false;
    }
    char path[256];
    snprintf(path, sizeof(path), "%s/wiiu/apps/ristretto/ristretto-debug.log",
             WHBGetSdCardMountPath());
    const bool ok = host_log_start(path);
    if (ok) WHBLogPrintf("log: writing %s", path);
    return ok;
}

static void stopLog(void) {
    host_log_stop();
    if (g_sd_mounted) {
        WHBUnmountSdCard();
        g_sd_mounted = false;
    }
}

static const uint8_t *gxReadGuest(void *user, uint32_t ea, uint32_t len) {
    (void)user;
    return wii_mem_range(ea, len);
}

static void gxNotifyBp(void *user, uint8_t command, uint32_t value) {
    (void)user;
    gx_peek_notify_bp(command, value);
    wii_pe_notify_bp(command, value);
}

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

static uint32_t g_guest_xfb = 0;

#define GUEST_SLICE_CYCLES         2000000u
#define GUEST_NO_STOP_PC           1u
#define GUEST_FRAME_HOST_MS        12u
#define GUEST_IDLE_WAIT_US         500u
#define GAMEPAD_POLL_MS            16u
#define GUEST_FRAME_MAX_CATCHUP    3u
#define PERFORMANCE_LOG_MS         3000u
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
#define APPLOADER_CALL_INSTS       2400000u
#define APPLOADER_MAX_CALLS        64u

typedef struct {
    PpcContext context;
    OSTime     run_ticks;
    bool       active;
    bool       capture_gx;
} GuestRun;

static GuestRun g_guest_run;

static bool runGuestFunction(PpcContext *context, uint32_t entry, uint32_t *return_value,
                             const char *name) {
    context->pc = entry;
    context->lr = APPLOADER_RETURN_EA;
    uint32_t executed = 0;
    const PpcInterpResult result = ppc_interp_run(context, APPLOADER_RETURN_EA,
                                                  APPLOADER_CALL_INSTS, &executed);
    if (result != PPC_INTERP_STOP) {
        WHBLogPrintf("boot: apploader %s stopped result=%d pc=0x%08X", name, result, context->pc);
        return false;
    }
    *return_value = context->gpr[3];
    return true;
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

// Let guest time advance by the host time since the prior call.
static OSTime raiseGuestTimeLimit(void) {
    static OSTime last;
    static uint64_t limit;
    const OSTime now = OSGetTime();
    const uint64_t host_elapsed = last ? (uint64_t)(now - last) : (uint64_t)OSMillisecondsToTicks(17u);
    const uint64_t host_khz = (uint64_t)OSSecondsToTicks(1) / 1000u;
    last = now;
    const uint64_t cycles = guest_clock_cycles();
    const uint64_t cap = cycles + 17u * GUEST_FRAME_MAX_CATCHUP * (GUEST_CLOCK_CPU_HZ / 1000u);
    limit = (limit ? limit : cycles) + host_elapsed * (GUEST_CLOCK_CPU_HZ / 1000u) / host_khz;
    if (limit > cap)
        limit = cap;
    guest_clock_set_limit(limit);
    return now;
}

static void logPerformance(void) {
    static uint64_t last_cycles;
    static OSTime last_time;
    static uint32_t last_frame;
    const OSTime now = OSGetTime();
    const uint64_t cycles = guest_clock_cycles();
    const uint32_t frame = gx_thread_submitter()->draw.frame;
    const uint32_t host_ms = last_time ? (uint32_t)OSTicksToMilliseconds(now - last_time) : 0;
    const uint32_t shown = presenter_take_count(), gpu = gpu_load_take();
    if (host_ms) {
        const uint32_t guest_ms = (uint32_t)((cycles - last_cycles) / (GUEST_CLOCK_CPU_HZ / 1000u));
        WHBLogPrintf("speed: %u%% cpu=%u%% gpu=%u%% frames=%u shown=%u in %u ms. audio restarts=%u",
                     guest_ms * 100u / host_ms,
                     (uint32_t)OSTicksToMilliseconds(g_guest_run.run_ticks) * 100u / host_ms, gpu,
                     frame - last_frame, shown, host_ms, audio_out_stats().restarts);
    }
    last_time = now;
    last_cycles = cycles;
    last_frame = frame;
    g_guest_run.run_ticks = 0;
}

static bool runGuestSlice(uint64_t max_cycles) {
    if (!g_guest_run.active)
        return false;

    PpcXlateSession session;
    const OSTime start = OSGetTime();
    const PpcXlateResult result = ppc_xlate_run(&g_guest_run.context, GUEST_NO_STOP_PC,
                                                max_cycles, &session);
    g_guest_run.run_ticks += OSGetTime() - start;

    const PpcContext *c = &g_guest_run.context;
    if (result != PPC_XLATE_OK) {
        WHBLogPrintf("guest: translator stopped with status %d pc=0x%08X", result, c->pc);
        g_guest_run.active = false;
    } else if (session.stop == PPC_XSTOP_FAULT) {
        WHBLogPrintf("guest: faulted @0x%08X word=0x%08X lr=0x%08X ctr=0x%08X msr=0x%08X srr0=0x%08X",
                     session.last_pc, session.last_word, c->lr, c->ctr, c->msr, c->srr0);
        for (uint32_t r = 0; r < 32u; r += 8u)
            WHBLogPrintf("guest: r%-2u %08X %08X %08X %08X %08X %08X %08X %08X", r, c->gpr[r],
                         c->gpr[r + 1u], c->gpr[r + 2u], c->gpr[r + 3u], c->gpr[r + 4u],
                         c->gpr[r + 5u], c->gpr[r + 6u], c->gpr[r + 7u]);
        for (uint32_t sp = c->gpr[1], i = 0; i < 12u && wii_mem_range(sp, 8u); ++i) {
            const uint32_t up = wii_read_u32(sp);
            if (up <= sp)
                break;
            WHBLogPrintf("guest: frame sp=0x%08X lr=0x%08X", up, wii_read_u32(up + 4u));
            sp = up;
        }
        g_guest_run.active = false;
    }

    uint32_t xfb = wii_vi_xfb_top();
    if (xfb)
        g_guest_xfb = xfb;
    return session.stop == PPC_XSTOP_TIME_LIMIT;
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
        WHBLogPrintf("boot: SD DOL loaded OK entry=0x%08X image=0x%08X...0x%08X (%s)",
                     r.entry_point, r.image_lo, r.image_hi, r.is_wii ? "Wii" : "GC");
    }

    if (!wii_mem_mapped()) {
        WHBLogPrint("guest: memory mapping unavailable");
        return;
    }

    wii_mmio_reset();
    ios_ipc_init();
    guest_clock_set_seconds(OSTicksToSeconds(OSGetTime()));

    static const GXDrawCallbacks gx_callbacks = {
        .read_guest = gxReadGuest,
        .notify_bp = gxNotifyBp,
    };
    const bool capture_gx = gx_thread_begin_guest(&gx_callbacks);
    wii_pe_set_efb_peek(gx_peek_read);
    if (capture_gx) {
        wii_cp_set_sink(gx_thread_push, NULL);
        wii_cp_set_busy(gx_thread_busy);
        guest_clock_set_graphics_busy(gx_thread_busy);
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
    if (disc_boot && !disc_async_start(&g_disc))
        WHBLogPrint("boot: disc worker unavailable");
    g_guest_run.context.pc     = launch_entry;
    g_guest_run.active         = true;
    g_guest_run.capture_gx     = capture_gx;
    WHBLogPrintf("guest: boot stack=0x%08X msr=0x%08X hid4=0x%08X",
                 g_guest_run.context.gpr[1], g_guest_run.context.msr,
                 g_guest_run.context.hid4);
    if (!g_guest_xfb)
        WHBLogPrint("guest: awaiting VI XFB configuration");
    else if (g_guest_run.active)
        WHBLogPrint("guest: frame scheduler armed");
}

static char g_disc_path[256];

static void mountDisc(void) {
    if (!g_disc_path[0]) return;
    if (!disc_open_file(&g_disc, g_disc_path)) {
        WHBLogPrintf("disc: cannot open %s", g_disc_path);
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

    ios_ipc_prepare_title_data();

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

static void selfTestGraphics(void *user) {
    (void)user;
    WHBLogPrintf("gx_fifo selftest: %s", gx_fifo_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_state selftest: %s", gx_state_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_tev selftest: %s", gx_tev_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_texture selftest: %s", gx_texture_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_xf selftest: %s", gx_xf_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_transform selftest: %s", gx_transform_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_vertex selftest: %s", gx_vertex_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_draw selftest: %s", gx_draw_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_submit selftest: %s", gx_submit_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("r700_emit selftest: %s", r700_emit_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx2_shader selftest: %s", gx2_shader_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gx_guest_sum selftest: %s", gx_guest_sum_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("shader_gen selftest: %s", shader_gen_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("tev_shader_gen selftest: %s", tev_shader_gen_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("xfb_present selftest: %s", xfb_present_selftest() ? "PASS" : "FAIL");
}

static bool processRunning(void) {
    switch (ProcUIProcessMessages(TRUE)) {
    case PROCUI_STATUS_IN_FOREGROUND:
        gx_thread_hold(false);
        return true;
    case PROCUI_STATUS_RELEASE_FOREGROUND:
        if (!gx_thread_hold(true)) WHBLogPrint("gx_thread: still busy as the foreground goes");
        audio_out_silence();
        ProcUIDrawDoneRelease();
        return true;
    case PROCUI_STATUS_EXITING:
        if (!gx_thread_hold(true)) WHBLogPrint("gx_thread: still busy at exit");
        WHBProcStopRunning();
        ProcUIShutdown();
        return false;
    default:
        return true;
    }
}

static void startGuest(void) {
    WHBLogPrintf("wii_mem selftest: %s", selfTestWiiMemory() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_dirty selftest: %s", wii_dirty_selftest() ? "PASS" : "FAIL");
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
    WHBLogPrintf("guest_clock selftest: %s", guest_clock_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("cpu_xlate selftest: decoder %s", ppc_decode_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("cpu_xlate selftest: interp/conditional-branches %s",
                 ppc_interp_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("cpu_xlate selftest: %s", ppc_xlate_selftest() ? "PASS" : "FAIL");
    switch (ios_ipc_selftest()) {
        case IOS_IPC_SELFTEST_PASS: WHBLogPrint("ios_ipc selftest: PASS"); break;
        case IOS_IPC_SELFTEST_FAIL: WHBLogPrint("ios_ipc selftest: FAIL"); break;
    }
    WHBLogPrintf("netkd selftest: %s", netkd_selftest() ? "PASS" : "FAIL");
    ios_ipc_vwii_nand_spike();
    if (ios_ipc_vwii_nand_available())
        WHBLogPrintf("vwii nand backing selftest: %s",
                     ios_ipc_vwii_nand_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wiimote selftest: %s", wiimote_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gamepad selftest: %s", gamepad_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("es_formats selftest: %s", es_formats_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("disc selftest: %s", disc_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("picture selftest: %s", picture_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("banner_archive selftest: %s", banner_archive_selftest() ? "PASS" : "FAIL");
    mountDisc();
    WHBLogPrintf("dsp_hle selftest: %s", dsp_hle_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_audio selftest: %s", wii_audio_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("audio: Cafe AX output %s", wii_audio_init() ? "enabled" : "unavailable");
    WHBLogPrintf("wii_cp selftest: %s", wii_cp_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_mmio selftest: %s", wii_mmio_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("region selftest: %s", region_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_exi selftest: %s", wii_exi_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_si selftest: %s", wii_si_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_vi selftest: %s", wii_vi_selftest() ? "PASS" : "FAIL");
    gx_thread_call(selfTestGraphics, NULL);
    loadAndRunGuestDol();
}

int main(int argc, char **argv) {
    WHBProcInit();
    if (!startLog()) WHBLogPrint("log: SD capture unavailable");
    if (!gx_thread_start()) {
        WHBLogPrint("Failed to start the graphics thread");
        stopLog();
        WHBProcShutdown();
        return -1;
    }

    if (!wii_mem_init()) {
        WHBLogPrint("Failed to allocate guest memory map");
        gx_thread_stop(true);
        stopLog();
        WHBProcShutdown();
        return -1;
    }

    wii_mem_setup_lowmem();
    wii_mem_log_layout();
    wii_audio_reset();
    gx_thread_follow_procui();
    const LauncherResult choice = launcher_run(WHBGetSdCardMountPath(), processRunning, g_disc_path,
                                               sizeof(g_disc_path));
    if (choice != LAUNCHER_CLOSED) {
        g_guest_xfb = LAUNCHER_XFB_EA;
        startGuest();
        if (!g_guest_run.active)
            launcher_message(choice == LAUNCHER_PICKED ? "This game could not be started" : "No games found",
                             choice == LAUNCHER_PICKED ? "See ristretto-debug.log on the SD card."
                                                       : "Put .wbfs files in wiiu/apps/ristretto/wbfs.");
    }
    while (choice != LAUNCHER_CLOSED && processRunning()) {
        gx_thread_set_display(g_guest_xfb, wii_vi_active_lines(), !g_guest_run.active);
        if (!g_guest_run.active) {
            OSSleepTicks(OSMillisecondsToTicks(GAMEPAD_POLL_MS));
            continue;
        }

        const OSTime now = raiseGuestTimeLimit();
        static OSTime next_poll;
        if (now >= next_poll) {
            next_poll = now + (OSTime)OSMillisecondsToTicks(GAMEPAD_POLL_MS);
            gamepad_poll();
            gamepad_set_rumble(wiimote_rumble());
        }
        const OSTime slice_deadline = now + (OSTime)OSMillisecondsToTicks(GUEST_FRAME_HOST_MS);
        bool caught_up = false;
        while (g_guest_run.active && !caught_up && OSGetTime() < slice_deadline) {
            caught_up = runGuestSlice(GUEST_SLICE_CYCLES);
            gx_thread_set_display(g_guest_xfb, wii_vi_active_lines(), false);
        }

        static OSTime next_progress;
        if (now >= next_progress) {
            next_progress = now + (OSTime)OSMillisecondsToTicks(PERFORMANCE_LOG_MS);
            logPerformance();
        }
        if (caught_up) OSSleepTicks(OSMicrosecondsToTicks(GUEST_IDLE_WAIT_US));
    }

    WHBLogPrint("Exiting...");
    if (g_guest_run.capture_gx) {
        const GXSubmitStats gx = gx_submit_stats(gx_thread_submitter());
        if (gx.failed) WHBLogPrintf("gx: submission stopped after %u rejected WGP bytes", gx.rejected_bytes);
    }
    wii_cp_set_sink(NULL, NULL);
    gx_thread_stop(false);
    free(g_dol_buf);

    if (g_disc_mounted) {
        ios_ipc_mount_disc(NULL);
        disc_close(&g_disc);
    }
    ios_ipc_shutdown();
    wii_audio_shutdown();
    ppc_xlate_shutdown();
    wii_mem_shutdown();
    stopLog();
    WHBProcShutdown();
    return 0;
}
