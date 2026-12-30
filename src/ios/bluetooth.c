// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ios/bluetooth.h"

#include <string.h>

#include <whb/log.h>

#include "cpu/guest_clock.h"
#include "input/controller.h"
#include "input/wiimote.h"
#include "ios/bt_link.h"
#include "mem/wii_memory.h"
#include "mem/wii_mmio.h"

// USBV0 ioctlv request numbers
enum {
    USBV0_CTRLMSG = 0,
    USBV0_BLKMSG  = 1,
    USBV0_INTRMSG = 2,
    USBV0_SUSPEND = 5,
    USBV0_RESUME  = 6,
};

// USB endpoints of the Bluetooth controller.
enum {
    EP_HCI_CTRL     = 0x00,
    EP_HCI_EVENT    = 0x81,
    EP_ACL_DATA_IN  = 0x82,
    EP_ACL_DATA_OUT = 0x02,
};

// HCI opcodes
enum {
    HCI_CMD_INQUIRY               = 0x0401,
    HCI_CMD_CREATE_CON            = 0x0405,
    HCI_CMD_DISCONNECT            = 0x0406,
    HCI_CMD_ACCEPT_CON            = 0x0409,
    HCI_CMD_LINK_KEY_REP          = 0x040B,
    HCI_CMD_LINK_KEY_NEG_REP      = 0x040C,
    HCI_CMD_CHANGE_CON_PACKET     = 0x040F,
    HCI_CMD_AUTH_REQ              = 0x0411,
    HCI_CMD_REMOTE_NAME_REQ       = 0x0419,
    HCI_CMD_READ_REMOTE_FEATURES  = 0x041B,
    HCI_CMD_READ_REMOTE_VER       = 0x041D,
    HCI_CMD_READ_CLOCK_OFFSET     = 0x041F,
    HCI_CMD_SNIFF_MODE            = 0x0803,
    HCI_CMD_WRITE_LINK_POLICY     = 0x080D,
    HCI_CMD_DELETE_STORED_LINK_KEY = 0x0C12,
    HCI_CMD_WRITE_SUPERVISION_TIMEOUT = 0x0C37,
    HCI_CMD_RESET                 = 0x0C03,
    HCI_CMD_SET_EVENT_FILTER      = 0x0C05,
    HCI_CMD_WRITE_PIN_TYPE        = 0x0C0A,
    HCI_CMD_READ_STORED_LINK_KEY  = 0x0C0D,
    HCI_CMD_WRITE_LOCAL_NAME      = 0x0C13,
    HCI_CMD_WRITE_PAGE_TIMEOUT    = 0x0C18,
    HCI_CMD_WRITE_SCAN_ENABLE     = 0x0C1A,
    HCI_CMD_WRITE_UNIT_CLASS      = 0x0C24,
    HCI_CMD_HOST_BUFFER_SIZE      = 0x0C33,
    HCI_CMD_WRITE_INQUIRY_SCAN_TYPE = 0x0C43,
    HCI_CMD_WRITE_INQUIRY_MODE    = 0x0C45,
    HCI_CMD_WRITE_PAGE_SCAN_TYPE  = 0x0C47,
    HCI_CMD_READ_LOCAL_VER        = 0x1001,
    HCI_CMD_READ_LOCAL_FEATURES   = 0x1003,
    HCI_CMD_READ_BUFFER_SIZE      = 0x1005,
    HCI_CMD_READ_BDADDR           = 0x1009,
};

enum {
    HCI_EVENT_INQUIRY_COMPL       = 0x01,
    HCI_EVENT_INQUIRY_RESULT      = 0x02,
    HCI_EVENT_CON_COMPL           = 0x03,
    HCI_EVENT_CON_REQ             = 0x04,
    HCI_EVENT_DISCON_COMPL        = 0x05,
    HCI_EVENT_AUTH_COMPL          = 0x06,
    HCI_EVENT_REMOTE_NAME         = 0x07,
    HCI_EVENT_REMOTE_FEATURES     = 0x0B,
    HCI_EVENT_REMOTE_VER          = 0x0C,
    HCI_EVENT_COMMAND_COMPL       = 0x0E,
    HCI_EVENT_COMMAND_STATUS      = 0x0F,
    HCI_EVENT_ROLE_CHANGE         = 0x12,
    HCI_EVENT_NUM_COMPL_PKTS      = 0x13,
    HCI_EVENT_MODE_CHANGE         = 0x14,
    HCI_EVENT_RETURN_LINK_KEYS    = 0x15,
    HCI_EVENT_CLOCK_OFFSET        = 0x1C,
    HCI_EVENT_PACKET_TYPE         = 0x1D,
};

