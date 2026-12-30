// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_INPUT_CONTROLLER_H
#define RISTRETTO_INPUT_CONTROLLER_H

#include <stdbool.h>

#include "input/wiimote.h"

// Takes over input to the last used controller.

void controller_poll(void);
void controller_silence(void);

const WiimoteInput *controller_wiimote(void);

bool controller_selftest(void);

#endif  // RISTRETTO_INPUT_CONTROLLER_H
