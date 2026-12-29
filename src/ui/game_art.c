// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/game_art.h"

#include <coreinit/mutex.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <malloc.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <whb/log.h>

#include "disc/disc.h"
#include "mem/wii_dirty.h"
#include "mem/wii_memory.h"
#include "net/http_get.h"

#define CORE          0u
#define PRIORITY      20
#define STACK_SIZE    (128u * 1024u)
#define IDLE_WAIT_MS  8u
#define BANNER_LIMIT  (8u * 1024u * 1024u)
#define COVER_LIMIT   (2u * 1024u * 1024u)
#define TITLE_SIZE    160u
#define ENGLISH       1u
#define COVER_HOST    "art.gametdb.com"
#define COVER_WIDTH   160u
#define COVER_HEIGHT  224u
#define FORMAT_RGB565 4u

#define ARENA_EA      0x90800000u
#define ICON_SLOTS    24u
#define ICON_ROOM     0x100000u
#define BANNER_SLOTS  2u
#define BANNER_ROOM   0x400000u
#define COVER_SLOTS   32u
#define COVER_ROOM    0x12000u
#define SLOTS         (ICON_SLOTS + BANNER_SLOTS + COVER_SLOTS)
#define ARENA_SIZE    (ICON_SLOTS * ICON_ROOM + BANNER_SLOTS * BANNER_ROOM + COVER_SLOTS * COVER_ROOM)

enum { FREE, QUEUED, LOADING, DONE };

typedef struct {
    ArtKind  kind;
    uint32_t ea, room;
    uint32_t stage;
    uint32_t game, used;
    char     path[256], id[7];
    Art      art;
} Slot;

static struct {
    char     folder[200];
    char   (*titles)[TITLE_SIZE];
    uint8_t *has_title;
    uint8_t *missing;
    uint32_t num_games, frame;
    Slot     slots[SLOTS];
    OSMutex  lock;
    bool     stop, running;
} s_art;

static OSThread s_thread;
static uint8_t *s_stack;

static void drop(Slot *slot) {
    banner_layout_free(slot->art.layout);
    free((void *)slot->art.sound.data);
    memset(&slot->art, 0, sizeof slot->art);
}

static uint8_t *read_file(const char *path, uint32_t limit, uint32_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *data = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        const long len = ftell(f);
        if (len > 0 && (unsigned long)len <= limit && fseek(f, 0, SEEK_SET) == 0 &&
            (data = memalign(0x40, (size_t)len)) && fread(data, 1, (size_t)len, f) != (size_t)len) {
            free(data);
            data = NULL;
        }
        *size = (uint32_t)len;
    }
    fclose(f);
    return data;
}

static void write_file(const char *path, const uint8_t *data, uint32_t size) {
    char part[300];
    snprintf(part, sizeof part, "%s.part", path);
    FILE *f = fopen(part, "wb");
    if (!f) return;
    const bool ok = fwrite(data, 1, size, f) == size;
    if (fclose(f) == 0 && ok && rename(part, path) == 0) return;
    remove(part);
}

static uint8_t *read_banner(const Slot *slot, uint32_t *size) {
    char copy[256];
    snprintf(copy, sizeof copy, "%s/%s.bnr", s_art.folder, slot->id);
    uint8_t *data = read_file(copy, BANNER_LIMIT, size);
    BannerSpan archive;
    if (data && banner_open((BannerSpan){data, *size}, &archive)) return data;
    free(data);

    data = NULL;
    Disc *disc = calloc(1, sizeof *disc);
    uint64_t partition;
    if (disc && disc_open_file(disc, slot->path)) {
        if (disc_find_game_partition(disc, &partition) && disc_open_partition(disc, partition))
            data = disc_load_file(disc, "opening.bnr", BANNER_LIMIT, size);
        disc_close(disc);
    }
    free(disc);
    if (data && banner_open((BannerSpan){data, *size}, &archive)) {
        write_file(copy, data, *size);
        return data;
    }
    free(data);
    WHBLogPrintf("menu: %s has no usable banner", slot->id);
    return NULL;
}

