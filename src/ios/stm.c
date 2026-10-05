// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ios/stm.h"

#include "mem/wii_memory.h"
#include "mem/wii_mmio.h"

enum {
    STM_IOCTL_HOTRESET        = 0x2001u,
    STM_IOCTL_HOTRESET_FOR_PD = 0x2002u,
    STM_IOCTL_SHUTDOWN        = 0x2003u,
    STM_IOCTL_IDLE            = 0x2004u,
    STM_IOCTL_WAKEUP          = 0x2005u,
    STM_IOCTL_GET_IDLEMODE    = 0x3001u,
    STM_IOCTL_RELEASE_EH      = 0x3002u,
    STM_IOCTL_READ_DDR_REG    = 0x4001u,
    STM_IOCTL_READ_DDR_REG2   = 0x4002u,
    STM_IOCTL_VIDIMMING       = 0x5001u,
    STM_IOCTL_LED_FLASH       = 0x6001u,
    STM_IOCTL_LED_MODE        = 0x6002u,
    STM_IOCTL_READ_VERSION    = 0x7001u,
    STM_IOCTL_WRITE_DMCU      = 0x8001u,
    STM_IOCTL_EVENTHOOK       = 0x1000u,
};

static struct {
    bool held;
    uint32_t block;
    uint32_t output;
} s_eventhook;

void stm_reset(void) {
    s_eventhook.held = false;
}

static void stm_eventhook_complete(uint32_t event) {
    if (!s_eventhook.held)
        return;
    wii_write_u32(s_eventhook.output, event);
    wii_write_u32(s_eventhook.block + 0x04, IOS_IPC_SUCCESS);
    s_eventhook.held = false;
    wii_mmio_ipc_post_reply(s_eventhook.block);
}

static int32_t stm_ioctl(int32_t fd, uint32_t request,
                         uint32_t in_ea, uint32_t in_len,
                         uint32_t io_ea, uint32_t io_len) {
    (void)fd;
    (void)in_ea;
    (void)in_len;
    (void)io_ea;
    (void)io_len;

    switch (request) {
    case STM_IOCTL_HOTRESET:
    case STM_IOCTL_HOTRESET_FOR_PD:
    case STM_IOCTL_SHUTDOWN:
    case STM_IOCTL_IDLE:
    case STM_IOCTL_WAKEUP:
    case STM_IOCTL_GET_IDLEMODE:
    case STM_IOCTL_READ_DDR_REG:
    case STM_IOCTL_READ_DDR_REG2:
    case STM_IOCTL_VIDIMMING:
    case STM_IOCTL_LED_FLASH:
    case STM_IOCTL_LED_MODE:
    case STM_IOCTL_READ_VERSION:
    case STM_IOCTL_WRITE_DMCU:
        return IOS_IPC_SUCCESS;
    case STM_IOCTL_RELEASE_EH:
        if (!s_eventhook.held)
            return IOS_IPC_ENOENT;
        stm_eventhook_complete(0);
        return IOS_IPC_SUCCESS;
    default:
        return IOS_IPC_EINVAL;
    }
}

static void stm_eventhook_close(int32_t fd) {
    (void)fd;
    s_eventhook.held = false;
}

static int32_t stm_eventhook_ioctl(int32_t fd, uint32_t request,
                                   uint32_t in_ea, uint32_t in_len,
                                   uint32_t io_ea, uint32_t io_len) {
    (void)fd;
    (void)in_ea;
    (void)in_len;
    if (request != STM_IOCTL_EVENTHOOK || io_len < 4 || !wii_mem_range(io_ea, 4))
        return IOS_IPC_EINVAL;
    if (s_eventhook.held)
        return IOS_IPC_EEXIST;

    s_eventhook.held = true;
    s_eventhook.block = ios_ipc_current_block();
    s_eventhook.output = io_ea;
    return IOS_IPC_ASYNC;
}

static const IosDevice s_device = {
    "/dev/stm/immediate", NULL, NULL, stm_ioctl, NULL,
};

static const IosDevice s_eventhook_device = {
    "/dev/stm/eventhook", NULL, stm_eventhook_close, stm_eventhook_ioctl, NULL,
};

const IosDevice *stm_immediate_device(void) {
    return &s_device;
}

const IosDevice *stm_eventhook_device(void) {
    return &s_eventhook_device;
}
