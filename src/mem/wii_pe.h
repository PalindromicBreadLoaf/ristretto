// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_MEM_WII_PE_H
#define RISTRETTO_MEM_WII_PE_H

#include <stdbool.h>
#include <stdint.h>

// Software model of the Wii Pixel Engine completion interface.

#define WII_PE_BASE    0xCC001000u
#define WII_PE_SIZE    0x100u
#define WII_PE_ALPHA_READ 0x08u
#define WII_PE_CONTROL 0x0Au
#define WII_PE_TOKEN   0x0Eu

static inline bool wii_ea_is_pe(uint32_t ea) {
    return ea >= WII_PE_BASE && ea < (WII_PE_BASE + WII_PE_SIZE);
}

void wii_pe_reset(void);
void wii_pe_write(uint32_t offset, uint32_t value, uint32_t size);
uint32_t wii_pe_read(uint32_t offset, uint32_t size);

// Notify PE after a fully decoded BP command reaches the graphics backend.
void wii_pe_notify_bp(uint8_t command, uint32_t value);

// The EFB as the CPU sees it.
static inline bool wii_ea_is_efb(uint32_t ea) {
    return (ea & 0xFC000000u) == 0xC8000000u;
}
typedef uint32_t (*WiiEfbPeek)(uint32_t ea);
void wii_pe_set_efb_peek(WiiEfbPeek peek);
uint64_t wii_pe_efb_read(uint32_t ea, uint32_t size);

uint32_t wii_pe_irq_cause(void);
bool wii_pe_selftest(void);

#endif  // RISTRETTO_MEM_WII_PE_H
