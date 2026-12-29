// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/wii_look.h"

#include <coreinit/time.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <whb/log.h>

#include "ios/ios_ipc.h"
#include "mem/wii_dirty.h"
#include "mem/wii_memory.h"
#include "ui/banner_layout.h"

#define TITLE_FOLDER  "/title/00000001/00000002/content/"
#define TMD_VERSION   0x1DCu
#define TMD_COUNT     0x1DEu
#define TMD_CONTENTS  0x1E4u
#define TMD_CONTENT   36u
#define SHARED        0x8000u
#define HASH_AT       16u
#define HASH_SIZE     20u
#define SHARED_FOLDER "/shared1/"
#define MAP_NAME      8u
#define FONT          "wbf1.brfna"
#define CONTENT_LIMIT (16u * 1024u * 1024u)
#define REGION_EUROPE 2u

#define ARENA_EA   0x92B00000u
#define ARENA_SIZE 0x00300000u

#define LAYOUT_W 608.0f
#define LAYOUT_H 456.0f
#define SQUEEZE  0.75f
#define UNIT_X   (MENU_WIDTH / LAYOUT_W)
#define UNIT_Y   (MENU_HEIGHT / LAYOUT_H)
#define FPS      60.0f

#define TILE_W       128.0f
#define TILE_H       96.0f
#define PAGE_W       (WII_LOOK_COLUMNS * TILE_W)
#define FIRST_TILE_X (-192.0f)
#define FIRST_TILE_Y 145.0f
#define SD_X         (-179.0f)
#define SD_Y         (-173.0f)
#define DATE_BELOW   53.0f

#define BUTTON_TEXT_H (48.0f * UNIT_Y)
#define NAME_SIZE    27.0f
#define DATE_COLOR   0x8E8E92FFu
#define TEXT_COLOR   0x646464FFu

enum { ARC_GRID, ARC_CHANNEL, ARC_BUTTONS, ARC_CURSOR, ARCS };

typedef struct {
    LookPart part;
    float    x, y, w, h;
} Spot;

static const Spot kGridSpots[] = {
    {LOOK_WII, -247.0f, -156.0f, 60.0f, 80.0f},
    {LOOK_SD, SD_X, SD_Y, 36.0f, 56.0f},
    {LOOK_MAIL, 248.0f, -156.0f, 60.0f, 80.0f},
    {LOOK_LEFT, -282.0f, 53.0f, 52.0f, 100.0f},
    {LOOK_RIGHT, 282.0f, 53.0f, 52.0f, 100.0f},
};
static const Spot kChannelSpots[] = {
    {LOOK_BACK, -118.0f, -160.0f, 182.0f, 71.0f},
    {LOOK_START, 118.0f, -160.0f, 182.0f, 71.0f},
};

static struct {
    BannerLayout *grid, *empty, *ring, *clock, *name, *buttons, *sd, *channel, *hand;
    uint32_t used, region;
    float    now;
    LookPart focus;
    bool     on[LOOK_PARTS];
    float    since[LOOK_PARTS];
    GxWriter *w;
    LookIcon icon;
    uint32_t pages;
    int32_t  middle;
    const char *title;
} s_look;

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static bool unpack(BannerSpan resources, const char *name, BannerSpan *out, uint32_t *ea) {
    char path[48];
    snprintf(path, sizeof path, "layout/common/%s.ash", name);
    BannerSpan member;
    uint32_t size = 0;
    uint8_t *data = banner_u8_find(resources, path, &member) ? banner_unpack(member, &size) : NULL;
    const uint32_t room = (size + 31u) & ~31u;
    uint8_t *guest = data && room <= ARENA_SIZE - s_look.used ? wii_mem_range(ARENA_EA + s_look.used, room) : NULL;
    if (guest) {
        memcpy(guest, data, size);
        *ea = ARENA_EA + s_look.used;
        *out = (BannerSpan){guest, size};
        wii_dirty_mark(*ea, room);
        s_look.used += room;
    }
    free(data);
    return guest != NULL;
}

