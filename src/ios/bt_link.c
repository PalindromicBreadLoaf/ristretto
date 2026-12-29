// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ios/bt_link.h"

#include <string.h>

#include <whb/log.h>

#include "input/wiimote.h"

enum { CID_SIGNAL = 1, CID_FIRST = 0x40 };
enum { PSM_SDP = 0x01, PSM_HID_CONTROL = 0x11, PSM_HID_INTERRUPT = 0x13 };
enum {
    SIG_REJECT = 1, SIG_CONNECT_REQ, SIG_CONNECT_RSP, SIG_CONFIG_REQ, SIG_CONFIG_RSP,
    SIG_DISCONNECT_REQ, SIG_DISCONNECT_RSP,
};
enum { CONNECT_OK = 0, CONNECT_PENDING = 1, CONNECT_NO_RESOURCES = 4 };

#define HID_SET_OUTPUT_REPORT 0x52u
#define HID_DATA_OUTPUT       0xA2u
#define HID_DATA_INPUT        0xA1u
#define REMOTE_MTU            185u
#define MAX_CHANNELS          4u
#define MAX_PACKET            200u
#define SDP_RECORD_HANDLE     0x10000u
#define SDP_CHUNK             0x76u

typedef struct {
    bool     used;
    uint16_t psm;
    uint16_t remote_cid;     // zero until the guest accepts a channel the remote opened
    bool     config_sent;
    bool     config_accepted;
    bool     guest_configured;
} Channel;

static struct {
    BtLinkSend send;
    Channel    channels[MAX_CHANNELS];   // local cid is CID_FIRST + index
    bool       up;
    bool       opening_hid;
    uint8_t    ident;
} s;

