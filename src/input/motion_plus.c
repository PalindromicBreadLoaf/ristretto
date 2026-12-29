// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "input/motion_plus.h"

#include <math.h>
#include <string.h>

#define SLAVE_IDLE        0x53u
#define SLAVE_ACTIVE      0x52u

#define REG_CALIBRATION   0x20u
#define REG_EXT_CALIB     0x40u
#define REG_CHALLENGE     0x50u
#define REG_INIT          0xF0u
#define REG_CHALLENGE_ASK 0xF1u
#define REG_EXT_ID_4      0xF6u
#define REG_STAGE         0xF7u
#define REG_EXT_ID_0      0xF8u
#define REG_EXT_ID_5      0xF9u
#define REG_ID            0xFAu
#define REG_MODE          0xFEu

enum { STAGE_PREPARING_X = 0x02, STAGE_X_READY = 0x0E, STAGE_PREPARING_Y = 0x14, STAGE_Y_READY = 0x1A };
enum { MODE_ALONE = 4, MODE_NUNCHUK = 5, MODE_CLASSIC = 7 };

#define TICKS(ms)         ((ms) * MOTION_PLUS_TICKS_PER_SECOND / 1000u)
#define CHALLENGE_LEN     64u
#define EXT_DATA_LEN      6u

// Readings are 14 bits wide, calibration 16.
#define GYRO_ZERO         0x2000
#define GYRO_MAX          0x3FFF
#define GYRO_SCALE        0x1100
#define SLOW_DEGREES      270
#define FAST_DEGREES      1200

static const uint8_t kChallengeX[CHALLENGE_LEN] = {
    0xA3, 0x3E, 0x12, 0x12, 0x5C, 0xC6, 0xBB, 0x1A, 0xA8, 0x71, 0x1C, 0x84, 0x76, 0xA1,
    0xD3, 0x14, 0x5F, 0xF2, 0x9A, 0xBA, 0x23, 0x47, 0x8B, 0x69, 0x74, 0x18, 0xD6, 0x6E,
    0x59, 0x3F, 0x9F, 0xFE, 0xFA, 0xE0, 0xAC, 0x54, 0xC0, 0xA3, 0xEB, 0x9F, 0x9C, 0x70,
    0xCE, 0x4A, 0x21, 0x2C, 0x11, 0x93, 0x21, 0x16, 0x23, 0xBA, 0x81, 0x7D, 0x27, 0xEC,
    0xCA, 0x1B, 0xCA, 0xB8, 0x45, 0x61, 0xBF, 0x71,
};
static const uint8_t kChallengeY0[CHALLENGE_LEN] = {
    0x00, 0xD2, 0x32, 0x2B, 0xDE, 0x49, 0x67, 0x30, 0xB4, 0xE3, 0x6B, 0xBD, 0x99, 0xF1,
    0x91, 0xA6, 0xFD, 0x0E, 0xAA, 0x14, 0xCE, 0x48, 0x2F, 0x40, 0xF0, 0x6D, 0xEC, 0x84,
    0xD8, 0x7F, 0x9A, 0xE2, 0x9E, 0x76, 0xFD, 0x83, 0x37, 0x1D, 0x91, 0x59, 0x50, 0x74,
    0x7C, 0x54, 0xA7, 0x56, 0x5A, 0xBD, 0xB5, 0x48, 0xB9, 0xAB, 0x3B, 0xF4, 0xB2, 0xD2,
    0x2B, 0xA7, 0xB6, 0x00, 0x71, 0x1D, 0xBF, 0x27,
};
static const uint8_t kChallengeY1[CHALLENGE_LEN] = {
    0x52, 0xFA, 0x83, 0x65, 0x15, 0xD6, 0x0C, 0xF3, 0x98, 0xAB, 0x13, 0xD4, 0xD5, 0x59,
    0x97, 0xDD, 0x54, 0x85, 0xB1, 0x45, 0x15, 0x1A, 0x86, 0xFB, 0xE4, 0x20, 0x68, 0x7E,
    0xDB, 0x21, 0x83, 0xE7, 0x53, 0xAA, 0x5F, 0x8A, 0xEA, 0x7D, 0x74, 0x01, 0x60, 0x71,
    0x9F, 0xDC, 0x07, 0x9C, 0xEE, 0x34, 0x45, 0x7E, 0x44, 0xF1, 0xED, 0x04, 0x74, 0xBC,
    0x8E, 0x94, 0xBA, 0x8E, 0xD0, 0x07, 0x88, 0x49,
};

static struct {
    uint8_t  reg[0x100];
    bool     active;
    bool     settling;
    bool     has_extension;
    bool     sent_motion;
    uint32_t timer;
} s;

static uint32_t crc32_add(uint32_t crc, const uint8_t *data, uint32_t len) {
    for (uint32_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (uint32_t bit = 0; bit < 8; ++bit) crc = crc >> 1 ^ (crc & 1u ? 0xEDB88320u : 0u);
    }
    return crc;
}