uint8_t *wii_look_load(BannerSpan *out) {
    ios_ipc_vwii_nand_spike();
    uint32_t tmd_size = 0;
    uint8_t *tmd = ios_ipc_vwii_nand_load(TITLE_FOLDER "title.tmd", 0x10000, &tmd_size), *found = NULL;
    if (!tmd) return NULL;
    if (tmd_size > TMD_CONTENTS) {
        s_look.region = tmd[TMD_VERSION + 1] & 0x1Fu;
        uint32_t count = (uint32_t)tmd[TMD_COUNT] << 8 | tmd[TMD_COUNT + 1];
        if (count > (tmd_size - TMD_CONTENTS) / TMD_CONTENT) count = (tmd_size - TMD_CONTENTS) / TMD_CONTENT;
        while (count-- && !found) {
            const uint8_t *entry = tmd + TMD_CONTENTS + count * TMD_CONTENT;
            if (((uint32_t)entry[6] << 8 | entry[7]) & SHARED) continue;
            char path[64];
            snprintf(path, sizeof path, TITLE_FOLDER "%08x.app", (unsigned)be32(entry));
            uint32_t size = 0;
            BannerSpan member;
            found = ios_ipc_vwii_nand_load(path, CONTENT_LIMIT, &size);
            *out = (BannerSpan){found, size};
            if (found && !banner_u8_find(*out, "layout/common/chanSel.ash", &member)) {
                free(found);
                found = NULL;
            }
        }
    }
    free(tmd);
    return found;
}

static uint8_t *load_font_archive(const uint8_t *hash, const uint8_t *map, uint32_t map_size, uint32_t *size) {
    for (uint32_t at = 0; at + MAP_NAME + HASH_SIZE <= map_size; at += MAP_NAME + HASH_SIZE) {
        if (memcmp(map + at + MAP_NAME, hash, HASH_SIZE) != 0) continue;
        char path[40];
        snprintf(path, sizeof path, SHARED_FOLDER "%.8s.app", (const char *)map + at);
        static uint8_t head[512] __attribute__((aligned(64)));
        const uint32_t got = ios_ipc_vwii_nand_head(path, head, sizeof head);
        for (uint32_t i = 0; i + sizeof FONT <= got; ++i)
            if (memcmp(head + i, FONT, sizeof FONT) == 0) return ios_ipc_vwii_nand_load(path, CONTENT_LIMIT, size);
        return NULL;
    }
    return NULL;
}

uint8_t *wii_look_load_font(uint32_t *size) {
    uint32_t tmd_size = 0, map_size = 0;
    uint8_t *tmd = ios_ipc_vwii_nand_load(TITLE_FOLDER "title.tmd", 0x10000, &tmd_size), *font = NULL;
    uint8_t *map = ios_ipc_vwii_nand_load(SHARED_FOLDER "content.map", 0x10000, &map_size);
    uint32_t count = tmd && tmd_size > TMD_CONTENTS ? (uint32_t)tmd[TMD_COUNT] << 8 | tmd[TMD_COUNT + 1] : 0;
    if (count && count > (tmd_size - TMD_CONTENTS) / TMD_CONTENT) count = (tmd_size - TMD_CONTENTS) / TMD_CONTENT;
    while (map && count-- && !font) {
        const uint8_t *entry = tmd + TMD_CONTENTS + count * TMD_CONTENT;
        if (!(((uint32_t)entry[6] << 8 | entry[7]) & SHARED)) continue;
        BannerSpan archive = {0}, member;
        uint8_t *data = load_font_archive(entry + HASH_AT, map, map_size, &archive.size);
        archive.data = data;
        if (data && banner_u8_find(archive, FONT, &member)) font = banner_unpack(member, size);
        free(data);
    }
    free(tmd);
    free(map);
    return font;
}

static void prepare(void) {
    char name[24];
    for (uint32_t i = 0; i < 5; ++i) {
        snprintf(name, sizeof name, "Picture_%02u", (unsigned)i);
        banner_layout_retexture(s_look.grid, name, "IplTopMask16x9.tpl");
        snprintf(name, sizeof name, "Edge%u", (unsigned)i);
        banner_layout_retexture(s_look.grid, name, "IplTopMaskEdge16x9.tpl");
    }
    banner_layout_show(s_look.channel, "N_Fre", false);
    for (uint32_t i = 1; i < 7; ++i) {
        snprintf(name, sizeof name, "Picture_%02u", (unsigned)i);
        banner_layout_show(s_look.channel, name, false);
    }
    banner_layout_show(s_look.clock, "AM_PM", false);
    banner_layout_show(s_look.clock, "AM_PM_R", s_look.region != REGION_EUROPE);
    banner_layout_show(s_look.sd, "N_Btn_Off", false);
}