#define HCI_SCAN_PAGE        0x02u
#define HCI_ERR_PAGE_TIMEOUT 0x04u
#define REMOTE_HANDLE        0x0100u
#define REMOTE_NAME          "Nintendo RVL-CNT-01"
#define REMOTE_CLOCK_OFFSET  0x3818u
#define REPORT_CYCLES        (GUEST_CLOCK_CPU_HZ / 100u)

// Controller buffer advertisement.
#define ACL_PKT_SIZE 339
#define ACL_PKT_NUM  10
#define SCO_PKT_SIZE 64
#define SCO_PKT_NUM  0

#define BT_EVENT_BUF   260u
#define BT_EVENT_MAX   32u

#define BT_ACL_MAX     32u

typedef struct {
    uint8_t  buf[BT_EVENT_BUF];
    uint32_t size;
} BtEvent;

typedef enum { REMOTE_IDLE, REMOTE_REQUESTED, REMOTE_CONNECTED } RemoteState;

static struct {
    bool     opened;

    BtEvent  events[BT_EVENT_MAX];
    uint32_t ev_head;
    uint32_t ev_count;

    // A parked HCI-event interrupt-IN transfer awaiting the next event.
    bool     hci_held;
    uint32_t hci_block;
    uint32_t hci_buf;
    uint32_t hci_buf_len;

    BtEvent  acl[BT_ACL_MAX];
    uint32_t acl_head;
    uint32_t acl_count;
    bool     acl_held;
    uint32_t acl_block;
    uint32_t acl_buf;
    uint32_t acl_buf_len;

    RemoteState remote;
    uint8_t  remote_bd[6];
    uint32_t completed_packets;
    uint64_t next_report;

    uint8_t  scan_enable;
    uint8_t  controller_bd[6];

} s_bt;

static uint8_t s_remote_bd[6] = {0x11, 0x02, 0x19, 0x79, 0x00, 0x00};

static void bt_queue_acl(const uint8_t *packet, uint32_t len) {
    if (s_bt.acl_count >= BT_ACL_MAX || len + 4u > BT_EVENT_BUF) return;
    BtEvent *e = &s_bt.acl[(s_bt.acl_head + s_bt.acl_count) % BT_ACL_MAX];
    ++s_bt.acl_count;
    e->buf[0] = REMOTE_HANDLE & 0xFFu;
    e->buf[1] = 0x20u | REMOTE_HANDLE >> 8;
    e->buf[2] = (uint8_t)len;
    e->buf[3] = (uint8_t)(len >> 8);
    memcpy(&e->buf[4], packet, len);
    e->size = len + 4u;
}

void bluetooth_reset(void) {
    memset(&s_bt, 0, sizeof s_bt);
    memcpy(s_bt.remote_bd, s_remote_bd, sizeof s_bt.remote_bd);
    static const uint8_t bd[6] = {0x11, 0x11, 0x11, 0x11, 0x11, 0x11};
    memcpy(s_bt.controller_bd, bd, sizeof bd);
    bt_link_reset(bt_queue_acl);
}

void bluetooth_set_remote_address(const uint8_t bd[6]) {
    memcpy(s_remote_bd, bd, sizeof(s_remote_bd));
}

static BtEvent *bt_event_alloc(void) {
    if (s_bt.ev_count >= BT_EVENT_MAX)
        return NULL;
    uint32_t tail = (s_bt.ev_head + s_bt.ev_count) % BT_EVENT_MAX;
    ++s_bt.ev_count;
    BtEvent *e = &s_bt.events[tail];
    e->size = 0;
    return e;
}

static void bt_command_complete(uint16_t opcode, const uint8_t *data, uint32_t data_size) {
    if (data_size + 5u > BT_EVENT_BUF)
        return;
    BtEvent *e = bt_event_alloc();
    if (!e)
        return;
    e->buf[0] = HCI_EVENT_COMMAND_COMPL;
    e->buf[1] = (uint8_t)(3u + data_size);  // num_cmd_pkts + opcode + params
    e->buf[2] = 0x01;                       // number of allowed HCI command packets
    e->buf[3] = (uint8_t)(opcode & 0xFF);
    e->buf[4] = (uint8_t)(opcode >> 8);
    if (data && data_size)
        memcpy(&e->buf[5], data, data_size);
    e->size = 5u + data_size;
}

