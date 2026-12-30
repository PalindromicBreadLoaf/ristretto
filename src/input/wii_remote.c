// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "input/wii_remote.h"

#include <math.h>
#include <string.h>

#include <coreinit/time.h>
#include <padscore/wpad.h>
#include <whb/log.h>

#define CHANNELS       4
#define SETUP_RETRY_MS 250u
#define SAMPLE_LOST_MS 200u
#define BATTERY_MS     60000u
#define CAMERA_TOP     767
#define STICK_RADIUS   96.0f
#define CORE_UNIT      104
#define NUNCHUK_UNIT   204
#define BUTTON_MASK    0x1F9Fu

static const WiimoteInput kIdle = {
    .battery = 4, .camera = true, .accel = {0, 0, 1}, .nunchuk_accel = {0, 0, 1},
};

static WiimoteInput s_input;
static bool     s_started;
static int      s_channel = -1;
static WPADExtensionType s_extension;
static bool     s_logged_sample, s_logged_dots;
static uint8_t  s_leds;
static OSTime   s_next_setup, s_next_battery, s_last_sample;
static WPADInfo s_info;
static volatile uint8_t s_battery;

static bool has_nunchuk(WPADExtensionType type) {
    return type == WPAD_EXT_NUNCHUK || type == WPAD_EXT_MPLUS_NUNCHUK;
}

static void on_info(WPADChan channel, WPADError status) {
    (void)channel;
    if (status == WPAD_ERROR_NONE) s_battery = s_info.batteryLevel;
}

void wii_remote_init(void) {
    WPADInit();
    WPADEnableWiiRemote(TRUE);
    s_input = kIdle;
    s_started = true;
}

void wii_remote_shutdown(void) {
    if (!s_started) return;
    wii_remote_set_rumble(false);
    WPADShutdown();
    s_started = false;
    s_channel = -1;
}

static bool probe(int channel, WPADExtensionType *type, bool *ready) {
    *type = WPAD_EXT_UNKNOWN;
    const WPADError error = WPADProbe((WPADChan)channel, type);
    *ready = error == WPAD_ERROR_NONE;
    return (*ready || error == WPAD_ERROR_NOT_READY) && *type != WPAD_EXT_DEV_NOT_FOUND &&
           *type != WPAD_EXT_PRO_CONTROLLER && *type != WPAD_EXT_BALANCE_BOARD;
}

static void connect(int channel, WPADExtensionType type) {
    s_channel = channel;
    s_extension = type;
    s_input = kIdle;
    s_battery = kIdle.battery;
    s_leds = 0;
    s_logged_sample = s_logged_dots = false;
    s_next_setup = s_next_battery = 0;
    s_last_sample = OSGetTime();
    WHBLogPrintf("wii remote: connected on channel %d with extension 0x%02X", channel, type);
}

static void set_up(OSTime now) {
    if (now < s_next_setup) return;
    const WPADChan channel = (WPADChan)s_channel;
    const bool nunchuk = has_nunchuk(s_extension);
    const WPADDataFormat format = nunchuk ? WPAD_FMT_NUNCHUK_ACC_DPD : WPAD_FMT_CORE_ACC_DPD;
    const WPADDpdFormat camera = nunchuk ? WPAD_DPD_FMT_BASIC : WPAD_DPD_FMT_EXTENDED;
    s_next_setup = now + (OSTime)OSMillisecondsToTicks(SETUP_RETRY_MS);
    if (WPADGetDpdFormat(channel) != camera) WPADControlDpd(channel, camera, NULL);
    if (WPADGetDataFormat(channel) != format) WPADSetDataFormat(channel, format);
    if (now >= s_next_battery && WPADGetInfoAsync(channel, &s_info, on_info) == WPAD_ERROR_NONE)
        s_next_battery = now + (OSTime)OSMillisecondsToTicks(BATTERY_MS);
}

bool wii_remote_poll(void) {
    if (!s_started) return false;
    WPADExtensionType type;
    bool ready = false;
    if (s_channel >= 0 && !probe(s_channel, &type, &ready)) {
        WHBLogPrintf("wii remote: channel %d disconnected", s_channel);
        s_channel = -1;
        s_input = kIdle;
    }
    for (int i = 0; s_channel < 0 && i < CHANNELS; ++i)
        if (probe(i, &type, &ready) && ready) connect(i, type);
    if (s_channel < 0) return false;

    if (ready && type != WPAD_EXT_UNKNOWN && type != s_extension) {
        WHBLogPrintf("wii remote: extension 0x%02X", type);
        s_extension = type;
        s_next_setup = 0;
    }
    if (ready) set_up(OSGetTime());
    return true;
}

static float in_g(int value, int unit, int usual_unit) {
    return (float)value / (float)(unit > 0 ? unit : usual_unit);
}

static void scale_accel(const WPADVec3D *raw, const WPADVec3D *unit, int usual_unit, float out[3]) {
    out[0] = in_g(raw->x, unit->x, usual_unit);
    out[1] = in_g(raw->y, unit->y, usual_unit);
    out[2] = in_g(raw->z, unit->z, usual_unit);
}

static WiimoteDot camera_dot(const WPADIRDot *dot) {
    if (dot->pixels == 0) return (WiimoteDot){0};
    const long radius = lroundf(sqrtf((float)dot->pixels / (float)M_PI));
    return (WiimoteDot){.x = dot->pos.x, .y = (int16_t)(CAMERA_TOP - dot->pos.y),
                        .size = (uint8_t)(radius < 1 ? 1 : radius > 14 ? 14 : radius)};
}