bool wii_look_open(BannerSpan resources) {
    const uint32_t region = s_look.region;
    memset(&s_look, 0, sizeof s_look);
    s_look.region = region;
    for (uint32_t i = 0; i < LOOK_PARTS; ++i) s_look.since[i] = -100.0f;
    const OSTime began = OSGetTime();
    BannerSpan arc[ARCS];
    uint32_t ea[ARCS];
    static const char *const names[ARCS] = {"chanSel", "chanTtl", "cmnBtn", "cursor"};
    bool ok = resources.data != NULL;
    for (uint32_t i = 0; ok && i < ARCS; ++i) ok = unpack(resources, names[i], &arc[i], &ea[i]);
    if (ok) {
#define LOAD(from, name, animation) banner_layout_load_named(arc[from], ea[from], name, animation, "ENG")
        s_look.grid = LOAD(ARC_GRID, "my_IplTop_a", NULL);
        s_look.empty = LOAD(ARC_GRID, "my_IplTop_b", "my_IplTop_b");
        s_look.ring = LOAD(ARC_GRID, "my_IplTop_d", "my_IplTop_d_FocusOn");
        s_look.clock = LOAD(ARC_GRID, "my_Clock_a", "my_Clock_a_Min");
        s_look.name = LOAD(ARC_GRID, "my_IplTopBalloon_a", "my_IplTopBalloon_a_BalloonInOut");
        s_look.buttons = LOAD(ARC_BUTTONS, "my_IplTop_e", "my_IplTop_e");
        s_look.sd = LOAD(ARC_BUTTONS, "mn_Sdcard_Btn", "mn_Sdcard_Btn_BtnL_RollOver");
        s_look.channel = LOAD(ARC_CHANNEL, "my_ChTop_a", "my_ChTop_a_FocusBtn_on");
        s_look.hand = LOAD(ARC_CURSOR, "P1_Def", NULL);
#undef LOAD
        ok = s_look.grid && s_look.empty && s_look.ring && s_look.clock && s_look.name && s_look.buttons &&
             s_look.sd && s_look.channel && s_look.hand;
    }
    WHBLogPrintf("menu: Wii Menu graphics %s, region %u, %u bytes, %u ms", ok ? "loaded" : "not available",
                 (unsigned)s_look.region, (unsigned)s_look.used,
                 (unsigned)OSTicksToMilliseconds(OSGetTime() - began));
    if (ok) prepare();
    else wii_look_close();
    return ok;
}

void wii_look_close(void) {
    BannerLayout **all[] = {&s_look.grid, &s_look.empty, &s_look.ring, &s_look.clock, &s_look.name,
                            &s_look.buttons, &s_look.sd, &s_look.channel, &s_look.hand};
    for (uint32_t i = 0; i < sizeof all / sizeof all[0]; ++i) {
        banner_layout_free(*all[i]);
        *all[i] = NULL;
    }
    uint8_t *arena = wii_mem_range(ARENA_EA, ARENA_SIZE);
    if (arena) memset(arena, 0, ARENA_SIZE);
    wii_dirty_mark(ARENA_EA, ARENA_SIZE);
}

static float turn(LookPart part, float in, float in_length, float out, float out_length) {
    const float age = (s_look.now - s_look.since[part]) * FPS;
    return s_look.on[part] ? in + fminf(age, in_length) : out + fminf(age, out_length);
}

