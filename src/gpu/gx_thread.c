// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_thread.h"

#include <malloc.h>
#include <string.h>

#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <gx2/event.h>
#include <whb/gfx.h>
#include <whb/log.h>
#include <whb/proc.h>

#include "gpu/gpu_load.h"
#include "gpu/gx_draw.h"
#include "gpu/gx_peek.h"
#include "gpu/presenter.h"
#include "mem/burst_copy.h"

#define CORE           2u
// This thread is often always "working" so disc and system stuff should take priority over it.
#define PRIORITY       17
#define STACK_SIZE     (512u * 1024u)
#define QUEUE_SIZE     (512u * 1024u)   // a power of two
#define CHUNK          (32u * 1024u)
#define IDLE_WAIT_US   50u
#define DISPLAY_WAIT_US 1000u
#define HOLD_LIMIT_MS  2000u

static struct {
    uint8_t *queue;
    uint32_t written;
    uint32_t read;
    bool     running;
    bool     stop;
    bool     release;
    bool     follow_procui;
    bool     hold;
    bool     idle;
    bool     guest;
    void   (*call)(void *user);
    void    *call_user;
    uint32_t xfb_ea;
    uint32_t xfb_lines;
    bool     idle_pattern;
    bool     narrow;
} s_gx;

static GXSubmitter s_submit;
static OSThread    s_thread;

#define LOAD(field)         __atomic_load_n(&s_gx.field, __ATOMIC_ACQUIRE)
#define STORE(field, value) __atomic_store_n(&s_gx.field, value, __ATOMIC_RELEASE)

static void pause(uint32_t microseconds) {
    OSSleepTicks(OSMicrosecondsToTicks(microseconds));
}

static bool run_commands(void) {
    const uint32_t read = s_gx.read;
    uint32_t len = LOAD(written) - read;
    if (len == 0) return false;
    const uint32_t at = read & (QUEUE_SIZE - 1u);
    if (len > QUEUE_SIZE - at) len = QUEUE_SIZE - at;
    if (len > CHUNK) len = CHUNK;
    if (s_gx.guest) gx_submit_push(&s_submit, s_gx.queue + at, len);
    STORE(read, read + len);
    return true;
}

static void show(void) {
    const PresenterView view = {
        .xfb_ea = LOAD(xfb_ea), .lines = LOAD(xfb_lines), .idle_pattern = LOAD(idle_pattern),
        .narrow = LOAD(narrow)};
    if (presenter_update(s_gx.guest ? &s_submit.draw : NULL, &view) && s_gx.guest)
        gx_submit_begin_frame(&s_submit);
}

static void set_idle(bool idle) {
    __atomic_store_n(&s_gx.idle, idle, __ATOMIC_SEQ_CST);
}

static bool held(void) {
    return __atomic_load_n(&s_gx.hold, __ATOMIC_SEQ_CST);
}

static int graphics_thread(int argc, void *argv) {
    (void)argc;
    (void)argv;
    WHBGfxInit();
    bool in_foreground = presenter_init();
    if (!in_foreground) WHBLogPrint("gx_thread: display setup failed");
    STORE(running, true);

    OSTime next_display = 0;
    bool drained = false;
    while (!LOAD(stop)) {
        if (held()) {
            if (!drained) {
                if (s_gx.guest) gx_draw_release_context(&s_submit.draw);
                GX2DrawDone();
                if (s_gx.guest) gx_draw_suspend(&s_submit.draw);
            }
            drained = true;
            gpu_load_pause(true);
            set_idle(true);
            if (LOAD(follow_procui) && !WHBProcIsRunning()) break;
            pause(DISPLAY_WAIT_US);
            set_idle(false);
            continue;
        }
        if (drained) {
            if (s_gx.guest) gx_draw_resume(&s_submit.draw);
            gpu_load_pause(false);
        }
        drained = false;
        void (*call)(void *) = LOAD(call);
        if (call) {
            call(s_gx.call_user);
            STORE(call, NULL);
        }
        const bool worked = run_commands();
        const OSTime now = OSGetTime();
        if (now >= next_display) {
            next_display = now + (OSTime)OSMicrosecondsToTicks(DISPLAY_WAIT_US);
            // This blocks for as long as another title has the screen.
            set_idle(true);
            const bool ending = LOAD(follow_procui) && !WHBProcIsRunning();
            set_idle(false);
            if (ending) break;
            if (in_foreground && !held()) show();
        }
        if (!worked) pause(IDLE_WAIT_US);
    }
    gpu_load_stop();
    set_idle(true);
    STORE(running, false);
    while (!LOAD(stop)) pause(DISPLAY_WAIT_US);
    if (s_gx.release) {
        if (s_gx.guest) {
            gx_submit_shutdown(&s_submit);
            gx_peek_shutdown();
        }
        presenter_shutdown();
    }
    WHBGfxShutdown();
    return 0;
}

