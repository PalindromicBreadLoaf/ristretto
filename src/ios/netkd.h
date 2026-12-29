// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

// /dev/net/kd
//
// Basically a stub at the moment
// TODO: All of it.

#ifndef RISTRETTO_IOS_NETKD_H
#define RISTRETTO_IOS_NETKD_H

#include "ios/ios_ipc.h"

const IosDevice *netkd_request_device(void);
const IosDevice *netkd_time_device(void);

void netkd_reset(void);

int netkd_selftest(void);

#endif
