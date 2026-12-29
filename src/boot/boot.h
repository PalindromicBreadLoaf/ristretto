// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_BOOT_BOOT_H
#define RISTRETTO_BOOT_BOOT_H

#include <stdbool.h>
#include <stdint.h>

#include "boot/dol.h"
#include "disc/disc.h"

// Finalises the low-MEM1 boot parameters a game reads at startup.

// How much MEM1 a game gets under a specific IOS.
void boot_apply_ios_memory_layout(uint32_t ios);

// disc_id6 is the 6-char game code
void boot_apply_params(const DolLoadResult *dol, const char *disc_id6);

bool boot_dol_from_buffer(const void *buf, uint32_t size, const char *disc_id6,
                          DolLoadResult *out);

// Load the game's main DOL directly from an already open, decrypted partition.
bool boot_dol_from_disc(Disc *disc, DolLoadResult *out);

// Seed the Wii BS2 disc state before the apploader loads the title image.
bool boot_prepare_disc(Disc *disc);

// Load the partition apploader image at its Wii BS2 address and return its entry point.
bool boot_apploader_from_disc(Disc *disc, uint32_t *entry_point);

#endif  // RISTRETTO_BOOT_BOOT_H