bool gx_thread_start(void) {
    static uint8_t *stack;
    s_gx.queue = memalign(64, QUEUE_SIZE);
    stack = memalign(16, STACK_SIZE);
    if (!s_gx.queue || !stack ||
        !OSCreateThread(&s_thread, graphics_thread, 0, NULL, stack + STACK_SIZE, STACK_SIZE, PRIORITY,
                        (OSThreadAttributes)(1u << CORE)))
        return false;
    OSSetThreadName(&s_thread, "graphics");
    OSResumeThread(&s_thread);
    while (!LOAD(running)) pause(DISPLAY_WAIT_US);
    return true;
}

void gx_thread_stop(bool release) {
    if (!s_gx.queue) return;
    s_gx.release = release;
    STORE(stop, true);
    OSJoinThread(&s_thread, NULL);
}

bool gx_thread_hold(bool hold) {
    __atomic_store_n(&s_gx.hold, hold, __ATOMIC_SEQ_CST);
    if (!hold) return true;
    const OSTime limit = OSGetTime() + (OSTime)OSMillisecondsToTicks(HOLD_LIMIT_MS);
    while (!__atomic_load_n(&s_gx.idle, __ATOMIC_SEQ_CST)) {
        if (OSGetTime() > limit) return false;
        pause(IDLE_WAIT_US);
    }
    return true;
}

void gx_thread_call(void (*fn)(void *user), void *user) {
    s_gx.call_user = user;
    STORE(call, fn);
    while (LOAD(call) && LOAD(running)) pause(IDLE_WAIT_US);
}

void gx_thread_follow_procui(void) {
    STORE(follow_procui, true);
}

static void begin_drawing(void *user) {
    if (!gx_submit_init(&s_submit, user)) {
        WHBLogPrint("gx: failed to initialise command submission");
        return;
    }
    WHBLogPrint(gx_draw_enable_live(&s_submit.draw) ? "gx: drawing to the EFB"
                                                    : "gx: live EFB allocation failed");
    gx_submit_begin_frame(&s_submit);
    s_gx.guest = true;
}

static void end_drawing(void *user) {
    (void)user;
    s_gx.guest = false;
    gx_draw_release_context(&s_submit.draw);
    GX2DrawDone();
    gx_submit_shutdown(&s_submit);
}

bool gx_thread_begin_drawing(const GXDrawCallbacks *callbacks, uint32_t scale) {
    gx_efb_set_scale(scale);
    gx_thread_call(begin_drawing, (void *)callbacks);
    return s_gx.guest && s_submit.draw.live;
}

void gx_thread_end_drawing(void) {
    while (gx_thread_busy() && LOAD(running)) pause(IDLE_WAIT_US);
    if (s_gx.guest) gx_thread_call(end_drawing, NULL);
}

static void begin_guest(void *user) {
    begin_drawing(user);
    if (!s_gx.guest) return;
    gx_peek_start(&s_submit.draw);
    if (!gpu_load_start()) WHBLogPrint("gpu_load: thread creation failed");
}

bool gx_thread_begin_guest(const GXDrawCallbacks *callbacks, uint32_t scale) {
    gx_efb_set_scale(scale);
    gx_thread_call(begin_guest, (void *)callbacks);
    return s_gx.guest;
}

void gx_thread_push(void *user, const uint8_t *bytes, uint32_t len) {
    (void)user;
    while (len && LOAD(running)) {
        const uint32_t written = s_gx.written;
        const uint32_t space = QUEUE_SIZE - (written - LOAD(read));
        if (space == 0) {
            pause(IDLE_WAIT_US);
            continue;
        }
        const uint32_t at = written & (QUEUE_SIZE - 1u);
        uint32_t part = QUEUE_SIZE - at;
        if (part > space) part = space;
        if (part > len) part = len;
        burst_copy(s_gx.queue + at, bytes, part);
        STORE(written, written + part);
        bytes += part;
        len -= part;
    }
}

bool gx_thread_busy(void) {
    return LOAD(read) != s_gx.written;
}

void gx_thread_set_display(uint32_t xfb_ea, uint32_t lines, bool idle_pattern) {
    STORE(xfb_lines, lines);
    STORE(idle_pattern, idle_pattern);
    STORE(xfb_ea, xfb_ea);
}

void gx_thread_set_narrow(bool narrow) {
    STORE(narrow, narrow);
}

const GXSubmitter *gx_thread_submitter(void) {
    return &s_submit;
}
