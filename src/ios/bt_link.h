// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_IOS_BT_LINK_H
#define RISTRETTO_IOS_BT_LINK_H

#include <stdbool.h>
#include <stdint.h>

// The remote's end of one Bluetooth baseband link: L2CAP signalling, service discovery and
// the two HID channels.

typedef void (*BtLinkSend)(const uint8_t *l2cap_packet, uint32_t len);

void bt_link_reset(BtLinkSend send);

// The baseband link came up. A link the remote asked for makes it open the HID channels.
void bt_link_connected(bool remote_initiated);

void bt_link_receive(const uint8_t *packet, uint32_t len);

// Advance channel configuration and HID channel creation.
void bt_link_update(void);

// True once reports can flow on the HID interrupt channel.
bool bt_link_hid_ready(void);

// Send an input report on the HID interrupt channel.
void bt_link_send_report(const uint8_t *report, uint32_t len);

#endif  // RISTRETTO_IOS_BT_LINK_H
