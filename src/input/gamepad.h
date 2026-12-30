// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_INPUT_GAMEPAD_H
#define RISTRETTO_INPUT_GAMEPAD_H

#include <stdbool.h>

#include "input/wiimote.h"

// Lie to games and say the GamePad is a real Wii Remote trust
bool gamepad_poll(void);
bool gamepad_selftest(void);

const WiimoteInput *gamepad_wiimote(void);

void gamepad_set_rumble(bool on);

#endif  // RISTRETTO_INPUT_GAMEPAD_H