static void bt_status_complete(uint16_t opcode) {
    uint8_t status = 0x00;
    bt_command_complete(opcode, &status, 1);
}

static void bt_event(uint8_t type, const uint8_t *data, uint32_t len) {
    BtEvent *e = len + 2u <= BT_EVENT_BUF ? bt_event_alloc() : NULL;
    if (!e) return;
    e->buf[0] = type;
    e->buf[1] = (uint8_t)len;
    memcpy(&e->buf[2], data, len);
    e->size = len + 2u;
}

static void bt_command_status(uint16_t opcode) {
    const uint8_t p[4] = {0, 1, (uint8_t)opcode, (uint8_t)(opcode >> 8)};
    bt_event(HCI_EVENT_COMMAND_STATUS, p, sizeof p);
}

static void bt_connection_complete(const uint8_t bd[6], uint8_t status) {
    uint8_t p[11] = {status, REMOTE_HANDLE & 0xFF, REMOTE_HANDLE >> 8};
    memcpy(&p[3], bd, 6);
    p[9] = 1;
    bt_event(HCI_EVENT_CON_COMPL, p, sizeof p);
}

static void bt_connect(const uint8_t bd[6], bool remote_initiated) {
    const bool ok = memcmp(bd, s_bt.remote_bd, 6) == 0 && s_bt.remote != REMOTE_CONNECTED;
    if (ok) {
        s_bt.remote = REMOTE_CONNECTED;
        bt_link_connected(remote_initiated);
        WHBLogPrint("bt: remote connected");
    }
    bt_connection_complete(bd, ok ? 0 : HCI_ERR_PAGE_TIMEOUT);
}

