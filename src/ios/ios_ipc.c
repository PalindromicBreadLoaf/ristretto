// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ios/ios_ipc.h"

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <coreinit/filesystem_fsa.h>
#include <whb/log.h>

#include "disc/disc.h"
#include "disc/disc_async.h"
#include "input/wiimote.h"
#include "boot/boot.h"
#include "ios/bluetooth.h"
#include "ios/es_formats.h"
#include "ios/mocha.h"
#include "ios/netkd.h"
#include "ios/stm.h"
#include "ios/region.h"
#include "mem/wii_exi.h"
#include "mem/wii_dirty.h"
#include "mem/wii_memory.h"
#include "mem/wii_mmio.h"

// Starlet ABI
#define IPC_OFF_CMD    0x00
#define IPC_OFF_RESULT 0x04
#define IPC_OFF_FD     0x08
#define IPC_OFF_ARG0   0x0C
#define IPC_OFF_ARG1   0x10
#define IPC_OFF_ARG2   0x14
#define IPC_OFF_ARG3   0x18
#define IPC_OFF_ARG4   0x1C

#define IOS_MAX_PATH 64
#define IOS_MAX_FDS 32

#define VWII_NAND_DEVICE "/dev/slccmpt01"
#define VWII_NAND_MOUNT  "/vol/storage_slccmpt01"
#define VWII_NAND_DMA_CHUNK 0x4000u

typedef struct {
    const uint8_t *bytes;
    uint32_t at, size;
} Overlay;

#define MAX_OVERLAYS 2u

typedef enum {
    IOS_FD_DEVICE,
    IOS_FD_VWII_FILE,
} IosFdKind;

static struct {
    bool used;
    IosFdKind kind;
    const IosDevice *dev;
    FSAFileHandle vwii_file;
    uint32_t size;
    uint32_t position;
    bool writable;
    Overlay overlays[MAX_OVERLAYS];
    bool is_sysconf;
} s_fds[IOS_MAX_FDS];
static uint32_t s_current_block;

uint32_t ios_ipc_current_block(void) {
    return s_current_block;
}

static void di_complete_reads(void);
static void di_reset(void);

void ios_ipc_update(void) {
    bluetooth_update();
    di_complete_reads();
}

static struct {
    bool fsa_initialized;
    bool mounted;
    bool ready;
    FSAClientHandle client;
    char probe_path[IOS_MAX_PATH];
} s_vwii_nand = {.client = -1};

static uint8_t s_vwii_dma[VWII_NAND_DMA_CHUNK] __attribute__((aligned(0x40)));

static int32_t vwii_fsa_to_ios(FSError error) {
    switch (error) {
    case FS_ERROR_OK:
        return IOS_IPC_SUCCESS;
    case FS_ERROR_NOT_FOUND:
        return ISFS_ENOENT;
    // Libraries see if a file is missing by listing it as a dir.
    // This seems really dumb, no? Like sure it works but c'mon Ninty, you can do better.
    case FS_ERROR_NOT_FILE:
    case FS_ERROR_NOT_DIR:
        return ISFS_EINVAL;
    case FS_ERROR_ACCESS_ERROR:
    case FS_ERROR_PERMISSION_ERROR:
    case FS_ERROR_WRITE_PROTECTED:
        return ISFS_EACCES;
    case FS_ERROR_ALREADY_EXISTS:
        return ISFS_EEXIST;
    case FS_ERROR_NOT_EMPTY:
        return ISFS_ENOTEMPTY;
    case FS_ERROR_STORAGE_FULL:
    case FS_ERROR_JOURNAL_FULL:
    case FS_ERROR_FILE_TOO_BIG:
        return ISFS_ENOSPC;
    case FS_ERROR_MAX_FILES:
    case FS_ERROR_OUT_OF_RESOURCES:
        return ISFS_EMFILE;
    case FS_ERROR_DATA_CORRUPTED:
        return ISFS_ECORRUPT;
    case FS_ERROR_MEDIA_ERROR:
        return ISFS_EIO;
    default:
        return ISFS_EINVAL;
    }
}

static bool vwii_make_host_path(const char *guest_path, char *host_path, size_t host_cap) {
    if (!guest_path || guest_path[0] != '/' || strstr(guest_path, "..")) return false;

    int written = snprintf(host_path, host_cap, "%s%s", VWII_NAND_MOUNT, guest_path);
    return written >= 0 && (size_t)written < host_cap;
}

static int32_t vwii_open_file(const char *guest_path, FSAFileHandle *out_file,
                              uint32_t *out_size, int32_t mode) {
    if (!s_vwii_nand.ready) return ISFS_ENOENT;

    char host_path[FS_MAX_PATH + 1];
    if (!vwii_make_host_path(guest_path, host_path, sizeof(host_path))) return ISFS_EINVAL;

    const char *fsa_mode;
    switch (mode) {
    case IOS_GUEST_OPEN_NONE:
    case IOS_GUEST_OPEN_READ:
        fsa_mode = "r";
        break;
    case IOS_GUEST_OPEN_WRITE:
    case IOS_GUEST_OPEN_RW:
        fsa_mode = "r+";
        break;
    default:
        return ISFS_EINVAL;
    }

    FSAFileHandle file = 0;
    FSError error = FSAOpenFileEx(s_vwii_nand.client, host_path, fsa_mode, (FSMode)0,
                                  FS_OPEN_FLAG_NONE, 0, &file);
    if (error != FS_ERROR_OK) return vwii_fsa_to_ios(error);

    FSAStat stat;
    error = FSAGetStatFile(s_vwii_nand.client, file, &stat);
    if (error != FS_ERROR_OK) {
        FSACloseFile(s_vwii_nand.client, file);
        return vwii_fsa_to_ios(error);
    }

    *out_file = file;
    *out_size = stat.size;
    return IOS_IPC_SUCCESS;
}

int32_t ios_ipc_read_nand(const char *path, void *dst, uint32_t length) {
    FSAFileHandle file = 0;
    uint32_t size = 0;
    const int32_t rc = vwii_open_file(path, &file, &size, IOS_GUEST_OPEN_READ);
    if (rc < 0) return rc;
    if (length > sizeof(s_vwii_dma)) length = sizeof(s_vwii_dma);
    const FSError got = FSAReadFile(s_vwii_nand.client, s_vwii_dma, 1, length, file, 0);
    FSACloseFile(s_vwii_nand.client, file);
    if (got < 0) return vwii_fsa_to_ios(got);
    memcpy(dst, s_vwii_dma, (uint32_t)got);
    return (int32_t)got;
}

static int32_t vwii_read_file(FSAFileHandle file, uint32_t dst_ea, uint32_t length) {
    if (!wii_mem_range(dst_ea, length)) return IOS_IPC_EINVAL;

    uint32_t copied = 0;
    while (copied < length) {
        uint32_t want = length - copied;
        if (want > sizeof(s_vwii_dma)) want = sizeof(s_vwii_dma);

        FSError got = FSAReadFile(s_vwii_nand.client, s_vwii_dma, 1, want, file, 0);
        if (got < 0) return copied ? (int32_t)copied : vwii_fsa_to_ios(got);
        if (got == 0) break;

        wii_mem_write(dst_ea + copied, s_vwii_dma, (uint32_t)got);
        copied += (uint32_t)got;
        if ((uint32_t)got < want) break;
    }
    return (int32_t)copied;
}

// SYSCONF
#define SYSCONF_BIG_ARRAY 1u
#define SYSCONF_BYTE      3u
#define SYSCONF_LONG      5u

static bool sysconf_find(const uint8_t *file, uint32_t size, uint32_t type, const char *name,
                         const uint8_t **data, uint32_t *len) {
    if (size < 6 || memcmp(file, "SCv0", 4) != 0) return false;
    const uint32_t count = file[4] << 8 | file[5], name_len = (uint32_t)strlen(name);
    for (uint32_t i = 0; i < count && 8 + i * 2 <= size; ++i) {
        const uint32_t at = file[6 + i * 2] << 8 | file[7 + i * 2];
        if (at + 3 + name_len > size || file[at] >> 5 != type ||
            (file[at] & 0x1Fu) + 1u != name_len || memcmp(&file[at + 1], name, name_len) != 0)
            continue;
        const uint8_t *p = &file[at + 1 + name_len];
        const bool array = type == SYSCONF_BIG_ARRAY;
        *len = array ? (uint32_t)(p[0] << 8 | p[1]) + 1u : type == SYSCONF_LONG ? 4u : 1u;
        *data = array ? p + 2 : p;
        return (uint32_t)(*data - file) + *len <= size;
    }
    return false;
}

static void adopt_console_settings(void) {
    static uint8_t sysconf[0x4000] __attribute__((aligned(0x40)));
    FSAFileHandle file = 0;
    if (FSAOpenFileEx(s_vwii_nand.client, VWII_NAND_MOUNT "/shared2/sys/SYSCONF", "r",
                      (FSMode)0, FS_OPEN_FLAG_NONE, 0, &file) != FS_ERROR_OK)
        return;
    const FSError got = FSAReadFile(s_vwii_nand.client, sysconf, 1, sizeof(sysconf), file, 0);
    FSACloseFile(s_vwii_nand.client, file);

    const uint8_t *pads, *bias, *bar;
    uint32_t len;
    if (got > 0 && sysconf_find(sysconf, (uint32_t)got, SYSCONF_LONG, "IPL.CB", &bias, &len))
        wii_exi_set_counter_bias((uint32_t)bias[0] << 24 | bias[1] << 16 | bias[2] << 8 | bias[3]);
    if (got > 0 && sysconf_find(sysconf, (uint32_t)got, SYSCONF_BYTE, "BT.BAR", &bar, &len)) {
        WHBLogPrintf("bt: sensor bar %s the screen", bar[0] ? "above" : "below");
        wiimote_set_sensor_bar(bar[0] != 0);
    }
    if (got <= 0 ||
        !sysconf_find(sysconf, (uint32_t)got, SYSCONF_BIG_ARRAY, "BT.DINF", &pads, &len) || len < 7) {
        WHBLogPrint("bt: no pairing table in SYSCONF");
        return;
    }
    WHBLogPrintf("bt: SYSCONF lists %u paired remote(s)", pads[0]);
    if (pads[0] == 0) return;
    uint8_t bd[6];
    for (uint32_t i = 0; i < 6; ++i) bd[i] = pads[6 - i];
    bluetooth_set_remote_address(bd);
}

static void vwii_nand_release(void) {
    if (s_vwii_nand.mounted)
        FSAUnmount(s_vwii_nand.client, VWII_NAND_MOUNT, FSA_UNMOUNT_FLAG_FORCE);
    if (s_vwii_nand.client >= 0)
        FSADelClient(s_vwii_nand.client);
    if (s_vwii_nand.fsa_initialized)
        FSAShutdown();
    mocha_deinit();
    memset(&s_vwii_nand, 0, sizeof(s_vwii_nand));
    s_vwii_nand.client = -1;
}

bool ios_ipc_vwii_nand_available(void) {
    return s_vwii_nand.ready;
}

// These return canned values with the real IOS ioctl numbers and reply layouts
// when SLCCMPT is unavailable.

// ES ioctls actually issued by early boot.
#define IOCTL_ES_LAUNCH       0x08
#define IOCTL_ES_GETVIEWCNT   0x12
#define IOCTL_ES_GETVIEWS     0x13
#define IOCTL_ES_DIGETTICKETVIEW 0x1B
#define IOCTL_ES_GETTITLEID  0x20
#define IOCTL_ES_GETTITLEDIR 0x1D
#define IOCTL_ES_GETSTOREDTMDSIZE 0x34
#define IOCTL_ES_GETSTOREDTMD 0x35
#define IOCTL_ES_DIGETTMDSIZE 0x39
#define IOCTL_ES_DIGETTMD    0x3A

#define DI_PARTITION_TMD   0x2A4u

