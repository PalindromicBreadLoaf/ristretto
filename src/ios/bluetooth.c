// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ios/bluetooth.h"

#include <string.h>

#include <whb/log.h>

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

#define HCI_EVENT_COMMAND_COMPL   0x0E

// Controller buffer advertisement.
#define ACL_PKT_SIZE 339
#define ACL_PKT_NUM  10
#define SCO_PKT_SIZE 64
#define SCO_PKT_NUM  0

#define BT_EVENT_BUF   256u
#define BT_EVENT_MAX   32u

typedef struct {
    uint8_t  buf[BT_EVENT_BUF];
    uint32_t size;
} BtEvent;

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

    uint8_t  scan_enable;
    uint8_t  controller_bd[6];

    uint32_t log_budget;
} s_bt;

void bluetooth_reset(void) {
    memset(&s_bt, 0, sizeof s_bt);
    static const uint8_t bd[6] = {0x11, 0x11, 0x11, 0x11, 0x11, 0x11};
    memcpy(s_bt.controller_bd, bd, sizeof bd);
    s_bt.log_budget = 64;
}

static void bt_log(const char *fmt_tag, uint32_t a, uint32_t b) {
    if (s_bt.log_budget == 0)
        return;
    --s_bt.log_budget;
    WHBLogPrintf("bt: %s a=0x%04X b=0x%04X", fmt_tag, a, b);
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

// Handle one HCI command packet from the control endpoint.
static void bt_execute_hci_command(uint32_t data_ea) {
    uint16_t opcode = (uint16_t)(wii_read_u8(data_ea) | (wii_read_u8(data_ea + 1) << 8));
    bt_log("hci cmd", opcode, 0);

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
        rp[0] = 0x00;
        rp[1] = 0xFF; rp[2] = 0x00;  // max_num_keys
        rp[3] = 0x00; rp[4] = 0x00;  // num_keys_read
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

// Copy the head event into a held endpoint buffer.
static void bt_deliver_to_held(void) {
    if (!s_bt.hci_held || s_bt.ev_count == 0 || !wii_mmio_ipc_reply_free())
        return;

    BtEvent *e = &s_bt.events[s_bt.ev_head];
    uint32_t n = e->size <= s_bt.hci_buf_len ? e->size : s_bt.hci_buf_len;
    if (n)
        wii_mem_write(s_bt.hci_buf, e->buf, n);
    wii_write_u32(s_bt.hci_block + 0x04, n);

    s_bt.ev_head = (s_bt.ev_head + 1) % BT_EVENT_MAX;
    --s_bt.ev_count;
    s_bt.hci_held = false;

    wii_mmio_ipc_post_reply(s_bt.hci_block);
}

void bluetooth_update(void) {
    bt_deliver_to_held();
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
        if (endpoint == EP_ACL_DATA_IN)
            return IOS_IPC_ASYNC;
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
