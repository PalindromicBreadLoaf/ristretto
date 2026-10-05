// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_IOS_BLUETOOTH_H
#define RISTRETTO_IOS_BLUETOOTH_H

#include "ios/ios_ipc.h"

// HLE of the Wii Bluetooth USB controller exposed at /dev/usb/oh1/57e/305.

// The device record registered.
const IosDevice *bluetooth_device(void);

// Drop all Bluetooth states..
void bluetooth_reset(void);

// Deliver a queued HCI event.
void bluetooth_update(void);

#endif  // RISTRETTO_IOS_BLUETOOTH_H
