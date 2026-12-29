// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "mem/wii_vi.h"

#include "cpu/guest_clock.h"
#include "mem/wii_mmio.h"

#include <string.h>

static uint8_t s_regs[WII_VI_SIZE];

static uint32_t s_half_line;
static uint32_t s_half_line_cycles;
static uint64_t s_field_count;
static uint64_t s_last_cycles;

static uint16_t rd16(uint32_t off) {
    return (uint16_t)((s_regs[off] << 8) | s_regs[off + 1]);
}

static void wr16(uint32_t off, uint16_t v) {
    s_regs[off]     = (uint8_t)(v >> 8);
    s_regs[off + 1] = (uint8_t)v;
}

static uint32_t rd32(uint32_t off) {
    return ((uint32_t)rd16(off) << 16) | rd16(off + 2);
}

static void wr32(uint32_t off, uint32_t v) {
    wr16(off, (uint16_t)(v >> 16));
    wr16(off + 2, (uint16_t)v);
}

// FB-info register
static uint32_t fb_xfb_addr(uint32_t off) {
    uint32_t v   = rd32(off);
    uint32_t fbb = v & 0x00FFFFFFu;
    bool     poff = (rd32(WII_VI_FB_LEFT_TOP_HI) >> 28) & 1u;
    return poff ? (fbb << 5) : fbb;
}

static void fb_apply_clrpoff(uint32_t off) {
    uint32_t v = rd32(off);
    if (off == WII_VI_FB_LEFT_TOP_HI && (v & 0x80000000u))
        wr32(WII_VI_FB_LEFT_TOP_HI, v & ~(1u << 28));
}

// Display interrupt register
static uint32_t di_off(uint32_t i)     { return WII_VI_DISPLAY_INT_0 + i * 4u; }
static uint32_t di_vct(uint32_t v)     { return (v >> 16) & 0x7FFu; }
static bool     di_mask(uint32_t v)    { return (v >> 28) & 1u; }
static bool     di_int(uint32_t v)     { return (v >> 31) & 1u; }
static uint32_t di_hct(uint32_t v)     { return v & 0x7FFu; }

static uint32_t half_line_width(void) {
    const uint32_t width = rd16(WII_VI_HORIZONTAL_TIMING + 2u) & 0x1FFu;
    return width ? width : 429u;
}

static uint32_t cycles_per_half_line(void) {
    const uint32_t sample_hz = (rd16(WII_VI_CLOCK) & 1u) ? 54000000u : 27000000u;
    return half_line_width() * (uint32_t)(2u * (uint64_t)GUEST_CLOCK_CPU_HZ / sample_hz);
}

static uint32_t half_lines_in_field(bool top) {
    const uint32_t timing = rd16(WII_VI_VERTICAL_TIMING);
    const uint32_t blank = rd32(top ? WII_VI_BLANK_ODD : WII_VI_BLANK_EVEN);
    const uint32_t lines = 3u * (timing & 0xFu) + 2u * ((timing >> 4) & 0x3FFu) +
                           (blank & 0x3FFu) + ((blank >> 16) & 0x3FFu);
    return lines >= 100u ? lines : 525u;
}

bool wii_vi_field_is_top(void) { return s_half_line < half_lines_in_field(true); }

void wii_vi_reset(void) {
    memset(s_regs, 0, sizeof(s_regs));
    s_half_line = 0;
    s_half_line_cycles = 0;
    s_field_count = 0;
    s_last_cycles = guest_clock_cycles();
    wr16(WII_VI_VERTICAL_TIMING, 6u);
    wr16(WII_VI_CONTROL, 1u);
    wr32(WII_VI_HORIZONTAL_TIMING, 71u << 24 | 105u << 16 | 429u);
    wr32(WII_VI_BLANK_ODD, 5u << 16 | 502u);
    wr32(WII_VI_BLANK_EVEN, 4u << 16 | 503u);
    wr32(WII_VI_DISPLAY_INT_0, (1u << 28) | (263u << 16) | 430u);
    wr32(WII_VI_DISPLAY_INT_1, (1u << 28) | (1u << 16) | 1u);
}