static void init_calibration(void) {
    static const uint8_t block[12] = {0x80, 0, 0x80, 0, 0x80, 0, 0x3C, 0, 0xC4, 0, 0x3C, 0};
    uint8_t *cal = &s.reg[REG_CALIBRATION];
    memcpy(&cal[0], block, sizeof block);
    memcpy(&cal[16], block, sizeof block);
    cal[12] = FAST_DEGREES / 6;
    cal[28] = SLOW_DEGREES / 6;
    cal[13] = 0x72;
    cal[29] = 0x15;
    const uint32_t crc = ~crc32_add(crc32_add(0xFFFFFFFFu, &cal[0], 14), &cal[16], 14);
    cal[14] = (uint8_t)(crc >> 24);
    cal[15] = (uint8_t)(crc >> 16);
    cal[30] = (uint8_t)(crc >> 8);
    cal[31] = (uint8_t)crc;
}

void motion_plus_reset(void) {
    static const uint8_t id[6] = {0x00, 0x00, 0xA6, 0x20, 0x00, 0x05};
    memset(&s, 0, sizeof s);
    memcpy(&s.reg[REG_ID], id, sizeof id);
    init_calibration();
}

bool motion_plus_active(void) {
    return s.active && !s.settling;
}

bool motion_plus_detected(bool extension) {
    return s.settling ? false : s.active || extension;
}

static void switch_over(bool active) {
    s.active = active;
    s.settling = true;
    s.timer = TICKS(20u);
    s.has_extension = s.sent_motion = false;
    s.reg[REG_ID + 2u] = active ? SLAVE_ACTIVE << 1 : SLAVE_IDLE << 1;
    s.reg[REG_STAGE] = 0;
    if (active) memset(s.reg, 0, REG_CALIBRATION);
}

MotionPlusResult motion_plus_read(uint8_t slave, uint8_t address, uint8_t *dst, uint32_t len) {
    if (s.settling) return MOTION_PLUS_NACK;
    if (slave != (s.active ? SLAVE_ACTIVE : SLAVE_IDLE))
        return s.active ? MOTION_PLUS_NACK : MOTION_PLUS_PASS;
    if (address + len > sizeof s.reg) return MOTION_PLUS_NACK;
    memcpy(dst, &s.reg[address], len);
    return MOTION_PLUS_DONE;
}

MotionPlusResult motion_plus_write(uint8_t slave, uint8_t address, const uint8_t *src, uint32_t len) {
    if (s.settling) return MOTION_PLUS_NACK;
    if (slave != (s.active ? SLAVE_ACTIVE : SLAVE_IDLE))
        return s.active ? MOTION_PLUS_NACK : MOTION_PLUS_PASS;
    if (address + len > sizeof s.reg) return MOTION_PLUS_NACK;
    memcpy(&s.reg[address], src, len);

    if (address == REG_MODE) {
        const uint8_t mode = s.reg[REG_MODE];
        const bool wanted = mode == MODE_ALONE || mode == MODE_NUNCHUK || mode == MODE_CLASSIC;
        if (wanted != s.active) switch_over(wanted);
    } else if (s.active && address == REG_INIT) {
        switch_over(false);
        return MOTION_PLUS_PASS;
    } else if (s.active && address == REG_CHALLENGE_ASK && s.reg[REG_STAGE] == STAGE_X_READY) {
        s.reg[REG_STAGE] = STAGE_PREPARING_Y;
        s.timer = s.reg[REG_CHALLENGE_ASK] ? TICKS(500u) : TICKS(30u);
    }
    return MOTION_PLUS_DONE;
}

void motion_plus_tick(const uint8_t *extension) {
    const bool due = s.timer == 0 || --s.timer == 0;
    if (s.settling) {
        if (!due) return;
        s.settling = false;
        if (s.active) {
            s.reg[REG_STAGE] = STAGE_PREPARING_X;
            s.timer = TICKS(500u);
        }
        return;
    }
    if (!s.active) return;
    if (extension && !s.has_extension) {
        s.reg[REG_EXT_ID_0] = extension[REG_ID];
        s.reg[REG_EXT_ID_4] = extension[REG_ID + 4u];
        s.reg[REG_EXT_ID_5] = extension[REG_ID + 5u];
        memcpy(&s.reg[REG_EXT_CALIB], &extension[0x20], 16);
    }
    s.has_extension = extension != NULL;
    if (!due) return;
    if (s.reg[REG_STAGE] == STAGE_PREPARING_X) {
        memcpy(&s.reg[REG_CHALLENGE], kChallengeX, CHALLENGE_LEN);
        s.reg[REG_STAGE] = STAGE_X_READY;
    } else if (s.reg[REG_STAGE] == STAGE_PREPARING_Y) {
        memcpy(&s.reg[REG_CHALLENGE], s.reg[REG_CHALLENGE_ASK] ? kChallengeY1 : kChallengeY0,
               CHALLENGE_LEN);
        s.reg[REG_STAGE] = STAGE_Y_READY;
    }
}

