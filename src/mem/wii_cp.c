// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "mem/wii_cp.h"

#include <string.h>

#include "mem/burst_copy.h"
#include "mem/wii_dirty.h"
#include "mem/wii_memory.h"

#define BURST        32u
#define ADDRESS_MASK 0x1FFFFFE0u

enum {  // register offsets
    CP_STATUS = 0x00, CP_CTRL = 0x02, CP_CLEAR = 0x04, CP_PAIRS = 0x20,
};
enum { P_BASE, P_END, P_HI_WATERMARK, P_LO_WATERMARK, P_DISTANCE, P_WRITE, P_READ, P_BREAK, P_COUNT };

enum {
    STATUS_OVERFLOW = 1u << 0, STATUS_UNDERFLOW = 1u << 1, STATUS_READ_IDLE = 1u << 2,
    STATUS_COMMAND_IDLE = 1u << 3, STATUS_BREAK = 1u << 4,
};
enum {
    CTRL_READ = 1u << 0, CTRL_BREAK = 1u << 1, CTRL_OVERFLOW_INT = 1u << 2,
    CTRL_UNDERFLOW_INT = 1u << 3, CTRL_LINK = 1u << 4, CTRL_BREAK_INT = 1u << 5,
};

static struct {
    uint32_t  pair[P_COUNT];
    uint16_t  ctrl;
    uint32_t  pi_base, pi_end, pi_write;
    uint8_t   pipe[BURST];
    uint32_t  pipe_len;
} s_cp;

static WiiCpSink s_sink;
static void     *s_sink_user;
static bool    (*s_busy)(void);

static uint8_t *fifo_ptr(uint32_t physical, uint32_t len) {
    return wii_mem_range(physical | 0x80000000u, len);
}

static uint32_t to_wrap(uint32_t at, uint32_t end) {
    return at <= end ? end - at + BURST : BURST;
}

static uint32_t advance(uint32_t at, uint32_t len, uint32_t base, uint32_t end) {
    return at + len == end + BURST ? base : at + len;
}

static bool at_breakpoint(void) {
    return (s_cp.ctrl & CTRL_BREAK) && s_cp.pair[P_READ] == s_cp.pair[P_BREAK];
}

static void run(void) {
    while ((s_cp.ctrl & CTRL_READ) && s_cp.pair[P_DISTANCE] >= BURST && !at_breakpoint()) {
        const uint32_t read = s_cp.pair[P_READ];
        uint32_t len = to_wrap(read, s_cp.pair[P_END]);
        if (len > s_cp.pair[P_DISTANCE]) len = s_cp.pair[P_DISTANCE] & ~(BURST - 1u);
        if ((s_cp.ctrl & CTRL_BREAK) && s_cp.pair[P_BREAK] > read &&
            s_cp.pair[P_BREAK] - read < len)
            len = s_cp.pair[P_BREAK] - read;
        const uint8_t *commands = fifo_ptr(read, len);
        s_cp.pair[P_READ] = advance(read, len, s_cp.pair[P_BASE], s_cp.pair[P_END]);
        s_cp.pair[P_DISTANCE] -= len;
        if (commands && s_sink) s_sink(s_sink_user, commands, len);
    }
}

static bool reads_as_written(void) {
    return (s_cp.ctrl & (CTRL_LINK | CTRL_READ | CTRL_BREAK)) == (CTRL_LINK | CTRL_READ) &&
           s_cp.pair[P_DISTANCE] == 0 && s_cp.pair[P_READ] == s_cp.pi_write &&
           s_cp.pair[P_BASE] == s_cp.pi_base && s_cp.pair[P_END] == s_cp.pi_end &&
           s_cp.pi_end > s_cp.pi_base;
}

static void store(const uint8_t *bytes, uint32_t len) {
    while (len) {
        uint32_t part = to_wrap(s_cp.pi_write, s_cp.pi_end);
        if (part > len) part = len;
        if (part >= BURST && reads_as_written()) {
            s_cp.pi_write = advance(s_cp.pi_write, part, s_cp.pi_base, s_cp.pi_end);
            s_cp.pair[P_WRITE] = s_cp.pair[P_READ] = s_cp.pi_write;
            if (s_sink) s_sink(s_sink_user, bytes, part);
            bytes += part;
            len -= part;
            continue;
        }
        uint8_t *dst = s_cp.pi_end > s_cp.pi_base ? fifo_ptr(s_cp.pi_write, part) : NULL;
        if (!dst) return;
        burst_copy(dst, bytes, part);
        wii_dirty_mark(s_cp.pi_write, part);
        s_cp.pi_write = advance(s_cp.pi_write, part, s_cp.pi_base, s_cp.pi_end);
        if (s_cp.ctrl & CTRL_LINK) {
            s_cp.pair[P_WRITE] = s_cp.pi_write;
            s_cp.pair[P_DISTANCE] += part;
            run();
        }
        bytes += part;
        len -= part;
    }
}