static bool load_layout(Slot *slot) {
    const bool icon = slot->kind == ART_ICON;
    uint32_t size = 0, unpacked_size = 0;
    uint8_t *opening = read_banner(slot, &size), *unpacked = NULL;
    if (!opening) return false;
    const BannerSpan whole = {opening, size};
    if (!s_art.has_title[slot->game] &&
        banner_title(whole, ENGLISH, s_art.titles[slot->game], TITLE_SIZE))
        __atomic_store_n(&s_art.has_title[slot->game], 1u, __ATOMIC_RELEASE);
    BannerSpan archive, member;
    if (banner_open(whole, &archive) &&
        banner_u8_find(archive, icon ? "meta/icon.bin" : "meta/banner.bin", &member))
        unpacked = banner_unpack(member, &unpacked_size);
    if (!icon && banner_open(whole, &archive) && banner_u8_find(archive, "meta/sound.bin", &member))
        slot->art.sound.data = banner_unpack(member, &slot->art.sound.size);
    free(opening);

    uint8_t *guest = unpacked && unpacked_size <= slot->room ? wii_mem_range(slot->ea, slot->room) : NULL;
    if (guest) {
        memcpy(guest, unpacked, unpacked_size);
        wii_dirty_mark(slot->ea, slot->room);
        // TODO: use the console's language.
        slot->art.layout = banner_layout_load((BannerSpan){guest, unpacked_size}, slot->ea,
                                              icon ? "icon" : "banner", "ENG");
    }
    free(unpacked);
    if (!slot->art.layout) WHBLogPrintf("menu: cannot play the %s of %s", icon ? "icon" : "banner", slot->id);
    return slot->art.layout != NULL;
}

static const char *cover_folder(char region) {
    switch (region) {
    case 'E': return "US";
    case 'J': return "JA";
    case 'K': return "KO";
    case 'W': return "ZH";
    default:  return "EN";
    }
}

static uint8_t *read_cover(const Slot *slot, uint32_t *size) {
    char copy[256], request[64];
    snprintf(copy, sizeof copy, "%s/%s.png", s_art.folder, slot->id);
    uint8_t *data = read_file(copy, COVER_LIMIT, size);
    if (data) return data;
    snprintf(request, sizeof request, "/wii/cover/%s/%s.png", cover_folder(slot->id[3]), slot->id);
    data = http_get(COVER_HOST, request, COVER_LIMIT, &s_art.stop, size);
    if (data) write_file(copy, data, *size);
    return data;
}

static bool load_cover(Slot *slot) {
    uint32_t size = 0;
    uint8_t *data = read_cover(slot, &size), *pixels = NULL;
    png_image image = {.version = PNG_IMAGE_VERSION};
    bool ok = false;
    if (data && png_image_begin_read_from_memory(&image, data, size) && image.width <= 2048u &&
        image.height <= 2048u) {
        image.format = PNG_FORMAT_RGB;
        pixels = malloc(PNG_IMAGE_SIZE(image));
        ok = pixels && png_image_finish_read(&image, NULL, pixels, 0, NULL);
    }
    png_image_free(&image);
    free(data);

    uint8_t *guest = ok ? wii_mem_range(slot->ea, slot->room) : NULL;
    if (guest) {
        for (uint32_t y = 0; y < COVER_HEIGHT; ++y)
            for (uint32_t x = 0; x < COVER_WIDTH; ++x) {
                const uint8_t *p = pixels + (y * image.height / COVER_HEIGHT * image.width +
                                             x * image.width / COVER_WIDTH) * 3u;
                const uint32_t c = (uint32_t)(p[0] >> 3) << 11 | (uint32_t)(p[1] >> 2) << 5 | p[2] >> 3;
                uint8_t *out = guest + (y / 4u * COVER_WIDTH * 4u + x / 4u * 16u + y % 4u * 4u + x % 4u) * 2u;
                out[0] = (uint8_t)(c >> 8);
                out[1] = (uint8_t)c;
            }
        wii_dirty_mark(slot->ea, slot->room);
        slot->art.cover = (GxwTexture){.ea = slot->ea, .width = COVER_WIDTH, .height = COVER_HEIGHT,
                                       .format = FORMAT_RGB565};
    }
    free(pixels);
    return guest != NULL;
}

static Slot *next_job(void) {
    Slot *best = NULL;
    OSLockMutex(&s_art.lock);
    for (uint32_t i = 0; i < SLOTS; ++i) {
        Slot *slot = &s_art.slots[i];
        if (slot->stage != QUEUED) continue;
        if (!best || slot->used > best->used || (slot->used == best->used && slot->kind < best->kind)) best = slot;
    }
    if (best) best->stage = LOADING;
    OSUnlockMutex(&s_art.lock);
    return best;
}