static bool bt_execute_link_command(uint16_t opcode, uint32_t param_ea) {
    uint8_t in[16];
    wii_mem_read(in, param_ea, sizeof in);
    const uint8_t handle[2] = {in[0], in[1]};

    switch (opcode) {
    case HCI_CMD_INQUIRY: {
        const bool found = s_bt.remote != REMOTE_CONNECTED;
        bt_command_status(opcode);
        if (found) {
            uint8_t p[15] = {1};
            memcpy(&p[1], s_bt.remote_bd, 6);
            p[7] = 1;
            p[10] = 0x00; p[11] = 0x04; p[12] = 0x48;
            p[13] = REMOTE_CLOCK_OFFSET & 0xFF;
            p[14] = REMOTE_CLOCK_OFFSET >> 8;
            bt_event(HCI_EVENT_INQUIRY_RESULT, p, sizeof p);
        }
        const uint8_t done[2] = {0, found};
        bt_event(HCI_EVENT_INQUIRY_COMPL, done, sizeof done);
        return true;
    }
    case HCI_CMD_CREATE_CON:
        bt_command_status(opcode);
        bt_connect(in, false);
        return true;
    case HCI_CMD_ACCEPT_CON:
        bt_command_status(opcode);
        if (in[6] == 0) {
            uint8_t p[8] = {0};
            memcpy(&p[1], in, 6);
            bt_event(HCI_EVENT_ROLE_CHANGE, p, sizeof p);
        }
        bt_connect(in, true);
        return true;
    case HCI_CMD_DISCONNECT: {
        const uint8_t p[4] = {0, handle[0], handle[1], in[2]};
        bt_command_status(opcode);
        bt_event(HCI_EVENT_DISCON_COMPL, p, sizeof p);
        s_bt.remote = REMOTE_IDLE;
        s_bt.acl_count = 0;
        bt_link_reset(bt_queue_acl);
        WHBLogPrintf("bt: guest disconnected the remote (reason %02X)", in[2]);
        return true;
    }
    case HCI_CMD_AUTH_REQ: {
        const uint8_t p[3] = {0, handle[0], handle[1]};
        bt_command_status(opcode);
        bt_event(HCI_EVENT_AUTH_COMPL, p, sizeof p);
        return true;
    }
    case HCI_CMD_REMOTE_NAME_REQ: {
        uint8_t p[1 + 6 + 248] = {0};
        memcpy(&p[1], in, 6);
        memcpy(&p[7], REMOTE_NAME, sizeof REMOTE_NAME);
        bt_command_status(opcode);
        bt_event(HCI_EVENT_REMOTE_NAME, p, sizeof p);
        return true;
    }
    case HCI_CMD_READ_REMOTE_FEATURES: {
        const uint8_t p[11] = {0, handle[0], handle[1],
                               0xBC, 0x02, 0x04, 0x38, 0x08, 0x00, 0x00, 0x00};
        bt_command_status(opcode);
        bt_event(HCI_EVENT_REMOTE_FEATURES, p, sizeof p);
        return true;
    }
    case HCI_CMD_READ_REMOTE_VER: {
        const uint8_t p[8] = {0, handle[0], handle[1], 0x02, 0x0F, 0x00, 0x29, 0x02};
        bt_command_status(opcode);
        bt_event(HCI_EVENT_REMOTE_VER, p, sizeof p);
        return true;
    }
    case HCI_CMD_READ_CLOCK_OFFSET: {
        const uint8_t p[5] = {0, handle[0], handle[1],
                              REMOTE_CLOCK_OFFSET & 0xFF, REMOTE_CLOCK_OFFSET >> 8};
        bt_command_status(opcode);
        bt_event(HCI_EVENT_CLOCK_OFFSET, p, sizeof p);
        return true;
    }
    case HCI_CMD_CHANGE_CON_PACKET: {
        const uint8_t p[5] = {0, handle[0], handle[1], in[2], in[3]};
        bt_command_status(opcode);
        bt_event(HCI_EVENT_PACKET_TYPE, p, sizeof p);
        return true;
    }
    case HCI_CMD_SNIFF_MODE: {
        const uint8_t p[6] = {0, handle[0], handle[1], 0x02, in[2], in[3]};
        bt_command_status(opcode);
        bt_event(HCI_EVENT_MODE_CHANGE, p, sizeof p);
        return true;
    }
    case HCI_CMD_WRITE_LINK_POLICY:
    case HCI_CMD_WRITE_SUPERVISION_TIMEOUT: {
        const uint8_t p[3] = {0, handle[0], handle[1]};
        bt_command_complete(opcode, p, sizeof p);
        return true;
    }
    case HCI_CMD_LINK_KEY_REP:
    case HCI_CMD_LINK_KEY_NEG_REP: {
        uint8_t p[7] = {0};
        memcpy(&p[1], in, 6);
        bt_command_complete(opcode, p, sizeof p);
        return true;
    }
    case HCI_CMD_DELETE_STORED_LINK_KEY: {
        const uint8_t p[3] = {0};
        bt_command_complete(opcode, p, sizeof p);
        return true;
    }
    default:
        return false;
    }
}