#define IOS_TITLE_TYPE 0x00000001u
#define IOS_TMD_SIZE 0x1E4u
#define IOS_TMD_TITLE_ID_OFFSET 0x18Cu
#define IOS_TICKET_VIEW_SIZE 0xD8u
#define IOS_TICKET_VIEW_TITLE_ID_OFFSET 0x10u
#define IOS_TICKET_SIZE 0x2A4u
#define IOS_TICKET_VERSION_OFFSET 0x1BCu
#define IOS_TICKET_ID_OFFSET 0x1D0u
#define IOS_VERSION_LOWMEM 0x80003140u

// Placeholder boot title
#define IOS_STUB_TITLE_ID 0x0000000152545354ULL  // 'RTST'

static const uint16_t kKnownIosVersions[] = {
    4, 9, 11, 12, 13, 14, 15, 17, 20, 21, 22, 28, 30, 31, 33, 34,
    35, 36, 37, 38, 40, 41, 43, 45, 46, 48, 50, 51, 52, 53, 55, 56,
    57, 58, 59, 60, 61, 62, 70, 80, 257,
};

static bool es_is_known_ios_title(uint64_t title_id) {
    if ((title_id >> 32) != IOS_TITLE_TYPE)
        return false;

    const uint32_t version = (uint32_t)title_id;
    for (uint32_t i = 0; i < sizeof(kKnownIosVersions) / sizeof(kKnownIosVersions[0]); ++i)
        if (kKnownIosVersions[i] == version) return true;
    return false;
}

static void es_write_ios_tmd(uint32_t dst_ea, uint64_t title_id) {
    uint8_t tmd[IOS_TMD_SIZE] = {0};
    tmd[1] = 1;
    tmd[3] = 1;
    for (uint32_t i = 0; i < 8; ++i)
        tmd[IOS_TMD_TITLE_ID_OFFSET + i] = (uint8_t)(title_id >> (56 - i * 8));
    wii_mem_write(dst_ea, tmd, sizeof(tmd));
}

static Disc *s_disc = NULL;

static uint64_t es_title_id(void) {
    return s_disc && s_disc->part_open ? s_disc->part_title_id : IOS_STUB_TITLE_ID;
}

static int32_t es_ioctl(int32_t fd, uint32_t request,
                        uint32_t in_ea, uint32_t in_len,
                        uint32_t io_ea, uint32_t io_len) {
    (void)fd;
    switch (request) {
    case IOCTL_ES_GETTITLEID:
        if (io_len < 8 || !wii_mem_range(io_ea, 8)) return IOS_IPC_EINVAL;
        wii_write_u64(io_ea, es_title_id());
        return IOS_IPC_SUCCESS;
    case IOCTL_ES_GETTITLEDIR: {
        if (in_len < 8 || !wii_mem_range(in_ea, 8)) return IOS_IPC_EINVAL;
        if (io_len < 30 || !wii_mem_range(io_ea, 30)) return IOS_IPC_EINVAL;
        uint64_t title = wii_read_u64(in_ea);
        char dir[30];
        snprintf(dir, sizeof(dir), "/title/%08x/%08x/data",
                 (unsigned)(title >> 32), (unsigned)(title & 0xFFFFFFFFu));
        wii_mem_write(io_ea, dir, 30);
        return IOS_IPC_SUCCESS;
    }
    default:
        return IOS_IPC_EINVAL;
    }
}

static bool es_tmd_path(uint64_t title_id, char *path, size_t path_cap) {
    int written = snprintf(path, path_cap, "/title/%08x/%08x/content/title.tmd",
                           (unsigned)(title_id >> 32), (unsigned)title_id);
    return written >= 0 && (size_t)written < path_cap;
}

static int32_t es_get_ticket_view_count(const IosIoVector *vectors,
                                        uint32_t in_count, uint32_t io_count) {
    if (in_count != 1 || io_count != 1 || vectors[0].size < 8 || vectors[1].size < 4 ||
        !wii_mem_range(vectors[0].addr, 8) || !wii_mem_range(vectors[1].addr, 4))
        return IOS_IPC_EINVAL;

    const uint64_t title_id = wii_read_u64(vectors[0].addr);
    if (!es_is_known_ios_title(title_id)) {
        WHBLogPrintf("ios: no ticket for title %016llX", (unsigned long long)title_id);
        return IOS_IPC_ENOENT;
    }
    wii_write_u32(vectors[1].addr, 1);
    return IOS_IPC_SUCCESS;
}

static int32_t es_get_ticket_views(const IosIoVector *vectors,
                                   uint32_t in_count, uint32_t io_count) {
    if (in_count != 2 || io_count != 1 || vectors[0].size < 8 || vectors[1].size < 4 ||
        !wii_mem_range(vectors[0].addr, 8) || !wii_mem_range(vectors[1].addr, 4))
        return IOS_IPC_EINVAL;

    const uint64_t title_id = wii_read_u64(vectors[0].addr);
    const uint32_t requested_views = wii_read_u32(vectors[1].addr);
    if (!es_is_known_ios_title(title_id)) return IOS_IPC_ENOENT;
    if (requested_views == 0) return IOS_IPC_SUCCESS;
    if (vectors[2].size < IOS_TICKET_VIEW_SIZE ||
        !wii_mem_range(vectors[2].addr, IOS_TICKET_VIEW_SIZE))
        return IOS_IPC_EINVAL;

    uint8_t view[IOS_TICKET_VIEW_SIZE] = {0};
    for (uint32_t i = 0; i < 8; ++i)
        view[IOS_TICKET_VIEW_TITLE_ID_OFFSET + i] = (uint8_t)(title_id >> (56 - i * 8));
    wii_mem_write(vectors[2].addr, view, sizeof(view));
    return IOS_IPC_SUCCESS;
}

static int32_t es_di_get_ticket_view(const IosIoVector *vectors, uint32_t in_count,
                                     uint32_t io_count) {
    if (in_count != 1 || io_count != 1 || vectors[1].size != IOS_TICKET_VIEW_SIZE ||
        !wii_mem_range(vectors[1].addr, IOS_TICKET_VIEW_SIZE))
        return IOS_IPC_EINVAL;
    uint8_t ticket[IOS_TICKET_SIZE];
    if (vectors[0].size == IOS_TICKET_SIZE && wii_mem_range(vectors[0].addr, IOS_TICKET_SIZE)) {
        wii_mem_read(ticket, vectors[0].addr, sizeof(ticket));
    } else if (vectors[0].size != 0 || !s_disc || !s_disc->part_open) {
        return IOS_IPC_EINVAL;
    } else {
        disc_async_drain();
        if (!disc_read_raw(s_disc, s_disc->part_offset, ticket, sizeof(ticket))) return IOS_IPC_EINVAL;
    }
    const uint8_t version[4] = {ticket[IOS_TICKET_VERSION_OFFSET]};
    wii_mem_write(vectors[1].addr, version, sizeof(version));
    wii_mem_write(vectors[1].addr + 4u, ticket + IOS_TICKET_ID_OFFSET, IOS_TICKET_VIEW_SIZE - 4u);
    return IOS_IPC_SUCCESS;
}

static void restart_ios(void) {
    uint32_t block;
    bool partition, ok;
    disc_async_drain();
    while (disc_async_take(&block, &partition, &ok)) {}
    for (int32_t fd = 0; fd < IOS_MAX_FDS; ++fd) {
        if (s_fds[fd].used && s_fds[fd].kind == IOS_FD_VWII_FILE)
            FSACloseFile(s_vwii_nand.client, s_fds[fd].vwii_file);
    }
    memset(s_fds, 0, sizeof(s_fds));
    di_reset();
    stm_reset();
    bluetooth_reset();
}

static int32_t es_launch_ios(const IosIoVector *vectors,
                             uint32_t in_count, uint32_t io_count) {
    if (in_count != 2 || io_count != 0 || vectors[0].size < 8 ||
        vectors[1].size < IOS_TICKET_VIEW_SIZE || !wii_mem_range(vectors[0].addr, 8) ||
        !wii_mem_range(vectors[1].addr, IOS_TICKET_VIEW_SIZE))
        return IOS_IPC_EINVAL;

    const uint64_t title_id = wii_read_u64(vectors[0].addr);
    if (!es_is_known_ios_title(title_id)) {
        // TODO: start other titles.
        WHBLogPrintf("ios: launch of title %016llX refused", (unsigned long long)title_id);
        return IOS_IPC_ENOENT;
    }

    const uint32_t version = (uint32_t)title_id;
    restart_ios();
    boot_apply_ios_memory_layout(version);
    WHBLogPrintf("ios: reloaded IOS%u", version);
    return IOS_IPC_RESTART;
}

static bool partition_tmd(uint32_t *size, uint64_t *offset) {
    uint8_t w[8];
    if (!s_disc || !s_disc->part_open) return false;
    disc_async_drain();
    if (!disc_read_raw(s_disc, s_disc->part_offset + DI_PARTITION_TMD, w, sizeof w)) return false;
    *size = (uint32_t)w[0] << 24 | w[1] << 16 | w[2] << 8 | w[3];
    if (offset)
        *offset = s_disc->part_offset +
                  ((uint64_t)((uint32_t)w[4] << 24 | w[5] << 16 | w[6] << 8 | w[7]) << 2);
    return true;
}

static int32_t es_ioctlv(int32_t fd, uint32_t request,
                         uint32_t in_count, uint32_t io_count,
                         const IosIoVector *vectors) {
    if (request == IOCTL_ES_GETTITLEID && in_count == 0 && io_count == 1)
        return es_ioctl(fd, request, 0, 0, vectors[0].addr, vectors[0].size);
    if (request == IOCTL_ES_GETTITLEDIR && in_count == 1 && io_count == 1)
        return es_ioctl(fd, request, vectors[0].addr, vectors[0].size,
                        vectors[1].addr, vectors[1].size);
    if (request == IOCTL_ES_GETVIEWCNT)
        return es_get_ticket_view_count(vectors, in_count, io_count);
    if (request == IOCTL_ES_GETVIEWS)
        return es_get_ticket_views(vectors, in_count, io_count);
    if (request == IOCTL_ES_DIGETTICKETVIEW)
        return es_di_get_ticket_view(vectors, in_count, io_count);
    if (request == IOCTL_ES_DIGETTMDSIZE) {
        uint32_t size;
        if (in_count != 0 || io_count != 1 || vectors[0].size != 4 ||
            !wii_mem_range(vectors[0].addr, 4) || !partition_tmd(&size, NULL))
            return IOS_IPC_EINVAL;
        wii_write_u32(vectors[0].addr, size);
        return IOS_IPC_SUCCESS;
    }
    if (request == IOCTL_ES_DIGETTMD) {
        uint32_t size;
        uint64_t offset;
        if (in_count != 1 || io_count != 1 || vectors[0].size != 4 ||
            !wii_mem_range(vectors[0].addr, 4) || !partition_tmd(&size, &offset) ||
            wii_read_u32(vectors[0].addr) != vectors[1].size || vectors[1].size < size)
            return IOS_IPC_EINVAL;
        void *tmd = wii_mem_range(vectors[1].addr, size);
        if (!tmd || !disc_read_raw(s_disc, offset, tmd, size)) return IOS_IPC_EINVAL;
        wii_dirty_mark(vectors[1].addr, size);
        return IOS_IPC_SUCCESS;
    }
    if (request == IOCTL_ES_LAUNCH)
        return es_launch_ios(vectors, in_count, io_count);

    if (request == IOCTL_ES_GETSTOREDTMDSIZE) {
        if (in_count != 1 || io_count != 1 || vectors[0].size < 8 || vectors[1].size < 4 ||
            !wii_mem_range(vectors[0].addr, 8) || !wii_mem_range(vectors[1].addr, 4))
            return IOS_IPC_EINVAL;
        const uint64_t title_id = wii_read_u64(vectors[0].addr);
        if (es_is_known_ios_title(title_id)) {
            wii_write_u32(vectors[1].addr, IOS_TMD_SIZE);
            return IOS_IPC_SUCCESS;
        }
        if (!s_vwii_nand.ready) return IOS_IPC_ENOENT;
        char path[IOS_MAX_PATH];
        if (!es_tmd_path(title_id, path, sizeof(path))) return IOS_IPC_EINVAL;
        FSAFileHandle file = 0;
        uint32_t size = 0;
        int32_t rc = vwii_open_file(path, &file, &size, IOS_GUEST_OPEN_READ);
        if (rc < 0) return rc;
        FSACloseFile(s_vwii_nand.client, file);
        wii_write_u32(vectors[1].addr, size);
        return IOS_IPC_SUCCESS;
    }

    if (request == IOCTL_ES_GETSTOREDTMD) {
        if (in_count != 2 || io_count != 1 || vectors[0].size < 8 || vectors[1].size < 4 ||
            !wii_mem_range(vectors[0].addr, 8) || !wii_mem_range(vectors[1].addr, 4) ||
            !wii_mem_range(vectors[2].addr, vectors[2].size))
            return IOS_IPC_EINVAL;
        const uint64_t title_id = wii_read_u64(vectors[0].addr);
        if (es_is_known_ios_title(title_id)) {
            if (wii_read_u32(vectors[1].addr) < IOS_TMD_SIZE || vectors[2].size < IOS_TMD_SIZE)
                return IOS_IPC_EINVAL;
            es_write_ios_tmd(vectors[2].addr, title_id);
            return IOS_IPC_SUCCESS;
        }
        if (!s_vwii_nand.ready) return IOS_IPC_ENOENT;
        char path[IOS_MAX_PATH];
        if (!es_tmd_path(title_id, path, sizeof(path))) return IOS_IPC_EINVAL;
        FSAFileHandle file = 0;
        uint32_t size = 0;
        int32_t rc = vwii_open_file(path, &file, &size, IOS_GUEST_OPEN_READ);
        if (rc < 0) return rc;
        if (wii_read_u32(vectors[1].addr) < size || vectors[2].size < size) {
            FSACloseFile(s_vwii_nand.client, file);
            return IOS_IPC_EINVAL;
        }
        rc = vwii_read_file(file, vectors[2].addr, size);
        FSACloseFile(s_vwii_nand.client, file);
        if (rc != (int32_t)size) return rc;
        EsTmdInfo info;
        void *raw_tmd = wii_mem_range(vectors[2].addr, size);
        if (!es_tmd_parse(raw_tmd, size, &info) || info.title_id != title_id)
            return IOS_IPC_EINVAL;
        return IOS_IPC_SUCCESS;
    }

    return IOS_IPC_EINVAL;
}

