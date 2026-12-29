// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "mem/wii_dirty.h"

WiiDirtyMap g_wii_dirty __attribute__((aligned(32))) = {.clock = 1};

static uint32_t first_page(uint32_t ea) {
    return (ea & 0x1FFFFFFFu) >> WII_DIRTY_PAGE_SHIFT;
}

static uint32_t page_count(uint32_t ea, uint32_t size) {
    const uint32_t offset = ea & ((1u << WII_DIRTY_PAGE_SHIFT) - 1u);
    const uint32_t first = first_page(ea);
    const uint32_t count = size ? (offset + size - 1u) / (1u << WII_DIRTY_PAGE_SHIFT) + 1u : 0u;
    return count < WII_DIRTY_PAGES - first ? count : WII_DIRTY_PAGES - first;
}

uint32_t wii_dirty_now(void) {
    return __atomic_load_n(&g_wii_dirty.clock, __ATOMIC_ACQUIRE);
}

void wii_dirty_tick(void) {
    __atomic_store_n(&g_wii_dirty.clock, g_wii_dirty.clock + 1u, __ATOMIC_RELEASE);
}

void wii_dirty_mark(uint32_t ea, uint32_t size) {
    const uint32_t now = wii_dirty_now(), first = first_page(ea), count = page_count(ea, size);
    for (uint32_t i = 0; i < count; ++i)
        __atomic_store_n(&g_wii_dirty.page[first + i], now, __ATOMIC_RELAXED);
}

bool wii_dirty_since(uint32_t ea, uint32_t size, uint32_t since) {
    const uint32_t first = first_page(ea), count = page_count(ea, size);
    for (uint32_t i = 0; i < count; ++i)
        if ((int32_t)(__atomic_load_n(&g_wii_dirty.page[first + i], __ATOMIC_RELAXED) - since) >= 0)
            return true;
    return false;
}

bool wii_dirty_selftest(void) {
    const uint32_t ea = 0x88000FF0u;
    wii_dirty_tick();
    const uint32_t before = wii_dirty_now();
    bool ok = !wii_dirty_since(ea, 0x2000u, before);
    wii_dirty_mark(ea + 0x40000000u, 0x20u);    // the uncached mirror
    ok &= wii_dirty_since(ea, 1u, before) && wii_dirty_since(ea + 0x10u, 1u, before) &&
          !wii_dirty_since(ea + 0x1010u, 0x1000u, before) && !wii_dirty_since(ea, 0u, before);
    wii_dirty_tick();
    ok &= wii_dirty_since(ea, 1u, before) && !wii_dirty_since(ea, 0x2000u, wii_dirty_now());
    wii_dirty_mark(0xFFFFFFF0u, 0xFFFFu);
    return ok;
}
