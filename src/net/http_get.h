// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_NET_HTTP_GET_H
#define RISTRETTO_NET_HTTP_GET_H

#include <stdbool.h>
#include <stdint.h>

uint8_t *http_get(const char *host, const char *path, uint32_t limit, const bool *cancel, uint32_t *size);

#endif  // RISTRETTO_NET_HTTP_GET_H