void wii_look_update(float now, LookPart focus) {
    s_look.now = now;
    s_look.focus = focus;
    for (uint32_t i = 0; i < LOOK_PARTS; ++i) {
        const bool on = i == (uint32_t)focus;
        if (on == s_look.on[i]) continue;
        s_look.on[i] = on;
        s_look.since[i] = now;
    }
    banner_layout_set_frame(s_look.empty, now * FPS);

    banner_layout_pose(s_look.buttons, "N_BtnL_a0_Set", turn(LOOK_WII, 6900, 6, 6930, 8));
    banner_layout_pose(s_look.buttons, "N_BtnR_a0_Bbs", turn(LOOK_MAIL, 900, 6, 930, 8));
    const float sway = 10000.0f + fmodf(now * FPS, 55.0f);
    static const struct { LookPart part; const char *sway, *disc, *glow, *flash; } arrows[] = {
        {LOOK_LEFT, "N_ArwL_Roop", "N_ArwBtnL", "ArwBtnL", "ArwBtnL_Ac"},
        {LOOK_RIGHT, "N_ArwR_Roop", "N_ArwBtnR", "ArwBtnR", "ArwBtnR_Ac"},
    };
    for (uint32_t i = 0; i < 2; ++i) {
        const float frame = turn(arrows[i].part, 10500, 20, 10520, 20);
        banner_layout_pose(s_look.buttons, arrows[i].sway, sway);
        banner_layout_pose(s_look.buttons, arrows[i].disc, frame);
        banner_layout_pose(s_look.buttons, arrows[i].glow, frame);
        banner_layout_pose(s_look.buttons, arrows[i].flash, frame);
    }
    const float card = turn(LOOK_SD, 0, 6, 0, 6);
    banner_layout_set_frame(s_look.sd, s_look.on[LOOK_SD] ? card : 6.0f - card);
    const float back = turn(LOOK_BACK, 0, 5, 0, 5), start = turn(LOOK_START, 0, 5, 0, 5);
    banner_layout_pose(s_look.channel, "N_BtnA", s_look.on[LOOK_BACK] ? back : 5.0f - back);
    banner_layout_pose(s_look.channel, "N_BtnB", s_look.on[LOOK_START] ? start : 5.0f - start);
}

typedef struct {
    float m[3][4];
} View;

static View view_at(float x, float y, float scale_x, float scale_y) {
    return (View){{{scale_x, 0, 0, x}, {0, scale_y, 0, y}, {0, 0, 1, 0}}};
}

static View whole(LookZoom z) {
    return view_at(MENU_WIDTH / 2.0f * z.scale_x + z.x, MENU_HEIGHT / 2.0f * z.scale_y + z.y, UNIT_X * z.scale_x,
                   UNIT_Y * z.scale_y);
}

static MenuRect to_screen(float x, float y, float w, float h) {
    return (MenuRect){MENU_WIDTH / 2.0f + (x - w / 2.0f) * UNIT_X, MENU_HEIGHT / 2.0f - (y + h / 2.0f) * UNIT_Y,
                      w * UNIT_X, h * UNIT_Y};
}

static void all_visible(GxWriter *w) {
    menu_clip(w, (MenuRect){0, 0, MENU_WIDTH, MENU_HEIGHT});
}

static void draw_clock(BannerPlace p) {
    static const char *const days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    OSCalendarTime t;
    OSTicksToCalendarTime(OSGetTime(), &t);
    const bool all_day = s_look.region == REGION_EUROPE;
    const uint32_t hour = all_day ? (uint32_t)t.tm_hour : ((uint32_t)t.tm_hour + 11u) % 12u + 1u;
    const uint32_t digits[4] = {(uint32_t)t.tm_min % 10u, (uint32_t)t.tm_min / 10u, hour % 10u, hour / 10u};
    for (uint32_t i = 0; i < 4; ++i) {
        char material[8], texture[20];
        snprintf(material, sizeof material, "Clock%u", (unsigned)i);
        snprintf(texture, sizeof texture, "my_Clock_a%u.tpl", (unsigned)digits[i]);
        banner_layout_retexture(s_look.clock, material, i == 3 && digits[3] == 0 ? "my_Clock_aa.tpl" : texture);
    }
    const char *half = t.tm_hour < 12 ? "my_Clock_b0.tpl" : "my_Clock_b1.tpl";
    banner_layout_retexture(s_look.clock, "AM_PM_R", half);
    banner_layout_set_frame(s_look.clock, fmaxf(fmodf(s_look.now, 2.0f) - 1.0f, 0.0f) * FPS);

    const float x = p.x + p.w / 2.0f, y = p.y + p.h / 2.0f, scale_y = p.h / 40.0f;
    const View v = view_at(x, y, scale_y * UNIT_X / UNIT_Y, scale_y);
    banner_layout_draw(s_look.clock, s_look.w, v.m, SQUEEZE, 0xFF);
    menu_draw_invalidate();
    char date[24];
    const int month = t.tm_mon + 1, day = t.tm_mday;
    snprintf(date, sizeof date, "%s %d/%d", days[t.tm_wday % 7], all_day ? day : month, all_day ? month : day);
    menu_text_zoomed(s_look.w, x, y + (DATE_BELOW + 9.0f) * scale_y, 32.0f, scale_y / UNIT_Y, MENU_WIDTH, TEXT_CENTER,
                     DATE_COLOR, date);
}