static void squeeze_nunchuk(uint8_t *d) {
    const uint8_t b = d[5];
    d[5] = (uint8_t)((b & 0x20u) | (b & 0x80u) >> 1 | (d[4] & 1u) << 7 | (b & 0x08u) << 1 |
                     (b & 0x02u) << 2 | (b & 0x01u) << 2);
}

void motion_plus_sample(const float gyro[3], const uint8_t *extension) {
    if (!motion_plus_active()) return;
    uint8_t *d = s.reg;
    const uint8_t mode = s.reg[REG_MODE];
    s.sent_motion = !(s.sent_motion && extension && mode == MODE_NUNCHUK);
    if (!s.sent_motion) {
        memcpy(d, extension, EXT_DATA_LEN);
        squeeze_nunchuk(d);
        d[4] = (uint8_t)((d[4] & 0xFEu) | s.has_extension);
        return;
    }
    uint32_t value[3];
    bool slow[3];
    for (uint32_t i = 0; i < 3; ++i) {
        slow[i] = fabsf(gyro[i]) < (float)(GYRO_ZERO - 1) * SLOW_DEGREES / GYRO_SCALE;
        const long raw = GYRO_ZERO + lroundf(gyro[i] * GYRO_SCALE / (slow[i] ? SLOW_DEGREES : FAST_DEGREES));
        value[i] = (uint32_t)(raw < 0 ? 0 : raw > GYRO_MAX ? GYRO_MAX : raw);
    }
    enum { PITCH, ROLL, YAW };
    d[0] = (uint8_t)value[YAW];
    d[1] = (uint8_t)value[ROLL];
    d[2] = (uint8_t)value[PITCH];
    d[3] = (uint8_t)(value[YAW] >> 8 << 2 | slow[YAW] << 1 | slow[PITCH]);
    d[4] = (uint8_t)(value[ROLL] >> 8 << 2 | slow[ROLL] << 1 | s.has_extension);
    d[5] = (uint8_t)(value[PITCH] >> 8 << 2 | 2u);
}

bool motion_plus_selftest(void) {
    uint8_t ext[0x100] = {0x80, 0x80, 0x80, 0x80, 0xB3, 0x03}, r[6];
    const float turning[3] = {0.0f, 270.0f, -1200.0f};
    const uint8_t on = MODE_NUNCHUK, ask = 1;
    motion_plus_reset();
    bool ok = motion_plus_read(SLAVE_ACTIVE, REG_ID, r, 6) == MOTION_PLUS_PASS &&
              motion_plus_read(SLAVE_IDLE, REG_ID, r, 6) == MOTION_PLUS_DONE && r[2] == 0xA6;
    ok &= motion_plus_write(SLAVE_IDLE, REG_MODE, &on, 1) == MOTION_PLUS_DONE &&
          !motion_plus_detected(true) && motion_plus_read(SLAVE_ACTIVE, REG_ID, r, 6) == MOTION_PLUS_NACK;
    for (uint32_t i = 0; i < TICKS(20u); ++i) motion_plus_tick(ext);
    ok &= motion_plus_active() && motion_plus_read(SLAVE_ACTIVE, REG_ID, r, 6) == MOTION_PLUS_DONE &&
          r[2] == 0xA4 && r[4] == MODE_NUNCHUK && s.reg[REG_STAGE] == STAGE_PREPARING_X;
    for (uint32_t i = 0; i < TICKS(500u); ++i) motion_plus_tick(ext);
    ok &= s.reg[REG_STAGE] == STAGE_X_READY;
    motion_plus_write(SLAVE_ACTIVE, REG_CHALLENGE_ASK, &ask, 1);
    for (uint32_t i = 0; i < TICKS(500u); ++i) motion_plus_tick(ext);
    ok &= s.reg[REG_STAGE] == STAGE_Y_READY && memcmp(&s.reg[REG_CHALLENGE], kChallengeY1, 64) == 0;
    motion_plus_sample(turning, ext);
    ok &= (s.reg[5] & 3u) == 2u && (s.reg[4] & 3u) == 3u && (s.reg[3] & 3u) == 1u &&
          s.reg[1] == 0x00 && s.reg[4] >> 2 == 0x31 && s.reg[3] >> 2 == 0x0F;
    motion_plus_sample(turning, ext);
    ok &= (s.reg[5] & 3u) == 0 && (s.reg[5] & 0x0Cu) == 0x0Cu && s.reg[5] >> 7 == 1u && (s.reg[4] & 1u);
    ok &= motion_plus_write(SLAVE_ACTIVE, REG_INIT, &ask, 1) == MOTION_PLUS_PASS;
    for (uint32_t i = 0; i < TICKS(20u); ++i) motion_plus_tick(ext);
    ok &= !motion_plus_active() && motion_plus_detected(true) && !motion_plus_detected(false);
    motion_plus_reset();
    return ok;
}
