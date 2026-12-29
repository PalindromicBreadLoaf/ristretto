// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_HOST_LOG_H
#define RISTRETTO_HOST_LOG_H

#include <stdbool.h>

// Log things to the sd (and over the network for debug builds).

bool host_log_start(const char *path);
void host_log_stop(void);

#endif  // RISTRETTO_HOST_LOG_H