static void grid_hook(void *user, const char *pane, BannerPlace p) {
    (void)user;
    if (strncmp(pane, "N_Clock", 7) == 0) {
        if (p.x + p.w > -100.0f && p.x < MENU_WIDTH + 100.0f) draw_clock(p);
        return;
    }
    if (strncmp(pane, "N_Ch_", 5) != 0 || strlen(pane) != 8) return;
    const int32_t page = s_look.middle + (pane[5] - 'c');
    const uint32_t cell = (uint32_t)(pane[6] - '0') * 10u + (uint32_t)(pane[7] - '0') - 1u;
    if (!s_look.icon || page < 0 || (uint32_t)page >= s_look.pages || cell >= WII_LOOK_PAGE) return;
    if (p.x >= MENU_WIDTH || p.x + p.w <= 0.0f || p.y >= MENU_HEIGHT || p.y + p.h <= 0.0f) return;
    const MenuRect r = {p.x, p.y, p.w, p.h};
    menu_draw_invalidate();
    if (!s_look.icon((uint32_t)page * WII_LOOK_PAGE + cell, r)) {
        const View v = view_at(r.x + r.w / 2.0f, r.y + r.h / 2.0f, r.w / TILE_W, r.h / TILE_H);
        menu_clip(s_look.w, r);
        banner_layout_draw(s_look.empty, s_look.w, v.m, SQUEEZE, 0xFF);
        menu_draw_invalidate();
    }
    all_visible(s_look.w);
}

void wii_look_grid(GxWriter *w, LookZoom zoom, float page, uint32_t pages, LookIcon icon) {
    static const struct { int32_t offset; const char *mask, *edge, *clock; } around[] = {
        {-2, "Picture_04", "Edge0", NULL}, {-1, "Picture_02", "Edge1", "N_Clock0"},
        {0, "Picture_00", "Edge2", "N_Clock1"}, {1, "Picture_01", "Edge3", "N_Clock2"},
        {2, "Picture_03", "Edge4", NULL},
    };
    s_look.w = w;
    s_look.icon = icon;
    s_look.pages = pages;
    s_look.middle = (int32_t)floorf(page + 0.5f);
    for (uint32_t i = 0; i < sizeof around / sizeof around[0]; ++i) {
        const int32_t at = s_look.middle + around[i].offset;
        const bool exists = at >= 0 && at < (int32_t)pages;
        banner_layout_show(s_look.grid, around[i].mask, exists && icon);
        banner_layout_show(s_look.grid, around[i].edge, exists && icon);
        if (around[i].clock) banner_layout_show(s_look.grid, around[i].clock, exists);
    }
    banner_layout_move(s_look.grid, "N_ChAll", ((float)s_look.middle - page) * PAGE_W, 0.0f);
    const View v = whole(zoom);
    banner_layout_draw_with(s_look.grid, w, v.m, SQUEEZE, 0xFF, grid_hook, NULL);
    menu_draw_invalidate();
}

void wii_look_background(GxWriter *w) {
    wii_look_grid(w, (LookZoom){1, 1, 0, 0}, 0.0f, 1, NULL);
}

void wii_look_ring(GxWriter *w, MenuRect tile, float age) {
    const View v = view_at(tile.x + tile.w / 2.0f, tile.y + tile.h / 2.0f, tile.w / TILE_W, tile.h / TILE_H);
    banner_layout_set_frame(s_look.ring, fminf(age * FPS, 4.0f));
    banner_layout_draw(s_look.ring, w, v.m, SQUEEZE, 0xFF);
    menu_draw_invalidate();
}

static void name_hook(void *user, const char *pane, BannerPlace p) {
    (void)user;
    if (strcmp(pane, "T_Balloon") != 0) return;
    menu_draw_invalidate();
    menu_text(s_look.w, p.x + p.w / 2.0f, p.y + p.h / 2.0f + 10.0f, NAME_SIZE, MENU_WIDTH, TEXT_CENTER,
              (TEXT_COLOR & 0xFFFFFF00u) | p.alpha, s_look.title);
}

void wii_look_name(GxWriter *w, MenuRect tile, float age, const char *name) {
    s_look.w = w;
    s_look.title = name;
    const float width = fminf(menu_text_width(name, NAME_SIZE) + 44.0f, MENU_WIDTH - 24.0f);
    const float edge = width / 2.0f + 12.0f;
    const float x = fminf(fmaxf(tile.x + tile.w / 2.0f, edge), MENU_WIDTH - edge);
    banner_layout_resize(s_look.name, "W_Base", width, 48.0f);
    banner_layout_resize(s_look.name, "W_Shade", width, 48.0f);
    banner_layout_set_frame(s_look.name, fminf(age * FPS, 6.0f));
    const View v = view_at(x, tile.y + tile.h + 10.0f, 1.0f / SQUEEZE, 1.0f);
    banner_layout_draw_with(s_look.name, w, v.m, SQUEEZE, 0xFF, name_hook, NULL);
    menu_draw_invalidate();
}

