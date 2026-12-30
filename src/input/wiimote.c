// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "input/wiimote.h"

#include <math.h>
#include <string.h>

#include <whb/log.h>

#include "input/ext_crypto.h"
#include "input/motion_plus.h"

enum {
    OUT_RUMBLE = 0x10, OUT_LEDS = 0x11, OUT_MODE = 0x12, OUT_IR_ENABLE = 0x13,
    OUT_SPEAKER_ENABLE = 0x14, OUT_STATUS = 0x15, OUT_WRITE = 0x16, OUT_READ = 0x17,
    OUT_SPEAKER_DATA = 0x18, OUT_SPEAKER_MUTE = 0x19, OUT_IR_ENABLE2 = 0x1A,
};
enum { IN_STATUS = 0x20, IN_READ_DATA = 0x21, IN_ACK = 0x22 };
enum { ERR_NONE = 0, ERR_BUSY = 4, ERR_SPACE = 6, ERR_NACK = 7, ERR_ADDRESS = 8 };

#define EEPROM_SIZE      0x1700u
#define I2C_SPEAKER      0x51u
#define I2C_EXTENSION    0x52u
#define I2C_MOTION_PLUS  0x53u
#define I2C_CAMERA       0x58u
#define I2C_EEPROM       0x50u

#define CAMERA_ENABLE    0x30u
#define CAMERA_MODE      0x33u
#define CAMERA_DATA      0x37u
#define CAMERA_DATA_LEN  36u
#define CAMERA_WIDTH     1024
#define CAMERA_HEIGHT    768

#define EXT_CALIBRATION  0x20u
#define EXT_KEY          0x40u
#define EXT_ENCRYPTION   0xF0u
#define EXT_IDENTIFIER   0xFAu
#define EXT_ENCRYPTED    0xAAu

#define ACCEL_ZERO       0x80
#define ACCEL_ONE_G      0x9A
#define NUNCHUK_ONE_G    0xB3
#define STICK_CENTRE     0x80
#define STICK_RADIUS     0x60

#define DOT_HALF_SPACING 66
#define DOT_SIZE         2
#define POINTER_REACH_X  234
#define POINTER_REACH_Y  227
#define BAR_OFFSET_Y     104

static bool s_bar_above = true;

static struct {
    WiimoteSend send;
    uint8_t  eeprom[EEPROM_SIZE];
    uint8_t  camera[0x100];
    uint8_t  speaker[0x100];
    uint8_t  extension[0x100];
    ExtCrypto crypto;
    bool     crypto_stale;

    uint8_t  mode;
    bool     rumble;
    bool     ir_enabled, speaker_enabled;
    bool     nunchuk;
    bool     detected;
    uint8_t  leds;
    uint8_t  battery;
    uint16_t buttons;

    uint8_t  read_space, read_slave;
    uint16_t read_address, read_size;
} s;

static void checksum(uint8_t *data, uint32_t len, uint32_t check_bytes) {
    uint8_t sum = 0x55;
    for (uint32_t i = 0; i < len - check_bytes; ++i) sum = (uint8_t)(sum + data[i]);
    for (uint32_t i = len - check_bytes; i < len; ++i, sum = (uint8_t)(sum + 0x55)) data[i] = sum;
}

static void init_eeprom(void) {
    uint8_t ir[11] = {0x7F, 0x5D, 0x00, 0x80, 0x5D, 0x80, 0xA2, 0x00, 0x7F, 0xA2, 0};
    ir[2] = 0x03;
    ir[7] = 0x80 | 0x30 | 0x08;
    checksum(ir, sizeof(ir), 1);
    memcpy(&s.eeprom[0x00], ir, sizeof(ir));
    memcpy(&s.eeprom[0x0B], ir, sizeof(ir));

    uint8_t accel[10] = {ACCEL_ZERO, ACCEL_ZERO, ACCEL_ZERO, 0,
                         ACCEL_ONE_G, ACCEL_ONE_G, ACCEL_ONE_G, 0, 0, 0};
    checksum(accel, sizeof(accel), 1);
    memcpy(&s.eeprom[0x16], accel, sizeof(accel));
    memcpy(&s.eeprom[0x20], accel, sizeof(accel));
}