void wii_cp_gather(const uint8_t *bytes, uint32_t len) {
    if (s_cp.pipe_len) {
        uint32_t part = BURST - s_cp.pipe_len;
        if (part > len) part = len;
        memcpy(s_cp.pipe + s_cp.pipe_len, bytes, part);
        s_cp.pipe_len += part;
        bytes += part;
        len -= part;
        if (s_cp.pipe_len < BURST) return;
        s_cp.pipe_len = 0;
        store(s_cp.pipe, BURST);
    }
    const uint32_t whole = len & ~(BURST - 1u);
    if (whole) store(bytes, whole);
    s_cp.pipe_len = len - whole;
    memcpy(s_cp.pipe, bytes + whole, s_cp.pipe_len);
}

void wii_cp_reset_pipe(void) {
    s_cp.pipe_len = 0;
}

static uint32_t status(void) {
    const uint32_t distance = s_cp.pair[P_DISTANCE];
    const bool stopped = at_breakpoint();
    const bool busy = s_busy && s_busy();
    return (busy ? 0u : STATUS_COMMAND_IDLE) | (distance > s_cp.pair[P_HI_WATERMARK] ? STATUS_OVERFLOW : 0u) |
           (distance < s_cp.pair[P_LO_WATERMARK] ? STATUS_UNDERFLOW : 0u) |
           (!busy && (distance < BURST || stopped || !(s_cp.ctrl & CTRL_READ)) ? STATUS_READ_IDLE : 0u) |
           (stopped ? STATUS_BREAK : 0u);
}

bool wii_cp_irq_pending(void) {
    if (!(s_cp.ctrl & CTRL_READ)) return false;
    const uint32_t now = status();
    return ((now & STATUS_BREAK) && (s_cp.ctrl & CTRL_BREAK_INT)) ||
           ((now & STATUS_OVERFLOW) && (s_cp.ctrl & CTRL_OVERFLOW_INT)) ||
           ((now & STATUS_UNDERFLOW) && (s_cp.ctrl & CTRL_UNDERFLOW_INT));
}

static void write16(uint32_t offset, uint32_t value) {
    if (offset == CP_CTRL) {
        s_cp.ctrl = (uint16_t)value;
        run();
        return;
    }
    if (offset < CP_PAIRS || offset >= CP_PAIRS + P_COUNT * 4u) return;
    const uint32_t index = (offset - CP_PAIRS) / 4u;
    uint32_t *pair = &s_cp.pair[index];
    if (offset & 2u) *pair = (*pair & 0xFFFFu) | (value & 0xFFFFu) << 16;
    else             *pair = (*pair & 0xFFFF0000u) | (value & 0xFFFFu);
    *pair &= ADDRESS_MASK;
    if (index == P_BREAK && (offset & 2u)) run();
}

static uint32_t read16(uint32_t offset) {
    if (offset == CP_STATUS) return status();
    if (offset == CP_CTRL) return s_cp.ctrl;
    if (offset < CP_PAIRS || offset >= CP_PAIRS + P_COUNT * 4u) return 0;
    const uint32_t pair = s_cp.pair[(offset - CP_PAIRS) / 4u];
    return offset & 2u ? pair >> 16 : pair & 0xFFFFu;
}

void wii_cp_write(uint32_t ea, uint32_t value, uint32_t size) {
    switch (ea) {
    case WII_PI_FIFO_BASE:  s_cp.pi_base = value & ADDRESS_MASK; return;
    case WII_PI_FIFO_END:   s_cp.pi_end = value & ADDRESS_MASK; return;
    case WII_PI_FIFO_WPTR:  s_cp.pi_write = value & ADDRESS_MASK; return;
    case WII_PI_FIFO_RESET: return;
    default: break;
    }
    const uint32_t offset = ea - WII_CP_BASE;
    if (size == 4) {
        write16(offset, value >> 16);
        write16(offset + 2u, value & 0xFFFFu);
    } else {
        write16(offset, value);
    }
}

