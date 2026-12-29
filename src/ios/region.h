// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_IOS_REGION_H
#define RISTRETTO_IOS_REGION_H

#include <stdbool.h>
#include <stdint.h>

// Swap console region temporarily to match what discs want.

#define SETTING_TXT_SIZE 256u

bool region_match_setting_txt(char region, uint8_t data[SETTING_TXT_SIZE]);

uint8_t region_match_language(char region, uint8_t language);

bool region_selftest(void);

#endif  // RISTRETTO_IOS_REGION_H
