// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "mem/wii_exi.h"

#include "mem/wii_memory.h"

#include <coreinit/time.h>
#include <string.h>

#include <whb/log.h>

#define EXI_CHANNELS 3u
#define EXI_STRIDE   0x14u

#define CSR_EXIINTMASK 0x0001u
#define CSR_EXIINT     0x0002u
#define CSR_TCINTMASK  0x0004u
#define CSR_TCINT      0x0008u
#define CSR_CLK        0x0070u
#define CSR_SELECT     0x0380u
#define CSR_EXTINTMASK 0x0400u
#define CSR_EXTINT     0x0800u
#define CSR_ROMDIS     0x2000u
#define CSR_LATCHED    (CSR_EXIINTMASK | CSR_TCINTMASK | CSR_CLK | CSR_SELECT | \
                        CSR_EXTINTMASK | CSR_ROMDIS)
#define CSR_ACK        (CSR_EXIINT | CSR_TCINT | CSR_EXTINT)

#define CR_TSTART 0x01u
#define CR_DMA    0x02u
#define CR_WRITE  0x04u   // RW field: 0 read, 1 write, 2 read and write
#define CR_RDWR   0x08u

#define SELECT_SYSTEM  0x0080u
#define COMMAND_WRITE  0x80000000u
#define SRAM_BASE      0x800000u
#define SRAM_SIZE      0x44u
#define UART_DATA      0x800400u
#define WII_RTC_FLAGS  0x840020u

typedef struct {
    uint32_t csr, address, length, control, data;
} ExiChannel;

static ExiChannel s_channels[EXI_CHANNELS];
static uint32_t s_command, s_command_bytes, s_cursor;
static uint32_t s_counter_bias;
static uint8_t  s_rtc_flags;
static uint8_t  s_sram[SRAM_SIZE];
static char     s_uart_line[256];
static uint32_t s_uart_length;

bool wii_exi_is_mmio(uint32_t ea) {
    return (ea | 0x01000000u) - WII_EXI_BASE < WII_EXI_SIZE;
}

void wii_exi_set_counter_bias(uint32_t seconds) { s_counter_bias = seconds; }

void wii_exi_reset(void) {
    memset(s_channels, 0, sizeof s_channels);
    s_command = s_command_bytes = s_cursor = 0;
    s_rtc_flags = 0;
    s_uart_length = 0;
    memset(s_sram, 0, sizeof s_sram);
    s_sram[0x17] = 0x2Cu;
    s_sram[0x05] = 0x2Cu;
    s_sram[0x06] = 0xFFu;
    s_sram[0x07] = 0xD0u;
}

static void latch_clock(void) {
    // CafeOS and the Wii both count from 2000 in local time because.
    const uint32_t now = (uint32_t)OSTicksToSeconds(OSGetTime()) - s_counter_bias;
    for (uint32_t i = 0; i < 4u; ++i)
        s_sram[i] = (uint8_t)(now >> (24u - i * 8u));
}

static void uart_putc(uint8_t c) {
    if (c == '\r' || c == '\n' || s_uart_length == sizeof s_uart_line - 1u) {
        s_uart_line[s_uart_length] = '\0';
        if (s_uart_length)
            WHBLogPrintf("uart: %s", s_uart_line);
        s_uart_length = 0;
    }
    if (c >= 0x20u)
        s_uart_line[s_uart_length++] = (char)c;
}

static uint8_t system_transfer(uint8_t in) {
    if (s_command_bytes < 4u) {
        s_command = s_command << 8 | in;
        if (++s_command_bytes == 4u)
            latch_clock();
        return 0xFFu;
    }
    const bool write = (s_command & COMMAND_WRITE) != 0;
    const uint32_t address = (s_command & ~COMMAND_WRITE) >> 6;
    if (address - SRAM_BASE < SRAM_SIZE) {
        uint8_t *cell = &s_sram[(address - SRAM_BASE + s_cursor++) % SRAM_SIZE];
        if (write)
            *cell = in;
        return *cell;
    }
    if (address == UART_DATA) {
        if (write)
            uart_putc(in);
        return 0;
    }
    if (address == WII_RTC_FLAGS) {
        if (write)
            s_rtc_flags = in;
        return s_rtc_flags;
    }
    // TODO: The boot ROM's two fonts are not provided.
    return 0;
}

static uint8_t transfer(uint32_t channel, uint8_t in) {
    return channel == 0 && (s_channels[0].csr & CSR_SELECT) == SELECT_SYSTEM
               ? system_transfer(in) : 0;
}