void wii_vi_write(uint32_t offset, uint32_t value, uint32_t size) {
    if (offset >= WII_VI_SIZE)
        return;
    switch (size) {
    case 1:
        s_regs[offset] = (uint8_t)value;
        break;
    case 2:
        wr16(offset, (uint16_t)value);
        break;
    case 4:
    default:
        wr32(offset, value);
        break;
    }

    if (offset == WII_VI_FB_LEFT_TOP_HI)
        fb_apply_clrpoff(WII_VI_FB_LEFT_TOP_HI);
}

uint32_t wii_vi_read(uint32_t offset, uint32_t size) {
    if (offset >= WII_VI_SIZE)
        return 0;
    if (offset >= WII_VI_VERTICAL_BEAM_POS && offset < WII_VI_DISPLAY_INT_0) {
        wii_vi_update();
        const uint32_t width = half_line_width();
        const uint32_t sample = s_half_line_cycles * width / cycles_per_half_line();
        wr16(WII_VI_VERTICAL_BEAM_POS, (uint16_t)(1u + s_half_line / 2u));
        wr16(WII_VI_HORIZONTAL_BEAM, (uint16_t)(1u + sample + (s_half_line & 1u) * width));
    }
    switch (size) {
    case 1:  return s_regs[offset];
    case 2:  return rd16(offset);
    case 4:
    default: return rd32(offset);
    }
}

uint32_t wii_vi_xfb_top(void)    { return fb_xfb_addr(WII_VI_FB_LEFT_TOP_HI); }
uint32_t wii_vi_xfb_bottom(void) { return fb_xfb_addr(WII_VI_FB_LEFT_BOTTOM_HI); }

uint32_t wii_vi_current_xfb(void) {
    if (!wii_vi_field_is_top()) {
        uint32_t bottom = wii_vi_xfb_bottom();
        if (bottom)
            return bottom;
    }
    return wii_vi_xfb_top();
}

uint32_t wii_vi_active_lines(void) {
    const uint32_t lines = (rd16(WII_VI_VERTICAL_TIMING) >> 4) & 0x3FFu;
    return lines > 300u ? lines : lines * 2u;
}

static void enter_next_half_line(void) {
    const uint32_t top = half_lines_in_field(true);
    ++s_half_line;
    if (s_half_line == top)
        ++s_field_count;
    if (s_half_line >= top + half_lines_in_field(false)) {
        s_half_line = 0;
        ++s_field_count;
    }

    const uint32_t line = 1u + s_half_line / 2u, width = half_line_width();
    for (uint32_t i = 0; i < WII_VI_NUM_DISPLAY_INT; ++i) {
        const uint32_t v = rd32(di_off(i));
        if (di_vct(v) == line && (di_hct(v) > width) == ((s_half_line & 1u) != 0))
            wr32(di_off(i), v | (1u << 31));
    }
}

void wii_vi_next_field(void) {
    const uint64_t field = s_field_count;
    while (s_field_count == field)
        enter_next_half_line();
}

void wii_vi_update(void) {
    const uint64_t now = guest_clock_cycles();
    uint64_t elapsed = now - s_last_cycles + s_half_line_cycles;
    s_last_cycles = now;
    const uint32_t length = cycles_per_half_line();
    while (elapsed >= length) {
        elapsed -= length;
        enter_next_half_line();
    }
    s_half_line_cycles = (uint32_t)elapsed;
}

bool wii_vi_irq_pending(void) {
    for (uint32_t i = 0; i < WII_VI_NUM_DISPLAY_INT; ++i) {
        uint32_t v = rd32(di_off(i));
        if (di_int(v) && di_mask(v))
            return true;
    }
    return false;
}

uint64_t wii_vi_field_count(void) { return s_field_count; }