// Handle one HCI command packet from the control endpoint.
static void bt_execute_hci_command(uint32_t data_ea) {
    uint16_t opcode = (uint16_t)(wii_read_u8(data_ea) | (wii_read_u8(data_ea + 1) << 8));
    if (bt_execute_link_command(opcode, data_ea + 3)) return;

    switch (opcode) {
    case HCI_CMD_READ_BUFFER_SIZE: {
        uint8_t rp[8];
        rp[0] = 0x00;                          // status
        rp[1] = (uint8_t)(ACL_PKT_SIZE & 0xFF);
        rp[2] = (uint8_t)(ACL_PKT_SIZE >> 8);  // max_acl_size
        rp[3] = SCO_PKT_SIZE;                  // max_sco_size
        rp[4] = (uint8_t)(ACL_PKT_NUM & 0xFF);
        rp[5] = (uint8_t)(ACL_PKT_NUM >> 8);   // num_acl_pkts
        rp[6] = (uint8_t)(SCO_PKT_NUM & 0xFF);
        rp[7] = (uint8_t)(SCO_PKT_NUM >> 8);   // num_sco_pkts
        bt_command_complete(opcode, rp, sizeof rp);
        break;
    }
    case HCI_CMD_READ_LOCAL_VER: {
        // status, hci_version, hci_revision(2), lmp_version, manufacturer(2),
        // lmp_subversion(2)
        static const uint8_t rp[9] = {0x00, 0x03, 0xA7, 0x40, 0x03,
                                      0x0F, 0x00, 0x0E, 0x43};
        bt_command_complete(opcode, rp, sizeof rp);
        break;
    }
    case HCI_CMD_READ_BDADDR: {
        uint8_t rp[7];
        rp[0] = 0x00;
        memcpy(&rp[1], s_bt.controller_bd, 6);
        bt_command_complete(opcode, rp, sizeof rp);
        break;
    }
    case HCI_CMD_READ_LOCAL_FEATURES: {
        static const uint8_t rp[9] = {0x00, 0xFF, 0xFF, 0x8D, 0xFE,
                                      0x9B, 0xF9, 0x00, 0x80};
        bt_command_complete(opcode, rp, sizeof rp);
        break;
    }
    case HCI_CMD_READ_STORED_LINK_KEY: {
        uint8_t rp[5];
        const bool all = wii_read_u8(data_ea + 9) == 1;
        uint8_t keys[1 + 6 + 16] = {all};
        memcpy(&keys[1], s_bt.remote_bd, 6);
        memset(&keys[7], 0xA0, 16);
        bt_event(HCI_EVENT_RETURN_LINK_KEYS, keys, all ? sizeof keys : 1);
        rp[0] = 0x00;
        rp[1] = 0xFF; rp[2] = 0x00;  // max_num_keys
        rp[3] = all;  rp[4] = 0x00;  // num_keys_read
        bt_command_complete(opcode, rp, sizeof rp);
        break;
    }
    case HCI_CMD_WRITE_SCAN_ENABLE:
        s_bt.scan_enable = wii_read_u8(data_ea + 3);
        bt_status_complete(opcode);
        break;

    case HCI_CMD_RESET:
    case HCI_CMD_SET_EVENT_FILTER:
    case HCI_CMD_WRITE_PIN_TYPE:
    case HCI_CMD_WRITE_LOCAL_NAME:
    case HCI_CMD_WRITE_PAGE_TIMEOUT:
    case HCI_CMD_WRITE_UNIT_CLASS:
    case HCI_CMD_HOST_BUFFER_SIZE:
    case HCI_CMD_WRITE_INQUIRY_SCAN_TYPE:
    case HCI_CMD_WRITE_INQUIRY_MODE:
    case HCI_CMD_WRITE_PAGE_SCAN_TYPE:
        bt_status_complete(opcode);
        break;

    default:
        bt_status_complete(opcode);
        break;
    }
}

static bool bt_complete_held(BtEvent *queue, uint32_t capacity, uint32_t *head, uint32_t *count,
                             bool *held, uint32_t block, uint32_t buf, uint32_t buf_len) {
    if (!*held || *count == 0 || !wii_mmio_ipc_reply_free()) return false;
    const BtEvent *e = &queue[*head];
    const uint32_t n = e->size <= buf_len ? e->size : buf_len;
    if (n) wii_mem_write(buf, e->buf, n);
    wii_write_u32(block + 0x04, n);
    *head = (*head + 1) % capacity;
    --*count;
    *held = false;
    wii_mmio_ipc_post_reply(block);
    return true;
}

static void bt_update_remote(void) {
    if (s_bt.remote == REMOTE_IDLE && (s_bt.scan_enable & HCI_SCAN_PAGE)) {
        uint8_t p[10];
        memcpy(p, s_bt.remote_bd, 6);
        p[6] = 0x00; p[7] = 0x04; p[8] = 0x48;
        p[9] = 1;                              // ACL link
        bt_event(HCI_EVENT_CON_REQ, p, sizeof p);
        s_bt.remote = REMOTE_REQUESTED;
    }
    if (s_bt.remote != REMOTE_CONNECTED) return;

    bt_link_update();
    if (s_bt.completed_packets && s_bt.ev_count < BT_EVENT_MAX) {
        const uint8_t p[5] = {1, REMOTE_HANDLE & 0xFF, REMOTE_HANDLE >> 8,
                              (uint8_t)s_bt.completed_packets, 0};
        bt_event(HCI_EVENT_NUM_COMPL_PKTS, p, sizeof p);
        s_bt.completed_packets = 0;
    }

    const uint64_t now = guest_clock_cycles();
    if (now < s_bt.next_report || !bt_link_hid_ready()) return;
    s_bt.next_report = now + REPORT_CYCLES;
    if (s_bt.acl_count > BT_ACL_MAX / 4u) return;
    wiimote_update(controller_wiimote());
}

