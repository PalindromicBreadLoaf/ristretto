// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_stream.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include <coreinit/time.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/state.h>

#include "gpu/gx_mem1.h"

#define SEGMENTS     4u
#define SEGMENT_SIZE GX_STREAM_MAX_RESERVE
#define ALIGNMENT    0x100u
#define RETIRE_CAP   1024u

typedef struct {
    void  *memory;
    OSTime stamp;
} Retired;

static struct {
    uint8_t *ring;
    uint32_t segment;
    uint32_t used;
    OSTime   stamp[SEGMENTS];
    Retired  retired[RETIRE_CAP];
    uint32_t retired_head;
    uint32_t retired_count;
    uint32_t unstamped;
} s_stream;

static OSTime submit(void) {
    GX2Flush();
    return GX2GetLastSubmittedTimeStamp();
}

bool gx_stream_init(void) {
    if (s_stream.ring) return true;
    memset(&s_stream, 0, sizeof s_stream);
    s_stream.ring = memalign(ALIGNMENT, SEGMENTS * SEGMENT_SIZE);
    return s_stream.ring != NULL;
}

void gx_stream_shutdown(bool wait_for_gpu) {
    if (wait_for_gpu) GX2DrawDone();
    for (; s_stream.retired_count; --s_stream.retired_count) {
        gx_mem1_free(s_stream.retired[s_stream.retired_head].memory);
        s_stream.retired_head = (s_stream.retired_head + 1u) % RETIRE_CAP;
    }
    free(s_stream.ring);
    memset(&s_stream, 0, sizeof s_stream);
}

void *gx_stream_reserve(uint32_t size) {
    if (!s_stream.ring || size > SEGMENT_SIZE) return NULL;
    if (s_stream.used + size > SEGMENT_SIZE) {
        s_stream.stamp[s_stream.segment] = submit();
        s_stream.segment = (s_stream.segment + 1u) % SEGMENTS;
        s_stream.used = 0;
        if (s_stream.stamp[s_stream.segment])
            GX2WaitTimeStamp(s_stream.stamp[s_stream.segment]);
        gx_stream_collect(false);
    }
    return s_stream.ring + s_stream.segment * SEGMENT_SIZE + s_stream.used;
}

void gx_stream_commit(uint32_t used) {
    s_stream.used += (used + ALIGNMENT - 1u) & ~(ALIGNMENT - 1u);
}

void *gx_stream_alloc(uint32_t size) {
    size = (size + ALIGNMENT - 1u) & ~(ALIGNMENT - 1u);
    void *memory = gx_stream_reserve(size);
    if (memory) gx_stream_commit(size);
    return memory;
}

void gx_stream_flush(const void *data, uint32_t size) {
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, (void *)data, size);
}

static void stamp_retired(void) {
    if (!s_stream.unstamped) return;
    const OSTime stamp = submit();
    for (; s_stream.unstamped; --s_stream.unstamped)
        s_stream.retired[(s_stream.retired_head + s_stream.retired_count - s_stream.unstamped) %
                         RETIRE_CAP].stamp = stamp;
}

void gx_stream_retire(void *memory) {
    if (!memory) return;
    if (s_stream.retired_count == RETIRE_CAP) gx_stream_collect(true);
    s_stream.retired[(s_stream.retired_head + s_stream.retired_count++) % RETIRE_CAP] =
        (Retired){.memory = memory};
    ++s_stream.unstamped;
}

void gx_stream_collect(bool wait) {
    stamp_retired();
    if (wait) GX2DrawDone();
    const OSTime done = GX2GetRetiredTimeStamp();
    while (s_stream.retired_count) {
        Retired *oldest = &s_stream.retired[s_stream.retired_head];
        if (!wait && oldest->stamp > done) break;
        gx_mem1_free(oldest->memory);
        s_stream.retired_head = (s_stream.retired_head + 1u) % RETIRE_CAP;
        --s_stream.retired_count;
    }
}