// DI
#define DI_DVDLOWINQUIRY         0x12
#define DI_DVDLOWREADDISKID      0x70
#define DI_DVDLOWREAD            0x71
#define DI_DVDLOWWAITCOVERCLOSE  0x79
#define DI_DVDLOWGETCOVERREG     0x7A
#define DI_DVDLOWNOTIFYRESET     0x7E
#define DI_DVDLOWGETLENGTH       0x83
#define DI_DVDLOWGETIMMBUF       0x84
#define DI_DVDLOWMASKCOVERINT    0x85
#define DI_DVDLOWCLEARCOVERINT   0x86
#define DI_DVDLOWUNMASKSTATUSINT 0x87
#define DI_DVDLOWGETCOVERSTATUS  0x88
#define DI_DVDLOWUNMASKCOVERINT  0x89
#define DI_DVDLOWRESET           0x8A
#define DI_DVDLOWOPENPARTITION   0x8B  // ioctlv
#define DI_DVDLOWCLOSEPARTITION  0x8C
#define DI_DVDLOWUNENCRYPTEDREAD 0x8D
#define DI_DVDLOWGETSTATUSREG     0x95
#define DI_DVDLOWGETCONTROLREG    0x96
#define DI_DVDLOWREPORTKEY        0xA4
#define DI_DVDLOWSEEK             0xAB
#define DI_DVDLOWSTOPLASER        0xD2
#define DI_DVDLOWOFFSET           0xD9
#define DI_DVDLOWREADDISKBCA      0xDA
#define DI_DVDLOWREQUESTSTATUS    0xDB
#define DI_DVDLOWREQUESTRETRY     0xDC
#define DI_DVDLOWSETROTATION      0xDD
#define DI_DVDLOWREQUESTERROR     0xE0
#define DI_DVDLOWAUDIOSTREAM      0xE1
#define DI_DVDLOWAUDIOSTATUS      0xE2
#define DI_DVDLOWSTOPMOTOR        0xE3
#define DI_DVDLOWAUDIOBUFFER      0xE4

// DI results occupy their own code space
#define DI_RESULT_SUCCESS  1
#define DI_RESULT_DRIVE    2
#define DI_RESULT_COVER    4
#define DI_RESULT_SECURITY 32
#define DI_RESULT_BADARG   128

#define DI_COVER_DISC_INSIDE 2u

#define DI_ERROR_NONE      0x00000000u
#define DI_ERROR_INVALID_COMMAND 0x00052000u
#define DI_ERROR_BLOCK_OOB 0x00052100u

static uint32_t s_di_last_error;
static uint32_t s_di_last_length;
static bool     s_di_partition_closed;

void ios_ipc_mount_disc(Disc *disc) {
    disc_async_stop();
    s_disc = disc;
    s_di_partition_closed = false;
}

uint32_t ios_ipc_vwii_nand_head(const char *path, uint8_t *out, uint32_t size) {
    char host[256];
    FSAFileHandle file = 0;
    if (!s_vwii_nand.ready) return 0;
    const int len = snprintf(host, sizeof host, VWII_NAND_MOUNT "%s", path);
    if (len < 0 || (size_t)len >= sizeof host ||
        FSAOpenFileEx(s_vwii_nand.client, host, "r", (FSMode)0, FS_OPEN_FLAG_NONE, 0, &file) != FS_ERROR_OK)
        return 0;
    const FSError got = FSAReadFile(s_vwii_nand.client, out, 1, size, file, 0);
    FSACloseFile(s_vwii_nand.client, file);
    return got > 0 ? (uint32_t)got : 0;
}

uint8_t *ios_ipc_vwii_nand_load(const char *path, uint32_t limit, uint32_t *size) {
    char host[256];
    FSAFileHandle file = 0;
    FSAStat stat;
    if (!s_vwii_nand.ready) return NULL;
    const int len = snprintf(host, sizeof host, VWII_NAND_MOUNT "%s", path);
    if (len < 0 || (size_t)len >= sizeof host ||
        FSAOpenFileEx(s_vwii_nand.client, host, "r", (FSMode)0, FS_OPEN_FLAG_NONE, 0, &file) != FS_ERROR_OK)
        return NULL;
    uint8_t *data = NULL;
    if (FSAGetStatFile(s_vwii_nand.client, file, &stat) == FS_ERROR_OK && stat.size && stat.size <= limit)
        data = memalign(0x40, (stat.size + 0x3Fu) & ~0x3Fu);
    for (uint32_t done = 0; data && done < stat.size;) {
        const uint32_t left = stat.size - done, want = left < 0x20000u ? left : 0x20000u;
        const FSError got = FSAReadFile(s_vwii_nand.client, data + done, 1, want, file, 0);
        if (got <= 0) {
            free(data);
            data = NULL;
            break;
        }
        done += (uint32_t)got;
        if (done < stat.size && (done & 0x3Fu)) {
            free(data);
            data = NULL;
        }
    }
    FSACloseFile(s_vwii_nand.client, file);
    if (data) *size = stat.size;
    return data;
}

void ios_ipc_vwii_nand_spike(void) {
    if (s_vwii_nand.ready) {
        adopt_console_settings();
        return;
    }

    FSError init = FSAInit();
    if (init != FS_ERROR_OK) {
        WHBLogPrintf("vwii nand: NO ACCESS (FSAInit=%d)", (int)init);
        return;
    }
    s_vwii_nand.fsa_initialized = true;

    FSAClientHandle client = FSAAddClient(NULL);
    if (client < 0) {
        WHBLogPrintf("vwii nand: NO ACCESS (FSAAddClient=%d)", (int)client);
        vwii_nand_release();
        return;
    }
    s_vwii_nand.client = client;

    MochaStatus mocha = mocha_init();
    if (mocha == MOCHA_OK) {
        mocha = mocha_unlock_fsa_client(client);
        if (mocha == MOCHA_OK)
            WHBLogPrint("vwii nand: FSA client elevated via mocha");
        else
            WHBLogPrintf("vwii nand: mocha unlock failed (%d)", (int)mocha);
    } else {
        WHBLogPrintf("vwii nand: no CFW FSA elevation (mocha=%d)", (int)mocha);
    }

    FSError mount = FSAMount(client, VWII_NAND_DEVICE, VWII_NAND_MOUNT,
                             FSA_MOUNT_FLAG_GLOBAL_MOUNT, NULL, 0);
    if (mount == FS_ERROR_ALREADY_EXISTS) {
        WHBLogPrint("vwii nand: using the existing mount");
    } else if (mount != FS_ERROR_OK) {
        WHBLogPrintf("vwii nand: NO ACCESS (FSAMount %s=%d)",
                     VWII_NAND_DEVICE, (int)mount);
        vwii_nand_release();
        return;
    }
    s_vwii_nand.mounted = mount == FS_ERROR_OK;

    static const char *const probe_paths[] = {
        VWII_NAND_MOUNT "/shared1/content.map",
        VWII_NAND_MOUNT "/shared2/sys/SYSCONF",
    };
    static const char *const guest_probe_paths[] = {
        "/shared1/content.map",
        "/shared2/sys/SYSCONF",
    };
    static uint8_t read_buf[512] __attribute__((aligned(0x40)));

    int32_t bytes_read = -1;
    const char *read_path = NULL;
    FSError read_error = FS_ERROR_NOT_FOUND;
    for (uint32_t i = 0; i < sizeof(probe_paths) / sizeof(probe_paths[0]); ++i) {
        FSAFileHandle file = 0;
        read_error = FSAOpenFileEx(client, probe_paths[i], "r", (FSMode)0,
                                    FS_OPEN_FLAG_NONE, 0, &file);
        if (read_error != FS_ERROR_OK)
            continue;

        read_error = FSAReadFile(client, read_buf, 1, sizeof(read_buf), file, 0);
        FSACloseFile(client, file);
        if (read_error >= 0) {
            bytes_read = read_error;
            read_path = guest_probe_paths[i];
            break;
        }
    }

    if (bytes_read >= 0) {
        s_vwii_nand.ready = true;
        snprintf(s_vwii_nand.probe_path, sizeof(s_vwii_nand.probe_path), "%s", read_path);
        WHBLogPrintf("vwii nand: MOUNTED read=%d bytes (%s)", bytes_read, read_path);
        mocha_deinit();
        adopt_console_settings();
    } else {
        WHBLogPrintf("vwii nand: NO ACCESS (FSAOpenFile/ReadFile=%d)", (int)read_error);
        vwii_nand_release();
    }
}

static int32_t di_read_result(bool partition, bool ok) {
    if (ok) return DI_RESULT_SUCCESS;
    if (!partition) s_di_last_error = DI_ERROR_BLOCK_OOB;
    return DI_RESULT_DRIVE;
}

static int32_t di_read(bool partition, uint32_t in_ea, uint32_t in_len,
                       uint32_t io_ea, uint32_t io_len) {
    if (in_len < 12 || !wii_mem_range(in_ea, 12)) return DI_RESULT_SECURITY;
    const uint32_t length = wii_read_u32(in_ea + 4);
    const uint64_t position = (uint64_t)wii_read_u32(in_ea + 8) << 2;
    void *dst = wii_mem_range(io_ea, length);
    if (io_len < length || !dst) return DI_RESULT_SECURITY;
    s_di_last_length = partition ? (uint32_t)(position >> 2) : length;  // as IOS does
    if (disc_async_read(s_current_block, partition, position, dst, length))
        return IOS_IPC_ASYNC;
    disc_async_drain();
    const bool ok = partition ? disc_read_partition(s_disc, position, dst, length)
                              : disc_read_raw(s_disc, position, dst, length);
    wii_dirty_mark(io_ea, length);
    return di_read_result(partition, ok);
}

