// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "cpu/guest_clock.h"

#include "audio/dsp_hle.h"
#include "audio/wii_audio.h"
#include "mem/wii_mmio.h"
#include "mem/wii_vi.h"

#include <whb/log.h>

#define DEVICE_POLL_CYCLES 182250u    // Eight 32 kHz audio frames

static uint64_t s_cycles;
static uint64_t s_timebase;
static uint32_t s_timebase_remainder;
static uint64_t s_next_device_poll = DEVICE_POLL_CYCLES;
static uint64_t s_ipc_reply = UINT64_MAX;
static uint64_t s_next_event = DEVICE_POLL_CYCLES;
static uint64_t s_limit = UINT64_MAX;
static bool (*s_graphics_busy)(void);

#define MAX_HOLD_CYCLES (GUEST_CLOCK_CPU_HZ / 1000u * 24u)

static void update_next_event(void) {
    s_next_event = s_ipc_reply < s_next_device_poll ? s_ipc_reply : s_next_device_poll;
}

void guest_clock_advance(uint32_t instructions) {
    s_cycles += instructions;
    s_timebase_remainder += instructions;
    if (s_timebase_remainder >= GUEST_CLOCK_TB_DIVISOR) {
        s_timebase += s_timebase_remainder / GUEST_CLOCK_TB_DIVISOR;
        s_timebase_remainder %= GUEST_CLOCK_TB_DIVISOR;
    }

    wii_audio_advance_guest_cycles(instructions);
    if (s_cycles < s_next_event)
        return;
    if (s_cycles >= s_ipc_reply) {
        s_ipc_reply = UINT64_MAX;
        wii_mmio_ipc_update();
    }
    if (s_cycles >= s_next_device_poll) {
        s_next_device_poll = s_cycles + DEVICE_POLL_CYCLES;
        wii_audio_tick();
        dsp_hle_update();
        wii_vi_update();
    }
    update_next_event();
}

void guest_clock_set_ipc_reply(uint64_t cycles) {
    s_ipc_reply = cycles;
    update_next_event();
}

uint64_t guest_clock_cycles(void)   { return s_cycles; }
uint64_t guest_clock_timebase(void) { return s_timebase; }

void guest_clock_set_seconds(uint64_t seconds) {
    s_timebase = seconds * (GUEST_CLOCK_CPU_HZ / GUEST_CLOCK_TB_DIVISOR);
    s_timebase_remainder = 0;
}

uint64_t guest_clock_cycles_until_timebase(uint64_t timebase) {
    if (timebase <= s_timebase)
        return 0;
    return (timebase - s_timebase) * GUEST_CLOCK_TB_DIVISOR - s_timebase_remainder;
}

void guest_clock_set_limit(uint64_t cycles) { s_limit = cycles; }
bool guest_clock_at_limit(void)             { return s_cycles >= s_limit; }

uint64_t guest_clock_cycles_until_event(void) {
    const uint64_t target = s_next_event < s_limit ? s_next_event : s_limit;
    return target > s_cycles ? target - s_cycles : 0;
}

void guest_clock_set_graphics_busy(bool (*busy)(void)) { s_graphics_busy = busy; }

void guest_clock_skip_idle(uint64_t max_cycles) {
    if (guest_clock_at_limit())
        return;
    if (s_graphics_busy && s_limit - s_cycles < MAX_HOLD_CYCLES && s_graphics_busy())
        return;
    uint64_t target = s_next_event < s_limit ? s_next_event : s_limit;
    if (max_cycles < target - s_cycles)
        target = s_cycles + max_cycles;
    if (target > s_cycles)
        guest_clock_advance((uint32_t)(target - s_cycles));
}

static bool st_busy(void) { return true; }

bool guest_clock_selftest(void) {
    const uint64_t cycles = s_cycles;
    const uint64_t timebase = s_timebase;
    const uint32_t remainder = s_timebase_remainder;

    for (uint32_t i = 0; i < GUEST_CLOCK_TB_DIVISOR * 3u; ++i)
        guest_clock_advance(1);
    guest_clock_advance(GUEST_CLOCK_TB_DIVISOR * 5u);

    bool ok = s_cycles - cycles == GUEST_CLOCK_TB_DIVISOR * 8u &&
              s_timebase - timebase == 8u && s_timebase_remainder == remainder;

    const uint64_t until = guest_clock_cycles_until_timebase(s_timebase + 2u);
    ok &= until == GUEST_CLOCK_TB_DIVISOR * 2u - s_timebase_remainder;
    guest_clock_set_limit(s_cycles + 5u);
    guest_clock_skip_idle(UINT64_MAX);
    ok &= guest_clock_at_limit();
    guest_clock_set_limit(UINT64_MAX);
    const uint64_t before_skip = s_cycles;
    guest_clock_skip_idle(7u);
    ok &= s_cycles - before_skip == 7u && !guest_clock_at_limit();

    bool (*const graphics_busy)(void) = s_graphics_busy;
    s_graphics_busy = st_busy;
    guest_clock_set_limit(s_cycles + 100u);
    guest_clock_skip_idle(7u);
    ok &= s_cycles - before_skip == 7u;
    guest_clock_set_limit(s_cycles + MAX_HOLD_CYCLES);
    guest_clock_skip_idle(7u);
    ok &= s_cycles - before_skip == 14u;
    guest_clock_set_limit(UINT64_MAX);
    s_graphics_busy = graphics_busy;
    if (!ok)
        WHBLogPrintf("guest_clock: cycles=+%llu timebase=+%llu remainder=%u->%u",
                     (unsigned long long)(s_cycles - cycles),
                     (unsigned long long)(s_timebase - timebase), remainder,
                     s_timebase_remainder);
    return ok;
}
