// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_CPU_GUEST_CLOCK_H
#define RISTRETTO_CPU_GUEST_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

// Emulated Broadway time. This cannot be checked using wall time otherwise we
// spend our entire budget doing nothing.

#define GUEST_CLOCK_CPU_HZ     729000000u
#define GUEST_CLOCK_TB_DIVISOR 12u  // timebase is (243 MHz bus clock / 4)

void guest_clock_advance(uint32_t instructions);

uint64_t guest_clock_cycles(void);
uint64_t guest_clock_timebase(void);

void guest_clock_set_seconds(uint64_t seconds);
uint64_t guest_clock_cycles_until_timebase(uint64_t timebase);

void guest_clock_set_ipc_reply(uint64_t cycles);

uint64_t guest_clock_cycles_until_event(void);

void guest_clock_set_limit(uint64_t cycles);
bool guest_clock_at_limit(void);

void guest_clock_skip_idle(uint64_t max_cycles);
void guest_clock_set_graphics_busy(bool (*busy)(void));

bool guest_clock_selftest(void);

#endif  // RISTRETTO_CPU_GUEST_CLOCK_H