static void di_complete_reads(void) {
    uint32_t block;
    bool partition, ok;
    while (disc_async_take(&block, &partition, &ok)) {
        wii_dirty_mark(wii_read_u32(block + IPC_OFF_ARG3), wii_read_u32(block + IPC_OFF_ARG4));
        wii_write_u32(block + IPC_OFF_RESULT, (uint32_t)di_read_result(partition, ok));
        wii_mmio_ipc_post_reply(block);
    }
}

static void di_reset(void) {
    s_di_last_error = DI_ERROR_NONE;
    s_di_partition_closed = true;
}

static int32_t di_reply_word(uint32_t io_ea, uint32_t io_len, uint32_t value) {
    if (io_len < 4 || !wii_mem_range(io_ea, 4)) return DI_RESULT_SECURITY;
    wii_write_u32(io_ea, value);
    return DI_RESULT_SUCCESS;
}

static int32_t di_ioctl(int32_t fd, uint32_t request,
                        uint32_t in_ea, uint32_t in_len,
                        uint32_t io_ea, uint32_t io_len) {
    (void)fd;
    if (request != DI_DVDLOWREQUESTERROR)
        s_di_last_error = DI_ERROR_NONE;
    switch (request) {
    case DI_DVDLOWINQUIRY:
        if (io_len < 8 || !wii_mem_range(io_ea, 8)) return DI_RESULT_SECURITY;
        // driveinfo: [0]=revision level, [1]=device code, [2..]=release date.
        wii_write_u32(io_ea + 0, 0x00000002u);
        wii_write_u32(io_ea + 4, 0x20080203u);
        return DI_RESULT_SUCCESS;

    case DI_DVDLOWREADDISKID: {
        if (!s_disc || !s_disc->valid) return DI_RESULT_DRIVE;
        void *dst = wii_mem_range(io_ea, 0x20);
        if (io_len < 0x20 || !dst) return DI_RESULT_SECURITY;
        disc_async_drain();
        if (!disc_read_raw(s_disc, 0, dst, 0x20)) return DI_RESULT_DRIVE;
        return DI_RESULT_SUCCESS;
    }

    case DI_DVDLOWREAD:
        if (!s_disc || !s_disc->part_open || s_di_partition_closed) return DI_RESULT_SECURITY;
        return di_read(true, in_ea, in_len, io_ea, io_len);

    case DI_DVDLOWUNENCRYPTEDREAD:
        if (!s_disc || !s_disc->valid) return DI_RESULT_DRIVE;
        return di_read(false, in_ea, in_len, io_ea, io_len);

    case DI_DVDLOWREPORTKEY:
        if (in_len < 12 || !wii_mem_range(in_ea, 12) ||
            io_len < 0x20 || !wii_mem_range(io_ea, 0x20))
            return DI_RESULT_SECURITY;
        s_di_last_error = DI_ERROR_INVALID_COMMAND;
        return DI_RESULT_DRIVE;

    case DI_DVDLOWREADDISKBCA: {
        if (!s_disc || !s_disc->valid) return DI_RESULT_DRIVE;
        uint8_t *bca = wii_mem_range(io_ea, 0x40);
        if (io_len < 0x40 || !bca) return DI_RESULT_SECURITY;
        memset(bca, 0, 0x40);
        bca[0x33] = 1;
        return DI_RESULT_SUCCESS;
    }

    case DI_DVDLOWREQUESTERROR:
        return di_reply_word(io_ea, io_len, s_di_last_error);

    case DI_DVDLOWGETCOVERSTATUS:
        return di_reply_word(io_ea, io_len, DI_COVER_DISC_INSIDE);
    case DI_DVDLOWGETLENGTH:
        return di_reply_word(io_ea, io_len, s_di_last_length);
    case DI_DVDLOWGETCOVERREG:
    case DI_DVDLOWGETIMMBUF:
    case DI_DVDLOWGETSTATUSREG:
    case DI_DVDLOWGETCONTROLREG:
    case DI_DVDLOWREQUESTSTATUS:
    case DI_DVDLOWREQUESTRETRY:
        return di_reply_word(io_ea, io_len, 0);
    case DI_DVDLOWWAITCOVERCLOSE:
        return DI_RESULT_COVER;
    case DI_DVDLOWCLOSEPARTITION:
        disc_async_drain();
        s_di_partition_closed = true;
        return DI_RESULT_SUCCESS;
    case DI_DVDLOWNOTIFYRESET:
    case DI_DVDLOWMASKCOVERINT:
    case DI_DVDLOWCLEARCOVERINT:
    case DI_DVDLOWUNMASKSTATUSINT:
    case DI_DVDLOWUNMASKCOVERINT:
    case DI_DVDLOWRESET:
    case DI_DVDLOWSEEK:
    case DI_DVDLOWSTOPLASER:
    case DI_DVDLOWOFFSET:
    case DI_DVDLOWSETROTATION:
    case DI_DVDLOWAUDIOSTREAM:
    case DI_DVDLOWAUDIOSTATUS:
    case DI_DVDLOWSTOPMOTOR:
    case DI_DVDLOWAUDIOBUFFER:
        return DI_RESULT_SUCCESS;

    default:
        WHBLogPrintf("di: unknown request 0x%02X", request);
        return DI_RESULT_SECURITY;
    }
}

static int32_t di_ioctlv(int32_t fd, uint32_t request,
                         uint32_t in_count, uint32_t io_count,
                         const IosIoVector *vectors) {
    (void)fd;
    if (request != DI_DVDLOWOPENPARTITION) return DI_RESULT_BADARG;
    if (in_count != 3 || io_count != 2) return DI_RESULT_BADARG;
    if (!s_disc || !s_disc->valid) return DI_RESULT_DRIVE;

    uint32_t params = vectors[0].addr;
    if (vectors[0].size < 8 || !wii_mem_range(params, 8)) return DI_RESULT_SECURITY;
    uint64_t part_offset = (uint64_t)wii_read_u32(params + 4) << 2;
    disc_async_drain();
    if (!disc_open_partition(s_disc, part_offset)) return DI_RESULT_SECURITY;
    s_di_partition_closed = false;

    uint32_t tmd_size;
    uint64_t tmd_at;
    if (!partition_tmd(&tmd_size, &tmd_at)) return DI_RESULT_DRIVE;
    void *tmd = wii_mem_range(vectors[3].addr, tmd_size);
    if (vectors[3].size >= tmd_size && tmd) {
        if (!disc_read_raw(s_disc, tmd_at, tmd, tmd_size)) return DI_RESULT_DRIVE;
        wii_dirty_mark(vectors[3].addr, tmd_size);
    }
    if (vectors[4].size >= 4 && wii_mem_range(vectors[4].addr, 4)) wii_write_u32(vectors[4].addr, 0);
    return DI_RESULT_SUCCESS;
}

// ISFS
#define ISFS_IOCTL_GETSTATS     2
#define ISFS_IOCTL_CREATEDIR    3
#define ISFS_IOCTLV_READDIR     4
#define ISFS_IOCTL_SETATTR      5
#define ISFS_IOCTL_GETATTR      6
#define ISFS_IOCTL_DELETE       7
#define ISFS_IOCTL_RENAME       8
#define ISFS_IOCTL_CREATEFILE   9
#define ISFS_IOCTL_SETVERSIONCTRL 10
#define ISFS_IOCTL_GETFILESTATS 11
#define ISFS_IOCTLV_GETUSAGE    12
#define ISFS_IOCTL_SHUTDOWN     13

#define ISFS_CLUSTER_SIZE 0x4000u
#define ISFS_MAX_DEPTH    8u

#define ISFS_ATTR_SIZE  0x4Cu
#define ISFS_ATTR_GROUP 0x04u
#define ISFS_ATTR_PATH  0x06u
#define ISFS_ATTR_MODES 0x46u

// ISFS directory names are fixed 13-byte NUL-padded fields.
#define ISFS_NAME_LEN 13

static int32_t fs_read_vwii_dir(const char *guest_path, const IosIoVector *names,
                                uint32_t max_names, uint32_t *out_count) {
    char host_path[FS_MAX_PATH + 1];
    if (!vwii_make_host_path(guest_path, host_path, sizeof(host_path))) return IOS_IPC_EINVAL;

    FSADirectoryHandle dir = 0;
    FSError error = FSAOpenDir(s_vwii_nand.client, host_path, &dir);
    if (error != FS_ERROR_OK) return vwii_fsa_to_ios(error);

    static FSADirectoryEntry entry __attribute__((aligned(0x40)));
    uint32_t total = 0;
    for (;;) {
        error = FSAReadDir(s_vwii_nand.client, dir, &entry);
        if (error == FS_ERROR_END_OF_DIR) break;
        if (error != FS_ERROR_OK) {
            FSACloseDir(s_vwii_nand.client, dir);
            return vwii_fsa_to_ios(error);
        }

        size_t name_len = 0;
        while (name_len < sizeof(entry.name) && entry.name[name_len]) ++name_len;
        if (name_len == 0 || name_len >= ISFS_NAME_LEN) continue;

        if (names && total < max_names) {
            char field[ISFS_NAME_LEN] = {0};
            memcpy(field, entry.name, name_len);
            wii_mem_write(names->addr + total * ISFS_NAME_LEN, field, sizeof(field));
        }
        ++total;
    }
    FSACloseDir(s_vwii_nand.client, dir);

    *out_count = names && total > max_names ? max_names : total;
    return IOS_IPC_SUCCESS;
}

static bool read_guest_string(uint32_t ea, char *dst, size_t cap);

// Do I let Wii Homebrew request higher permissions than this via AHBPROT?
// cIOS installs via Ristretto would be funny if completely pointless.
// Actually WAD installation could be useful.
static bool fs_may_modify(const char *path) {
    char own[IOS_MAX_PATH];
    const uint64_t title = es_title_id();
    const int len = snprintf(own, sizeof(own), "/title/%08x/%08x/data/",
                             (unsigned)(title >> 32), (unsigned)title);
    return strncmp(path, own, (size_t)len) == 0 || strncmp(path, "/tmp/", 5) == 0 ||
           strncmp(path, "/shared2/", 9) == 0;
}

static int32_t fs_guest_path(uint32_t ea, bool modify, char *path, char *host, size_t host_cap) {
    if (!read_guest_string(ea, path, IOS_MAX_PATH)) return ISFS_EINVAL;
    if (!vwii_make_host_path(path, host, host_cap)) return ISFS_EINVAL;
    if (modify && !fs_may_modify(path)) return ISFS_EACCES;
    return IOS_IPC_SUCCESS;
}

static FSMode fs_mode_from_isfs(const uint8_t modes[3]) {
    uint32_t mode = 0;
    for (uint32_t i = 0; i < 3; ++i) {
        if (modes[i] & 1u) mode |= (uint32_t)FS_MODE_READ_OWNER >> (4 * i);
        if (modes[i] & 2u) mode |= (uint32_t)FS_MODE_WRITE_OWNER >> (4 * i);
    }
    return (FSMode)mode;
}

static bool nand_ensure_dir(const char *host, const uint8_t modes[3]) {
    FSAStat stat;
    FSError error = FSAGetStat(s_vwii_nand.client, host, &stat);
    if (error == FS_ERROR_NOT_FOUND) {
        error = FSAMakeDir(s_vwii_nand.client, host, fs_mode_from_isfs(modes));
        if (error == FS_ERROR_OK) error = FSAGetStat(s_vwii_nand.client, host, &stat);
    }
    if (error != FS_ERROR_OK) WHBLogPrintf("nand: %s unavailable (%d)", host, (int)error);
    return error == FS_ERROR_OK;
}

