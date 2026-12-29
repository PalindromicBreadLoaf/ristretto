// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "mem/wii_memory.h"

#include "mem/wii_dirty.h"

#include <coreinit/cache.h>
#include <coreinit/memorymap.h>
#include <malloc.h>
#include <string.h>

#include <whb/log.h>

static uint8_t *sBacking[3];   // heap blocks behind the MEM1, MEM2, and locked cache mappings
static bool     sMapped;

static const struct { uint32_t host, size; } kBanks[3] = {
    {WII_HOST_XOR ^ WII_MEM1_PHYS, WII_MEM1_SIZE},
    {WII_HOST_XOR ^ WII_MEM2_PHYS, WII_MEM2_SIZE},
    {WII_LC_HOST, OS_PAGE_SIZE},
};

// Resolve a guest EA to its host address and the bytes remaining in its bank.
static uint8_t *bank_of(uint32_t ea, uint32_t *remaining) {
    if (ea >= WII_LC_EA) {
        const uint32_t off = ea - WII_LC_EA;
        if (off >= WII_LC_SIZE || !sMapped)
            return NULL;
        *remaining = WII_LC_SIZE - off;
        return (uint8_t *)(uintptr_t)(WII_LC_HOST + off);
    }
    const uint32_t phys = ea & WII_FASTMEM_MASK;
    if ((ea & 0x20000000u) || !sMapped)
        return NULL;
    if (phys < WII_MEM1_SIZE)
        *remaining = WII_MEM1_SIZE - phys;
    else if (phys - WII_MEM2_PHYS < WII_MEM2_SIZE)
        *remaining = WII_MEM2_SIZE - (phys - WII_MEM2_PHYS);
    else
        return NULL;
    return (uint8_t *)(uintptr_t)(WII_HOST_XOR ^ phys);
}

static bool map_bank(uint32_t index) {
    const uint32_t host = kBanks[index].host, size = kBanks[index].size;
    sBacking[index] = memalign(OS_PAGE_SIZE, size);
    if (!sBacking[index])
        return false;
    memset(sBacking[index], 0, size);
    DCFlushRange(sBacking[index], size);
    if (OSAllocVirtAddr(host, size, OS_PAGE_SIZE) != host) {
        WHBLogPrintf("wii_mem: host range 0x%08X+0x%X unavailable", host, size);
        return false;
    }
    if (!OSMapMemory(host, OSEffectiveToPhysical((uint32_t)(uintptr_t)sBacking[index]), size,
                     OS_MAP_MEMORY_READ_WRITE)) {
        WHBLogPrintf("wii_mem: mapping 0x%08X+0x%X failed", host, size);
        return false;
    }
    return true;
}

bool wii_mem_init(void) {
    if (sMapped)
        return true;
    sMapped = map_bank(0) && map_bank(1) && map_bank(2);
    if (!sMapped)
        wii_mem_shutdown();
    return sMapped;
}

void wii_mem_shutdown(void) {
    for (uint32_t i = 0; i < 3u; ++i) {
        if (!sBacking[i])
            continue;
        OSUnmapMemory(kBanks[i].host, kBanks[i].size);
        OSFreeVirtAddr(kBanks[i].host, kBanks[i].size);
        free(sBacking[i]);
        sBacking[i] = NULL;
    }
    sMapped = false;
}

bool wii_mem_mapped(void) { return sMapped; }

void *wii_mem_ptr(uint32_t ea) {
    uint32_t remaining;
    return bank_of(ea, &remaining);
}

void *wii_mem_range(uint32_t ea, uint32_t size) {
    uint32_t remaining;
    uint8_t *host = bank_of(ea, &remaining);
    return host && size <= remaining ? host : NULL;
}

uint8_t wii_read_u8(uint32_t ea) {
    const uint8_t *p = wii_mem_range(ea, sizeof(uint8_t));
    return p ? *p : 0;
}

uint16_t wii_read_u16(uint32_t ea) {
    const void *p = wii_mem_range(ea, sizeof(uint16_t));
    uint16_t v = 0;
    if (p) memcpy(&v, p, sizeof(v));
    return v;
}

uint32_t wii_read_u32(uint32_t ea) {
    const void *p = wii_mem_range(ea, sizeof(uint32_t));
    uint32_t v = 0;
    if (p) memcpy(&v, p, sizeof(v));
    return v;
}

uint64_t wii_read_u64(uint32_t ea) {
    const void *p = wii_mem_range(ea, sizeof(uint64_t));
    uint64_t v = 0;
    if (p) memcpy(&v, p, sizeof(v));
    return v;
}

void wii_write_u8(uint32_t ea, uint8_t value) {
    uint8_t *p = wii_mem_range(ea, sizeof(value));
    if (p) *p = value;
}

void wii_write_u16(uint32_t ea, uint16_t value) {
    void *p = wii_mem_range(ea, sizeof(value));
    if (p) memcpy(p, &value, sizeof(value));
}

void wii_write_u32(uint32_t ea, uint32_t value) {
    void *p = wii_mem_range(ea, sizeof(value));
    if (p) memcpy(p, &value, sizeof(value));
}

void wii_write_u64(uint32_t ea, uint64_t value) {
    void *p = wii_mem_range(ea, sizeof(value));
    if (p) memcpy(p, &value, sizeof(value));
}

