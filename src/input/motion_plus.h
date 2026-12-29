// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_INPUT_MOTION_PLUS_H
#define RISTRETTO_INPUT_MOTION_PLUS_H

#include <stdbool.h>
#include <stdint.h>

// Wii Motion Plus things

#define MOTION_PLUS_TICKS_PER_SECOND 100u

typedef enum { MOTION_PLUS_PASS, MOTION_PLUS_DONE, MOTION_PLUS_NACK } MotionPlusResult;

void motion_plus_reset(void);
bool motion_plus_active(void);

bool motion_plus_detected(bool extension);

MotionPlusResult motion_plus_read(uint8_t slave, uint8_t address, uint8_t *dst, uint32_t len);
MotionPlusResult motion_plus_write(uint8_t slave, uint8_t address, const uint8_t *src, uint32_t len);

void motion_plus_tick(const uint8_t *extension);

void motion_plus_sample(const float gyro[3], const uint8_t *extension);

bool motion_plus_selftest(void);

#endif  // RISTRETTO_INPUT_MOTION_PLUS_H