void bluetooth_update(void) {
    if (!s_bt.opened) return;
    bt_update_remote();
    if (bt_complete_held(s_bt.events, BT_EVENT_MAX, &s_bt.ev_head, &s_bt.ev_count,
                         &s_bt.hci_held, s_bt.hci_block, s_bt.hci_buf, s_bt.hci_buf_len))
        return;
    if (s_bt.ev_count == 0)
        bt_complete_held(s_bt.acl, BT_ACL_MAX, &s_bt.acl_head, &s_bt.acl_count,
                         &s_bt.acl_held, s_bt.acl_block, s_bt.acl_buf, s_bt.acl_buf_len);
}

static void bt_receive_acl(uint32_t ea, uint32_t size) {
    uint8_t packet[ACL_PKT_SIZE + 4];
    if (size < 4 || size > sizeof packet) return;
    wii_mem_read(packet, ea, size);
    const uint32_t len = packet[2] | (uint32_t)packet[3] << 8;
    const uint32_t handle = (packet[0] | (uint32_t)packet[1] << 8) & 0xFFFu;
    if (handle != REMOTE_HANDLE || len > size - 4u) return;
    ++s_bt.completed_packets;
    bt_link_receive(packet + 4, len);
}

static int32_t bt_open(const char *path, int32_t mode) {
    (void)path;
    (void)mode;
    bluetooth_reset();
    s_bt.opened = true;
    return IOS_IPC_SUCCESS;
}

static void bt_close(int32_t fd) {
    (void)fd;
    s_bt.opened = false;
    s_bt.hci_held = false;
    s_bt.acl_held = false;
}

static int32_t bt_ioctl(int32_t fd, uint32_t request,
                        uint32_t in_ea, uint32_t in_len,
                        uint32_t io_ea, uint32_t io_len) {
    (void)fd; (void)in_ea; (void)in_len; (void)io_ea; (void)io_len;
    if (request == USBV0_SUSPEND || request == USBV0_RESUME)
        return IOS_IPC_SUCCESS;
    return IOS_IPC_SUCCESS;
}

static int32_t bt_ioctlv(int32_t fd, uint32_t request,
                         uint32_t in_count, uint32_t io_count,
                         const IosIoVector *vectors) {
    (void)fd;
    if (io_count == 0)
        return IOS_IPC_EINVAL;
    const IosIoVector *data = &vectors[in_count];

    switch (request) {
    case USBV0_CTRLMSG:
        bt_execute_hci_command(data->addr);
        return (int32_t)data->size;

    case USBV0_INTRMSG: {
        uint8_t endpoint = (in_count >= 1) ? wii_read_u8(vectors[0].addr) : 0;
        if (endpoint != EP_HCI_EVENT)
            return IOS_IPC_SUCCESS;
        if (s_bt.ev_count > 0) {
            BtEvent *e = &s_bt.events[s_bt.ev_head];
            uint32_t n = e->size <= data->size ? e->size : data->size;
            if (n)
                wii_mem_write(data->addr, e->buf, n);
            s_bt.ev_head = (s_bt.ev_head + 1) % BT_EVENT_MAX;
            --s_bt.ev_count;
            return (int32_t)n;
        }
        s_bt.hci_held = true;
        s_bt.hci_block = ios_ipc_current_block();
        s_bt.hci_buf = data->addr;
        s_bt.hci_buf_len = data->size;
        return IOS_IPC_ASYNC;
    }

    case USBV0_BLKMSG: {
        uint8_t endpoint = (in_count >= 1) ? wii_read_u8(vectors[0].addr) : 0;
        if (endpoint == EP_ACL_DATA_IN) {
            s_bt.acl_held = true;
            s_bt.acl_block = ios_ipc_current_block();
            s_bt.acl_buf = data->addr;
            s_bt.acl_buf_len = data->size;
            return IOS_IPC_ASYNC;
        }
        if (endpoint == EP_ACL_DATA_OUT)
            bt_receive_acl(data->addr, data->size);
        return (int32_t)data->size;
    }

    default:
        return IOS_IPC_SUCCESS;
    }
}

static const IosDevice s_device = {
    "/dev/usb/oh1/57e/305", bt_open, bt_close, bt_ioctl, bt_ioctlv,
};

const IosDevice *bluetooth_device(void) {
    return &s_device;
}
