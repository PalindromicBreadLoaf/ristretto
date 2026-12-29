// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "net/http_get.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#define PORT        80
#define HEADER_ROOM 4096u
#define STEP_MS     100u
#define QUIET_STEPS 50u

static bool wait_for(int fd, bool writing, const bool *cancel) {
    for (uint32_t i = 0; i < QUIET_STEPS && !__atomic_load_n(cancel, __ATOMIC_ACQUIRE); ++i) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);
        struct timeval step = {.tv_usec = STEP_MS * 1000};
        const int ready = select(fd + 1, writing ? NULL : &set, writing ? &set : NULL, NULL, &step);
        if (ready) return ready > 0;
    }
    return false;
}

static int open_connection(const char *host, const bool *cancel) {
    const struct hostent *found = gethostbyname(host);
    if (!found || found->h_addrtype != AF_INET || !found->h_addr_list[0]) return -1;
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(PORT)};
    memcpy(&to.sin_addr, found->h_addr_list[0], sizeof to.sin_addr);
    const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return -1;
    int error = 0;
    socklen_t len = sizeof error;
    if (fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK) == 0 &&
        (connect(fd, (struct sockaddr *)&to, sizeof to) == 0 || errno == EINPROGRESS) &&
        wait_for(fd, true, cancel) && getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) == 0 && error == 0)
        return fd;
    close(fd);
    return -1;
}

uint8_t *http_get(const char *host, const char *path, uint32_t limit, const bool *cancel, uint32_t *size) {
    const int fd = open_connection(host, cancel);
    if (fd < 0) return NULL;
    char request[256];
    const int len = snprintf(request, sizeof request, "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n",
                             path, host);
    const uint32_t room = limit + HEADER_ROOM;
    char *reply = NULL;
    uint32_t used = 0;
    if (len > 0 && (size_t)len < sizeof request && send(fd, request, (size_t)len, 0) == len)
        reply = malloc(room + 1u);
    while (reply && used < room && wait_for(fd, false, cancel)) {
        const int got = recv(fd, reply + used, room - used, 0);
        if (got <= 0) break;
        used += (uint32_t)got;
    }
    close(fd);
    if (!reply) return NULL;

    reply[used] = 0;
    char *body = strstr(reply, "\r\n\r\n");
    uint32_t want = 0;
    if (body && strncmp(reply, "HTTP/1.", 7) == 0 && strncmp(reply + 8, " 200", 4) == 0) {
        for (const char *line = strstr(reply, "\r\n"); line && line < body; line = strstr(line + 2, "\r\n"))
            if (strncasecmp(line + 2, "Content-Length:", 15) == 0) want = (uint32_t)strtoul(line + 17, NULL, 10);
        body += 4;
        if (want && want <= limit && used - (uint32_t)(body - reply) >= want) {
            memmove(reply, body, want);
            *size = want;
            return (uint8_t *)reply;
        }
    }
    free(reply);
    return NULL;
}