// HID service record of a Wii Remote, from Dolphin's WiimoteHIDAttr.cpp.
static const uint8_t kServiceRecord[] = {
    0x36, 0x01, 0xcc, 0x09, 0x00, 0x00, 0x0a, 0x00, 0x01, 0x00, 0x00, 0x09, 0x00, 0x01, 0x35, 0x03,
    0x19, 0x11, 0x24, 0x09, 0x00, 0x04, 0x35, 0x0d, 0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x11,
    0x35, 0x03, 0x19, 0x00, 0x11, 0x09, 0x00, 0x05, 0x35, 0x03, 0x19, 0x10, 0x02, 0x09, 0x00, 0x06,
    0x35, 0x09, 0x09, 0x65, 0x6e, 0x09, 0x00, 0x6a, 0x09, 0x01, 0x00, 0x09, 0x00, 0x09, 0x35, 0x08,
    0x35, 0x06, 0x19, 0x11, 0x24, 0x09, 0x01, 0x00, 0x09, 0x00, 0x0d, 0x35, 0x0f, 0x35, 0x0d, 0x35,
    0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x13, 0x35, 0x03, 0x19, 0x00, 0x11, 0x09, 0x01, 0x00, 0x25,
    0x13, 0x4e, 0x69, 0x6e, 0x74, 0x65, 0x6e, 0x64, 0x6f, 0x20, 0x52, 0x56, 0x4c, 0x2d, 0x43, 0x4e,
    0x54, 0x2d, 0x30, 0x31, 0x09, 0x01, 0x01, 0x25, 0x13, 0x4e, 0x69, 0x6e, 0x74, 0x65, 0x6e, 0x64,
    0x6f, 0x20, 0x52, 0x56, 0x4c, 0x2d, 0x43, 0x4e, 0x54, 0x2d, 0x30, 0x31, 0x09, 0x01, 0x02, 0x25,
    0x08, 0x4e, 0x69, 0x6e, 0x74, 0x65, 0x6e, 0x64, 0x6f, 0x09, 0x02, 0x00, 0x09, 0x01, 0x00, 0x09,
    0x02, 0x01, 0x09, 0x01, 0x11, 0x09, 0x02, 0x02, 0x08, 0x04, 0x09, 0x02, 0x03, 0x08, 0x33, 0x09,
    0x02, 0x04, 0x28, 0x00, 0x09, 0x02, 0x05, 0x28, 0x01, 0x09, 0x02, 0x06, 0x35, 0xdf, 0x35, 0xdd,
    0x08, 0x22, 0x25, 0xd9, 0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, 0x85, 0x10, 0x15, 0x00, 0x26, 0xff,
    0x00, 0x75, 0x08, 0x95, 0x01, 0x06, 0x00, 0xff, 0x09, 0x01, 0x91, 0x00, 0x85, 0x11, 0x95, 0x01,
    0x09, 0x01, 0x91, 0x00, 0x85, 0x12, 0x95, 0x02, 0x09, 0x01, 0x91, 0x00, 0x85, 0x13, 0x95, 0x01,
    0x09, 0x01, 0x91, 0x00, 0x85, 0x14, 0x95, 0x01, 0x09, 0x01, 0x91, 0x00, 0x85, 0x15, 0x95, 0x01,
    0x09, 0x01, 0x91, 0x00, 0x85, 0x16, 0x95, 0x15, 0x09, 0x01, 0x91, 0x00, 0x85, 0x17, 0x95, 0x06,
    0x09, 0x01, 0x91, 0x00, 0x85, 0x18, 0x95, 0x15, 0x09, 0x01, 0x91, 0x00, 0x85, 0x19, 0x95, 0x01,
    0x09, 0x01, 0x91, 0x00, 0x85, 0x1a, 0x95, 0x01, 0x09, 0x01, 0x91, 0x00, 0x85, 0x20, 0x95, 0x06,
    0x09, 0x01, 0x81, 0x00, 0x85, 0x21, 0x95, 0x15, 0x09, 0x01, 0x81, 0x00, 0x85, 0x22, 0x95, 0x04,
    0x09, 0x01, 0x81, 0x00, 0x85, 0x30, 0x95, 0x02, 0x09, 0x01, 0x81, 0x00, 0x85, 0x31, 0x95, 0x05,
    0x09, 0x01, 0x81, 0x00, 0x85, 0x32, 0x95, 0x0a, 0x09, 0x01, 0x81, 0x00, 0x85, 0x33, 0x95, 0x11,
    0x09, 0x01, 0x81, 0x00, 0x85, 0x34, 0x95, 0x15, 0x09, 0x01, 0x81, 0x00, 0x85, 0x35, 0x95, 0x15,
    0x09, 0x01, 0x81, 0x00, 0x85, 0x36, 0x95, 0x15, 0x09, 0x01, 0x81, 0x00, 0x85, 0x37, 0x95, 0x15,
    0x09, 0x01, 0x81, 0x00, 0x85, 0x3d, 0x95, 0x15, 0x09, 0x01, 0x81, 0x00, 0x85, 0x3e, 0x95, 0x15,
    0x09, 0x01, 0x81, 0x00, 0x85, 0x3f, 0x95, 0x15, 0x09, 0x01, 0x81, 0x00, 0xc0, 0x09, 0x02, 0x07,
    0x35, 0x08, 0x35, 0x06, 0x09, 0x04, 0x09, 0x09, 0x01, 0x00, 0x09, 0x02, 0x08, 0x28, 0x00, 0x09,
    0x02, 0x09, 0x28, 0x01, 0x09, 0x02, 0x0a, 0x28, 0x01, 0x09, 0x02, 0x0b, 0x09, 0x01, 0x00, 0x09,
    0x02, 0x0c, 0x09, 0x0c, 0x80, 0x09, 0x02, 0x0d, 0x28, 0x00, 0x09, 0x02, 0x0e, 0x28, 0x00,
};

static uint16_t le16(const uint8_t *p) {
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint16_t be16(const uint8_t *p) {
    return (uint16_t)(p[0] << 8 | p[1]);
}

static uint8_t *put_le16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    return p + 2;
}

static uint8_t *put_be16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
    return p + 2;
}

static Channel *find_psm(uint16_t psm) {
    for (uint32_t i = 0; i < MAX_CHANNELS; ++i)
        if (s.channels[i].used && s.channels[i].psm == psm) return &s.channels[i];
    return NULL;
}

static Channel *find_cid(uint16_t cid) {
    const uint32_t i = (uint32_t)cid - CID_FIRST;
    return i < MAX_CHANNELS && s.channels[i].used ? &s.channels[i] : NULL;
}

static uint16_t local_cid(const Channel *ch) {
    return (uint16_t)(CID_FIRST + (ch - s.channels));
}

static Channel *open_channel(uint16_t psm, uint16_t remote_cid) {
    for (uint32_t i = 0; i < MAX_CHANNELS; ++i) {
        if (s.channels[i].used) continue;
        s.channels[i] = (Channel){.used = true, .psm = psm, .remote_cid = remote_cid};
        return &s.channels[i];
    }
    return NULL;
}

