// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_OPTIONS_H
#define RISTRETTO_OPTIONS_H

#include <stdbool.h>
#include <stdint.h>

// Ristretto-specific settings saved to the SD card

typedef enum { OPTION_RESOLUTION, OPTION_ASPECT, OPTION_GAMEPAD, OPTION_LOG, OPTION_COUNT } Option;

enum { RESOLUTION_480P, RESOLUTION_960P };
enum { ASPECT_WIDE, ASPECT_NARROW };
enum { GAMEPAD_NUNCHUK, GAMEPAD_UPRIGHT, GAMEPAD_SIDEWAYS };
enum { LOG_ON, LOG_OFF };

void options_load(const char *path);

uint32_t options_get(Option option);

// Progress to the next option, looping at the end.
void options_step(Option option, int32_t step);

void options_log(void);

bool options_selftest(void);

#endif  // RISTRETTO_OPTIONS_H
