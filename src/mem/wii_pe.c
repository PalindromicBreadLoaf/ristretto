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

#define LOAD(field)         __atomic_load_n(&s_pe.field, __ATOMIC_ACQUIRE)
#define STORE(field, value) __atomic_store_n(&s_pe.field, value, __ATOMIC_RELEASE)

static WiiEfbPeek s_efb_peek;

static struct {
    uint16_t control;
    uint16_t alpha_read;
    uint16_t token;
    bool token_pending;
    bool finish_pending;
} s_pe;

void wii_pe_reset(void) {
    s_pe.control = 0;
    s_pe.alpha_read = 0;
    s_pe.token = 0;
    s_pe.token_pending = false;
    s_pe.finish_pending = false;
}

void wii_pe_write(uint32_t offset, uint32_t value, uint32_t size) {
    (void)size;
    if (offset == WII_PE_ALPHA_READ)
        s_pe.alpha_read = value & 7u;
    if (offset != WII_PE_CONTROL)
        return;

    const uint16_t write = (uint16_t)value;
    if (write & PE_CONTROL_TOKEN_ACK)
        STORE(token_pending, false);
    if (write & PE_CONTROL_FINISH_ACK)
        STORE(finish_pending, false);
    s_pe.control = write & (PE_CONTROL_TOKEN_ENABLE | PE_CONTROL_FINISH_ENABLE);
}

uint32_t wii_pe_read(uint32_t offset, uint32_t size) {
    (void)size;
    if (offset == WII_PE_CONTROL)
        return s_pe.control;
    if (offset == WII_PE_TOKEN)
        return LOAD(token);
    if (offset == WII_PE_ALPHA_READ)
        return s_pe.alpha_read;
    return 0;
}

void wii_pe_set_efb_peek(WiiEfbPeek peek) {
    s_efb_peek = peek;
}

static uint32_t efb_word(uint32_t ea) {
    const uint32_t value = s_efb_peek ? s_efb_peek(ea) : 0;
    if (ea & 0x00400000u)
        return value;
    switch (s_pe.alpha_read & 3u) {
    case 0:  return value & 0x00FFFFFFu;
    case 1:  return value | 0xFF000000u;
    default: return value;
    }
}

uint64_t wii_pe_efb_read(uint32_t ea, uint32_t size) {
    if (size == 8)
        return (uint64_t)efb_word(ea) << 32 | efb_word(ea + 4u);
    return (efb_word(ea & ~3u) >> ((4u - size - (ea & 3u)) * 8u)) &
           (size == 4 ? 0xFFFFFFFFu : (1u << size * 8u) - 1u);
}

void wii_pe_notify_bp(uint8_t command, uint32_t value) {
    switch (command) {
    case BP_PE_TOKEN:
        STORE(token, (uint16_t)value);
        break;
    case BP_PE_TOKEN_INT:
        STORE(token, (uint16_t)value);
        STORE(token_pending, true);
        break;
    case BP_SET_DRAW_DONE:
        if ((value & 0xFFu) == 2u) STORE(finish_pending, true);
        break;
    default:
        break;
    }
}

uint32_t wii_pe_irq_cause(void) {
    uint32_t cause = 0;
    if (LOAD(token_pending) && (s_pe.control & PE_CONTROL_TOKEN_ENABLE))
        cause |= PI_PE_TOKEN;
    if (LOAD(finish_pending) && (s_pe.control & PE_CONTROL_FINISH_ENABLE))
        cause |= PI_PE_FINISH;
    return cause;
}

static uint32_t st_peek(uint32_t ea) {
    return ea;
}

static bool efb_selftest(void) {
    const WiiEfbPeek peek = s_efb_peek;
    s_efb_peek = st_peek;
    bool ok = wii_ea_is_efb(0xC8400000u) && !wii_ea_is_efb(0xCC008000u) && !wii_ea_is_efb(0xC0000000u);
    ok &= wii_pe_efb_read(0xC8401004u, 4) == 0xC8401004u && wii_pe_efb_read(0xC8401006u, 2) == 0x1004u;
    wii_pe_write(WII_PE_ALPHA_READ, 0, 2);
    ok &= wii_pe_efb_read(0xC8001004u, 4) == 0x00001004u;
    wii_pe_write(WII_PE_ALPHA_READ, 1, 2);
    ok &= wii_pe_efb_read(0xC8001004u, 4) == 0xFF001004u;
    s_efb_peek = peek;
    return ok;
}

bool wii_pe_selftest(void) {
    wii_pe_reset();
    if (!efb_selftest())
        return false;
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
