// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_INPUT_WIIMOTE_H
#define RISTRETTO_INPUT_WIIMOTE_H

#include <stdbool.h>
#include <stdint.h>

// HID-level model of a Wii Remote Plus (+- a Nunchuk).

enum {
    WIIMOTE_LEFT  = 0x0100, WIIMOTE_RIGHT = 0x0200, WIIMOTE_DOWN = 0x0400, WIIMOTE_UP = 0x0800,
    WIIMOTE_PLUS  = 0x1000,
    WIIMOTE_TWO   = 0x0001, WIIMOTE_ONE   = 0x0002, WIIMOTE_B    = 0x0004, WIIMOTE_A  = 0x0008,
    WIIMOTE_MINUS = 0x0010, WIIMOTE_HOME  = 0x0080,
};

#define WIIMOTE_DOTS 4u

typedef struct {
    int16_t x, y;
    uint8_t size;
} WiimoteDot;

typedef struct {
    uint16_t buttons;
    uint8_t  battery;                 // 0 to 4
    bool     nunchuk;
    bool     nunchuk_c, nunchuk_z;
    float    stick_x, stick_y;        // -1..1, right up positive
    bool     pointer_visible;
    float    pointer_x, pointer_y;    // -1..1 across the screen, right down positive
    bool     camera;
    WiimoteDot dots[WIIMOTE_DOTS];
    float    accel[3];
    float    nunchuk_accel[3];
    float    gyro[3];
} WiimoteInput;

typedef void (*WiimoteSend)(const uint8_t *report, uint32_t len);

void wiimote_reset(WiimoteSend send);

void wiimote_output_report(const uint8_t *data, uint32_t len);

void wiimote_update(const WiimoteInput *input);

void wiimote_set_sensor_bar(bool above);

bool wiimote_rumble(void);
uint8_t wiimote_leds(void);

bool wiimote_reads_gyro(void);

bool wiimote_selftest(void);

#endif  // RISTRETTO_INPUT_WIIMOTE_H
