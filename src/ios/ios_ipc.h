// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_IOS_IOS_IPC_H
#define RISTRETTO_IOS_IOS_IPC_H

#include <stdbool.h>
#include <stdint.h>

#include "disc/disc.h"

// HLE of the Wii IOS IPC surface.

// IPC command types matching Starlet's ABI.
enum {
    IOS_CMD_OPEN   = 1,
    IOS_CMD_CLOSE  = 2,
    IOS_CMD_READ   = 3,
    IOS_CMD_WRITE  = 4,
    IOS_CMD_SEEK   = 5,
    IOS_CMD_IOCTL  = 6,
    IOS_CMD_IOCTLV = 7,
    IOS_REPLY      = 8,
};

// Guest IOS_Open modes
enum {
    IOS_GUEST_OPEN_NONE  = 0,
    IOS_GUEST_OPEN_READ  = 1,
    IOS_GUEST_OPEN_WRITE = 2,
    IOS_GUEST_OPEN_RW    = 3,
};

// Sentinel dispatch result
#define IOS_IPC_ASYNC ((int32_t)0x7FFFFFFE)
#define IOS_IPC_RESTART ((int32_t)0x7FFFFFFD)

// IOS return codes
enum {
    IOS_IPC_SUCCESS = 0,
    IOS_IPC_EACCES  = -1,
    IOS_IPC_EEXIST  = -2,
    IOS_IPC_EINVAL  = -4,
    IOS_IPC_EMAX    = -5,
    IOS_IPC_ENOENT  = -6,
    IOS_IPC_ENOMEM  = -22,

    ISFS_EINVAL    = -101,
    ISFS_EACCES    = -102,
    ISFS_ECORRUPT  = -103,
    ISFS_EEXIST    = -105,
    ISFS_ENOENT    = -106,
    ISFS_EMFILE    = -107,
    ISFS_ENOSPC    = -108,
    ISFS_EIO       = -114,
    ISFS_ENOTEMPTY = -115,
};

// An ioctlv argument vector
typedef struct {
    uint32_t addr;  // guest EA of the buffer
    uint32_t size;  // byte length
} IosIoVector;

#define IOS_IOCTLV_MAX_VECTORS 16

// A /dev/* device.
typedef struct IosDevice {
    const char *name;
    int32_t (*open)(const char *path, int32_t mode);
    void    (*close)(int32_t fd);
    int32_t (*ioctl)(int32_t fd, uint32_t request,
                     uint32_t in_ea, uint32_t in_len,
                     uint32_t io_ea, uint32_t io_len);
    int32_t (*ioctlv)(int32_t fd, uint32_t request,
                      uint32_t in_count, uint32_t io_count,
                      const IosIoVector *vectors);
} IosDevice;

// Register the inbuilt device stubs
void ios_ipc_init(void);

void ios_ipc_set_wide(bool wide);

void ios_ipc_shutdown(void);

// Attach a disc image for /dev/di to loop its reads back over.
void ios_ipc_mount_disc(Disc *disc);

int32_t ios_ipc_read_nand(const char *path, void *dst, uint32_t length);

// Verify the mounted title has a data directory on NAND.
void ios_ipc_prepare_title_data(void);

// Mount SLCCMPT read-only and retain it as the preferred FS/ES data backing.
void ios_ipc_vwii_nand_spike(void);

bool ios_ipc_vwii_nand_available(void);
bool ios_ipc_vwii_nand_selftest(void);

uint32_t ios_ipc_vwii_nand_head(const char *path, uint8_t *out, uint32_t size);
uint8_t *ios_ipc_vwii_nand_load(const char *path, uint32_t limit, uint32_t *size);

// Service one guest-resident IPC command block at effective address `cmd_block_ea`.
int32_t ios_ipc_dispatch(uint32_t cmd_block_ea);

// The command block currently being serviced by ios_ipc_dispatch.
uint32_t ios_ipc_current_block(void);

// Drive time-based IOS work.
void ios_ipc_update(void);

typedef enum {
    IOS_IPC_SELFTEST_PASS,
    IOS_IPC_SELFTEST_FAIL,
} IosIpcSelfTestResult;

IosIpcSelfTestResult ios_ipc_selftest(void);

#endif  // RISTRETTO_IOS_IOS_IPC_H