static void start_transfer(uint32_t index) {
    ExiChannel *c = &s_channels[index];
    const bool reads = !(c->control & CR_WRITE);
    const bool writes = (c->control & (CR_WRITE | CR_RDWR)) != 0;
    if (c->control & CR_DMA) {
        for (uint32_t i = 0; i < c->length; ++i) {
            const uint8_t out = transfer(index, writes ? wii_read_u8(c->address + i) : 0);
            if (reads)
                wii_write_u8(c->address + i, out);
        }
    } else {
        const uint32_t count = ((c->control >> 4) & 3u) + 1u;
        uint32_t in = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t shift = 24u - i * 8u;
            in |= (uint32_t)transfer(index, writes ? (uint8_t)(c->data >> shift) : 0) << shift;
        }
        if (reads)
            c->data = in;
    }
    c->control &= ~CR_TSTART;
    c->csr |= CSR_TCINT;
}

void wii_exi_write(uint32_t ea, uint32_t value, uint32_t size) {
    if (size != 4)
        return;
    const uint32_t offset = (ea | 0x01000000u) - WII_EXI_BASE, index = offset / EXI_STRIDE;
    ExiChannel *c = &s_channels[index];
    switch (offset % EXI_STRIDE) {
    case 0x00:
        if (index == 0 && ((c->csr ^ value) & CSR_SELECT)) {
            s_command_bytes = 0;
            s_cursor = 0;
        }
        c->csr = (c->csr & CSR_ACK & ~value) | (value & CSR_LATCHED);
        break;
    case 0x04: c->address = value; break;
    case 0x08: c->length = value; break;
    case 0x0C:
        c->control = value;
        if (value & CR_TSTART)
            start_transfer(index);
        break;
    case 0x10: c->data = value; break;
    default: break;
    }
}

uint32_t wii_exi_read(uint32_t ea, uint32_t size) {
    const uint32_t offset = (ea | 0x01000000u) - WII_EXI_BASE;
    const ExiChannel *c = &s_channels[offset / EXI_STRIDE];
    uint32_t value = 0;
    switch (offset % EXI_STRIDE & ~3u) {
    case 0x00: value = c->csr; break;
    case 0x04: value = c->address; break;
    case 0x08: value = c->length; break;
    case 0x0C: value = c->control; break;
    case 0x10: value = c->data; break;
    default: break;
    }
    if (size == 2)
        return (offset & 2u) ? value & 0xFFFFu : value >> 16;
    if (size == 1)
        return (value >> (24u - (offset & 3u) * 8u)) & 0xFFu;
    return value;
}

bool wii_exi_irq_pending(void) {
    for (uint32_t i = 0; i < EXI_CHANNELS; ++i) {
        const uint32_t csr = s_channels[i].csr;
        if ((csr >> 1) & csr & (CSR_EXIINTMASK | CSR_TCINTMASK | CSR_EXTINTMASK))
            return true;
    }
    return false;
}

static uint32_t immediate(uint32_t control, uint32_t data) {
    wii_exi_write(WII_EXI_BASE + 0x10u, data, 4);
    wii_exi_write(WII_EXI_BASE + 0x0Cu, control | 0x30u | CR_TSTART, 4);
    return wii_exi_read(WII_EXI_BASE + 0x10u, 4);
}

static uint32_t system_read(uint32_t command) {
    wii_exi_write(WII_EXI_BASE, SELECT_SYSTEM | CSR_TCINT, 4);
    immediate(CR_WRITE, command);
    const uint32_t value = immediate(0, 0);
    wii_exi_write(WII_EXI_BASE, CSR_TCINT, 4);
    return value;
}

bool wii_exi_selftest(void) {
    const uint32_t bias = s_counter_bias;
    wii_exi_reset();
    wii_exi_set_counter_bias(0);
    const uint32_t now = system_read(0x20000000u);
    wii_exi_set_counter_bias(1000);
    const uint32_t biased = system_read(0x20000000u);
    wii_exi_set_counter_bias(bias);
    bool ok = now != 0 && now - biased >= 998u && now - biased <= 1000u;
    ok &= system_read(0x20000100u) == 0x002CFFD0u;

    wii_exi_write(WII_EXI_BASE, SELECT_SYSTEM | CSR_TCINT | CSR_TCINTMASK, 4);
    ok &= !wii_exi_irq_pending();
    immediate(CR_WRITE, 0);
    ok &= wii_exi_irq_pending() && !(wii_exi_read(WII_EXI_BASE + 0x0Cu, 4) & CR_TSTART);
    wii_exi_write(WII_EXI_BASE, CSR_TCINT, 4);
    ok &= !wii_exi_irq_pending();
    wii_exi_reset();
    return ok;
}
