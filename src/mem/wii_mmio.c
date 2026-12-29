// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "mem/wii_mmio.h"

#include "audio/wii_audio.h"
#include "cpu/guest_clock.h"
#include "ios/ios_ipc.h"
#include "mem/wii_cp.h"
#include "mem/wii_exi.h"
#include "mem/wii_memory.h"
#include "mem/wii_pe.h"
#include "mem/wii_si.h"
#include "mem/wii_vi.h"

#include <string.h>

// Completed IOS command blocks waiting to be presented.
#define IPC_REPLY_QUEUE_CAP 32u
#define IPC_REPLY_CYCLES (2700u * GUEST_CLOCK_TB_DIVISOR)

#define IOS_START_CYCLES (2600000u * GUEST_CLOCK_TB_DIVISOR)
#define ACKNOWLEDGEMENT  0u
#define IPC_COMMAND_REPLY 8u

static struct {
    uint32_t block;
    uint64_t due;
} s_reply_queue[IPC_REPLY_QUEUE_CAP];
static uint32_t s_reply_head;
static uint32_t s_reply_count;

// Captured write-gather stream.
#define WGP_CAP 0x10000u
static uint8_t  s_wgp[WGP_CAP];
static uint32_t s_wgp_len;
static uint64_t s_wgp_bytes_written;
static uint32_t s_wgp_bytes_dropped;

// Latched Hollywood IPC mailbox state.
static uint32_t s_ipc_msg;
static uint32_t s_ipc_arm_msg;
static uint32_t s_ipc_status;
static uint32_t s_ipc_interrupt_enable;
static WiiIpcStats s_ipc_stats;
static uint32_t s_pi_int_mask;

static uint32_t pi_int_cause(void) {
    uint32_t cause = 0;
    if (wii_si_irq_pending()) cause |= WII_MMIO_PI_SI;
    if (wii_exi_irq_pending()) cause |= WII_MMIO_PI_EXI;
    if (wii_audio_ai_irq_pending()) cause |= WII_MMIO_PI_AI;
    if (wii_audio_dsp_irq_pending()) cause |= WII_MMIO_PI_DSP;
    if (wii_vi_irq_pending()) cause |= WII_MMIO_PI_VI;
    if (wii_cp_irq_pending()) cause |= WII_MMIO_PI_CP;
    cause |= wii_pe_irq_cause();
    if (((s_ipc_status & WII_MMIO_IPC_CTRL_Y1) &&
         (s_ipc_interrupt_enable & WII_MMIO_IPC_CTRL_IY1)) ||
        ((s_ipc_status & WII_MMIO_IPC_CTRL_Y2) &&
         (s_ipc_interrupt_enable & WII_MMIO_IPC_CTRL_IY2)))
        cause |= WII_MMIO_PI_IPC;
    return cause;
}

static void ipc_reply_drain(void) {
    if (s_reply_count == 0 || (s_ipc_status & WII_MMIO_IPC_CTRL_Y1))
        return;
    if (guest_clock_cycles() < s_reply_queue[s_reply_head].due) {
        guest_clock_set_ipc_reply(s_reply_queue[s_reply_head].due);
        return;
    }
    const uint32_t block = s_reply_queue[s_reply_head].block;
    s_reply_head = (s_reply_head + 1u) % IPC_REPLY_QUEUE_CAP;
    --s_reply_count;
    if (block == ACKNOWLEDGEMENT) {
        s_ipc_status |= WII_MMIO_IPC_CTRL_Y2;
        return;
    }
    s_ipc_arm_msg = block;
    s_ipc_status |= WII_MMIO_IPC_CTRL_Y1;
    s_ipc_stats.replies++;
}

static void ipc_reply_enqueue(uint32_t block, uint32_t delay) {
    if (s_reply_count >= IPC_REPLY_QUEUE_CAP)
        return;  // guest is not draining; drop rather than corrupt the ring
    if (block != ACKNOWLEDGEMENT) {
        wii_write_u32(block + 0x08u, wii_read_u32(block));
        wii_write_u32(block, IPC_COMMAND_REPLY);
    }
    uint32_t tail = (s_reply_head + s_reply_count) % IPC_REPLY_QUEUE_CAP;
    s_reply_queue[tail].block = block;
    s_reply_queue[tail].due = guest_clock_cycles() + delay;
    ++s_reply_count;
}

