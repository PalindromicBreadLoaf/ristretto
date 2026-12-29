// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_DISC_DISC_ASYNC_H
#define RISTRETTO_DISC_DISC_ASYNC_H

#include <stdbool.h>
#include <stdint.h>

#include "disc/disc.h"

// Runs disc reads on core 0/2 (often 0 over 2)

bool disc_async_start(Disc *d);
void disc_async_stop(void);

bool disc_async_read(uint32_t tag, bool partition, uint64_t offset, void *dst, uint32_t len);

bool disc_async_take(uint32_t *tag, bool *partition, bool *ok);

void disc_async_drain(void);

#endif  // RISTRETTO_DISC_DISC_ASYNC_H