static bool channel_ready(const Channel *ch) {
    return ch && ch->remote_cid && ch->config_accepted && ch->guest_configured;
}

static void send_packet(uint16_t cid, const uint8_t *payload, uint32_t len) {
    uint8_t packet[MAX_PACKET];
    if (len + 4u > sizeof(packet)) return;
    put_le16(packet, len);
    put_le16(packet + 2, cid);
    memcpy(packet + 4, payload, len);
    s.send(packet, len + 4u);
}

static void send_signal(uint8_t code, uint8_t ident, const uint8_t *data, uint32_t len) {
    uint8_t command[MAX_PACKET - 4u];
    if (len + 4u > sizeof(command)) return;
    command[0] = code;
    command[1] = ident;
    put_le16(command + 2, len);
    memcpy(command + 4, data, len);
    send_packet(CID_SIGNAL, command, len + 4u);
}

static uint8_t next_ident(void) {
    if (++s.ident == 0) s.ident = 1;
    return s.ident;
}

static void on_connect_request(uint8_t ident, const uint8_t *p) {
    const uint16_t psm = le16(p), remote_cid = le16(p + 2);
    Channel *ch = find_psm(psm) ? NULL : open_channel(psm, remote_cid);
    uint8_t rsp[8];
    put_le16(rsp, ch ? local_cid(ch) : 0);
    put_le16(rsp + 2, remote_cid);
    put_le16(rsp + 4, ch ? CONNECT_OK : CONNECT_NO_RESOURCES);
    put_le16(rsp + 6, 0);
    send_signal(SIG_CONNECT_RSP, ident, rsp, sizeof(rsp));
}

static void on_connect_response(const uint8_t *p) {
    Channel *ch = find_cid(le16(p + 2));
    const uint16_t result = le16(p + 4);
    if (!ch || result == CONNECT_PENDING) return;
    if (result == CONNECT_OK) {
        ch->remote_cid = le16(p);
    } else {
        WHBLogPrintf("bt: guest refused channel psm=%02X result=%u", ch->psm, result);
        ch->used = false;
        s.opening_hid = false;
    }
}

static void on_config_request(uint8_t ident, const uint8_t *p, uint32_t len) {
    Channel *ch = find_cid(le16(p));
    uint8_t rsp[MAX_PACKET - 8u];
    const uint32_t options = len - 4u;
    if (!ch || options + 6u > sizeof(rsp)) return;
    put_le16(rsp, ch->remote_cid);
    put_le16(rsp + 2, 0);
    put_le16(rsp + 4, 0);
    memcpy(rsp + 6, p + 4, options);
    send_signal(SIG_CONFIG_RSP, ident, rsp, 6u + options);
    ch->guest_configured = true;
}

static void on_signal(const uint8_t *p, uint32_t len) {
    while (len >= 4) {
        const uint8_t code = p[0], ident = p[1];
        const uint32_t size = le16(p + 2);
        if (size > len - 4u) return;
        const uint8_t *data = p + 4;
        if (code == SIG_CONNECT_REQ && size >= 4) {
            on_connect_request(ident, data);
        } else if (code == SIG_CONNECT_RSP && size >= 8) {
            on_connect_response(data);
        } else if (code == SIG_CONFIG_REQ && size >= 4) {
            on_config_request(ident, data, size);
        } else if (code == SIG_CONFIG_RSP && size >= 6) {
            Channel *ch = find_cid(le16(data));
            if (ch && le16(data + 4) == 0) ch->config_accepted = true;
        } else if (code == SIG_DISCONNECT_REQ && size >= 4) {
            Channel *ch = find_cid(le16(data));
            if (ch) ch->used = false;
            send_signal(SIG_DISCONNECT_RSP, ident, data, 4);
        } else {
            WHBLogPrintf("bt: unhandled L2CAP signal %02X len=%u", code, size);
        }
        p += 4u + size;
        len -= 4u + size;
    }
}

