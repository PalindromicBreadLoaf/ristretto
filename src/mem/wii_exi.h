// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_MEM_WII_EXI_H
#define RISTRETTO_MEM_WII_EXI_H

#include <stdbool.h>
#include <stdint.h>

#define WII_EXI_BASE 0xCD006800u
#define WII_EXI_SIZE 0x3Cu

bool wii_exi_is_mmio(uint32_t ea);
void wii_exi_reset(void);

void     wii_exi_write(uint32_t ea, uint32_t value, uint32_t size);
uint32_t wii_exi_read(uint32_t ea, uint32_t size);
bool     wii_exi_irq_pending(void);

void wii_exi_set_counter_bias(uint32_t seconds);

bool wii_exi_selftest(void);

#endif  // RISTRETTO_MEM_WII_EXI_H