static void init_nunchuk(void) {
    static const uint8_t id[6] = {0x00, 0x00, 0xA4, 0x20, 0x00, 0x00};
    memcpy(&s.extension[EXT_IDENTIFIER], id, sizeof(id));
    uint8_t *cal = &s.extension[EXT_CALIBRATION];
    memset(cal, 0, 16);
    memset(&cal[0], ACCEL_ZERO, 3);
    memset(&cal[4], NUNCHUK_ONE_G, 3);
    for (uint32_t axis = 0; axis < 2; ++axis) {
        cal[8 + axis * 3] = STICK_CENTRE + STICK_RADIUS;
        cal[9 + axis * 3] = STICK_CENTRE - STICK_RADIUS;
        cal[10 + axis * 3] = STICK_CENTRE;
    }
    checksum(cal, 16, 2);
}

void wiimote_reset(WiimoteSend send) {
    memset(&s, 0, sizeof(s));
    s.send = send;
    s.mode = 0x30;
    s.battery = 4;
    s.crypto_stale = true;
    init_eeprom();
    init_nunchuk();
    motion_plus_reset();
}

void wiimote_set_sensor_bar(bool above) { s_bar_above = above; }

bool wiimote_rumble(void) {
    return s.rumble;
}

uint8_t wiimote_leds(void) { return s.leds; }

bool wiimote_reads_gyro(void) { return motion_plus_active(); }

static void put_buttons(uint8_t *p) {
    p[0] = (uint8_t)(s.buttons >> 8);
    p[1] = (uint8_t)s.buttons;
}

static void send_ack(uint8_t report, uint8_t error) {
    uint8_t r[5] = {IN_ACK, 0, 0, report, error};
    put_buttons(&r[1]);
    s.send(r, sizeof(r));
}

static void send_status(void) {
    static const uint8_t charge[5] = {0x01, 0x1C, 0x3C, 0x4C, 0xC0};
    const uint8_t level = s.battery < 5u ? s.battery : 4u;
    uint8_t r[7] = {IN_STATUS, 0, 0, 0, 0, 0, charge[level]};
    put_buttons(&r[1]);
    s.detected = motion_plus_detected(s.nunchuk);
    r[3] = (uint8_t)(s.leds << 4 | s.ir_enabled << 3 | s.speaker_enabled << 2 | s.detected << 1 |
                     (level == 0));
    s.send(r, sizeof(r));
}

static uint8_t *i2c_device(uint8_t slave) {
    switch (slave) {
    case I2C_SPEAKER:   return s.speaker;
    case I2C_EXTENSION: return s.nunchuk ? s.extension : NULL;
    case I2C_CAMERA:    return s.ir_enabled ? s.camera : NULL;
    default:            return NULL;
    }
}

static bool i2c_read(uint8_t slave, uint8_t address, uint8_t *dst, uint32_t len) {
    if (slave == I2C_EXTENSION || slave == I2C_MOTION_PLUS) {
        const MotionPlusResult result = motion_plus_read(slave, address, dst, len);
        if (result != MOTION_PLUS_PASS) return result == MOTION_PLUS_DONE;
    }
    const uint8_t *reg = i2c_device(slave);
    if (!reg || address + len > 0x100u) return false;
    memcpy(dst, reg + address, len);
    if (slave == I2C_EXTENSION && reg[EXT_ENCRYPTION] == EXT_ENCRYPTED) {
        if (s.crypto_stale) {
            ext_crypto_set_key(&s.crypto, &s.extension[EXT_KEY]);
            s.crypto_stale = false;
        }
        ext_crypto_encrypt(&s.crypto, dst, address, len);
    }
    return true;
}

static bool i2c_write(uint8_t slave, uint8_t address, const uint8_t *src, uint32_t len) {
    bool taken = false;
    if (slave == I2C_EXTENSION || slave == I2C_MOTION_PLUS) {
        const bool active = motion_plus_active();
        const MotionPlusResult result = motion_plus_write(slave, address, src, len);
        if (result != MOTION_PLUS_PASS) return result == MOTION_PLUS_DONE;
        taken = active;
    }
    uint8_t *reg = i2c_device(slave);
    if (!reg && taken) return true;
    if (!reg || address + len > 0x100u) return false;
    memcpy(reg + address, src, len);
    if (slave == I2C_EXTENSION && address + len > EXT_KEY && address < EXT_KEY + 16u)
        s.crypto_stale = true;
    return true;
}

