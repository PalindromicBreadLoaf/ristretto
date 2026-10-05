// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_IOS_STM_H
#define RISTRETTO_IOS_STM_H

#include "ios/ios_ipc.h"

const IosDevice *stm_immediate_device(void);
const IosDevice *stm_eventhook_device(void);
void stm_reset(void);

#endif  // RISTRETTO_IOS_STM_H