static void on_sdp(const Channel *ch, const uint8_t *p, uint32_t len) {
    uint8_t rsp[MAX_PACKET - 4u];
    if (len < 5) return;
    rsp[1] = p[1];           // transaction id
    rsp[2] = p[2];

    if (p[0] == 0x02) {      // ServiceSearchRequest
        rsp[0] = 0x03;
        uint8_t *q = put_be16(rsp + 3, 9);
        q = put_be16(q, 1);
        q = put_be16(q, 1);
        q = put_be16(q, SDP_RECORD_HANDLE >> 16);
        q = put_be16(q, SDP_RECORD_HANDLE & 0xFFFFu);
        *q++ = 0;
        send_packet(ch->remote_cid, rsp, (uint32_t)(q - rsp));
    } else if (p[0] == 0x04 && len >= 14) {   // ServiceAttributeRequest
        const uint32_t list = 11, state = list + 2u + p[list + 1];
        if (state >= len) return;
        const uint32_t from = p[state] == 2 && state + 2 < len ? be16(&p[state + 1]) : 0;
        if (from >= sizeof(kServiceRecord)) return;
        const uint32_t left = sizeof(kServiceRecord) - from;
        const uint32_t n = left < SDP_CHUNK ? left : SDP_CHUNK;
        const bool more = n < left;

        rsp[0] = 0x05;
        uint8_t *q = put_be16(rsp + 3, 2u + n + (more ? 3u : 1u));
        q = put_be16(q, n);
        memcpy(q, kServiceRecord + from, n);
        q += n;
        *q++ = more ? 2 : 0;
        if (more) q = put_be16(q, from + n);
        send_packet(ch->remote_cid, rsp, (uint32_t)(q - rsp));
    }
}

void bt_link_reset(BtLinkSend send) {
    memset(&s, 0, sizeof(s));
    s.send = send;
}

void bt_link_connected(bool remote_initiated) {
    bt_link_reset(s.send);
    s.up = true;
    s.opening_hid = remote_initiated;
    wiimote_reset(bt_link_send_report);
}

void bt_link_receive(const uint8_t *packet, uint32_t len) {
    if (!s.up || len < 4 || le16(packet) != len - 4u) return;
    const uint16_t cid = le16(packet + 2);
    const uint8_t *data = packet + 4;
    len -= 4;
    if (cid == CID_SIGNAL) {
        on_signal(data, len);
        return;
    }

    const Channel *ch = find_cid(cid);
    if (!ch || len == 0) return;
    if (ch->psm == PSM_SDP) {
        on_sdp(ch, data, len);
    } else if (ch->psm == PSM_HID_CONTROL && data[0] == HID_SET_OUTPUT_REPORT) {
        const uint8_t handshake_ok = 0;
        send_packet(ch->remote_cid, &handshake_ok, 1);
        wiimote_output_report(data + 1, len - 1);
    } else if (ch->psm == PSM_HID_INTERRUPT && data[0] == HID_DATA_OUTPUT) {
        wiimote_output_report(data + 1, len - 1);
    }
}

// Returns true once the channel is fully configured.
static bool link_channel(uint16_t psm) {
    const Channel *ch = find_psm(psm);
    if (ch) return channel_ready(ch);
    ch = open_channel(psm, 0);
    if (!ch) return false;
    uint8_t req[4];
    put_le16(req, psm);
    put_le16(req + 2, local_cid(ch));
    send_signal(SIG_CONNECT_REQ, next_ident(), req, sizeof(req));
    return false;
}

void bt_link_update(void) {
    if (!s.up) return;
    for (uint32_t i = 0; i < MAX_CHANNELS; ++i) {
        Channel *ch = &s.channels[i];
        if (!ch->used || !ch->remote_cid || ch->config_sent) continue;
        uint8_t req[8];
        put_le16(req, ch->remote_cid);
        put_le16(req + 2, 0);
        req[4] = 1;          // MTU option
        req[5] = 2;
        put_le16(req + 6, REMOTE_MTU);
        ch->config_sent = true;
        send_signal(SIG_CONFIG_REQ, next_ident(), req, sizeof(req));
    }
    if (s.opening_hid && link_channel(PSM_HID_CONTROL) && link_channel(PSM_HID_INTERRUPT))
        s.opening_hid = false;
}

bool bt_link_hid_ready(void) {
    return s.up && channel_ready(find_psm(PSM_HID_INTERRUPT));
}

void bt_link_send_report(const uint8_t *report, uint32_t len) {
    const Channel *ch = find_psm(PSM_HID_INTERRUPT);
    uint8_t payload[32];
    if (!channel_ready(ch) || len + 1u > sizeof(payload)) return;
    payload[0] = HID_DATA_INPUT;
    memcpy(payload + 1, report, len);
    send_packet(ch->remote_cid, payload, len + 1u);
}
