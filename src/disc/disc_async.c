// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "disc/disc_async.h"

#include <coreinit/semaphore.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>

#define CORE       0u
#define PRIORITY   16
#define QUEUE_CAP  16u
#define STACK_SIZE (32u * 1024u)

typedef struct {
    uint32_t tag;
    bool     partition;
    bool     ok;
    uint64_t offset;
    void    *dst;
    uint32_t len;
} DiscRequest;

static struct {
    Disc        *disc;
    bool         running;
    bool         stop;
    OSSemaphore  work;
    DiscRequest  queue[QUEUE_CAP];
    uint32_t     submitted;
    uint32_t     finished;
    uint32_t     taken;
} s_async;

static OSThread s_thread;
static uint8_t  s_stack[STACK_SIZE] __attribute__((aligned(16)));

static int worker(int argc, void *argv) {
    (void)argc;
    (void)argv;
    for (;;) {
        OSWaitSemaphore(&s_async.work);
        if (__atomic_load_n(&s_async.stop, __ATOMIC_ACQUIRE))
            return 0;
        DiscRequest *r = &s_async.queue[s_async.finished % QUEUE_CAP];
        r->ok = r->partition ? disc_read_partition(s_async.disc, r->offset, r->dst, r->len)
                             : disc_read_raw(s_async.disc, r->offset, r->dst, r->len);
        __atomic_store_n(&s_async.finished, s_async.finished + 1u, __ATOMIC_RELEASE);
    }
}

bool disc_async_start(Disc *d) {
    if (s_async.running || !d)
        return s_async.running;
    s_async.disc = d;
    s_async.stop = false;
    s_async.submitted = s_async.finished = s_async.taken = 0;
    OSInitSemaphore(&s_async.work, 0);
    if (!OSCreateThread(&s_thread, worker, 0, NULL, s_stack + sizeof s_stack, sizeof s_stack, PRIORITY,
                        (OSThreadAttributes)(1u << CORE)))
        return false;
    OSSetThreadName(&s_thread, "disc");
    s_async.running = true;
    OSResumeThread(&s_thread);
    return true;
}

void disc_async_drain(void) {
    if (!s_async.running)
        return;
    while (__atomic_load_n(&s_async.finished, __ATOMIC_ACQUIRE) != s_async.submitted)
        OSSleepTicks(OSMicrosecondsToTicks(200));
}

void disc_async_stop(void) {
    if (!s_async.running)
        return;
    disc_async_drain();
    __atomic_store_n(&s_async.stop, true, __ATOMIC_RELEASE);
    OSSignalSemaphore(&s_async.work);
    OSJoinThread(&s_thread, NULL);
    s_async.running = false;
}

bool disc_async_read(uint32_t tag, bool partition, uint64_t offset, void *dst, uint32_t len) {
    if (!s_async.running || s_async.submitted - s_async.taken >= QUEUE_CAP)
        return false;
    s_async.queue[s_async.submitted % QUEUE_CAP] = (DiscRequest){
        .tag = tag, .partition = partition, .offset = offset, .dst = dst, .len = len,
    };
    ++s_async.submitted;
    OSSignalSemaphore(&s_async.work);
    return true;
}

bool disc_async_take(uint32_t *tag, bool *partition, bool *ok) {
    if (__atomic_load_n(&s_async.finished, __ATOMIC_ACQUIRE) == s_async.taken)
        return false;
    const DiscRequest *r = &s_async.queue[s_async.taken++ % QUEUE_CAP];
    *tag = r->tag;
    *partition = r->partition;
    *ok = r->ok;
    return true;
}