// TODO: assign the title's uid and group as IOS does.
void ios_ipc_prepare_title_data(void) {
    static const uint8_t title_modes[3] = {3, 3, 1}, data_modes[3] = {3, 0, 0};
    if (!s_disc || !s_disc->part_open || !s_vwii_nand.ready) return;
    char host[FS_MAX_PATH + 1];
    const int len = snprintf(host, sizeof(host), VWII_NAND_MOUNT "/title/%08x/%08x",
                             (unsigned)(s_disc->part_title_id >> 32),
                             (unsigned)s_disc->part_title_id);
    if (!nand_ensure_dir(host, title_modes)) return;
    snprintf(host + len, sizeof(host) - (size_t)len, "/data");
    nand_ensure_dir(host, data_modes);
}

static int32_t fs_create(uint32_t attr_ea, bool directory) {
    char path[IOS_MAX_PATH], host[FS_MAX_PATH + 1];
    int32_t rc = fs_guest_path(attr_ea + ISFS_ATTR_PATH, true, path, host, sizeof(host));
    if (rc < 0) return rc;
    uint8_t modes[3];
    wii_mem_read(modes, attr_ea + ISFS_ATTR_MODES, sizeof(modes));
    const FSMode mode = fs_mode_from_isfs(modes);

    FSAStat stat;
    FSError error = FSAGetStat(s_vwii_nand.client, host, &stat);
    if (error == FS_ERROR_OK) return ISFS_EEXIST;
    if (error != FS_ERROR_NOT_FOUND) return vwii_fsa_to_ios(error);

    if (directory) {
        error = FSAMakeDir(s_vwii_nand.client, host, mode);
    } else {
        FSAFileHandle file = 0;
        error = FSAOpenFileEx(s_vwii_nand.client, host, "w", mode, FS_OPEN_FLAG_NONE, 0, &file);
        if (error == FS_ERROR_OK) error = FSACloseFile(s_vwii_nand.client, file);
    }
    if (error != FS_ERROR_OK) WHBLogPrintf("nand: create %s%s -> %d", path, directory ? "/" : "", (int)error);
    return vwii_fsa_to_ios(error);
}

static int32_t fs_delete(uint32_t path_ea) {
    char path[IOS_MAX_PATH], host[FS_MAX_PATH + 1];
    const int32_t rc = fs_guest_path(path_ea, true, path, host, sizeof(host));
    if (rc < 0) return rc;
    const FSError error = FSARemove(s_vwii_nand.client, host);
    if (error != FS_ERROR_OK) WHBLogPrintf("nand: delete %s -> %d", path, (int)error);
    return vwii_fsa_to_ios(error);
}

#define SYSCONF_PATH     "/shared2/sys/SYSCONF"
#define SETTING_TXT_PATH "/title/00000001/00000002/data/setting.txt"

static uint8_t s_setting_overlay[SETTING_TXT_SIZE];
static bool s_wide = true;

enum { SHOWN_LANGUAGE, SHOWN_ASPECT, SHOWN_COUNT };
static struct {
    const char *name;
    uint8_t shown, real;
} s_shown[SHOWN_COUNT] = {[SHOWN_LANGUAGE] = {.name = "IPL.LNG"}, [SHOWN_ASPECT] = {.name = "IPL.AR"}};
_Static_assert(SHOWN_COUNT <= MAX_OVERLAYS, "one overlay for each");

void ios_ipc_set_wide(bool wide) {
    s_wide = wide;
}

static void overlay_sysconf(int32_t fd, uint32_t size, bool on_disc, char region) {
    for (uint32_t i = 0; i < SHOWN_COUNT; ++i) {
        const uint8_t *value;
        uint32_t len;
        if (i == SHOWN_LANGUAGE && !on_disc) continue;
        if (!sysconf_find(s_vwii_dma, size, SYSCONF_BYTE, s_shown[i].name, &value, &len)) continue;
        s_shown[i].real = *value;
        s_shown[i].shown = i == SHOWN_ASPECT ? s_wide : region_match_language(region, *value);
        if (s_shown[i].shown == s_shown[i].real) continue;
        s_fds[fd].overlays[i] = (Overlay){&s_shown[i].shown, (uint32_t)(value - s_vwii_dma), 1};
        WHBLogPrintf("sysconf: %s is %u on the console. The game sees %u", s_shown[i].name, s_shown[i].real,
                     s_shown[i].shown);
    }
}

static void overlay_settings(int32_t fd, const char *path) {
    memset(s_fds[fd].overlays, 0, sizeof s_fds[fd].overlays);
    s_fds[fd].is_sysconf = strcmp(path, SYSCONF_PATH) == 0;
    const bool is_setting = strcmp(path, SETTING_TXT_PATH) == 0, on_disc = s_disc && s_disc->valid;
    if (!s_fds[fd].is_sysconf && !(is_setting && on_disc)) return;

    const FSAFileHandle file = s_fds[fd].vwii_file;
    const char region = on_disc ? s_disc->game_id[3] : 0;
    const FSError got = FSAReadFile(s_vwii_nand.client, s_vwii_dma, 1, sizeof(s_vwii_dma), file, 0);
    FSASetPosFile(s_vwii_nand.client, file, 0);
    if (got <= 0) return;

    if (s_fds[fd].is_sysconf) {
        overlay_sysconf(fd, (uint32_t)got, on_disc, region);
        return;
    }
    if (got != SETTING_TXT_SIZE) return;
    memcpy(s_setting_overlay, s_vwii_dma, SETTING_TXT_SIZE);
    if (!region_match_setting_txt(region, s_setting_overlay)) return;
    s_fds[fd].overlays[0] = (Overlay){s_setting_overlay, 0, SETTING_TXT_SIZE};
    WHBLogPrint("region: console area differs from the disc's");
}

static void restore_sysconf(const char *host_path) {
    bool differs = false;
    for (uint32_t i = 0; i < SHOWN_COUNT; ++i) differs |= s_shown[i].shown != s_shown[i].real;
    if (!differs) return;
    FSAFileHandle file = 0;
    if (FSAOpenFileEx(s_vwii_nand.client, host_path, "r+", (FSMode)0, FS_OPEN_FLAG_NONE, 0,
                      &file) != FS_ERROR_OK)
        return;
    const FSError got = FSAReadFile(s_vwii_nand.client, s_vwii_dma, 1, sizeof(s_vwii_dma), file, 0);
    uint32_t at[SHOWN_COUNT];
    bool replace[SHOWN_COUNT] = {false};
    for (uint32_t i = 0; got > 0 && i < SHOWN_COUNT; ++i) {
        const uint8_t *value;
        uint32_t len;
        if (s_shown[i].shown == s_shown[i].real ||
            !sysconf_find(s_vwii_dma, (uint32_t)got, SYSCONF_BYTE, s_shown[i].name, &value, &len))
            continue;
        at[i] = (uint32_t)(value - s_vwii_dma);
        replace[i] = *value == s_shown[i].shown;
    }
    for (uint32_t i = 0; i < SHOWN_COUNT; ++i) {
        if (!replace[i] || FSASetPosFile(s_vwii_nand.client, file, at[i]) != FS_ERROR_OK) continue;
        s_vwii_dma[0] = s_shown[i].real;
        FSAWriteFile(s_vwii_nand.client, s_vwii_dma, 1, 1, file, 0);
    }
    FSACloseFile(s_vwii_nand.client, file);
}

static int32_t fs_rename(uint32_t paths_ea) {
    char from[IOS_MAX_PATH], to[IOS_MAX_PATH];
    char host_from[FS_MAX_PATH + 1], host_to[FS_MAX_PATH + 1];
    int32_t rc = fs_guest_path(paths_ea, true, from, host_from, sizeof(host_from));
    if (rc == IOS_IPC_SUCCESS)
        rc = fs_guest_path(paths_ea + IOS_MAX_PATH, true, to, host_to, sizeof(host_to));
    if (rc < 0) return rc;
    if (strcmp(from, to) == 0) return IOS_IPC_SUCCESS;
    if (strcmp(to, SYSCONF_PATH) == 0) restore_sysconf(host_from);

    FSError error = FSARename(s_vwii_nand.client, host_from, host_to);
    if (error == FS_ERROR_ALREADY_EXISTS) {
        FSAStat source, target;
        error = FSAGetStat(s_vwii_nand.client, host_from, &source);
        if (error == FS_ERROR_OK) error = FSAGetStat(s_vwii_nand.client, host_to, &target);
        if (error != FS_ERROR_OK) return vwii_fsa_to_ios(error);
        if ((source.flags ^ target.flags) & FS_STAT_DIRECTORY) return ISFS_EINVAL;
        error = FSARemove(s_vwii_nand.client, host_to);
        if (error == FS_ERROR_OK) error = FSARename(s_vwii_nand.client, host_from, host_to);
    }
    if (error != FS_ERROR_OK) WHBLogPrintf("nand: rename %s -> %s: %d", from, to, (int)error);
    return vwii_fsa_to_ios(error);
}

static int32_t fs_get_attributes(uint32_t path_ea, uint32_t attr_ea) {
    char path[IOS_MAX_PATH], host[FS_MAX_PATH + 1];
    const int32_t rc = fs_guest_path(path_ea, false, path, host, sizeof(host));
    if (rc < 0) return rc;
    FSAStat stat;
    const FSError error = FSAGetStat(s_vwii_nand.client, host, &stat);
    if (error != FS_ERROR_OK) return vwii_fsa_to_ios(error);

    uint8_t attr[ISFS_ATTR_SIZE] = {0};
    for (uint32_t i = 0; i < 3; ++i) {
        attr[ISFS_ATTR_MODES + i] =
            (uint8_t)((stat.mode & ((uint32_t)FS_MODE_READ_OWNER >> (4 * i)) ? 1u : 0u) |
                      (stat.mode & ((uint32_t)FS_MODE_WRITE_OWNER >> (4 * i)) ? 2u : 0u));
    }
    attr[ISFS_ATTR_GROUP] = (uint8_t)(stat.group >> 8);
    attr[ISFS_ATTR_GROUP + 1] = (uint8_t)stat.group;
    wii_mem_write(attr_ea, attr, sizeof(attr));
    wii_write_u32(attr_ea, stat.owner);
    return IOS_IPC_SUCCESS;
}

static int32_t fs_set_attributes(uint32_t attr_ea) {
    char path[IOS_MAX_PATH], host[FS_MAX_PATH + 1];
    const int32_t rc = fs_guest_path(attr_ea + ISFS_ATTR_PATH, true, path, host, sizeof(host));
    if (rc < 0) return rc;
    uint8_t modes[3];
    wii_mem_read(modes, attr_ea + ISFS_ATTR_MODES, sizeof(modes));
    return vwii_fsa_to_ios(FSAChangeMode(s_vwii_nand.client, host, fs_mode_from_isfs(modes)));
}

static FSError fs_add_usage(const char *host, uint32_t depth, uint32_t *clusters, uint32_t *inodes) {
    FSADirectoryHandle dir = 0;
    FSError error = FSAOpenDir(s_vwii_nand.client, host, &dir);
    if (error != FS_ERROR_OK) return error;
    ++*inodes;
    FSADirectoryEntry entry __attribute__((aligned(0x40)));
    while ((error = FSAReadDir(s_vwii_nand.client, dir, &entry)) == FS_ERROR_OK) {
        if (!(entry.info.flags & FS_STAT_DIRECTORY)) {
            *clusters += (entry.info.size + ISFS_CLUSTER_SIZE - 1u) / ISFS_CLUSTER_SIZE;
            ++*inodes;
            continue;
        }
        char child[FS_MAX_PATH + 1];
        const int len = snprintf(child, sizeof(child), "%s/%s", host, entry.name);
        if (depth == 0 || len < 0 || (size_t)len >= sizeof(child)) continue;
        error = fs_add_usage(child, depth - 1u, clusters, inodes);
        if (error != FS_ERROR_OK) break;
    }
    FSACloseDir(s_vwii_nand.client, dir);
    return error == FS_ERROR_END_OF_DIR ? FS_ERROR_OK : error;
}