void wii_mmio_ipc_post_reply(uint32_t cmd_block_ea) {
    ipc_reply_enqueue(cmd_block_ea, 0);
    ipc_reply_drain();
}

void wii_mmio_ipc_update(void) {
    ipc_reply_drain();
}

bool wii_mmio_ipc_reply_free(void) {
    return !(s_ipc_status & WII_MMIO_IPC_CTRL_Y1) && s_reply_count == 0;
}

void wii_mmio_reset(void) {
    s_wgp_len = 0;
    s_wgp_bytes_written = 0;
    s_wgp_bytes_dropped = 0;
    s_ipc_msg = 0;
    s_ipc_arm_msg = 0;
    s_ipc_status = 0;
    s_ipc_interrupt_enable = 0;
    memset(&s_ipc_stats, 0, sizeof s_ipc_stats);
    s_reply_head = 0;
    s_reply_count = 0;
    s_pi_int_mask = 0;
    wii_audio_reset();
    wii_cp_reset();
    wii_exi_reset();
    wii_pe_reset();
    wii_si_reset();
    wii_vi_reset();
}

void wii_mmio_wgp_write(const uint8_t *bytes, uint32_t len) {
    const uint32_t room = WGP_CAP - s_wgp_len;
    const uint32_t kept = len < room ? len : room;
    memcpy(s_wgp + s_wgp_len, bytes, kept);
    s_wgp_len += kept;
    s_wgp_bytes_written += len;
    s_wgp_bytes_dropped += len - kept;
    wii_cp_gather(bytes, len);
}

static void wgp_append(uint64_t value, uint32_t size) {
    uint8_t bytes[sizeof(value)];
    if (size > sizeof(bytes)) {
        s_wgp_bytes_dropped += size;
        return;
    }
    for (uint32_t i = 0; i < size; ++i)
        bytes[i] = (uint8_t)(value >> ((size - 1 - i) * 8));
    wii_mmio_wgp_write(bytes, size);
}

void wii_mmio_write(uint32_t ea, uint64_t value, uint32_t size) {
    if (wii_ea_is_wgp(ea)) {
        wgp_append(value, size);
        return;
    }
    if (wii_ea_is_vi(ea)) {
        wii_vi_write(ea - WII_VI_BASE, (uint32_t)value, size);
        return;
    }
    if (wii_cp_is_mmio(ea)) {
        wii_cp_write(ea, (uint32_t)value, size);
        return;
    }
    if (wii_ea_is_pe(ea)) {
        wii_pe_write(ea - WII_PE_BASE, (uint32_t)value, size);
        return;
    }
    if (wii_audio_is_mmio(ea)) {
        wii_audio_write(ea, (uint32_t)value, size);
        return;
    }
    if (wii_exi_is_mmio(ea)) {
        wii_exi_write(ea, (uint32_t)value, size);
        return;
    }
    if (wii_si_is_mmio(ea)) {
        wii_si_write(ea, (uint32_t)value, size);
        return;
    }
    switch (ea) {
    case WII_MMIO_PI_INTMR:
        s_pi_int_mask = (uint32_t)value;
        return;
    case WII_MMIO_IPC_PPCMSG:
        s_ipc_msg = (uint32_t)value;
        return;
    case WII_MMIO_IPC_PPCCTRL:
        s_ipc_interrupt_enable = (uint32_t)value &
                                 (WII_MMIO_IPC_CTRL_IY1 | WII_MMIO_IPC_CTRL_IY2);
        if ((value & WII_MMIO_IPC_CTRL_Y1) && s_ipc_arm_msg != 0) {
            s_ipc_arm_msg = 0;
            s_ipc_status &= ~WII_MMIO_IPC_CTRL_Y1;
            s_ipc_stats.acknowledgements++;
            ipc_reply_drain();
        }
        if (value & WII_MMIO_IPC_CTRL_Y2)
            s_ipc_status &= ~WII_MMIO_IPC_CTRL_Y2;
        if (value & WII_MMIO_IPC_CTRL_X1) {
            int32_t rc = ios_ipc_dispatch(s_ipc_msg);
            s_ipc_stats.requests++;
            s_ipc_status |= WII_MMIO_IPC_CTRL_Y2;
            if (rc == IOS_IPC_RESTART) {
                s_reply_count = 0;
                s_ipc_arm_msg = 0;
                s_ipc_status &= ~WII_MMIO_IPC_CTRL_Y1;
                ipc_reply_enqueue(ACKNOWLEDGEMENT, IOS_START_CYCLES);
                ipc_reply_drain();
            } else if (rc != IOS_IPC_ASYNC) {
                ipc_reply_enqueue(s_ipc_msg, IPC_REPLY_CYCLES);
                ipc_reply_drain();
            }
        }
        return;
    default:
        return;   // unmodelled register
    }
}

