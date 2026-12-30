// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "input/controller.h"

#include <whb/log.h>

#include "input/gamepad.h"
#include "input/wii_remote.h"

static bool s_connected, s_use_remote;
static uint16_t s_held;

static bool choose_remote(bool current, bool was_connected, bool connected, bool remote_pressed,
                          bool gamepad_pressed) {
    if (!connected) return false;
    if (!was_connected || remote_pressed) return true;
    return current && !gamepad_pressed;
}

void controller_poll(void) {
    const bool gamepad_pressed = gamepad_poll();
    const bool connected = wii_remote_poll();
    const uint16_t held = connected ? wii_remote_read()->buttons : 0;
    const bool use_remote = choose_remote(s_use_remote, s_connected, connected, held & ~s_held, gamepad_pressed);
    if (use_remote != s_use_remote)
        WHBLogPrintf("controller: now the %s", use_remote ? "Wii Remote" : "GamePad");
    s_use_remote = use_remote;
    s_connected = connected;
    s_held = held;

    const bool rumble = wiimote_rumble();
    gamepad_set_rumble(rumble && !use_remote);
    wii_remote_set_rumble(rumble && use_remote);
    wii_remote_set_leds(wiimote_leds());
}

void controller_silence(void) {
    gamepad_set_rumble(false);
    wii_remote_set_rumble(false);
}

const WiimoteInput *controller_wiimote(void) {
    return s_use_remote ? wii_remote_read() : gamepad_wiimote();
}

bool controller_selftest(void) {
    return choose_remote(false, false, true, false, false) &&
           choose_remote(true, true, true, false, false) &&
           !choose_remote(true, true, true, false, true) &&
           !choose_remote(false, true, true, false, false) &&
           choose_remote(false, true, true, true, true) &&
           !choose_remote(true, true, false, false, false);
}
