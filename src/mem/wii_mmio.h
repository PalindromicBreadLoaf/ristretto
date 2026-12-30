// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_MEM_WII_MMIO_H
#define RISTRETTO_MEM_WII_MMIO_H

#include <stdbool.h>
#include <stdint.h>

// Wii memory-mapped hardware register routing.

// 0xCC.. is the GP/PE/PI + write-gather region
// 0xCD.. is the Hollywood IPC block.
#define WII_MMIO_HW_BASE   0xCC000000u
#define WII_MMIO_IPC_BASE  0xCD000000u

// Write gather pipe: every write lands at this one address and streams into the FIFO.
#define WII_MMIO_WGP_EA    0xCC008000u

#define WII_MMIO_PI_INTSR  0xCC003000u
#define WII_MMIO_PI_INTMR  0xCC003004u
#define WII_MMIO_PI_SI     0x00000008u
#define WII_MMIO_PI_EXI    0x00000010u
#define WII_MMIO_PI_AI     0x00000020u
#define WII_MMIO_PI_DSP    0x00000040u
#define WII_MMIO_PI_VI     0x00000100u
#define WII_MMIO_PI_PE_TOKEN  0x00000200u
#define WII_MMIO_PI_PE_FINISH 0x00000400u
#define WII_MMIO_PI_CP     0x00000800u
#define WII_MMIO_PI_IPC    0x00004000u

// Hollywood IPC registers the guest pokes to signal Starlet.
#define WII_MMIO_IPC_PPCMSG   0xCD000000u
#define WII_MMIO_IPC_PPCCTRL  0xCD000004u
#define WII_MMIO_IPC_ARMMSG   0xCD000008u
#define WII_MMIO_IPC_CTRL_X1  0x00000001u   // IOS request bit
#define WII_MMIO_IPC_CTRL_Y2  0x00000002u   // IOS request acknowledgement
#define WII_MMIO_IPC_CTRL_Y1  0x00000004u   // IOS reply pending
#define WII_MMIO_IPC_CTRL_IY1 0x00000010u   // IOS reply interrupt enable
#define WII_MMIO_IPC_CTRL_IY2 0x00000020u   // IOS request acknowledgement interrupt enable

typedef struct {
    uint64_t bytes_written;
    uint32_t bytes_captured;
    uint32_t bytes_dropped;
} WiiWgpStats;

typedef struct {
    uint32_t requests;
    uint32_t replies;
    uint32_t acknowledgements;
} WiiIpcStats;

static inline bool wii_ea_is_mmio(uint32_t ea) {
    uint32_t top = ea & 0xFF000000u;
    return top == WII_MMIO_HW_BASE || top == WII_MMIO_IPC_BASE;
}

static inline bool wii_ea_is_wgp(uint32_t ea) {
    return (ea & 0xFFFFFF00u) == (WII_MMIO_WGP_EA & 0xFFFFFF00u);
}

void wii_mmio_reset(void);

void     wii_mmio_write(uint32_t ea, uint64_t value, uint32_t size);
uint32_t wii_mmio_read(uint32_t ea, uint32_t size);

void wii_mmio_wgp_write(const uint8_t *bytes, uint32_t len);

extern uint32_t g_wii_pi_mask;

bool wii_mmio_irq_pending(void);
uint32_t wii_mmio_irq_cause(void);

void wii_mmio_ipc_update(void);

void wii_mmio_ipc_post_reply(uint32_t cmd_block_ea);
bool wii_mmio_ipc_reply_free(void);

// The diagnostic write-gather prefix captured since the last reset.
const uint8_t *wii_mmio_wgp_data(uint32_t *len);
WiiWgpStats wii_mmio_wgp_stats(void);
WiiIpcStats wii_mmio_ipc_stats(void);

bool wii_mmio_selftest(void);

#endif  // RISTRETTO_MEM_WII_MMIO_H