static void convert(const WPADStatusNunchuk *status, bool nunchuk, const WPADVec3D *unit,
                    const WPADVec3D *nunchuk_unit, WiimoteInput *out) {
    const uint16_t held = status->core.buttons;
    out->buttons = (uint16_t)(held << 8 | held >> 8) & BUTTON_MASK;
    scale_accel(&status->core.acc, unit, CORE_UNIT, out->accel);
    for (uint32_t i = 0; i < WIIMOTE_DOTS; ++i) out->dots[i] = camera_dot(&status->core.ir[i]);

    out->nunchuk = nunchuk;
    if (!nunchuk) return;
    out->nunchuk_c = held & WPAD_BUTTON_C;
    out->nunchuk_z = held & WPAD_BUTTON_Z;
    out->stick_x = (float)status->stick.x / STICK_RADIUS;
    out->stick_y = (float)status->stick.y / STICK_RADIUS;
    scale_accel(&status->acc, nunchuk_unit, NUNCHUK_UNIT, out->nunchuk_accel);
}

static void log_sample(const WPADStatus *status, const WPADVec3D *unit) {
    uint32_t seen = 0;
    for (uint32_t i = 0; i < WPAD_MAX_IR_DOTS; ++i) seen += status->ir[i].pixels != 0;
    if (s_logged_sample && (s_logged_dots || seen < 2)) return;
    s_logged_sample = true;
    s_logged_dots |= seen >= 2;
    WHBLogPrintf("wii remote: accel %d %d %d (1 g = %d %d %d), dots %d,%d/%u %d,%d/%u, battery %u",
                 status->acc.x, status->acc.y, status->acc.z, unit->x, unit->y, unit->z,
                 status->ir[0].pos.x, status->ir[0].pos.y, status->ir[0].pixels,
                 status->ir[1].pos.x, status->ir[1].pos.y, status->ir[1].pixels, s_battery);
}

// TODO: read the gyroscope of a MotionPlus.
const WiimoteInput *wii_remote_read(void) {
    if (s_channel < 0) return &s_input;
    const WPADChan channel = (WPADChan)s_channel;
    union {
        WPADStatusNunchuk nunchuk;
        uint8_t room[0x100];
    } status;
    memset(&status, 0, sizeof status);
    WPADRead(channel, &status.nunchuk.core);

    const OSTime now = OSGetTime();
    const bool nunchuk = has_nunchuk(s_extension);
    const WPADDataFormat format = nunchuk ? WPAD_FMT_NUNCHUK_ACC_DPD : WPAD_FMT_CORE_ACC_DPD;
    if (status.nunchuk.core.error != WPAD_ERROR_NONE || WPADGetDataFormat(channel) != format) {
        if (now - s_last_sample > (OSTime)OSMillisecondsToTicks(SAMPLE_LOST_MS)) {
            const bool had_nunchuk = s_input.nunchuk;
            s_input = kIdle;
            s_input.nunchuk = had_nunchuk;
        }
        return &s_input;
    }
    s_last_sample = now;

    WPADVec3D unit = {0}, nunchuk_unit = {0};
    WPADGetAccGravityUnit(channel, WPAD_EXT_CORE, &unit);
    if (nunchuk) WPADGetAccGravityUnit(channel, WPAD_EXT_NUNCHUK, &nunchuk_unit);
    convert(&status.nunchuk, nunchuk, &unit, &nunchuk_unit, &s_input);
    s_input.battery = s_battery;
    log_sample(&status.nunchuk.core, &unit);
    return &s_input;
}

void wii_remote_set_rumble(bool on) {
    if (s_channel >= 0) WPADControlMotor((WPADChan)s_channel, on);
}

void wii_remote_set_leds(uint8_t leds) {
    if (s_channel < 0 || leds == 0 || leds == s_leds) return;
    if (WPADControlLed((WPADChan)s_channel, (WPADLed)leds, NULL) == WPAD_ERROR_NONE) s_leds = leds;
}

bool wii_remote_selftest(void) {
    const WPADVec3D unit = {100, 104, 108}, nunchuk_unit = {200, 204, 208};
    const WPADStatusNunchuk status = {
        .core = {.buttons = WPAD_BUTTON_A | WPAD_BUTTON_LEFT | WPAD_BUTTON_HOME | WPAD_BUTTON_Z,
                 .acc = {-100, 0, 108},
                 .ir = {{.pos = {300, 700}, .pixels = 12}, {.pos = {0, CAMERA_TOP}, .pixels = 0}}},
        .acc = {0, 204, 0},
        .stick = {96, -48},
    };
    WiimoteInput in = kIdle;
    convert(&status, true, &unit, &nunchuk_unit, &in);
    bool ok = in.buttons == (WIIMOTE_A | WIIMOTE_LEFT | WIIMOTE_HOME) && in.nunchuk_z && !in.nunchuk_c;
    ok &= in.accel[0] == -1.0f && in.accel[1] == 0.0f && in.accel[2] == 1.0f && in.nunchuk_accel[1] == 1.0f;
    ok &= in.stick_x == 1.0f && in.stick_y == -0.5f;
    ok &= in.dots[0].x == 300 && in.dots[0].y == 67 && in.dots[0].size == 2 && in.dots[1].size == 0;
    return ok;
}