uint32_t wii_cp_read(uint32_t ea, uint32_t size) {
    switch (ea) {
    case WII_PI_FIFO_BASE:  return s_cp.pi_base;
    case WII_PI_FIFO_END:   return s_cp.pi_end;
    case WII_PI_FIFO_WPTR:  return s_cp.pi_write;
    case WII_PI_FIFO_RESET: return 0;
    default: break;
    }
    const uint32_t offset = ea - WII_CP_BASE;
    return size == 4 ? read16(offset) << 16 | read16(offset + 2u) : read16(offset);
}

void wii_cp_set_sink(WiiCpSink sink, void *user) {
    s_sink = sink;
    s_sink_user = user;
}

void wii_cp_set_busy(bool (*busy)(void)) {
    s_busy = busy;
}

void wii_cp_reset(void) {
    memset(&s_cp, 0, sizeof s_cp);
}

// Self test
#define ST_RING 0x10300000u  // physical
#define ST_LIST 0x10300200u

typedef struct {
    uint8_t  bytes[512];
    uint32_t len;
} TestSink;

static void test_sink(void *user, const uint8_t *bytes, uint32_t len) {
    TestSink *t = user;
    if (t->len + len <= sizeof t->bytes) memcpy(t->bytes + t->len, bytes, len);
    t->len += len;
}

static void set_pair(uint32_t index, uint32_t value) {
    wii_cp_write(WII_CP_BASE + CP_PAIRS + index * 4u, value & 0xFFFFu, 2);
    wii_cp_write(WII_CP_BASE + CP_PAIRS + index * 4u + 2u, value >> 16, 2);
}

static void set_pi(uint32_t base, uint32_t end, uint32_t at) {
    wii_cp_write(WII_PI_FIFO_BASE, base, 4);
    wii_cp_write(WII_PI_FIFO_END, end, 4);
    wii_cp_write(WII_PI_FIFO_WPTR, at, 4);
}

bool wii_cp_selftest(void) {
    static TestSink sink;
    const WiiCpSink old_sink = s_sink;
    void *old_user = s_sink_user;
    uint8_t data[320];
    for (uint32_t i = 0; i < sizeof data; ++i) data[i] = (uint8_t)(i * 7u + 1u);

    memset(&sink, 0, sizeof sink);
    wii_cp_reset();
    wii_cp_set_sink(test_sink, &sink);
    set_pi(ST_RING, ST_RING + 0x60u, ST_RING);
    set_pair(P_BASE, ST_RING);
    set_pair(P_END, ST_RING + 0x60u);
    set_pair(P_HI_WATERMARK, 0x40u);
    set_pair(P_WRITE, ST_RING);
    set_pair(P_READ, ST_RING);
    wii_cp_write(WII_CP_BASE + CP_CTRL, CTRL_READ | CTRL_LINK, 2);

    // Nothing leaves the pipe before a burst fills it.
    wii_cp_gather(data, 5);
    bool ok = sink.len == 0;
    wii_cp_gather(data + 5, sizeof data - 5u);
    ok &= sink.len == sizeof data && memcmp(sink.bytes, data, sizeof data) == 0;

    // An unlinked pipe records to memory with the command processor seeing none of it.
    wii_cp_write(WII_CP_BASE + CP_CTRL, CTRL_READ, 2);
    set_pi(ST_LIST, ST_LIST + 0xE0u, ST_LIST);
    wii_cp_gather(data, 64);
    const uint8_t *list = fifo_ptr(ST_LIST, 64);
    ok &= sink.len == sizeof data && wii_cp_read(WII_PI_FIFO_WPTR, 4) == ST_LIST + 64u &&
          list && memcmp(list, data, 64) == 0;

    // A breakpoint holds the reader and interrupts until it moves.
    sink.len = 0;
    const uint32_t at = s_cp.pair[P_READ];
    ok &= at == ST_RING + 0x40u;
    set_pi(ST_RING, ST_RING + 0x60u, at);
    set_pair(P_BREAK, ST_RING);
    wii_cp_write(WII_CP_BASE + CP_CTRL, CTRL_READ | CTRL_LINK | CTRL_BREAK | CTRL_BREAK_INT, 2);
    ok &= !wii_cp_irq_pending();
    wii_cp_gather(data, 128);
    ok &= sink.len == 64 && wii_cp_irq_pending() &&
          (wii_cp_read(WII_CP_BASE + CP_STATUS, 2) & STATUS_BREAK);
    wii_cp_write(WII_CP_BASE + CP_CTRL, CTRL_READ | CTRL_LINK, 2);
    ok &= sink.len == 128 && !wii_cp_irq_pending() && memcmp(sink.bytes, data, 128) == 0;

    wii_cp_reset();
    wii_cp_set_sink(old_sink, old_user);
    return ok;
}
