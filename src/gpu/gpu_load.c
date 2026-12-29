// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gpu_load.h"

#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <gx2/event.h>

#include <stdint.h>

#define CORE       0u
#define PRIORITY   13
#define STACK_SIZE (8u * 1024u)
#define PERIOD_US  1000u

static struct {
    bool     running;
    bool     stop;
    bool     paused;
    uint32_t looks;
    uint32_t busy;
} s_load;

static OSThread s_thread;
static uint8_t  s_stack[STACK_SIZE] __attribute__((aligned(16)));

static int watch(int argc, void *argv) {
    (void)argc;
    (void)argv;
    while (!__atomic_load_n(&s_load.stop, __ATOMIC_ACQUIRE)) {
        if (!__atomic_load_n(&s_load.paused, __ATOMIC_ACQUIRE)) {
            const bool busy = GX2GetRetiredTimeStamp() < GX2GetLastSubmittedTimeStamp();
            __atomic_store_n(&s_load.busy, s_load.busy + busy, __ATOMIC_RELAXED);
            __atomic_store_n(&s_load.looks, s_load.looks + 1u, __ATOMIC_RELAXED);
        }
        OSSleepTicks(OSMicrosecondsToTicks(PERIOD_US));
    }
    return 0;
}

bool gpu_load_start(void) {
    if (s_load.running) return true;
    s_load.stop = false;
    if (!OSCreateThread(&s_thread, watch, 0, NULL, s_stack + sizeof s_stack, sizeof s_stack, PRIORITY,
                        (OSThreadAttributes)(1u << CORE)))
        return false;
    OSSetThreadName(&s_thread, "gpu load");
    s_load.running = true;
    OSResumeThread(&s_thread);
    return true;
}

void gpu_load_stop(void) {
    if (!s_load.running) return;
    __atomic_store_n(&s_load.stop, true, __ATOMIC_RELEASE);
    OSJoinThread(&s_thread, NULL);
    s_load.running = false;
}

void gpu_load_pause(bool paused) {
    __atomic_store_n(&s_load.paused, paused, __ATOMIC_RELEASE);
}

unsigned gpu_load_take(void) {
    static uint32_t last_looks, last_busy;
    const uint32_t looks = __atomic_load_n(&s_load.looks, __ATOMIC_RELAXED);
    const uint32_t busy = __atomic_load_n(&s_load.busy, __ATOMIC_RELAXED);
    const uint32_t n = looks - last_looks;
    const unsigned percent = n ? (unsigned)((busy - last_busy) * 100u / n) : 0u;
    last_looks = looks;
    last_busy = busy;
    return percent;
}
