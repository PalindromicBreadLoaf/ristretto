// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "input/gamepad.h"

#include <math.h>
#include <string.h>

#include <coreinit/time.h>
#include <vpad/input.h>

#define POINTER_SPEED  1.6f
#define STICK_DEADZONE 0.2f
#define SHAKE_G        3.0f
#define SWING_MS       75u
#define SHAKE_SWINGS   4u
#define GRAVITY_BLEND  0.1f
#define MOTION_MIN_G   0.2f
#define LINK_LOST_MS   200u
#define POINTER_MS     3000u
#define STICK_AS_PAD   0.5f
#define PULSE_MS       120u

static WiimoteInput s_input = {
    .battery = 4, .nunchuk = true, .accel = {0, 0, 1}, .nunchuk_accel = {0, 0, 1},
};
static bool   s_shaking;
static OSTime s_shake_start;
static GamepadHold s_hold;
static OSTime s_hold_changed;
static bool   s_reads_gyro;
static float  s_touch_width = 1.0f;
static float  s_level_sin, s_level_cos = 1.0f;

static float clamp_unit(float v) {
    return v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v;
}

static float aim_speed(float v) {
    const float past = (fabsf(v) - STICK_DEADZONE) / (1.0f - STICK_DEADZONE);
    return past <= 0.0f ? 0.0f : copysignf(past * past, v);
}

static float shake_at(uint32_t ms) {
    const uint32_t swing = ms / SWING_MS;
    return swing >= SHAKE_SWINGS ? 0.0f : swing & 1u ? -SHAKE_G : SHAKE_G;
}

static bool since(OSTime now, OSTime then, uint32_t ms) {
    return now - then > (OSTime)OSMillisecondsToTicks(ms);
}

static void remote_axes(const VPADVec3D *v, float out[3]) {
    out[0] = v->x;
    out[1] = v->z;
    out[2] = -v->y;
}

static void level(float v[3]) {
    const float y = v[1], z = v[2];
    v[1] = y * s_level_cos - z * s_level_sin;
    v[2] = y * s_level_sin + z * s_level_cos;
}

static void turn_sideways(float v[3]) {
    const float left = v[0];
    v[0] = v[1];
    v[1] = -left;
}

static void read_motion(const VPADStatus *pad) {
    static float gravity[3];
    static bool settled;
    float acc[3], gyro[3];
    remote_axes(&pad->accelerometer.acc, acc);
    remote_axes(&pad->gyro, gyro);
    for (uint32_t i = 0; i < 3; ++i) {
        gravity[i] = settled ? gravity[i] + (acc[i] - gravity[i]) * GRAVITY_BLEND : acc[i];
        gyro[i] *= 360.0f;
    }
    settled = true;

    const bool reads_gyro = wiimote_reads_gyro();
    if (reads_gyro && !s_reads_gyro) {
        const float size = sqrtf(gravity[1] * gravity[1] + gravity[2] * gravity[2]);
        s_level_sin = size > MOTION_MIN_G ? gravity[1] / size : 0.0f;
        s_level_cos = size > MOTION_MIN_G ? gravity[2] / size : 1.0f;
    }
    s_reads_gyro = reads_gyro;

    if (reads_gyro) {
        level(acc);
        level(gyro);
    } else if (s_hold != HOLD_SIDEWAYS) {
        float size = 0.0f;
        for (uint32_t i = 0; i < 3; ++i) {
            acc[i] -= gravity[i];
            size += acc[i] * acc[i];
        }
        if (size < MOTION_MIN_G * MOTION_MIN_G) acc[0] = acc[1] = acc[2] = 0.0f;
        acc[2] += 1.0f;
    }
    if (s_hold == HOLD_SIDEWAYS) {
        turn_sideways(acc);
        turn_sideways(gyro);
    }
    memcpy(s_input.accel, acc, sizeof acc);
    memcpy(s_input.gyro, gyro, sizeof gyro);
}

static uint16_t map_buttons(uint32_t held, float stick_x, float stick_y) {
    static const struct { uint32_t pad; uint16_t remote, sideways; } map[] = {
        {VPAD_BUTTON_A, WIIMOTE_A, WIIMOTE_TWO},
        {VPAD_BUTTON_B, WIIMOTE_B, WIIMOTE_ONE},
        {VPAD_BUTTON_ZR, WIIMOTE_B, WIIMOTE_B},
        {VPAD_BUTTON_Y, WIIMOTE_ONE, WIIMOTE_ONE},
        {VPAD_BUTTON_R, WIIMOTE_TWO, WIIMOTE_A},
        {VPAD_BUTTON_PLUS, WIIMOTE_PLUS, WIIMOTE_PLUS},
        {VPAD_BUTTON_MINUS, WIIMOTE_MINUS, WIIMOTE_MINUS},
        {VPAD_BUTTON_UP, WIIMOTE_UP, WIIMOTE_RIGHT},
        {VPAD_BUTTON_DOWN, WIIMOTE_DOWN, WIIMOTE_LEFT},
        {VPAD_BUTTON_LEFT, WIIMOTE_LEFT, WIIMOTE_UP},
        {VPAD_BUTTON_RIGHT, WIIMOTE_RIGHT, WIIMOTE_DOWN},
        {VPAD_BUTTON_STICK_R, WIIMOTE_HOME, WIIMOTE_HOME},
    };
    if (s_hold != HOLD_NUNCHUK) {
        if (stick_y > STICK_AS_PAD) held |= VPAD_BUTTON_UP;
        if (stick_y < -STICK_AS_PAD) held |= VPAD_BUTTON_DOWN;
        if (stick_x < -STICK_AS_PAD) held |= VPAD_BUTTON_LEFT;
        if (stick_x > STICK_AS_PAD) held |= VPAD_BUTTON_RIGHT;
    }
    uint16_t buttons = 0;
    for (uint32_t i = 0; i < sizeof(map) / sizeof(map[0]); ++i)
        if (held & map[i].pad)
            buttons |= s_hold == HOLD_SIDEWAYS ? map[i].sideways : map[i].remote;
    return buttons;
}

