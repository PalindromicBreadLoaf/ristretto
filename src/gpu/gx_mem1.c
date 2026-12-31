// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_mem1.h"

#include <stdlib.h>

#define MEM1_BASE 0xF4000000u
#define MEM1_SIZE 0x02000000u

void *GfxHeapAllocMEM1(uint32_t size, uint32_t alignment);
void  GfxHeapFreeMEM1(void *block);

void *gx_mem1_alloc(uint32_t size, uint32_t alignment) {
    return GfxHeapAllocMEM1(size, alignment);
}

bool gx_mem1_holds(const void *memory) {
    return (uintptr_t)memory - MEM1_BASE < MEM1_SIZE;
}

void gx_mem1_free(void *memory) {
    if (gx_mem1_holds(memory)) GfxHeapFreeMEM1(memory);
    else free(memory);
}