static void write_memory(const uint8_t *p) {
    const uint8_t space = (p[0] >> 2) & 3u, slave = p[1] >> 1, size = p[4];
    const uint16_t address = (uint16_t)(p[2] << 8 | p[3]);
    if (size == 0 || size > 16) return;   // hardware ignores these without acknowledgement

    uint8_t error = ERR_NONE;
    if (space == 0) {
        if (address + size > EEPROM_SIZE) error = ERR_ADDRESS;
        else memcpy(&s.eeprom[address], &p[5], size);
    } else if (space == 3) {
        error = ERR_SPACE;
    } else if (slave == I2C_EEPROM) {
        error = ERR_ADDRESS;
    } else if (!i2c_write(slave, (uint8_t)address, &p[5], size)) {
        error = ERR_NACK;
    }
    send_ack(OUT_WRITE, error);
}

static bool continue_read(void) {
    if (s.read_size == 0) return false;
    const uint32_t len = s.read_size < 16 ? s.read_size : 16;
    uint8_t r[22] = {IN_READ_DATA};
    put_buttons(&r[1]);
    r[4] = (uint8_t)(s.read_address >> 8);
    r[5] = (uint8_t)s.read_address;

    uint8_t error = ERR_NONE;
    if (s.read_space == 0) {
        if (s.read_address + s.read_size > EEPROM_SIZE) error = ERR_ADDRESS;
        else memcpy(&r[6], &s.eeprom[s.read_address], len);
    } else if (s.read_space == 3) {
        error = ERR_SPACE;
    } else if (s.read_slave == I2C_EEPROM) {
        error = ERR_ADDRESS;
    } else if (!i2c_read(s.read_slave, (uint8_t)s.read_address, &r[6], len)) {
        error = ERR_NACK;
    }

    if (error) {
        r[3] = 0xF0u | error;
        s.read_size = 0;
    } else {
        r[3] = (uint8_t)((len - 1) << 4);
        s.read_address = (uint16_t)(s.read_address + len);
        s.read_size = (uint16_t)(s.read_size - len);
    }
    s.send(r, sizeof(r));
    return true;
}

void wiimote_output_report(const uint8_t *data, uint32_t len) {
    static const uint8_t min_len[] = {2, 2, 3, 2, 2, 2, 22, 7, 22, 2, 2};
    if (len < 2 || data[0] < OUT_RUMBLE || data[0] > OUT_IR_ENABLE2 ||
        len < min_len[data[0] - OUT_RUMBLE])
        return;

    const uint8_t *p = data + 1;
    const bool ack = p[0] & 2u, enable = p[0] & 4u;
    s.rumble = p[0] & 1u;
    switch (data[0]) {
    case OUT_LEDS:           s.leds = p[0] >> 4; break;
    case OUT_MODE:           s.mode = p[1]; break;
    case OUT_IR_ENABLE:      s.ir_enabled = enable; break;
    case OUT_SPEAKER_ENABLE: s.speaker_enabled = enable; break;
    case OUT_STATUS:         send_status(); return;
    case OUT_WRITE:          write_memory(p); return;
    case OUT_READ:
        if (s.read_size) {
            send_ack(OUT_READ, ERR_BUSY);
            return;
        }
        s.read_space = (p[0] >> 2) & 3u;
        s.read_slave = p[1] >> 1;
        s.read_address = (uint16_t)(p[2] << 8 | p[3]);
        s.read_size = (uint16_t)(p[4] << 8 | p[5]);
        continue_read();
        return;
    case OUT_RUMBLE:
    case OUT_SPEAKER_DATA:   return;
    default:                 break;
    }
    if (ack) send_ack(data[0], ERR_NONE);
}

