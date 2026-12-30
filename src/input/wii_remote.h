// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_INPUT_WII_REMOTE_H
#define RISTRETTO_INPUT_WII_REMOTE_H

#include <stdbool.h>
#include <stdint.h>

#include "input/wiimote.h"

// A real Wii Remote.

void wii_remote_init(void);
void wii_remote_shutdown(void);

bool wii_remote_poll(void);

const WiimoteInput *wii_remote_read(void);

void wii_remote_set_rumble(bool on);
void wii_remote_set_leds(uint8_t leds);

bool wii_remote_selftest(void);

#endif  // RISTRETTO_INPUT_WII_REMOTE_H