void wii_mem_write(uint32_t ea, const void *src, uint32_t size) {
    const uint32_t start = ea, total = size;
    const uint8_t *in = src;
    while (size) {
        uint32_t remaining;
        uint8_t *bank = bank_of(ea, &remaining);
        if (!bank)
            return;
        uint32_t n = size < remaining ? size : remaining;
        memcpy(bank, in, n);
        ea += n;
        in += n;
        size -= n;
    }
    wii_dirty_mark(start, total);
}

void wii_mem_read(void *dst, uint32_t ea, uint32_t size) {
    uint8_t *out = dst;
    while (size) {
        uint32_t remaining;
        uint8_t *bank = bank_of(ea, &remaining);
        if (!bank) {
            memset(out, 0, size);
            return;
        }
        uint32_t n = size < remaining ? size : remaining;
        memcpy(out, bank, n);
        ea += n;
        out += n;
        size -= n;
    }
}

void wii_mem_setup_lowmem(void) {
    // Globals the retail IPL/BS2 leaves in low MEM1 before handing off to the
    // apploader.
    // Sourced from Dolphin's SetupWiiMemory.
    wii_write_u32(0x00000020, 0x0D15EA5E);      // boot magic
    wii_write_u32(0x00000024, 0x00000001);      // version
    wii_write_u32(0x00000028, WII_MEM1_SIZE);   // physical MEM1 size (24 MiB)
    wii_write_u32(0x0000002C, 0x00000023);      // board model: RVL_Retail3
    wii_write_u32(0x00000030, 0x00000000);      // arena low
    wii_write_u32(0x00000034, 0x817FEC60);      // arena high
    // 0x38/0x3C (FST start/size) filled by the apploader HLE.
    wii_write_u32(0x000000CC, 0x00000000);      // VI region
    wii_write_u32(0x000000E4, 0x8008F7B8);      // __OSThreadInit thunk
    wii_write_u32(0x000000F0, WII_MEM1_SIZE);   // simulated memory size
    wii_write_u32(0x000000F4, 0x8179B500);      // __start
    wii_write_u32(0x000000F8, 0x0E7BE2C0);      // bus clock speed
    wii_write_u32(0x000000FC, 0x2B73A840);      // CPU clock speed

    wii_write_u32(0x000030C0, 0x00000000);      // EXI
    wii_write_u32(0x000030C4, 0x00000000);      // EXI
    wii_write_u32(0x000030DC, 0x00000000);      // time
    wii_write_u32(0x000030D8, 0xFFFFFFFF);      // set by every official NAND title
    wii_write_u16(0x000030E0, 0x0000);          // PADInit
    wii_write_u16(0x000030E6, 0x8201);          // dev/debug-capable console flag
    wii_write_u32(0x000030F0, 0x00000000);      // apploader

    wii_write_u16(0x0000315E, 0x0113);          // devkit boot program version (v1.13)
    wii_write_u8(0x0000315C, 0x80);             // OSInit state
    wii_write_u32(0x00003184, 0x80000000);      // GameID address

    for (uint32_t ea = 0x00003000; ea <= 0x00003038; ea += 4)
        wii_write_u32(ea, 0x00000000);          // clear exception-handler slots
}

bool wii_mem_strays_fault(void) {
    static const struct { uint32_t ea, size; bool memory; } kRanges[] = {
        {0x00000000u, WII_MEM1_SIZE, true},  {0x10000000u, WII_MEM2_SIZE, true},
        {0xC0000000u, WII_MEM1_SIZE, true},  {0xD0000000u, WII_MEM2_SIZE, true},
        {WII_LC_EA, WII_LC_SIZE, true},      {0xC8000000u, 0x00800000u, false},
        {0xCC000000u, 0x00010000u, false},   {0xCD000000u, 0x00010000u, false},
    };
    bool ok = true;
    for (uint32_t i = 0; i < sizeof kRanges / sizeof kRanges[0]; ++i) {
        for (uint32_t at = 0; at < kRanges[i].size; at += OS_PAGE_SIZE) {
            const uint32_t ea = kRanges[i].ea + at;
            const bool cached_form = OSIsAddressValid(ea ^ WII_CACHED_XOR);
            const bool full_form = OSIsAddressValid(wii_host_address(ea));
            if (!cached_form && full_form == kRanges[i].memory) continue;
            WHBLogPrintf("wii_mem: EA 0x%08X: host 0x%08X %s, 0x%08X %s", ea, ea ^ WII_CACHED_XOR,
                         cached_form ? "mapped" : "unmapped", wii_host_address(ea),
                         full_form ? "mapped" : "unmapped");
            ok = false;
            break;
        }
    }
    return ok;
}

void wii_mem_log_layout(void) {
    WHBLogPrintf("wii_mem: MEM1 host=0x%08X backing=%p size=%u KiB", WII_HOST_XOR ^ WII_MEM1_PHYS,
                 sBacking[0], WII_MEM1_SIZE >> 10);
    WHBLogPrintf("wii_mem: MEM2 host=0x%08X backing=%p size=%u KiB", WII_HOST_XOR ^ WII_MEM2_PHYS,
                 sBacking[1], WII_MEM2_SIZE >> 10);
    WHBLogPrintf("wii_mem: lowmem magic@0x80000020=0x%08X ramsize@0x80000028=0x%08X",
                 wii_read_u32(0x80000020), wii_read_u32(0x80000028));
}