uint32_t wii_mmio_read(uint32_t ea, uint32_t size) {
    if (wii_ea_is_vi(ea))
        return wii_vi_read(ea - WII_VI_BASE, size);
    if (wii_cp_is_mmio(ea))
        return wii_cp_read(ea, size);
    if (wii_ea_is_pe(ea))
        return wii_pe_read(ea - WII_PE_BASE, size);
    if (wii_audio_is_mmio(ea))
        return wii_audio_read(ea, size);
    if (wii_exi_is_mmio(ea))
        return wii_exi_read(ea, size);
    if (wii_si_is_mmio(ea))
        return wii_si_read(ea, size);
    if (ea == WII_MMIO_PI_INTSR)
        return pi_int_cause();
    if (ea == WII_MMIO_PI_INTMR)
        return s_pi_int_mask;
    if (ea == WII_MMIO_IPC_PPCMSG)
        return s_ipc_msg;
    if (ea == WII_MMIO_IPC_PPCCTRL)
        return s_ipc_status | s_ipc_interrupt_enable;
    if (ea == WII_MMIO_IPC_ARMMSG)
        return s_ipc_arm_msg;
    return 0;
}

uint32_t wii_mmio_irq_cause(void) {
    return pi_int_cause();
}

bool wii_mmio_irq_pending(void) {
    return (wii_mmio_irq_cause() & s_pi_int_mask) != 0;
}

const uint8_t *wii_mmio_wgp_data(uint32_t *len) {
    if (len)
        *len = s_wgp_len;
    return s_wgp;
}

WiiWgpStats wii_mmio_wgp_stats(void) {
    return (WiiWgpStats){
        .bytes_written = s_wgp_bytes_written,
        .bytes_captured = s_wgp_len,
        .bytes_dropped = s_wgp_bytes_dropped,
    };
}

WiiIpcStats wii_mmio_ipc_stats(void) {
    return s_ipc_stats;
}