static int32_t fs_get_usage(const IosIoVector *v) {
    char path[IOS_MAX_PATH], host[FS_MAX_PATH + 1];
    if (v[1].size < 4 || v[2].size < 4 || !wii_mem_range(v[1].addr, 4) ||
        !wii_mem_range(v[2].addr, 4))
        return ISFS_EINVAL;
    const int32_t rc = fs_guest_path(v[0].addr, false, path, host, sizeof(host));
    if (rc < 0) return rc;
    uint32_t clusters = 0, inodes = 0;
    const FSError error = fs_add_usage(host, ISFS_MAX_DEPTH, &clusters, &inodes);
    if (error != FS_ERROR_OK) return vwii_fsa_to_ios(error);
    wii_write_u32(v[1].addr, clusters);
    wii_write_u32(v[2].addr, inodes);
    return IOS_IPC_SUCCESS;
}

static int32_t fs_ioctl(int32_t fd, uint32_t request,
                        uint32_t in_ea, uint32_t in_len,
                        uint32_t io_ea, uint32_t io_len) {
    if (request == ISFS_IOCTL_GETFILESTATS) {
        if (fd < 0 || fd >= IOS_MAX_FDS || !s_fds[fd].used ||
            s_fds[fd].kind != IOS_FD_VWII_FILE ||
            io_len < 8 || !wii_mem_range(io_ea, 8))
            return IOS_IPC_EINVAL;
        wii_write_u32(io_ea + 0, s_fds[fd].size);
        wii_write_u32(io_ea + 4, s_fds[fd].position);
        return IOS_IPC_SUCCESS;
    }
    if (request == ISFS_IOCTL_GETSTATS) {
        if (io_len < 28 || !wii_mem_range(io_ea, 28)) return IOS_IPC_EINVAL;
        uint32_t free_clusters = 0x00007F00u;
        if (s_vwii_nand.ready) {
            uint64_t free_bytes = 0;
            if (FSAGetFreeSpaceSize(s_vwii_nand.client, VWII_NAND_MOUNT, &free_bytes) == FS_ERROR_OK)
                free_clusters = free_bytes / 0x4000u > UINT32_MAX ? UINT32_MAX :
                                (uint32_t)(free_bytes / 0x4000u);
        }
        wii_write_u32(io_ea + 0x00, 0x00004000u);  // cluster_size
        wii_write_u32(io_ea + 0x04, free_clusters);
        wii_write_u32(io_ea + 0x08, 0x00000100u);  // used_clusters
        wii_write_u32(io_ea + 0x0C, 0x00000000u);  // bad_clusters
        wii_write_u32(io_ea + 0x10, 0x00000000u);  // reserved_clusters
        wii_write_u32(io_ea + 0x14, 0x00001700u);  // free_inodes
        wii_write_u32(io_ea + 0x18, 0x00000100u);  // used_inodes
        return IOS_IPC_SUCCESS;
    }
    if (request == ISFS_IOCTL_SETVERSIONCTRL || request == ISFS_IOCTL_SHUTDOWN)
        return IOS_IPC_SUCCESS;

    if (!s_vwii_nand.ready) return ISFS_ENOENT;
    const uint32_t need = request == ISFS_IOCTL_RENAME ? 2u * IOS_MAX_PATH :
                          request == ISFS_IOCTL_DELETE || request == ISFS_IOCTL_GETATTR ?
                          IOS_MAX_PATH : ISFS_ATTR_SIZE;
    if (in_len < need || !wii_mem_range(in_ea, need)) return ISFS_EINVAL;
    switch (request) {
    case ISFS_IOCTL_CREATEDIR:  return fs_create(in_ea, true);
    case ISFS_IOCTL_CREATEFILE: return fs_create(in_ea, false);
    case ISFS_IOCTL_SETATTR:    return fs_set_attributes(in_ea);
    case ISFS_IOCTL_DELETE:     return fs_delete(in_ea);
    case ISFS_IOCTL_RENAME:     return fs_rename(in_ea);
    case ISFS_IOCTL_GETATTR:
        if (io_len < ISFS_ATTR_SIZE || !wii_mem_range(io_ea, ISFS_ATTR_SIZE)) return ISFS_EINVAL;
        return fs_get_attributes(in_ea, io_ea);
    default:
        return ISFS_EINVAL;
    }
}

static const char *const kFsStubDir[] = {"file0.bin", "file1.bin"};

static int32_t fs_ioctlv(int32_t fd, uint32_t request,
                         uint32_t in_count, uint32_t io_count,
                         const IosIoVector *vectors) {
    (void)fd;
    if (request == ISFS_IOCTLV_GETUSAGE && in_count == 1 && io_count == 2)
        return s_vwii_nand.ready ? fs_get_usage(vectors) : ISFS_ENOENT;
    if (request != ISFS_IOCTLV_READDIR) return IOS_IPC_EINVAL;

    const IosIoVector *names = NULL;
    const IosIoVector *count = NULL;
    uint32_t max_names = 0;
    if (in_count == 1 && io_count == 1) {
        count = &vectors[1];
    } else if (in_count == 1 && io_count == 2) {
        names = &vectors[1];
        count = &vectors[2];
        if (names->size % ISFS_NAME_LEN) return IOS_IPC_EINVAL;
        max_names = names->size / ISFS_NAME_LEN;
    } else if (in_count == 2 && io_count == 2) {
        if (vectors[1].size < 4 || !wii_mem_range(vectors[1].addr, 4)) return IOS_IPC_EINVAL;
        names = &vectors[2];
        count = &vectors[3];
        max_names = wii_read_u32(vectors[1].addr);
        if (max_names > UINT32_MAX / ISFS_NAME_LEN) return IOS_IPC_EINVAL;
        if (names->size < max_names * ISFS_NAME_LEN) return IOS_IPC_EINVAL;
    } else {
        return IOS_IPC_EINVAL;
    }
    if (count->size < 4 || !wii_mem_range(count->addr, 4)) return IOS_IPC_EINVAL;
    if (names && !wii_mem_range(names->addr, names->size))
        return IOS_IPC_EINVAL;

    char path[IOS_MAX_PATH];
    if (vectors[0].size == 0 || !wii_mem_range(vectors[0].addr, vectors[0].size))
        return IOS_IPC_EINVAL;
    uint32_t path_bytes = vectors[0].size < sizeof(path) ? vectors[0].size : sizeof(path);
    wii_mem_read(path, vectors[0].addr, path_bytes);
    if (!memchr(path, 0, path_bytes)) return IOS_IPC_EINVAL;
    path[sizeof(path) - 1] = 0;

    if (s_vwii_nand.ready) {
        uint32_t n = 0;
        int32_t rc = fs_read_vwii_dir(path, names, max_names, &n);
        if (rc == IOS_IPC_SUCCESS) wii_write_u32(count->addr, n);
        return rc;
    }

    uint32_t n = (uint32_t)(sizeof(kFsStubDir) / sizeof(kFsStubDir[0]));
    if (!names) {
        wii_write_u32(count->addr, n);
        return IOS_IPC_SUCCESS;
    }
    if (max_names < n) n = max_names;

    for (uint32_t i = 0; i < n; ++i) {
        char field[ISFS_NAME_LEN];
        memset(field, 0, sizeof(field));
        strncpy(field, kFsStubDir[i], ISFS_NAME_LEN - 1);
        wii_mem_write(names->addr + i * ISFS_NAME_LEN, field, ISFS_NAME_LEN);
    }
    wii_write_u32(count->addr, n);
    return IOS_IPC_SUCCESS;
}

// SDI
static int32_t sdi_ioctl(int32_t fd, uint32_t request,
                         uint32_t in_ea, uint32_t in_len,
                         uint32_t io_ea, uint32_t io_len) {
    (void)fd; (void)request; (void)in_ea; (void)in_len; (void)io_ea; (void)io_len;
    return IOS_IPC_SUCCESS;
}

static const IosDevice kDevices[] = {
    {"/dev/es",          NULL, NULL, es_ioctl,  es_ioctlv},
    {"/dev/di",          NULL, NULL, di_ioctl,  di_ioctlv},
    {"/dev/fs",          NULL, NULL, fs_ioctl,  fs_ioctlv},
    {"/dev/sdio/slot0",  NULL, NULL, sdi_ioctl, NULL},
};
#define NUM_DEVICES (sizeof(kDevices) / sizeof(kDevices[0]))

void ios_ipc_init(void) {
    memset(s_fds, 0, sizeof(s_fds));
    stm_reset();
    s_current_block = 0;
    s_di_last_error = DI_ERROR_NONE;
    bluetooth_reset();
    netkd_reset();
}

void ios_ipc_shutdown(void) {
    for (int32_t fd = 0; fd < IOS_MAX_FDS; ++fd) {
        if (s_fds[fd].used && s_fds[fd].kind == IOS_FD_VWII_FILE)
            FSACloseFile(s_vwii_nand.client, s_fds[fd].vwii_file);
    }
    memset(s_fds, 0, sizeof(s_fds));
    stm_reset();
    vwii_nand_release();
}

static const IosDevice *find_device(const char *name) {
    for (size_t i = 0; i < NUM_DEVICES; ++i)
        if (strcmp(kDevices[i].name, name) == 0) return &kDevices[i];
    const IosDevice *stm = stm_immediate_device();
    if (strcmp(stm->name, name) == 0) return stm;
    const IosDevice *stm_eventhook = stm_eventhook_device();
    if (strcmp(stm_eventhook->name, name) == 0) return stm_eventhook;
    const IosDevice *kd = netkd_request_device();
    if (strcmp(kd->name, name) == 0) return kd;
    const IosDevice *kd_time = netkd_time_device();
    if (strcmp(kd_time->name, name) == 0) return kd_time;
    const IosDevice *bt = bluetooth_device();
    if (strcmp(bt->name, name) == 0) return bt;
    return NULL;
}

static bool read_guest_string(uint32_t ea, char *dst, size_t cap) {
    if (!cap) return false;
    size_t i = 0;
    for (; i < cap - 1; ++i) {
        if (!wii_mem_range(ea + (uint32_t)i, 1)) {
            dst[i] = 0;
            return false;
        }
        uint8_t c = wii_read_u8(ea + (uint32_t)i);
        if (c == 0) {
            dst[i] = 0;
            return true;
        }
        dst[i] = (char)c;
    }
    dst[i] = 0;
    return false;
}

static int32_t do_open(uint32_t block) {
    char path[IOS_MAX_PATH];
    if (!read_guest_string(wii_read_u32(block + IPC_OFF_ARG0), path, sizeof(path)))
        return IOS_IPC_EINVAL;
    int32_t mode = (int32_t)wii_read_u32(block + IPC_OFF_ARG1);

    int32_t fd = -1;
    for (int32_t i = 0; i < IOS_MAX_FDS; ++i) {
        if (!s_fds[i].used) {
            fd = i;
            break;
        }
    }
    if (fd < 0) return IOS_IPC_EMAX;

    const IosDevice *dev = find_device(path);
    if (dev) {
        if (dev->open) {
            int32_t rc = dev->open(path, mode);
            if (rc < 0) return rc;
        }
        s_fds[fd].used = true;
        s_fds[fd].kind = IOS_FD_DEVICE;
        s_fds[fd].dev = dev;
        return fd;
    }

    if (strncmp(path, "/dev/", 5) == 0) return IOS_IPC_ENOENT;

    const bool writable = mode == IOS_GUEST_OPEN_WRITE || mode == IOS_GUEST_OPEN_RW;
    if (writable && !fs_may_modify(path)) return ISFS_EACCES;

    FSAFileHandle file = 0;
    uint32_t size = 0;
    int32_t rc = vwii_open_file(path, &file, &size, mode);
    if (rc < 0) return rc;

    s_fds[fd].used = true;
    s_fds[fd].kind = IOS_FD_VWII_FILE;
    s_fds[fd].dev = find_device("/dev/fs");
    s_fds[fd].vwii_file = file;
    s_fds[fd].size = size;
    s_fds[fd].position = 0;
    s_fds[fd].writable = writable;
    overlay_settings(fd, path);
    return fd;
}

