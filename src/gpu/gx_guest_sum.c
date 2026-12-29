// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_guest_sum.h"

#include <string.h>

#include "mem/wii_dirty.h"

#define LINE       32u
#define STEP       (LINE * GX_GUEST_SUM_PARTS)
#define SMALL      1024u
#define READ_AHEAD 2u

typedef uint32_t __attribute__((aligned(1), may_alias)) UnalignedU32;

static inline void mix_line(uint32_t *a, uint32_t *b, const uint8_t *line) {
    const UnalignedU32 *w = (const UnalignedU32 *)line;
    uint32_t x = *a, y = *b;
    x = (((x ^ w[0]) << 5 | (x ^ w[0]) >> 27) + w[1]) * 0x9E3779B1u;
    y = (((y ^ w[2]) << 7 | (y ^ w[2]) >> 25) + w[3]) * 0xC2B2AE3Du;
    x = (((x ^ w[4]) << 5 | (x ^ w[4]) >> 27) + w[5]) * 0x9E3779B1u;
    y = (((y ^ w[6]) << 7 | (y ^ w[6]) >> 25) + w[7]) * 0xC2B2AE3Du;
    *a = x;
    *b = y;
}

static uint32_t finish_part(const uint8_t *data, uint32_t size, uint32_t at, uint32_t a, uint32_t b) {
    for (; at + LINE <= size; at += STEP) {
        __builtin_prefetch(data + at + READ_AHEAD * STEP);
        mix_line(&a, &b, data + at);
    }
    for (; at < size; ++at) a = (a ^ data[at]) * 0x01000193u;
    return a ^ (b >> 15 | b << 17);
}

static uint32_t sum_part(const uint8_t *data, uint32_t size, uint32_t part) {
    return finish_part(data, size, part * LINE, 0x9E3779B9u ^ size, 0x85EBCA6Bu + part);
}

void gx_guest_sum_begin(GXGuestSumPass *pass, uint32_t size) {
    pass->at = 0;
    pass->checked = wii_dirty_now();
    for (uint32_t i = 0; i < GX_GUEST_SUM_PARTS; ++i) {
        pass->a[i] = 0x9E3779B9u ^ size;
        pass->b[i] = 0x85EBCA6Bu + i;
    }
}

void gx_guest_sum_read(GXGuestSumPass *pass, const uint8_t *data, uint32_t end) {
    for (; pass->at + STEP <= end; pass->at += STEP)
        for (uint32_t i = 0; i < GX_GUEST_SUM_PARTS; ++i) {
            const uint8_t *line = data + pass->at + i * LINE;
            __builtin_prefetch(line + 4u * LINE);
            mix_line(&pass->a[i], &pass->b[i], line);
        }
}

void gx_guest_sum_end(GXGuestSum *sum, const GXGuestSumPass *pass, uint32_t ea, const uint8_t *data,
                      uint32_t size) {
    sum->size = size;
    sum->checked = pass->checked;
    sum->due = 0;
    sum->next = 0;
    sum->rests = ea / LINE;
    for (uint32_t i = 0; i < GX_GUEST_SUM_PARTS; ++i)
        sum->part[i] = finish_part(data, size, pass->at + i * LINE, pass->a[i], pass->b[i]);
}

void gx_guest_sum_take(GXGuestSum *sum, uint32_t ea, const uint8_t *data, uint32_t size) {
    GXGuestSumPass pass;
    gx_guest_sum_begin(&pass, size);
    gx_guest_sum_read(&pass, data, size);
    gx_guest_sum_end(sum, &pass, ea, data, size);
}

bool gx_guest_sum_check(GXGuestSum *sum, uint32_t ea, const uint8_t *data, uint32_t *read) {
    const uint32_t now = wii_dirty_now();
    if (wii_dirty_since(ea, sum->size, sum->checked)) sum->due = sum->size > SMALL ? GX_GUEST_SUM_PARTS : 1u;
    sum->checked = now;
    if (sum->due) --sum->due;
    else if (++sum->rests % GX_GUEST_SUM_REST) return true;

    if (sum->size > SMALL) {
        const uint32_t part = sum->next++ % GX_GUEST_SUM_PARTS;
        if (read) *read += sum->size / GX_GUEST_SUM_PARTS;
        return sum_part(data, sum->size, part) == sum->part[part];
    }
    if (read) *read += sum->size;
    for (uint32_t i = 0; i < GX_GUEST_SUM_PARTS; ++i)
        if (sum_part(data, sum->size, i) != sum->part[i]) return false;
    return true;
}

int gx_guest_sum_selftest(void) {
    static uint8_t data[4096 + 13];
    const uint32_t ea = 0x88000000u;
    for (uint32_t i = 0; i < sizeof data; ++i) data[i] = (uint8_t)(i * 31u >> 3);
    static const uint32_t kSizes[] = {1, 31, 32, 300, 1024, 1025, 4096, sizeof data};
    for (uint32_t s = 0; s < sizeof kSizes / sizeof kSizes[0]; ++s) {
        const uint32_t size = kSizes[s];
        GXGuestSum sum;
        gx_guest_sum_take(&sum, ea, data, size);
        for (uint32_t at = 0; at < size; at += size / 97u + 1u) {
            for (uint32_t flushed = 0; flushed < 2; ++flushed) {
                const uint32_t limit = !flushed      ? GX_GUEST_SUM_PARTS * GX_GUEST_SUM_REST
                                       : size > SMALL ? GX_GUEST_SUM_PARTS : 1u;
                bool noticed = false;
                data[at] ^= 0x10;
                if (flushed) wii_dirty_mark(ea + at, 1u);
                for (uint32_t i = 0; i < limit; ++i) {
                    wii_dirty_tick();
                    noticed |= !gx_guest_sum_check(&sum, ea, data, NULL);
                }
                data[at] ^= 0x10;
                if (!noticed) return 0;
            }
        }
        uint32_t read = 0;
        for (uint32_t i = 0; i < GX_GUEST_SUM_PARTS * GX_GUEST_SUM_REST * 2u; ++i)
            if (!gx_guest_sum_check(&sum, ea, data, &read)) return 0;
        if (size > SMALL && read > size * 3u) return 0;
    }
    return 1;
}
