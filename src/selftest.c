// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "selftest.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <whb/log.h>

#include "audio/dsp_hle.h"
#include "audio/wii_audio.h"
#include "boot/boot.h"
#include "cpu/cpu_exec.h"
#include "cpu/guest_clock.h"
#include "cpu/ppc_decode.h"
#include "cpu/ppc_interp.h"
#include "cpu/ppc_xlate.h"
#include "disc/disc.h"
#include "gpu/gx2_shader.h"
#include "gpu/gx_draw.h"
#include "gpu/gx_fifo.h"
#include "gpu/gx_guest_sum.h"
#include "gpu/gx_state.h"
#include "gpu/gx_submit.h"
#include "gpu/gx_tev.h"
#include "gpu/gx_texture.h"
#include "gpu/gx_thread.h"
#include "gpu/gx_transform.h"
#include "gpu/gx_vertex.h"
#include "gpu/gx_xf.h"
#include "gpu/r700_emit.h"
#include "gpu/shader_gen.h"
#include "gpu/tev_shader_gen.h"
#include "gpu/xfb_present.h"
#include "input/controller.h"
#include "input/gamepad.h"
#include "input/wii_remote.h"
#include "input/wiimote.h"
#include "ios/es_formats.h"
#include "ios/ios_ipc.h"
#include "ios/netkd.h"
#include "ios/region.h"
#include "mem/wii_cp.h"
#include "mem/wii_dirty.h"
#include "mem/wii_exi.h"
#include "mem/wii_memory.h"
#include "mem/wii_mmio.h"
#include "mem/wii_si.h"
#include "mem/wii_vi.h"
#include "options.h"
#include "ui/banner_archive.h"
#include "ui/picture.h"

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

void selftest_run(void) {
    WHBLogPrintf("wii_mem selftest: %s", selfTestWiiMemory() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_dirty selftest: %s", wii_dirty_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("boot selftest: %s", selfTestBoot() ? "PASS" : "FAIL");
    WHBLogPrintf("boot disc selftest: %s", selfTestDiscBoot() ? "PASS" : "FAIL");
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
    WHBLogPrintf("wiimote selftest: %s", wiimote_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("options selftest: %s", options_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("gamepad selftest: %s", gamepad_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii remote selftest: %s", wii_remote_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("controller selftest: %s", controller_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("es_formats selftest: %s", es_formats_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("disc selftest: %s", disc_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("picture selftest: %s", picture_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("banner_archive selftest: %s", banner_archive_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("dsp_hle selftest: %s", dsp_hle_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_audio selftest: %s", wii_audio_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_cp selftest: %s", wii_cp_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_mmio selftest: %s", wii_mmio_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("region selftest: %s", region_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_exi selftest: %s", wii_exi_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_si selftest: %s", wii_si_selftest() ? "PASS" : "FAIL");
    WHBLogPrintf("wii_vi selftest: %s", wii_vi_selftest() ? "PASS" : "FAIL");
    gx_thread_call(selfTestGraphics, NULL);
    ios_ipc_vwii_nand_spike();
    if (ios_ipc_vwii_nand_available())
        WHBLogPrintf("vwii nand backing selftest: %s",
                     ios_ipc_vwii_nand_selftest() ? "PASS" : "FAIL");
}
