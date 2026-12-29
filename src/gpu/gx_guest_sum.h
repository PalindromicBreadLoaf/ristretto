// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_GPU_GX_GUEST_SUM_H
#define RISTRETTO_GPU_GX_GUEST_SUM_H

#include <stdbool.h>
#include <stdint.h>

// Notices when guest memory behind a cached GPU resource changes.

#define GX_GUEST_SUM_PARTS 8u
#define GX_GUEST_SUM_REST  8u

typedef struct {
    uint32_t size;
    uint32_t checked;
    uint32_t due;
    uint32_t next;
    uint32_t rests;
    uint32_t part[GX_GUEST_SUM_PARTS];
} GXGuestSum;

typedef struct {
    uint32_t at, checked;
    uint32_t a[GX_GUEST_SUM_PARTS], b[GX_GUEST_SUM_PARTS];
} GXGuestSumPass;

void gx_guest_sum_begin(GXGuestSumPass *pass, uint32_t size);
void gx_guest_sum_read(GXGuestSumPass *pass, const uint8_t *data, uint32_t end);
void gx_guest_sum_end(GXGuestSum *sum, const GXGuestSumPass *pass, uint32_t ea, const uint8_t *data,
                      uint32_t size);

void gx_guest_sum_take(GXGuestSum *sum, uint32_t ea, const uint8_t *data, uint32_t size);

// Compare `sum->size` bytes with the sum and see whether they have changed.
bool gx_guest_sum_check(GXGuestSum *sum, uint32_t ea, const uint8_t *data, uint32_t *read);

int gx_guest_sum_selftest(void);

#endif  // RISTRETTO_GPU_GX_GUEST_SUM_H
