// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio/dsp_worker.h"

#include <coreinit/semaphore.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>

#include <stdint.h>

#define CORE       0u
#define PRIORITY   14
#define STACK_SIZE (32u * 1024u)
#define WAIT_US    50u

static struct {
    bool        running;
    bool        stop;
    bool        busy;
    OSSemaphore work;
    void      (*job)(void *arg);
    void       *arg;
} s_dsp;

static OSThread s_thread;
static uint8_t  s_stack[STACK_SIZE] __attribute__((aligned(16)));

static int worker(int argc, void *argv) {
    (void)argc;
    (void)argv;
    for (;;) {
        OSWaitSemaphore(&s_dsp.work);
        if (__atomic_load_n(&s_dsp.stop, __ATOMIC_ACQUIRE)) return 0;
        s_dsp.job(s_dsp.arg);
        __atomic_store_n(&s_dsp.busy, false, __ATOMIC_RELEASE);
    }
}

bool dsp_worker_start(void) {
    if (s_dsp.running) return true;
    s_dsp.stop = false;
    OSInitSemaphore(&s_dsp.work, 0);
    if (!OSCreateThread(&s_thread, worker, 0, NULL, s_stack + sizeof s_stack, sizeof s_stack, PRIORITY,
                        (OSThreadAttributes)(1u << CORE)))
        return false;
    OSSetThreadName(&s_thread, "dsp");
    s_dsp.running = true;
    OSResumeThread(&s_thread);
    return true;
}

void dsp_worker_stop(void) {
    if (!s_dsp.running) return;
    dsp_worker_wait();
    __atomic_store_n(&s_dsp.stop, true, __ATOMIC_RELEASE);
    OSSignalSemaphore(&s_dsp.work);
    OSJoinThread(&s_thread, NULL);
    s_dsp.running = false;
}

void dsp_worker_run(void (*job)(void *arg), void *arg) {
    if (!s_dsp.running) {
        job(arg);
        return;
    }
    s_dsp.job = job;
    s_dsp.arg = arg;
    __atomic_store_n(&s_dsp.busy, true, __ATOMIC_RELEASE);
    OSSignalSemaphore(&s_dsp.work);
}

bool dsp_worker_busy(void) { return __atomic_load_n(&s_dsp.busy, __ATOMIC_ACQUIRE); }

void dsp_worker_wait(void) {
    while (dsp_worker_busy()) OSSleepTicks(OSMicrosecondsToTicks(WAIT_US));
}