static int32_t do_close(uint32_t block) {
    int32_t fd = (int32_t)wii_read_u32(block + IPC_OFF_FD);
    if (fd < 0 || fd >= IOS_MAX_FDS || !s_fds[fd].used) return IOS_IPC_EINVAL;
    int32_t rc = IOS_IPC_SUCCESS;
    if (s_fds[fd].kind == IOS_FD_VWII_FILE) {
        FSError error = FSACloseFile(s_vwii_nand.client, s_fds[fd].vwii_file);
        rc = vwii_fsa_to_ios(error);
        if (s_fds[fd].is_sysconf && s_fds[fd].writable)
            restore_sysconf(VWII_NAND_MOUNT SYSCONF_PATH);
    } else if (s_fds[fd].dev->close) {
        s_fds[fd].dev->close(fd);
    }
    memset(&s_fds[fd], 0, sizeof(s_fds[fd]));
    return rc;
}

static int32_t do_ioctl(uint32_t block) {
    int32_t fd = (int32_t)wii_read_u32(block + IPC_OFF_FD);
    if (fd < 0 || fd >= IOS_MAX_FDS || !s_fds[fd].used) return IOS_IPC_EINVAL;
    const IosDevice *dev = s_fds[fd].dev;
    if (!dev->ioctl) return IOS_IPC_EINVAL;
    return dev->ioctl(fd,
                      wii_read_u32(block + IPC_OFF_ARG0),
                      wii_read_u32(block + IPC_OFF_ARG1),
                      wii_read_u32(block + IPC_OFF_ARG2),
                      wii_read_u32(block + IPC_OFF_ARG3),
                      wii_read_u32(block + IPC_OFF_ARG4));
}

static int32_t do_ioctlv(uint32_t block) {
    int32_t fd = (int32_t)wii_read_u32(block + IPC_OFF_FD);
    if (fd < 0 || fd >= IOS_MAX_FDS || !s_fds[fd].used) return IOS_IPC_EINVAL;
    const IosDevice *dev = s_fds[fd].dev;
    if (!dev->ioctlv) return IOS_IPC_EINVAL;

    uint32_t request  = wii_read_u32(block + IPC_OFF_ARG0);
    uint32_t in_count = wii_read_u32(block + IPC_OFF_ARG1);
    uint32_t io_count = wii_read_u32(block + IPC_OFF_ARG2);
    uint32_t vec_base = wii_read_u32(block + IPC_OFF_ARG3);

    uint32_t total = in_count + io_count;
    if (total > IOS_IOCTLV_MAX_VECTORS) return IOS_IPC_EINVAL;
    if (total && !wii_mem_range(vec_base, total * 8)) return IOS_IPC_EINVAL;

    IosIoVector vectors[IOS_IOCTLV_MAX_VECTORS];
    for (uint32_t i = 0; i < total; ++i) {
        vectors[i].addr = wii_read_u32(vec_base + i * 8);
        vectors[i].size = wii_read_u32(vec_base + i * 8 + 4);
    }
    return dev->ioctlv(fd, request, in_count, io_count, vectors);
}

static int32_t do_read(uint32_t block) {
    int32_t fd = (int32_t)wii_read_u32(block + IPC_OFF_FD);
    if (fd < 0 || fd >= IOS_MAX_FDS || !s_fds[fd].used ||
        s_fds[fd].kind != IOS_FD_VWII_FILE)
        return IOS_IPC_EINVAL;

    const uint32_t dst_ea = wii_read_u32(block + IPC_OFF_ARG0);
    const int32_t rc = vwii_read_file(s_fds[fd].vwii_file, dst_ea,
                                      wii_read_u32(block + IPC_OFF_ARG1));
    if (rc <= 0) return rc;
    for (uint32_t o = 0; o < MAX_OVERLAYS; ++o) {
        const Overlay *overlay = &s_fds[fd].overlays[o];
        for (uint32_t i = 0; i < overlay->size; ++i) {
            const uint32_t at = overlay->at + i - s_fds[fd].position;
            if (at < (uint32_t)rc)
                wii_write_u8(dst_ea + at, overlay->bytes[i]);
        }
    }
    s_fds[fd].position += (uint32_t)rc;
    return rc;
}

static int32_t do_write(uint32_t block) {
    int32_t fd = (int32_t)wii_read_u32(block + IPC_OFF_FD);
    if (fd < 0 || fd >= IOS_MAX_FDS || !s_fds[fd].used ||
        s_fds[fd].kind != IOS_FD_VWII_FILE)
        return IOS_IPC_EINVAL;
    if (!s_fds[fd].writable) return IOS_IPC_EACCES;

    uint32_t src_ea = wii_read_u32(block + IPC_OFF_ARG0);
    uint32_t length = wii_read_u32(block + IPC_OFF_ARG1);
    if (!wii_mem_range(src_ea, length)) return IOS_IPC_EINVAL;

    uint32_t copied = 0;
    while (copied < length) {
        uint32_t want = length - copied;
        if (want > sizeof(s_vwii_dma)) want = sizeof(s_vwii_dma);
        wii_mem_read(s_vwii_dma, src_ea + copied, want);

        FSError wrote = FSAWriteFile(s_vwii_nand.client, s_vwii_dma, 1, want,
                                     s_fds[fd].vwii_file, 0);
        if (wrote < 0) return copied ? (int32_t)copied : vwii_fsa_to_ios(wrote);
        if (wrote == 0) break;

        copied += (uint32_t)wrote;
        s_fds[fd].position += (uint32_t)wrote;
        if (s_fds[fd].position > s_fds[fd].size)
            s_fds[fd].size = s_fds[fd].position;
        if ((uint32_t)wrote < want) break;
    }
    return (int32_t)copied;
}

static int32_t do_seek(uint32_t block) {
    int32_t fd = (int32_t)wii_read_u32(block + IPC_OFF_FD);
    if (fd < 0 || fd >= IOS_MAX_FDS || !s_fds[fd].used ||
        s_fds[fd].kind != IOS_FD_VWII_FILE)
        return IOS_IPC_EINVAL;

    int64_t base;
    switch (wii_read_u32(block + IPC_OFF_ARG1)) {
    case 0: base = 0; break;
    case 1: base = s_fds[fd].position; break;
    case 2: base = s_fds[fd].size; break;
    default: return IOS_IPC_EINVAL;
    }
    int64_t target = base + (int32_t)wii_read_u32(block + IPC_OFF_ARG0);
    if (target < 0 || target > UINT32_MAX) return IOS_IPC_EINVAL;

    FSError error = FSASetPosFile(s_vwii_nand.client, s_fds[fd].vwii_file, (uint32_t)target);
    if (error != FS_ERROR_OK) return vwii_fsa_to_ios(error);
    s_fds[fd].position = (uint32_t)target;
    return (int32_t)target;
}

int32_t ios_ipc_dispatch(uint32_t block) {
    if (!wii_mem_range(block, 0x20)) return IOS_IPC_EINVAL;

    s_current_block = block;
    uint32_t command = wii_read_u32(block + IPC_OFF_CMD);
    int32_t rc;
    switch (command) {
    case IOS_CMD_OPEN:   rc = do_open(block);   break;
    case IOS_CMD_CLOSE:  rc = do_close(block);  break;
    case IOS_CMD_READ:   rc = do_read(block);   break;
    case IOS_CMD_WRITE:  rc = do_write(block);  break;
    case IOS_CMD_SEEK:   rc = do_seek(block);   break;
    case IOS_CMD_IOCTL:  rc = do_ioctl(block);  break;
    case IOS_CMD_IOCTLV: rc = do_ioctlv(block); break;
    default:
        rc = IOS_IPC_EINVAL;
        break;
    }
    if (rc != IOS_IPC_ASYNC && rc != IOS_IPC_RESTART)
        wii_write_u32(block + IPC_OFF_RESULT, (uint32_t)rc);
    return rc;
}

// Self test

#define ST_BLOCK 0x90200000u  // scratch command block in MEM2
#define ST_BUF   0x90200100u  // scratch data buffers
#define ST_VECS  0x90200400u  // scratch ioctlv vector array
#define ST_IOS_TMD 0x90201000u

static void build_open(uint32_t path_ea, int32_t mode) {
    wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_OPEN);
    wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, path_ea);
    wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, (uint32_t)mode);
}

static int32_t open_dev(const char *path) {
    uint32_t path_ea = ST_BUF;
    wii_mem_write(path_ea, path, (uint32_t)strlen(path) + 1);
    build_open(path_ea, IOS_GUEST_OPEN_NONE);
    return ios_ipc_dispatch(ST_BLOCK);
}

bool ios_ipc_vwii_nand_selftest(void) {
    if (!s_vwii_nand.ready) return false;

    wii_mem_write(ST_BUF, s_vwii_nand.probe_path,
                  (uint32_t)strlen(s_vwii_nand.probe_path) + 1);
    build_open(ST_BUF, IOS_GUEST_OPEN_READ);
    int32_t fd = ios_ipc_dispatch(ST_BLOCK);
    if (fd < 0) {
        WHBLogPrintf("vwii nand backing: open %s failed (%d)", s_vwii_nand.probe_path, fd);
        return false;
    }

    wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_READ);
    wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)fd);
    wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, ST_BUF + 0x80);
    wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 32);
    int32_t first = ios_ipc_dispatch(ST_BLOCK);

    wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_SEEK);
    wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, 0);
    wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 0);
    int32_t seek = ios_ipc_dispatch(ST_BLOCK);

    wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_READ);
    wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, ST_BUF + 0xC0);
    wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 32);
    int32_t second = ios_ipc_dispatch(ST_BLOCK);

    uint8_t first_bytes[32];
    uint8_t second_bytes[32];
    if (first > 0) wii_mem_read(first_bytes, ST_BUF + 0x80, (uint32_t)first);
    if (second > 0) wii_mem_read(second_bytes, ST_BUF + 0xC0, (uint32_t)second);

    wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_CLOSE);
    wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)fd);
    int32_t close = ios_ipc_dispatch(ST_BLOCK);

    const char *dir_path = strncmp(s_vwii_nand.probe_path, "/shared1/", 9) == 0 ?
                           "/shared1" : "/shared2/sys";
    int32_t fs_fd = open_dev("/dev/fs");
    int32_t read_dir = IOS_IPC_EINVAL;
    uint32_t entry_count = 0;
    int32_t fs_close = IOS_IPC_EINVAL;
    if (fs_fd >= 0) {
        wii_mem_write(ST_BUF, dir_path, (uint32_t)strlen(dir_path) + 1);
        wii_write_u32(ST_VECS + 0x00, ST_BUF);
        wii_write_u32(ST_VECS + 0x04, (uint32_t)strlen(dir_path) + 1);
        wii_write_u32(ST_VECS + 0x08, ST_BUF + 0x80);
        wii_write_u32(ST_VECS + 0x0C, 4);
        wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_IOCTLV);
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)fs_fd);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, ISFS_IOCTLV_READDIR);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 1);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG2, 1);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG3, ST_VECS);
        read_dir = ios_ipc_dispatch(ST_BLOCK);
        entry_count = wii_read_u32(ST_BUF + 0x80);
        wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_CLOSE);
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)fs_fd);
        fs_close = ios_ipc_dispatch(ST_BLOCK);
    }

    bool ok = first >= 0 && seek == 0 && second == first && close == IOS_IPC_SUCCESS &&
              (first == 0 || memcmp(first_bytes, second_bytes, (size_t)first) == 0) &&
              read_dir == IOS_IPC_SUCCESS && entry_count > 0 && fs_close == IOS_IPC_SUCCESS;
    if (!ok)
        WHBLogPrintf("vwii nand backing: read=%d seek=%d reread=%d close=%d readdir=%d entries=%u fsclose=%d",
                     first, seek, second, close, read_dir, entry_count, fs_close);
    return ok;
}