static int clamp(int v, int lo, int hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

static uint16_t accel_raw(float g, int one_g) {
    return (uint16_t)clamp(ACCEL_ZERO * 4 + (int)lroundf(g * (float)((one_g - ACCEL_ZERO) * 4)), 0, 1023);
}

static void update_nunchuk(const WiimoteInput *in) {
    uint8_t *d = s.extension;
    d[0] = (uint8_t)clamp(STICK_CENTRE + (int)lroundf(in->stick_x * STICK_RADIUS), 0, 255);
    d[1] = (uint8_t)clamp(STICK_CENTRE + (int)lroundf(in->stick_y * STICK_RADIUS), 0, 255);
    d[5] = (uint8_t)((in->nunchuk_z ? 0u : 1u) | (in->nunchuk_c ? 0u : 2u));
    for (uint32_t i = 0; i < 3; ++i) {
        const uint16_t a = accel_raw(in->nunchuk_accel[i], NUNCHUK_ONE_G);
        d[2 + i] = (uint8_t)(a >> 2);
        d[5] |= (uint8_t)((a & 3u) << (2 + i * 2));
    }
}

static void put_extended(uint8_t *p, const WiimoteDot *dot) {
    p[0] = (uint8_t)dot->x;
    p[1] = (uint8_t)dot->y;
    p[2] = (uint8_t)((dot->y >> 8) << 6 | (dot->x >> 8) << 4 | dot->size);
}

static void aim_dots(const WiimoteInput *in, WiimoteDot dots[WIIMOTE_DOTS]) {
    if (!in->pointer_visible) return;
    const int cx = CAMERA_WIDTH / 2 - (int)(in->pointer_x * POINTER_REACH_X);
    const int cy = CAMERA_HEIGHT / 2 + (int)(in->pointer_y * POINTER_REACH_Y) +
                   (s_bar_above ? BAR_OFFSET_Y : -BAR_OFFSET_Y);
    dots[0] = (WiimoteDot){(int16_t)(cx + DOT_HALF_SPACING), (int16_t)cy, DOT_SIZE};
    dots[1] = (WiimoteDot){(int16_t)(cx - DOT_HALF_SPACING), (int16_t)cy, DOT_SIZE};
}

static void update_camera(const WiimoteInput *in) {
    uint8_t *out = &s.camera[CAMERA_DATA];
    memset(out, 0xFF, CAMERA_DATA_LEN);
    if (s.camera[CAMERA_ENABLE] != 0x08) return;

    WiimoteDot dots[WIIMOTE_DOTS] = {0};
    if (in->camera) memcpy(dots, in->dots, sizeof dots);
    else aim_dots(in, dots);
    for (uint32_t i = 0; i < WIIMOTE_DOTS; ++i)
        if (dots[i].x < 0 || dots[i].x >= CAMERA_WIDTH || dots[i].y < 0 || dots[i].y >= CAMERA_HEIGHT)
            dots[i].size = 0;

    switch (s.camera[CAMERA_MODE]) {
    case 1:
        for (uint32_t i = 0; i < WIIMOTE_DOTS; i += 2) {
            const WiimoteDot *a = &dots[i], *b = &dots[i + 1];
            const int x0 = a->size ? a->x : 1023, y0 = a->size ? a->y : 1023;
            const int x1 = b->size ? b->x : 1023, y1 = b->size ? b->y : 1023;
            uint8_t *p = &out[i / 2 * 5];
            p[0] = (uint8_t)x0;
            p[1] = (uint8_t)y0;
            p[2] = (uint8_t)((y0 >> 8) << 6 | (x0 >> 8) << 4 | (y1 >> 8) << 2 | x1 >> 8);
            p[3] = (uint8_t)x1;
            p[4] = (uint8_t)y1;
        }
        break;
    case 3:
        for (uint32_t i = 0; i < WIIMOTE_DOTS; ++i)
            if (dots[i].size) put_extended(&out[i * 3], &dots[i]);
        break;
    case 5:
        for (uint32_t i = 0; i < WIIMOTE_DOTS; ++i) {
            if (!dots[i].size) continue;
            uint8_t *p = &out[i * 9];
            put_extended(p, &dots[i]);
            p[3] = (uint8_t)clamp((dots[i].x - dots[i].size) / 8, 0, 127);
            p[4] = (uint8_t)clamp((dots[i].y - dots[i].size) / 8, 0, 95);
            p[5] = (uint8_t)clamp((dots[i].x + dots[i].size) / 8, 0, 127);
            p[6] = (uint8_t)clamp((dots[i].y + dots[i].size) / 8, 0, 95);
            p[7] = 0;
            p[8] = 0x20;
        }
        break;
    default:
        break;
    }
}

typedef struct {
    uint8_t core, accel, ir_at, ir_len, ir_from, ext_at, ext_len;
} ReportLayout;

static bool report_layout(uint8_t mode, ReportLayout *l) {
    static const struct { uint8_t mode; ReportLayout layout; } table[] = {
        {0x30, {1, 0, 0, 0, 0, 0, 0}},   {0x31, {1, 1, 0, 0, 0, 0, 0}},
        {0x32, {1, 0, 0, 0, 0, 2, 8}},   {0x33, {1, 1, 5, 12, 0, 0, 0}},
        {0x34, {1, 0, 0, 0, 0, 2, 19}},  {0x35, {1, 1, 0, 0, 0, 5, 16}},
        {0x36, {1, 0, 2, 10, 0, 12, 9}}, {0x37, {1, 1, 5, 10, 0, 15, 6}},
        {0x3D, {0, 0, 0, 0, 0, 0, 21}},
        {0x3E, {1, 0, 3, 18, 0, 0, 0}},  {0x3F, {1, 0, 3, 18, 18, 0, 0}},
    };
    for (uint32_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i)
        if (table[i].mode == mode) {
            *l = table[i].layout;
            return true;
        }
    return false;
}

static void send_data_report(const WiimoteInput *in) {
    ReportLayout l;
    if (!report_layout(s.mode, &l)) return;
    uint8_t r[22] = {s.mode};
    uint8_t *p = &r[1];
    uint32_t len = l.core ? 2 : 0;
    if (l.core) put_buttons(p);

    const uint16_t ax = accel_raw(in->accel[0], ACCEL_ONE_G);
    const uint16_t ay = accel_raw(in->accel[1], ACCEL_ONE_G);
    const uint16_t az = accel_raw(in->accel[2], ACCEL_ONE_G);
    if (l.accel) {
        p[0] |= (uint8_t)((ax & 3u) << 5);
        p[1] |= (uint8_t)((ay >> 1 & 1u) << 5 | (az >> 1 & 1u) << 6);
        p[2] = (uint8_t)(ax >> 2);
        p[3] = (uint8_t)(ay >> 2);
        p[4] = (uint8_t)(az >> 2);
        len = 5;
    }
    if (l.ir_len) {
        update_camera(in);
        if (!i2c_read(I2C_CAMERA, (uint8_t)(CAMERA_DATA + l.ir_from), p + l.ir_at, l.ir_len))
            memset(p + l.ir_at, 0xFF, l.ir_len);
        len = l.ir_at + l.ir_len;
    }
    if (l.ext_len) {
        motion_plus_sample(in->gyro, s.nunchuk ? s.extension : NULL);
        if (!i2c_read(I2C_EXTENSION, 0, p + l.ext_at, l.ext_len))
            memset(p + l.ext_at, 0xFF, l.ext_len);
        len = l.ext_at + l.ext_len;
    }
    if (s.mode == 0x3E) {
        p[2] = (uint8_t)(ax >> 2);
        p[0] |= (uint8_t)((az >> 6 & 3u) << 5);
        p[1] |= (uint8_t)((az >> 8 & 3u) << 5);
        s.mode = 0x3F;
    } else if (s.mode == 0x3F) {
        p[2] = (uint8_t)(ay >> 2);
        p[0] |= (uint8_t)((az >> 2 & 3u) << 5);
        p[1] |= (uint8_t)((az >> 4 & 3u) << 5);
        s.mode = 0x3E;
    }
    s.send(r, 1 + len);
}

void wiimote_update(const WiimoteInput *input) {
    s.buttons = input->buttons;
    s.battery = input->battery;
    s.nunchuk = input->nunchuk;
    update_nunchuk(input);
    motion_plus_tick(s.nunchuk ? s.extension : NULL);
    if (s.detected != motion_plus_detected(s.nunchuk)) {
        s.mode = 0;
        send_status();
        return;
    }
    if (continue_read()) return;
    send_data_report(input);
}

// Self test

static uint8_t st_report[32];
static uint32_t st_len, st_count;

static void st_send(const uint8_t *report, uint32_t len) {
    memcpy(st_report, report, len);
    st_len = len;
    ++st_count;
}

static bool st_expect(bool ok, const char *what) {
    if (!ok) WHBLogPrintf("wiimote selftest: %s wrong", what);
    return ok;
}

bool wiimote_selftest(void) {
    static const uint8_t read_id[] = {OUT_READ, 0x04, 0xA4, 0x00, 0xFA, 0x00, 0x06};
    static const uint8_t read_eeprom[] = {OUT_READ, 0x00, 0x00, 0x00, 0x16, 0x00, 0x0A};
    static const uint8_t plain[22] = {OUT_WRITE, 0x04, 0xA4, 0x00, 0xF0, 0x01, 0x55};
    static const uint8_t mode[] = {OUT_MODE, 0x02, 0x37};
    static const uint8_t ir_on[] = {OUT_IR_ENABLE, 0x04};
    WiimoteInput in = {.buttons = WIIMOTE_A, .nunchuk = true, .stick_x = 1.0f, .nunchuk_z = true,
                             .pointer_visible = true, .accel = {0, 0, 1}, .nunchuk_accel = {0, 0, 1}};
    bool ok = true;
    st_count = 0;
    wiimote_reset(st_send);

    wiimote_update(&in);
    ok &= st_expect(st_report[0] == IN_STATUS && (st_report[3] & 2), "extension status");
    wiimote_output_report(plain, sizeof(plain));
    ok &= st_expect(st_report[0] == IN_ACK && st_report[3] == OUT_WRITE && !st_report[4], "write ack");
    wiimote_output_report(read_id, sizeof(read_id));
    ok &= st_expect(st_report[0] == IN_READ_DATA && st_report[3] == 0x50 &&
                    st_report[8] == 0xA4 && st_report[9] == 0x20, "extension id");
    wiimote_output_report(read_eeprom, sizeof(read_eeprom));
    ok &= st_expect(st_report[6] == ACCEL_ZERO && st_report[10] == ACCEL_ONE_G, "calibration");

    wiimote_output_report(ir_on, sizeof(ir_on));
    s.camera[CAMERA_ENABLE] = 0x08;
    s.camera[CAMERA_MODE] = 1;
    wiimote_output_report(mode, sizeof(mode));
    ok &= st_expect(st_report[0] == IN_ACK && st_report[3] == OUT_MODE, "mode ack");
    wiimote_update(&in);
    ok &= st_expect(st_len == 22 && st_report[0] == 0x37 && (st_report[2] & 0x0F) == 0x08 &&
                    st_report[5] == ACCEL_ONE_G, "data report");
    ok &= st_expect(st_report[6] == 0x42 && st_report[9] == 0xBE, "camera dots");
    ok &= st_expect(st_report[16] == STICK_CENTRE + STICK_RADIUS && !(st_report[21] & 1) &&
                    (st_report[21] & 2), "nunchuk data");
    ok &= st_expect(st_count == 6, "report count");

    in.camera = true;
    in.dots[0] = (WiimoteDot){300, 67, 2};
    in.dots[3] = (WiimoteDot){1000, 700, 3};
    wiimote_update(&in);
    ok &= st_expect(st_report[6] == (300 & 0xFF) && st_report[7] == 67 && st_report[8] == 0x1F &&
                    st_report[9] == 0xFF && st_report[14] == (1000 & 0xFF) && st_report[15] == (700 & 0xFF),
                    "real camera dots");
    static const uint8_t ask_status[] = {OUT_STATUS, 0x00};
    in.battery = 2;
    wiimote_update(&in);
    wiimote_output_report(ask_status, sizeof(ask_status));
    ok &= st_expect(st_report[0] == IN_STATUS && st_report[6] == 0x3C && !(st_report[3] & 1), "battery");

    static const uint8_t crypt[22] = {OUT_WRITE, 0x04, 0xA4, 0x00, 0xF0, 0x01, EXT_ENCRYPTED};
    wiimote_output_report(crypt, sizeof(crypt));
    wiimote_output_report(read_id, sizeof(read_id));
    uint8_t decoded[6];
    for (uint32_t i = 0; i < 6; ++i) {
        const uint32_t at = (EXT_IDENTIFIER + i) & 7u;
        decoded[i] = (uint8_t)((st_report[6 + i] ^ s.crypto.sb[at]) + s.crypto.ft[at]);
    }
    ok &= st_expect(memcmp(decoded, &s.extension[EXT_IDENTIFIER], 6) == 0, "encrypted id");

    in.nunchuk = false;
    wiimote_update(&in);
    ok &= st_expect(st_report[0] == IN_STATUS && !(st_report[3] & 2), "unplugged status");
    wiimote_output_report(read_id, sizeof(read_id));
    ok &= st_expect(st_report[0] == IN_READ_DATA && st_report[3] == (0xF0 | ERR_NACK), "unplugged read");
    ok &= st_expect(motion_plus_selftest(), "gyroscope");
    wiimote_reset(st_send);
    return ok;
}
