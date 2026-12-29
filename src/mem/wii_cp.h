// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_MEM_WII_CP_H
#define RISTRETTO_MEM_WII_CP_H

#include <stdbool.h>
#include <stdint.h>

// Graphics FIFO

#define WII_CP_BASE 0xCC000000u
#define WII_CP_SIZE 0x80u

#define WII_PI_FIFO_BASE  0xCC00300Cu
#define WII_PI_FIFO_END   0xCC003010u
#define WII_PI_FIFO_WPTR  0xCC003014u
#define WII_PI_FIFO_RESET 0xCC003018u

typedef void (*WiiCpSink)(void *user, const uint8_t *bytes, uint32_t len);

static inline bool wii_cp_is_mmio(uint32_t ea) {
    return (ea >= WII_CP_BASE && ea < WII_CP_BASE + WII_CP_SIZE) ||
           (ea >= WII_PI_FIFO_BASE && ea < WII_PI_FIFO_RESET + 4u);
}

void     wii_cp_reset(void);
void     wii_cp_write(uint32_t ea, uint32_t value, uint32_t size);
uint32_t wii_cp_read(uint32_t ea, uint32_t size);

void wii_cp_gather(const uint8_t *bytes, uint32_t len);
void wii_cp_reset_pipe(void);

void wii_cp_set_sink(WiiCpSink sink, void *user);
void wii_cp_set_busy(bool (*busy)(void));

bool wii_cp_irq_pending(void);

bool wii_cp_selftest(void);

#endif  // RISTRETTO_MEM_WII_CP_H