bool wii_mmio_selftest(void) {
    wii_mmio_reset();
    wii_mmio_write(WII_MMIO_WGP_EA, 0x11223344u, 4);
    wii_mmio_write(WII_MMIO_WGP_EA, 0xAABBu, 2);

    uint32_t captured = 0;
    const uint8_t *data = wii_mmio_wgp_data(&captured);
    WiiWgpStats stats = wii_mmio_wgp_stats();
    bool ok = captured == 6 && stats.bytes_written == 6 &&
              stats.bytes_captured == 6 && stats.bytes_dropped == 0 &&
              memcmp(data, "\x11\x22\x33\x44\xAA\xBB", 6) == 0;

    wii_mmio_reset();

    if (!wii_pe_selftest())
        return false;
    wii_pe_reset();

    wii_mmio_write(WII_AI_WII_BASE + 8u, 0x12345678u, 4);
    if (wii_mmio_read(WII_AI_SAMPLE_COUNTER, 4) != 0x12345678u) {
        wii_mmio_reset();
        return false;
    }
    wii_mmio_reset();

    uint32_t di0 = (1u << 28) | (240u << 16);
    wii_mmio_write(WII_VI_BASE + WII_VI_DISPLAY_INT_0, di0, 4);
    wii_mmio_write(WII_MMIO_PI_INTMR, WII_MMIO_PI_VI, 4);
    wii_vi_next_field();
    if (!(wii_mmio_read(WII_MMIO_PI_INTSR, 4) & WII_MMIO_PI_VI) ||
        !wii_mmio_irq_pending()) {
        wii_mmio_reset();
        return false;
    }
    wii_mmio_reset();

    const uint32_t ipc_int_en = WII_MMIO_IPC_CTRL_IY1 | WII_MMIO_IPC_CTRL_IY2;
    wii_mmio_write(WII_MMIO_IPC_PPCCTRL, ipc_int_en, 4);
    wii_mmio_write(WII_MMIO_PI_INTMR, WII_MMIO_PI_IPC, 4);
    wii_write_u32(0x90000000u, 2u);
    wii_write_u32(0x90000008u, 7u);
    wii_mmio_write(WII_MMIO_IPC_PPCMSG, 0x90000000u, 4);
    wii_mmio_write(WII_MMIO_IPC_PPCCTRL, ipc_int_en | WII_MMIO_IPC_CTRL_X1, 4);

    if (wii_mmio_read(WII_MMIO_IPC_PPCCTRL, 4) & WII_MMIO_IPC_CTRL_Y1) {
        wii_mmio_reset();
        return false;
    }
    guest_clock_advance(IPC_REPLY_CYCLES);

    WiiIpcStats ipc = wii_mmio_ipc_stats();
    if (wii_mmio_read(WII_MMIO_IPC_ARMMSG, 4) != 0x90000000u ||
        wii_read_u32(0x90000000u) != IPC_COMMAND_REPLY || wii_read_u32(0x90000008u) != 2u ||
        !(wii_mmio_read(WII_MMIO_IPC_PPCCTRL, 4) & WII_MMIO_IPC_CTRL_Y1) ||
        !(wii_mmio_read(WII_MMIO_IPC_PPCCTRL, 4) & WII_MMIO_IPC_CTRL_Y2) ||
        !(wii_mmio_read(WII_MMIO_PI_INTSR, 4) & WII_MMIO_PI_IPC) ||
        !wii_mmio_irq_pending() || ipc.requests != 1 || ipc.replies != 1) {
        wii_mmio_reset();
        return false;
    }

    wii_mmio_write(WII_MMIO_IPC_PPCCTRL, ipc_int_en | WII_MMIO_IPC_CTRL_Y2, 4);
    if ((wii_mmio_read(WII_MMIO_IPC_PPCCTRL, 4) & WII_MMIO_IPC_CTRL_Y2) ||
        !(wii_mmio_read(WII_MMIO_IPC_PPCCTRL, 4) & WII_MMIO_IPC_CTRL_Y1) ||
        !wii_mmio_irq_pending()) {
        wii_mmio_reset();
        return false;
    }

    wii_mmio_write(WII_MMIO_IPC_PPCCTRL, ipc_int_en | WII_MMIO_IPC_CTRL_Y1, 4);
    ipc = wii_mmio_ipc_stats();
    if (wii_mmio_irq_pending() || ipc.acknowledgements != 1 ||
        (wii_mmio_read(WII_MMIO_IPC_PPCCTRL, 4) & WII_MMIO_IPC_CTRL_Y1)) {
        wii_mmio_reset();
        return false;
    }

    wii_mmio_ipc_post_reply(0x90000100u);
    wii_mmio_ipc_post_reply(0x90000200u);

    if (wii_mmio_read(WII_MMIO_IPC_ARMMSG, 4) != 0x90000100u ||
        wii_mmio_ipc_reply_free()) {
        wii_mmio_reset();
        return false;
    }
    wii_mmio_write(WII_MMIO_IPC_PPCCTRL, ipc_int_en | WII_MMIO_IPC_CTRL_Y1, 4);
    if (wii_mmio_read(WII_MMIO_IPC_ARMMSG, 4) != 0x90000200u) {
        wii_mmio_reset();
        return false;
    }

    wii_mmio_reset();
    return ok;
}