static void update_pointer(const VPADStatus *pad, OSTime now) {
    static OSTime last_aimed, last_moved;
    const float dx = aim_speed(pad->rightStick.x), dy = aim_speed(pad->rightStick.y);
    const uint32_t elapsed = (uint32_t)OSTicksToMilliseconds(now - last_moved);
    const float step = POINTER_SPEED * (float)(elapsed < LINK_LOST_MS ? elapsed : 0u) / 1000.0f;
    last_moved = now;
    VPADTouchData touch;
    VPADGetTPCalibratedPoint(VPAD_CHAN_0, &touch, &pad->tpNormal);
    const bool touched = touch.touched && touch.validity == VPAD_VALID;
    const bool firing = pad->hold & (VPAD_BUTTON_A | VPAD_BUTTON_B | VPAD_BUTTON_ZR);
    if (touched || dx != 0.0f || dy != 0.0f) {
        if (!s_input.pointer_visible) s_input.pointer_x = s_input.pointer_y = 0.0f;
        s_input.pointer_visible = true;
        last_aimed = now;
    } else if (s_input.pointer_visible && firing) {
        last_aimed = now;
    } else if (since(now, last_aimed, POINTER_MS)) {
        s_input.pointer_visible = false;
    }
    s_input.pointer_x = clamp_unit(s_input.pointer_x + dx * step);
    s_input.pointer_y = clamp_unit(s_input.pointer_y - dy * step);
    if (touched) {
        s_input.pointer_x = clamp_unit(((float)touch.x / 640.0f - 1.0f) / s_touch_width);
        s_input.pointer_y = clamp_unit((float)touch.y / 360.0f - 1.0f);
    }
}

void gamepad_set_up(GamepadHold hold, bool narrow) {
    s_hold = hold;
    s_input.nunchuk = hold == HOLD_NUNCHUK;
    s_touch_width = narrow ? 0.75f : 1.0f;
}

bool gamepad_poll(void) {
    VPADStatus pad;
    VPADReadError error;
    static OSTime last_read;
    const OSTime now = OSGetTime();
    if (VPADRead(VPAD_CHAN_0, &pad, 1, &error) <= 0 || error != VPAD_READ_SUCCESS) {
        if (since(now, last_read, LINK_LOST_MS)) {
            s_input.buttons = 0;
            s_input.nunchuk_z = s_input.nunchuk_c = false;
            s_input.stick_x = s_input.stick_y = 0.0f;
        }
        return false;
    }
    last_read = now;

    if (pad.trigger & VPAD_BUTTON_STICK_L) {
        s_hold = (GamepadHold)((s_hold + 1u) % HOLD_COUNT);
        s_hold_changed = now;
    }
    s_input.nunchuk = s_hold == HOLD_NUNCHUK;
    s_input.buttons = map_buttons(pad.hold, pad.leftStick.x, pad.leftStick.y);
    s_input.nunchuk_z = pad.hold & VPAD_BUTTON_ZL;
    s_input.nunchuk_c = pad.hold & VPAD_BUTTON_L;
    s_input.stick_x = pad.leftStick.x;
    s_input.stick_y = pad.leftStick.y;
    update_pointer(&pad, now);

    if (pad.trigger & VPAD_BUTTON_X) {
        s_shaking = true;
        s_shake_start = now;
    }
    const float swing = s_shaking ? shake_at((uint32_t)OSTicksToMilliseconds(now - s_shake_start)) : 0.0f;
    s_shaking = swing != 0.0f;
    read_motion(&pad);
    s_input.accel[0] += swing;
    s_input.accel[2] += swing;
    return pad.trigger != 0;
}

static bool announcing_hold(void) {
    if (!s_hold_changed) return false;
    const uint32_t beat = (uint32_t)OSTicksToMilliseconds(OSGetTime() - s_hold_changed) / PULSE_MS;
    if (beat >= 2u * ((uint32_t)s_hold + 1u)) s_hold_changed = 0;
    return s_hold_changed && !(beat & 1u);
}

const WiimoteInput *gamepad_wiimote(void) {
    return &s_input;
}

void gamepad_set_rumble(bool on) {
    static bool running;
    static uint8_t pattern[15] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                  0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    on |= announcing_hold();
    if (on) VPADControlMotor(VPAD_CHAN_0, pattern, 120);
    else if (running) VPADStopMotor(VPAD_CHAN_0);
    running = on;
}

bool gamepad_selftest(void) {
    float smooth = 0.0f, largest = 0.0f;
    for (uint32_t ms = 0; ms < SWING_MS * SHAKE_SWINGS; ms += 10u) {
        smooth += (shake_at(ms) - smooth) * 0.15f;
        if (fabsf(smooth) > largest) largest = fabsf(smooth);
    }
    return largest > 1.5f && shake_at(SWING_MS * SHAKE_SWINGS) == 0.0f;
}
