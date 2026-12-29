// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ios/netkd.h"

#include <coreinit/time.h>
#include <whb/log.h>

#include "mem/wii_memory.h"

#define KD_SUSPEND_SCHEDULER     0x01
#define KD_TRY_SUSPEND_SCHEDULER 0x02
#define KD_RESUME_SCHEDULER      0x03
#define KD_GET_TIME_TRIGGERS     0x04
#define KD_SET_SCHEDULE_SPAN     0x05
#define KD_STARTUP_SOCKET        0x06
#define KD_CLEANUP_SOCKET        0x07
#define KD_LOCK_SOCKET           0x08
#define KD_UNLOCK_SOCKET         0x09
#define KD_GENERATE_USER_ID      0x0F
#define KD_GET_SCHEDULER_STAT    0x1E
#define KD_REQUEST_SHUTDOWN      0x28

#define KD_GET_UNIVERSAL_TIME    0x14
#define KD_SET_UNIVERSAL_TIME    0x15
#define KD_SET_RTC_COUNTER       0x17
#define KD_GET_TIME_DIFF         0x18

#define WC24_OK                  0
#define WC24_ERR_FATAL           (-1)
#define WC24_ERR_ID_GENERATED    (-35)
#define WC24_ERR_ID_REGISTERED   (-36)
#define WC24_ERR_DISABLED        (-39)

// nwc24msg.cfg
#define CONFIG_PATH              "/shared2/wc24/nwc24msg.cfg"
#define CONFIG_MAGIC             0x57634366u    // 'WcCf'
#define STAGE_GENERATED          1u
#define STAGE_REGISTERED         2u

#define UNIX_TIME_OF_2000        946684800ll

static int64_t s_time_offset;
static uint32_t s_rtc;

static int64_t universal_time(void) {
    return UNIX_TIME_OF_2000 + (int64_t)OSTicksToSeconds(OSGetTime()) + s_time_offset;
}

static void write_u64(uint32_t ea, uint64_t value) {
    wii_write_u32(ea, (uint32_t)(value >> 32));
    wii_write_u32(ea + 4u, (uint32_t)value);
}

static bool reply(uint32_t io_ea, uint32_t io_len, uint32_t need, int32_t status) {
    if (io_len < need || !wii_mem_range(io_ea, need)) return false;
    for (uint32_t i = 0; i < need; i += 4u) wii_write_u32(io_ea + i, 0);
    wii_write_u32(io_ea, (uint32_t)status);
    return true;
}

// TODO: generate friend codes.
static int32_t user_id(uint32_t io_ea, uint32_t io_len) {
    uint32_t config[6] = {0};
    int32_t status = WC24_ERR_FATAL;
    if (ios_ipc_read_nand(CONFIG_PATH, config, sizeof config) == (int32_t)sizeof config &&
        config[0] == CONFIG_MAGIC) {
        if (config[5] == STAGE_GENERATED) status = WC24_ERR_ID_GENERATED;
        if (config[5] == STAGE_REGISTERED) status = WC24_ERR_ID_REGISTERED;
    }
    if (!reply(io_ea, io_len, 16, status)) return IOS_IPC_EINVAL;
    wii_write_u32(io_ea + 4u, config[2]);
    wii_write_u32(io_ea + 8u, config[3]);
    wii_write_u32(io_ea + 12u, config[5]);
    return IOS_IPC_SUCCESS;
}

static int32_t request_ioctl(int32_t fd, uint32_t request, uint32_t in_ea, uint32_t in_len,
                             uint32_t io_ea, uint32_t io_len) {
    (void)fd; (void)in_ea; (void)in_len;
    uint32_t need = 4;
    int32_t status = WC24_OK;
    switch (request) {
    case KD_SUSPEND_SCHEDULER:
    case KD_TRY_SUSPEND_SCHEDULER:
    case KD_RESUME_SCHEDULER:
    case KD_SET_SCHEDULE_SPAN:
    case KD_CLEANUP_SOCKET:
    case KD_LOCK_SOCKET:
    case KD_UNLOCK_SOCKET:
    case KD_REQUEST_SHUTDOWN:
        break;
    case KD_GENERATE_USER_ID:
        return user_id(io_ea, io_len);
    case KD_STARTUP_SOCKET:
        need = 8;
        break;
    case KD_GET_TIME_TRIGGERS:
        need = 12;
        break;
    case KD_GET_SCHEDULER_STAT:
        need = 16;
        break;
    default:
        WHBLogPrintf("netkd: request 0x%02X refused", (unsigned)request);
        status = WC24_ERR_DISABLED;
        break;
    }
    return reply(io_ea, io_len, need, status) ? IOS_IPC_SUCCESS : IOS_IPC_EINVAL;
}

