// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_GPU_GX_MEM1_H
#define RISTRETTO_GPU_GX_MEM1_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Allocate to the 32MBs of dedicated GPU memory
void *gx_mem1_alloc(uint32_t size, uint32_t alignment);
bool  gx_mem1_holds(const void *memory);

void gx_mem1_free(void *memory);

#ifdef __cplusplus
}
#endif

#endif  // RISTRETTO_GPU_GX_MEM1_H
