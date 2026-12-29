// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_MEM_WII_DIRTY_H
#define RISTRETTO_MEM_WII_DIRTY_H

#include <stdbool.h>
#include <stdint.h>

#define WII_DIRTY_PAGE_SHIFT 12u
#define WII_DIRTY_PAGES      (0x20000000u >> WII_DIRTY_PAGE_SHIFT)

typedef struct {
    uint32_t clock;
    uint32_t pad[7];
    uint32_t page[WII_DIRTY_PAGES];
} WiiDirtyMap;

extern WiiDirtyMap g_wii_dirty;

void wii_dirty_mark(uint32_t ea, uint32_t size);

void wii_dirty_tick(void);
uint32_t wii_dirty_now(void);

bool wii_dirty_since(uint32_t ea, uint32_t size, uint32_t since);

bool wii_dirty_selftest(void);

#endif  // RISTRETTO_MEM_WII_DIRTY_H