bool wii_vi_selftest(void) {
    bool ok = true;

    // Drive through the MMIO router the way translated guest stores will.
    wii_mmio_reset();

    // NTSC 640x480 XFB at physical 0x00300000
    uint32_t fb_top = (0x00300000u >> 5) | (1u << 28);
    wii_mmio_write(WII_VI_BASE + WII_VI_FB_LEFT_TOP_HI, fb_top, 4);
    if (wii_vi_xfb_top() != 0x00300000u) {
        ok = false;  // POFF address derivation wrong
    }
    if (wii_vi_current_xfb() != 0x00300000u) {
        ok = false;  // top field should scan the top XFB
    }

    wii_vi_write(WII_VI_FB_LEFT_BOTTOM_HI, 0x00301E00u >> 5, 4);
    if (wii_vi_xfb_bottom() != 0x00301E00u) {
        ok = false;
    }

    // Arm DI0 at a retrace line with its mask set.
    uint32_t di0 = (0u << 31) | (1u << 28) | (240u << 16) | 430u;  // VCT=240
    wii_mmio_write(WII_VI_BASE + WII_VI_DISPLAY_INT_0, di0, 4);
    if (wii_vi_irq_pending()) {
        ok = false;  // nothing should be pending before a field elapses
    }

    // A field retrace should raise DI0 (VCT 240 < 263 lines) but leave DI2 clear.
    wii_vi_next_field();
    if (!wii_vi_irq_pending()) {
        ok = false;
    }
    uint32_t di0_after = wii_vi_read(WII_VI_DISPLAY_INT_0, 4);
    if (!((di0_after >> 31) & 1u)) {
        ok = false;  // IR_INT not latched
    }
    if ((wii_vi_read(WII_VI_DISPLAY_INT_2, 4) >> 31) & 1u) {
        ok = false;  // disabled interrupt fired
    }
    if (wii_vi_field_count() != 1 || wii_vi_field_is_top()) {
        ok = false;  // one field elapsed
    }

    // The bottom field scans the bottom XFB.
    if (wii_vi_current_xfb() != 0x00301E00u) {
        ok = false;
    }

    // Guest acks by writing IR_INT back to 0.
    wii_mmio_write(WII_VI_BASE + WII_VI_DISPLAY_INT_0, di0_after & ~(1u << 31), 4);
    if (wii_vi_irq_pending()) {
        ok = false;
    }

    wii_mmio_reset();
    wii_vi_write(WII_VI_VERTICAL_TIMING, 240u << 4 | 6u, 2);
    wii_vi_write(WII_VI_BLANK_ODD, 3u << 16 | 24u, 4);
    wii_vi_write(WII_VI_BLANK_EVEN, 2u << 16 | 25u, 4);
    wii_vi_write(WII_VI_DISPLAY_INT_0, 1u << 28 | 263u << 16 | 430u, 4);
    for (uint32_t i = 0; i < 524u; ++i)
        enter_next_half_line();
    ok &= !wii_vi_irq_pending() && wii_vi_field_is_top() && wii_vi_active_lines() == 480u;
    enter_next_half_line();
    ok &= wii_vi_irq_pending() && !wii_vi_field_is_top() &&
          wii_vi_read(WII_VI_VERTICAL_BEAM_POS, 2) == 263u &&
          wii_vi_read(WII_VI_HORIZONTAL_BEAM, 2) >= 430u;

    wii_mmio_reset();
    for (uint32_t field = 0; field < 4u; ++field) {
        uint32_t raised = 0;
        for (uint32_t i = 0; i < 525u; ++i) {
            enter_next_half_line();
            raised += wii_vi_irq_pending();
            for (uint32_t d = 0; d < WII_VI_NUM_DISPLAY_INT; ++d)
                wr32(di_off(d), rd32(di_off(d)) & ~(1u << 31));
        }
        ok &= raised == 1;
    }

    wii_mmio_reset();
    return ok;
}
