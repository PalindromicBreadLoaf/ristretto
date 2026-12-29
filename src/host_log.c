// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "host_log.h"

#include <arpa/inet.h>
#include <coreinit/mutex.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <whb/log.h>

#define CORE       0u
#define PRIORITY   24
#define STACK_SIZE (32u * 1024u)
#define QUEUE_SIZE (64u * 1024u)
#define PACKET     1200u
#define POLL_MS    5u
#define UDP_PORT   4405u
#define COMMIT_MS  1000u
#define KEEP_OLD   4u

static struct {
    OSMutex  lock;
    uint32_t written;
    uint32_t read;
    uint32_t dropped;
    bool     running;
    bool     stop;
    bool     uncommitted;
    FILE    *file;
    int      socket;
    char     queue[QUEUE_SIZE];
} s_log = {.socket = -1};

static OSThread s_thread;
static uint8_t  s_stack[STACK_SIZE] __attribute__((aligned(16)));

static void copy_in(uint32_t at, const char *bytes, uint32_t len) {
    const uint32_t offset = at & (QUEUE_SIZE - 1u), first = QUEUE_SIZE - offset;
    if (len > first) {
        memcpy(s_log.queue, bytes + first, len - first);
        len = first;
    }
    memcpy(s_log.queue + offset, bytes, len);
}

static void enqueue(const char *message) {
    const uint32_t len = (uint32_t)strlen(message);
    const bool newline = len == 0 || message[len - 1u] != '\n';
    OSLockMutex(&s_log.lock);
    const uint32_t used = s_log.written - __atomic_load_n(&s_log.read, __ATOMIC_ACQUIRE);
    if (len + 1u > QUEUE_SIZE - used) {
        ++s_log.dropped;
    } else {
        copy_in(s_log.written, message, len);
        if (newline) copy_in(s_log.written + len, "\n", 1);
        __atomic_store_n(&s_log.written, s_log.written + len + newline, __ATOMIC_RELEASE);
    }
    OSUnlockMutex(&s_log.lock);
}

static void send_packet(const char *bytes, uint32_t len) {
    const struct sockaddr_in to = {
        .sin_family = AF_INET, .sin_port = htons(UDP_PORT), .sin_addr.s_addr = htonl(INADDR_BROADCAST)};
    if (s_log.socket >= 0) sendto(s_log.socket, bytes, len, 0, (const struct sockaddr *)&to, sizeof to);
}

static bool write_some(void) {
    static char packet[PACKET];
    const uint32_t read = s_log.read;
    uint32_t len = __atomic_load_n(&s_log.written, __ATOMIC_ACQUIRE) - read;
    if (len == 0) return false;
    if (len > PACKET) len = PACKET;
    for (uint32_t i = 0; i < len; ++i) packet[i] = s_log.queue[(read + i) & (QUEUE_SIZE - 1u)];
    uint32_t end = len;
    while (end && packet[end - 1u] != '\n') --end;
    if (end) len = end;
    __atomic_store_n(&s_log.read, read + len, __ATOMIC_RELEASE);
    if (s_log.file) {
        fwrite(packet, 1, len, s_log.file);
        fflush(s_log.file);
        s_log.uncommitted = true;
    }
    send_packet(packet, len);
    return true;
}

static int writer(int argc, void *argv) {
    (void)argc;
    (void)argv;
    uint32_t reported = 0;
    OSTime committed = OSGetTime();
    for (;;) {
        const bool stop = __atomic_load_n(&s_log.stop, __ATOMIC_ACQUIRE);
        while (write_some()) {}
        const uint32_t dropped = __atomic_load_n(&s_log.dropped, __ATOMIC_RELAXED);
        if (dropped != reported) {
            WHBLogPrintf("log: %u messages lost", dropped - reported);
            reported = dropped;
            continue;
        }
        if (stop) return 0;
        if (s_log.uncommitted && OSGetTime() - committed > (OSTime)OSMillisecondsToTicks(COMMIT_MS)) {
            fsync(fileno(s_log.file));
            s_log.uncommitted = false;
            committed = OSGetTime();
        }
        OSSleepTicks(OSMillisecondsToTicks(POLL_MS));
    }
}

static void old_name(char *out, size_t size, const char *path, uint32_t age) {
    const char *dot = strrchr(path, '.');
    const int stem = dot ? (int)(dot - path) : (int)strlen(path);
    if (age) snprintf(out, size, "%.*s-%u%s", stem, path, (unsigned)age, dot ? dot : "");
    else snprintf(out, size, "%s", path);
}

static void rotate(const char *path) {
    char from[256], to[256];
    old_name(to, sizeof to, path, KEEP_OLD);
    remove(to);
    for (uint32_t age = KEEP_OLD; age--;) {
        old_name(from, sizeof from, path, age);
        old_name(to, sizeof to, path, age + 1u);
        rename(from, to);
    }
}

bool host_log_start(const char *path) {
    OSInitMutex(&s_log.lock);
    s_log.stop = false;
#ifdef RISTRETTO_DEBUG
    s_log.socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    const int on = 1;
    if (s_log.socket >= 0) setsockopt(s_log.socket, SOL_SOCKET, SO_BROADCAST, &on, sizeof on);
#endif
    if (path) rotate(path);
    s_log.file = path ? fopen(path, "w") : NULL;
    if (!OSCreateThread(&s_thread, writer, 0, NULL, s_stack + sizeof s_stack, sizeof s_stack, PRIORITY,
                        (OSThreadAttributes)(1u << CORE)))
        return false;
    OSSetThreadName(&s_thread, "log");
    s_log.running = WHBAddLogHandler(enqueue);
    OSResumeThread(&s_thread);
    return s_log.running && (s_log.file || !path);
}

void host_log_stop(void) {
    if (!s_log.running) return;
    __atomic_store_n(&s_log.stop, true, __ATOMIC_RELEASE);
    OSJoinThread(&s_thread, NULL);
    WHBRemoveLogHandler(enqueue);
    if (s_log.file) fclose(s_log.file);
    if (s_log.socket >= 0) close(s_log.socket);
    s_log.file = NULL;
    s_log.socket = -1;
    s_log.running = false;
}