static int32_t time_ioctl(int32_t fd, uint32_t request, uint32_t in_ea, uint32_t in_len,
                          uint32_t io_ea, uint32_t io_len) {
    (void)fd;
    switch (request) {
    case KD_GET_UNIVERSAL_TIME:
        if (!reply(io_ea, io_len, 12, WC24_OK)) return IOS_IPC_EINVAL;
        write_u64(io_ea + 4u, (uint64_t)universal_time());
        return IOS_IPC_SUCCESS;
    case KD_SET_UNIVERSAL_TIME:
        if (in_len < 8 || !wii_mem_range(in_ea, 8)) return IOS_IPC_EINVAL;
        s_time_offset += (int64_t)wii_read_u64(in_ea) - universal_time();
        break;
    case KD_SET_RTC_COUNTER:
        if (in_len < 4 || !wii_mem_range(in_ea, 4)) return IOS_IPC_EINVAL;
        s_rtc = wii_read_u32(in_ea);
        break;
    case KD_GET_TIME_DIFF:
        if (!reply(io_ea, io_len, 12, WC24_OK)) return IOS_IPC_EINVAL;
        write_u64(io_ea + 4u, (uint64_t)(universal_time() - s_rtc));
        return IOS_IPC_SUCCESS;
    default:
        WHBLogPrintf("netkd: time request 0x%02X refused", (unsigned)request);
        return IOS_IPC_EINVAL;
    }
    return reply(io_ea, io_len, 4, WC24_OK) ? IOS_IPC_SUCCESS : IOS_IPC_EINVAL;
}

const IosDevice *netkd_request_device(void) {
    static const IosDevice device = {"/dev/net/kd/request", NULL, NULL, request_ioctl, NULL};
    return &device;
}

const IosDevice *netkd_time_device(void) {
    static const IosDevice device = {"/dev/net/kd/time", NULL, NULL, time_ioctl, NULL};
    return &device;
}

void netkd_reset(void) {
    s_time_offset = 0;
    s_rtc = 0;
}

#define ST_IN  0x90200100u
#define ST_OUT 0x90200140u

int netkd_selftest(void) {
    wii_write_u32(ST_IN, 0);
    wii_write_u32(ST_OUT, 0xDEADBEEFu);
    if (request_ioctl(0, KD_REQUEST_SHUTDOWN, ST_IN, 32, ST_OUT, 32) != IOS_IPC_SUCCESS ||
        wii_read_u32(ST_OUT) != WC24_OK)
        return 0;
    if (request_ioctl(0, 0x0E, ST_IN, 32, ST_OUT, 32) != IOS_IPC_SUCCESS ||
        wii_read_u32(ST_OUT) != (uint32_t)WC24_ERR_DISABLED)
        return 0;
    if (request_ioctl(0, KD_SUSPEND_SCHEDULER, 0, 0, ST_OUT, 0) != IOS_IPC_EINVAL) return 0;

    const uint64_t moment = 0x123456789ull;
    write_u64(ST_IN, moment);
    if (time_ioctl(0, KD_SET_UNIVERSAL_TIME, ST_IN, 12, ST_OUT, 32) != IOS_IPC_SUCCESS ||
        time_ioctl(0, KD_GET_UNIVERSAL_TIME, 0, 0, ST_OUT, 32) != IOS_IPC_SUCCESS ||
        wii_read_u64(ST_OUT + 4u) - moment > 2u)
        return 0;
    netkd_reset();
    return 1;
}
