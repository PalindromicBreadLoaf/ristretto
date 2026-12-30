// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <stdint.h>
#include <string.h>

// Copy a command stream into cached memory that is written front to back over far more than the
// cache keeps.
static inline void burst_copy(uint8_t *dst, const uint8_t *src, uint32_t len) {
    const uint32_t head = (uint32_t)-(uintptr_t)dst & 31u;
    if (len >= head + 32u) {
        if (head) memcpy(dst, src, head);
        dst += head;
        src += head;
        len -= head;
        for (; len >= 32u; dst += 32, src += 32, len -= 32u) {
            uint32_t w[8];
            __asm__ volatile("dcbz 0,%0" ::"r"(dst) : "memory");
            memcpy(&w[0], src, 4);       memcpy(&w[1], src + 4, 4);
            memcpy(&w[2], src + 8, 4);   memcpy(&w[3], src + 12, 4);
            memcpy(dst, &w[0], 4);       memcpy(dst + 4, &w[1], 4);
            memcpy(dst + 8, &w[2], 4);   memcpy(dst + 12, &w[3], 4);
            memcpy(&w[4], src + 16, 4);  memcpy(&w[5], src + 20, 4);
            memcpy(&w[6], src + 24, 4);  memcpy(&w[7], src + 28, 4);
            memcpy(dst + 16, &w[4], 4);  memcpy(dst + 20, &w[5], 4);
            memcpy(dst + 24, &w[6], 4);  memcpy(dst + 28, &w[7], 4);
        }
    }
    if (len) memcpy(dst, src, len);
}
