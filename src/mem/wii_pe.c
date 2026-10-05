// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "mem/wii_pe.h"

enum {
    PI_PE_TOKEN = 0x00000200u,
    PI_PE_FINISH = 0x00000400u,
    BP_SET_DRAW_DONE = 0x45u,
    BP_PE_TOKEN = 0x47u,
    BP_PE_TOKEN_INT = 0x48u,
    PE_CONTROL_TOKEN_ENABLE = 1u << 0,
    PE_CONTROL_FINISH_ENABLE = 1u << 1,
    PE_CONTROL_TOKEN_ACK = 1u << 2,
    PE_CONTROL_FINISH_ACK = 1u << 3,
};

static struct {
    uint16_t control;
    uint16_t token;
    bool token_pending;
    bool finish_pending;
    uint32_t token_commands;
    uint32_t token_interrupts;
    uint32_t finish_interrupts;
} s_pe;

void wii_pe_reset(void) {
    s_pe.control = 0;
    s_pe.token = 0;
    s_pe.token_pending = false;
    s_pe.finish_pending = false;
    s_pe.token_commands = 0;
    s_pe.token_interrupts = 0;
    s_pe.finish_interrupts = 0;
}

void wii_pe_write(uint32_t offset, uint32_t value, uint32_t size) {
    (void)size;
    if (offset != WII_PE_CONTROL)
        return;

    const uint16_t write = (uint16_t)value;
    if (write & PE_CONTROL_TOKEN_ACK)
        s_pe.token_pending = false;
    if (write & PE_CONTROL_FINISH_ACK)
        s_pe.finish_pending = false;
    s_pe.control = write & (PE_CONTROL_TOKEN_ENABLE | PE_CONTROL_FINISH_ENABLE);
}

uint32_t wii_pe_read(uint32_t offset, uint32_t size) {
    (void)size;
    if (offset == WII_PE_CONTROL)
        return s_pe.control;
    if (offset == WII_PE_TOKEN)
        return s_pe.token;
    return 0;
}

void wii_pe_notify_bp(uint8_t command, uint32_t value) {
    switch (command) {
    case BP_PE_TOKEN:
        ++s_pe.token_commands;
        s_pe.token = (uint16_t)value;
        break;
    case BP_PE_TOKEN_INT:
        ++s_pe.token_commands;
        ++s_pe.token_interrupts;
        s_pe.token = (uint16_t)value;
        s_pe.token_pending = true;
        break;
    case BP_SET_DRAW_DONE:
        if ((value & 0xFFu) == 2u) {
            ++s_pe.finish_interrupts;
            s_pe.finish_pending = true;
        }
        break;
    default:
        break;
    }
}

uint32_t wii_pe_irq_cause(void) {
    uint32_t cause = 0;
    if (s_pe.token_pending && (s_pe.control & PE_CONTROL_TOKEN_ENABLE))
        cause |= PI_PE_TOKEN;
    if (s_pe.finish_pending && (s_pe.control & PE_CONTROL_FINISH_ENABLE))
        cause |= PI_PE_FINISH;
    return cause;
}

WiiPeStats wii_pe_stats(void) {
    return (WiiPeStats){
        .token_commands = s_pe.token_commands,
        .token_interrupts = s_pe.token_interrupts,
        .finish_interrupts = s_pe.finish_interrupts,
        .token = s_pe.token,
    };
}

bool wii_pe_selftest(void) {
    wii_pe_reset();
    wii_pe_notify_bp(BP_PE_TOKEN_INT, 0x2468u);
    if (wii_pe_irq_cause() != 0 || wii_pe_read(WII_PE_TOKEN, 2) != 0x2468u)
        return false;

    wii_pe_write(WII_PE_CONTROL, PE_CONTROL_TOKEN_ENABLE, 2);
    if (wii_pe_irq_cause() != PI_PE_TOKEN)
        return false;
    wii_pe_write(WII_PE_CONTROL, PE_CONTROL_TOKEN_ENABLE | PE_CONTROL_TOKEN_ACK, 2);
    if (wii_pe_irq_cause() != 0)
        return false;

    wii_pe_notify_bp(BP_SET_DRAW_DONE, 2);
    wii_pe_write(WII_PE_CONTROL, PE_CONTROL_FINISH_ENABLE, 2);
    if (wii_pe_irq_cause() != PI_PE_FINISH)
        return false;
    wii_pe_write(WII_PE_CONTROL, PE_CONTROL_FINISH_ENABLE | PE_CONTROL_FINISH_ACK, 2);
    return wii_pe_irq_cause() == 0;
}