static int worker(int argc, void *argv) {
    (void)argc;
    (void)argv;
    while (!__atomic_load_n(&s_art.stop, __ATOMIC_ACQUIRE)) {
        Slot *slot = next_job();
        if (!slot) {
            OSSleepTicks(OSMillisecondsToTicks(IDLE_WAIT_MS));
            continue;
        }
        const bool ok = slot->kind == ART_COVER ? load_cover(slot) : load_layout(slot);
        slot->art.state = ok ? ART_READY : ART_MISSING;
        OSLockMutex(&s_art.lock);
        slot->stage = DONE;
        OSUnlockMutex(&s_art.lock);
    }
    return 0;
}

bool game_art_start(const char *folder, uint32_t num_games) {
    memset(&s_art, 0, sizeof s_art);
    snprintf(s_art.folder, sizeof s_art.folder, "%s", folder);
    mkdir(folder, 0777);
    s_art.num_games = num_games;
    s_art.titles = calloc(num_games, sizeof *s_art.titles);
    s_art.has_title = calloc(num_games, 1);
    s_art.missing = calloc(num_games, 1);
    if (!s_stack) s_stack = memalign(16, STACK_SIZE);
    uint32_t ea = ARENA_EA;
    for (uint32_t i = 0; i < SLOTS; ++i) {
        Slot *slot = &s_art.slots[i];
        slot->kind = i < ICON_SLOTS ? ART_ICON : i < ICON_SLOTS + BANNER_SLOTS ? ART_BANNER : ART_COVER;
        slot->room = slot->kind == ART_ICON ? ICON_ROOM : slot->kind == ART_BANNER ? BANNER_ROOM : COVER_ROOM;
        slot->ea = ea;
        ea += slot->room;
    }
    OSInitMutex(&s_art.lock);
    s_art.running = s_art.titles && s_art.has_title && s_art.missing && s_stack &&
                    OSCreateThread(&s_thread, worker, 0, NULL, s_stack + STACK_SIZE, STACK_SIZE, PRIORITY,
                                   (OSThreadAttributes)(1u << CORE));
    if (!s_art.running) return false;
    OSSetThreadName(&s_thread, "game art");
    OSResumeThread(&s_thread);
    return true;
}

void game_art_stop(void) {
    if (s_art.running) {
        __atomic_store_n(&s_art.stop, true, __ATOMIC_RELEASE);
        OSJoinThread(&s_thread, NULL);
        s_art.running = false;
    }
    for (uint32_t i = 0; i < SLOTS; ++i) drop(&s_art.slots[i]);
    memset(s_art.slots, 0, sizeof s_art.slots);
    free(s_art.titles);
    free(s_art.has_title);
    free(s_art.missing);
    s_art.titles = NULL;
    s_art.has_title = s_art.missing = NULL;
    uint8_t *arena = wii_mem_range(ARENA_EA, ARENA_SIZE);
    if (arena) memset(arena, 0, ARENA_SIZE);
    wii_dirty_mark(ARENA_EA, ARENA_SIZE);
}

Art game_art_get(ArtKind kind, uint32_t game, const char *path, const char *id) {
    const Art waiting = {.state = ART_WAITING}, missing = {.state = ART_MISSING};
    if (!s_art.running || game >= s_art.num_games || s_art.missing[game] >> kind & 1u) return missing;
    OSLockMutex(&s_art.lock);
    Slot *oldest = NULL;
    Art found = waiting;
    for (uint32_t i = 0; i < SLOTS; ++i) {
        Slot *slot = &s_art.slots[i];
        if (slot->kind != kind) continue;
        if (slot->stage != FREE && slot->game == game) {
            slot->used = s_art.frame;
            if (slot->stage == DONE) found = slot->art;
            if (found.state == ART_MISSING) {
                s_art.missing[game] |= (uint8_t)(1u << kind);
                slot->stage = FREE;
            }
            OSUnlockMutex(&s_art.lock);
            return found;
        }
        if (slot->stage != LOADING && (slot->stage == FREE || slot->used + 2u < s_art.frame) &&
            (!oldest || slot->stage == FREE || (oldest->stage != FREE && slot->used < oldest->used)))
            oldest = slot;
    }
    if (oldest) {
        drop(oldest);
        oldest->game = game;
        oldest->used = s_art.frame;
        snprintf(oldest->path, sizeof oldest->path, "%s", path);
        snprintf(oldest->id, sizeof oldest->id, "%s", id);
        oldest->stage = QUEUED;
    }
    OSUnlockMutex(&s_art.lock);
    return waiting;
}

void game_art_frame(void) {
    ++s_art.frame;
}

const char *game_art_title(uint32_t game) {
    return s_art.has_title && game < s_art.num_games &&
                   __atomic_load_n(&s_art.has_title[game], __ATOMIC_ACQUIRE)
               ? s_art.titles[game]
               : NULL;
}