void wii_look_buttons(GxWriter *w, LookZoom zoom, bool left, bool right) {
    banner_layout_show(s_look.buttons, "N_ArwL", left);
    banner_layout_show(s_look.buttons, "N_ArwR", right);
    const View v = whole(zoom);
    banner_layout_draw(s_look.buttons, w, v.m, SQUEEZE, 0xFF);
    const MenuRect sd = to_screen(SD_X, SD_Y, 0, 0);
    const View card = view_at(sd.x * zoom.scale_x + zoom.x, sd.y * zoom.scale_y + zoom.y, UNIT_X * zoom.scale_x,
                              UNIT_Y * zoom.scale_y);
    banner_layout_draw(s_look.sd, w, card.m, SQUEEZE, 0xFF);
    menu_draw_invalidate();
}

static void channel_hook(void *user, const char *pane, BannerPlace p) {
    (void)user;
    const bool back = strcmp(pane, "T_BtnA") == 0;
    if (!back && strcmp(pane, "T_BtnB") != 0) return;
    menu_draw_invalidate();
    const float zoom = p.h / BUTTON_TEXT_H;
    menu_text_zoomed(s_look.w, p.x + p.w / 2.0f, p.y + p.h * 0.74f, BUTTON_TEXT_H * 0.624f, zoom, p.w * 1.1f / zoom,
                     TEXT_CENTER, (TEXT_COLOR & 0xFFFFFF00u) | p.alpha, back ? "Wii Menu" : "Start");
}

void wii_look_channel(GxWriter *w, MenuRect r, float alpha, float edge) {
    s_look.w = w;
    banner_layout_show(s_look.channel, "Picture_00", false);
    const View v = view_at(r.x + r.w / 2.0f, r.y + r.h / 2.0f, r.w / LAYOUT_W, r.h / LAYOUT_H);
    banner_layout_draw_with(s_look.channel, w, v.m, SQUEEZE, (uint8_t)(alpha * 255.0f), channel_hook, NULL);
    if (edge > 0.0f) {
        static const char *const rest[] = {"Base0", "Base1", "N_BtnA0", "N_BtnB0", "Change"};
        for (uint32_t i = 0; i < sizeof rest / sizeof rest[0]; ++i) banner_layout_show(s_look.channel, rest[i], false);
        banner_layout_show(s_look.channel, "Picture_00", true);
        banner_layout_draw(s_look.channel, w, v.m, SQUEEZE, (uint8_t)(edge * 255.0f));
        for (uint32_t i = 0; i < sizeof rest / sizeof rest[0]; ++i) banner_layout_show(s_look.channel, rest[i], true);
    }
    menu_draw_invalidate();
}

void wii_look_hand(GxWriter *w, float x, float y) {
    const View v = view_at(x, y, 1.0f / SQUEEZE, 1.0f);
    banner_layout_draw(s_look.hand, w, v.m, SQUEEZE, 0xFF);
    menu_draw_invalidate();
}

MenuRect wii_look_tile(uint32_t channel, float page) {
    const uint32_t cell = channel % WII_LOOK_PAGE;
    return to_screen(FIRST_TILE_X + (float)(cell % WII_LOOK_COLUMNS) * TILE_W +
                         ((float)(channel / WII_LOOK_PAGE) - page) * PAGE_W,
                     FIRST_TILE_Y - (float)(cell / WII_LOOK_COLUMNS) * TILE_H, TILE_W, TILE_H);
}

LookPart wii_look_part_at(float x, float y, bool channel) {
    const Spot *spots = channel ? kChannelSpots : kGridSpots;
    const uint32_t count = channel ? sizeof kChannelSpots / sizeof *spots : sizeof kGridSpots / sizeof *spots;
    for (uint32_t i = 0; i < count; ++i) {
        const MenuRect r = to_screen(spots[i].x, spots[i].y, spots[i].w, spots[i].h);
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) return spots[i].part;
    }
    return LOOK_NONE;
}