IosIpcSelfTestResult ios_ipc_selftest(void) {
    ios_ipc_init();
    const bool nand_ready = s_vwii_nand.ready;
    s_vwii_nand.ready = false;
    bool ok = true;
    const uint32_t prior_ios_version = wii_read_u32(IOS_VERSION_LOWMEM);

    // Unknown device
    if (open_dev("/dev/nope") != IOS_IPC_ENOENT) {
        WHBLogPrint("ios_ipc: open of unknown device did not return ENOENT");
        ok = false;
    }

    // Open /dev/es
    int32_t es_fd = open_dev("/dev/es");
    if (es_fd < 0) {
        WHBLogPrintf("ios_ipc: open /dev/es failed (%d)", es_fd);
        ok = false;
    } else {
        wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_IOCTL);
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)es_fd);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, IOCTL_ES_GETTITLEID);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 0);            // in buffer
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG2, 0);            // in len
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG3, ST_BUF);       // io buffer
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG4, 8);            // io len
        int32_t rc = ios_ipc_dispatch(ST_BLOCK);
        if (rc != IOS_IPC_SUCCESS || wii_read_u64(ST_BUF) != IOS_STUB_TITLE_ID) {
            WHBLogPrintf("ios_ipc: ES GETTITLEID wrong (rc=%d id=0x%016llX)",
                         rc, (unsigned long long)wii_read_u64(ST_BUF));
            ok = false;
        }

        const uint64_t ios58_title = 0x000000010000003AULL;
        const uint64_t invalid_ios_title = 0x00000001000000A7ULL;
        const uint32_t count_ea = ST_BUF + 0x10;
        const uint32_t view_ea = ST_BUF + 0x100;
        const uint32_t tmd_ea = ST_IOS_TMD;

        wii_write_u64(ST_BUF, ios58_title);
        wii_write_u32(ST_VECS + 0x00, ST_BUF);      wii_write_u32(ST_VECS + 0x04, 8);
        wii_write_u32(ST_VECS + 0x08, count_ea);    wii_write_u32(ST_VECS + 0x0C, 4);
        wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_IOCTLV);
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)es_fd);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, IOCTL_ES_GETVIEWCNT);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 1);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG2, 1);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG3, ST_VECS);
        rc = ios_ipc_dispatch(ST_BLOCK);
        if (rc != IOS_IPC_SUCCESS || wii_read_u32(count_ea) != 1) {
            WHBLogPrintf("ios_ipc: IOS58 view count wrong (rc=%d count=%u)",
                         rc, wii_read_u32(count_ea));
            ok = false;
        }

        wii_write_u32(ST_VECS + 0x00, ST_BUF);      wii_write_u32(ST_VECS + 0x04, 8);
        wii_write_u32(ST_VECS + 0x08, count_ea);    wii_write_u32(ST_VECS + 0x0C, 4);
        wii_write_u32(ST_VECS + 0x10, view_ea);
        wii_write_u32(ST_VECS + 0x14, IOS_TICKET_VIEW_SIZE);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, IOCTL_ES_GETVIEWS);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 2);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG2, 1);
        rc = ios_ipc_dispatch(ST_BLOCK);
        if (rc != IOS_IPC_SUCCESS ||
            wii_read_u64(view_ea + IOS_TICKET_VIEW_TITLE_ID_OFFSET) != ios58_title) {
            WHBLogPrintf("ios_ipc: IOS58 view wrong (rc=%d title=0x%016llX)", rc,
                         (unsigned long long)wii_read_u64(view_ea + IOS_TICKET_VIEW_TITLE_ID_OFFSET));
            ok = false;
        }

        wii_write_u32(ST_VECS + 0x00, ST_BUF);      wii_write_u32(ST_VECS + 0x04, 8);
        wii_write_u32(ST_VECS + 0x08, view_ea);
        wii_write_u32(ST_VECS + 0x0C, IOS_TICKET_VIEW_SIZE);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, IOCTL_ES_LAUNCH);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 2);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG2, 0);
        rc = ios_ipc_dispatch(ST_BLOCK);
        if (rc != IOS_IPC_RESTART || wii_read_u32(IOS_VERSION_LOWMEM) >> 16 != 58) {
            WHBLogPrintf("ios_ipc: IOS58 launch wrong (rc=%d version=%u)", rc,
                         wii_read_u32(IOS_VERSION_LOWMEM));
            ok = false;
        }

        es_fd = open_dev("/dev/es");
        wii_write_u64(ST_BUF, ios58_title);
        wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_IOCTLV);
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)es_fd);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG3, ST_VECS);
        wii_write_u32(ST_VECS + 0x00, ST_BUF);      wii_write_u32(ST_VECS + 0x04, 8);
        wii_write_u32(ST_VECS + 0x08, count_ea);    wii_write_u32(ST_VECS + 0x0C, 4);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, IOCTL_ES_GETSTOREDTMDSIZE);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 1);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG2, 1);
        rc = ios_ipc_dispatch(ST_BLOCK);
        if (rc != IOS_IPC_SUCCESS || wii_read_u32(count_ea) != IOS_TMD_SIZE) {
            WHBLogPrintf("ios_ipc: IOS58 TMD size wrong (rc=%d size=%u)",
                         rc, wii_read_u32(count_ea));
            ok = false;
        }

        wii_write_u32(ST_VECS + 0x00, ST_BUF);      wii_write_u32(ST_VECS + 0x04, 8);
        wii_write_u32(ST_VECS + 0x08, count_ea);    wii_write_u32(ST_VECS + 0x0C, 4);
        wii_write_u32(ST_VECS + 0x10, tmd_ea);
        wii_write_u32(ST_VECS + 0x14, IOS_TMD_SIZE);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, IOCTL_ES_GETSTOREDTMD);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 2);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG2, 1);
        rc = ios_ipc_dispatch(ST_BLOCK);
        EsTmdInfo tmd_info;
        if (rc != IOS_IPC_SUCCESS || !es_tmd_parse(wii_mem_ptr(tmd_ea), IOS_TMD_SIZE, &tmd_info) ||
            tmd_info.title_id != ios58_title) {
            WHBLogPrintf("ios_ipc: IOS58 TMD wrong (rc=%d)", rc);
            ok = false;
        }

        wii_write_u64(ST_BUF, invalid_ios_title);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, IOCTL_ES_GETVIEWCNT);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 1);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG2, 1);
        rc = ios_ipc_dispatch(ST_BLOCK);
        if (rc != IOS_IPC_ENOENT) {
            WHBLogPrintf("ios_ipc: invalid IOS view count wrong (rc=%d)", rc);
            ok = false;
        }
    }

    int32_t stm_fd = open_dev("/dev/stm/immediate");
    if (stm_fd < 0) {
        WHBLogPrintf("ios_ipc: open /dev/stm/immediate failed (%d)", stm_fd);
        ok = false;
    } else {
        wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_IOCTL);
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)stm_fd);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, 0x3001u);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 0);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG2, 0);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG3, 0);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG4, 0);
        if (ios_ipc_dispatch(ST_BLOCK) != IOS_IPC_SUCCESS) {
            WHBLogPrint("ios_ipc: STM GET_IDLEMODE failed");
            ok = false;
        }
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, 0x3002u);
        if (ios_ipc_dispatch(ST_BLOCK) != IOS_IPC_ENOENT) {
            WHBLogPrint("ios_ipc: STM RELEASE_EH did not report no event hook");
            ok = false;
        }
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, 0xFFFFu);
        if (ios_ipc_dispatch(ST_BLOCK) != IOS_IPC_EINVAL) {
            WHBLogPrint("ios_ipc: STM unknown ioctl did not return EINVAL");
            ok = false;
        }
    }

    int32_t stm_eventhook_fd = open_dev("/dev/stm/eventhook");
    if (stm_eventhook_fd < 0) {
        WHBLogPrintf("ios_ipc: open /dev/stm/eventhook failed (%d)", stm_eventhook_fd);
        ok = false;
    } else if (stm_fd >= 0) {
        wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_IOCTL);
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)stm_eventhook_fd);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, 0x1000u);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 0);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG2, 0);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG3, ST_BUF);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG4, 4);
        if (ios_ipc_dispatch(ST_BLOCK) != IOS_IPC_ASYNC) {
            WHBLogPrint("ios_ipc: STM event hook did not defer");
            ok = false;
        }
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)stm_fd);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, 0x3002u);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 0);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG2, 0);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG3, 0);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG4, 0);
        if (ios_ipc_dispatch(ST_BLOCK) != IOS_IPC_SUCCESS || wii_read_u32(ST_BUF) != 0 ||
            (int32_t)wii_read_u32(ST_BLOCK + IPC_OFF_RESULT) != IOS_IPC_SUCCESS) {
            WHBLogPrint("ios_ipc: STM RELEASE_EH did not complete event hook");
            ok = false;
        }
    }

    // Open /dev/fs
    int32_t fs_fd = open_dev("/dev/fs");
    if (fs_fd < 0) {
        WHBLogPrintf("ios_ipc: open /dev/fs failed (%d)", fs_fd);
        ok = false;
    } else {
        uint32_t path_ea  = ST_BUF;         // in[0]
        uint32_t names_ea = ST_BUF + 0x40;  // io[0]
        uint32_t count_ea = ST_BUF + 0x80;  // io[1]
        wii_mem_write(path_ea, "/title", 7);
        wii_write_u32(ST_VECS + 0x00, path_ea);  wii_write_u32(ST_VECS + 0x04, 7);
        wii_write_u32(ST_VECS + 0x08, names_ea); wii_write_u32(ST_VECS + 0x0C, 2 * ISFS_NAME_LEN);
        wii_write_u32(ST_VECS + 0x10, count_ea); wii_write_u32(ST_VECS + 0x14, 4);

        wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_IOCTLV);
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)fs_fd);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, ISFS_IOCTLV_READDIR);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG1, 1);        // in count
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG2, 2);        // io count
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG3, ST_VECS);  // vector base
        int32_t rc = ios_ipc_dispatch(ST_BLOCK);

        char name0[ISFS_NAME_LEN + 1] = {0};
        wii_mem_read(name0, names_ea, ISFS_NAME_LEN);
        if (rc != IOS_IPC_SUCCESS || wii_read_u32(count_ea) != 2 ||
            strcmp(name0, "file0.bin") != 0) {
            WHBLogPrintf("ios_ipc: FS READDIR wrong (rc=%d count=%u name0=%s)",
                         rc, wii_read_u32(count_ea), name0);
            ok = false;
        }
    }

    // Close /dev/es
    if (es_fd >= 0) {
        wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_CLOSE);
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)es_fd);
        if (ios_ipc_dispatch(ST_BLOCK) != IOS_IPC_SUCCESS) {
            WHBLogPrint("ios_ipc: close /dev/es failed");
            ok = false;
        }
        wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_IOCTL);
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)es_fd);
        wii_write_u32(ST_BLOCK + IPC_OFF_ARG0, IOCTL_ES_GETTITLEID);
        if (ios_ipc_dispatch(ST_BLOCK) != IOS_IPC_EINVAL) {
            WHBLogPrint("ios_ipc: ioctl on closed fd did not return EINVAL");
            ok = false;
        }
    }

    if (stm_fd >= 0) {
        wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_CLOSE);
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)stm_fd);
        if (ios_ipc_dispatch(ST_BLOCK) != IOS_IPC_SUCCESS) {
            WHBLogPrint("ios_ipc: close /dev/stm/immediate failed");
            ok = false;
        }
    }
    if (stm_eventhook_fd >= 0) {
        wii_write_u32(ST_BLOCK + IPC_OFF_CMD, IOS_CMD_CLOSE);
        wii_write_u32(ST_BLOCK + IPC_OFF_FD, (uint32_t)stm_eventhook_fd);
        if (ios_ipc_dispatch(ST_BLOCK) != IOS_IPC_SUCCESS) {
            WHBLogPrint("ios_ipc: close /dev/stm/eventhook failed");
            ok = false;
        }
    }

    s_vwii_nand.ready = nand_ready;
    wii_write_u32(IOS_VERSION_LOWMEM, prior_ios_version);
    return ok ? IOS_IPC_SELFTEST_PASS : IOS_IPC_SELFTEST_FAIL;
}
