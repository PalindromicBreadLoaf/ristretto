// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <whb/log.h>

#include "mem/wii_dirty.h"
#include "mem/wii_memory.h"
#include "options.h"
#include "ui/menu_draw.h"
#include "ui/picture.h"
#include "version.h"

#define ARENA_EA     0x92E00000u
#define ARENA_SIZE   0x00100000u
#define FORMAT_RGBA8 6u

#define PAGE_W 608.0f
#define PAGE_H 456.0f
#define UNIT_X (MENU_WIDTH / PAGE_W)
#define UNIT_Y (MENU_HEIGHT / PAGE_H)

#define ROWS        4u
#define ROW_STEP    72.0f
#define TEXT_SIZE   25.0f
#define TEXT_DOWN   8.5f
#define VERSION_SIZE 18.0f
#define EMPTY_ALPHA 0.3f
#define TEXT_INDENT 36.0f
#define NAME_SHARE  0.5f

#define INK    0x333333FFu
#define WHITE  0xFFFFFFFFu
#define BLACK  0x000000FFu
#define LINE   0x34B6E4FFu

typedef struct {
    const char *name;
    Option      option;
    const char *values[3];
} Setting;

static const Setting kSettings[] = {
    {"Resolution", OPTION_RESOLUTION, {[RESOLUTION_480P] = "480p", [RESOLUTION_960P] = "960p"}},
    {"Aspect Ratio", OPTION_ASPECT, {[ASPECT_WIDE] = "16:9", [ASPECT_NARROW] = "4:3"}},
    {"GamePad Is", OPTION_GAMEPAD,
     {[GAMEPAD_NUNCHUK] = "Remote + Nunchuk", [GAMEPAD_UPRIGHT] = "Wii Remote",
      [GAMEPAD_SIDEWAYS] = "Sideways Remote"}},
    {"Log To File", OPTION_LOG, {[LOG_ON] = "On", [LOG_OFF] = "Off"}},
};

#define COUNT ((int32_t)(sizeof kSettings / sizeof kSettings[0]))
_Static_assert(sizeof kSettings / sizeof kSettings[0] <= ROWS, "the screen has no pages");

enum { PIC_BACKGROUND, PIC_TITLE, PIC_ROW, PIC_ROW_ON, PIC_BACK, PIC_BACK_ON, PICTURES };

static struct {
    GxwTexture picture[PICTURES];
    bool       loaded;
    uint32_t   log_at_start;
} s_settings;

static const MenuRect kTitle = {24.0f, 27.0f, 408.0f, 36.0f};
static const MenuRect kBack = {28.0f, 371.0f, 272.0f, 72.0f};
static const MenuRect kFirstRow = {104.0f, 76.0f, 400.0f, 64.0f};

static MenuRect on_screen(MenuRect r) {
    return (MenuRect){r.x * UNIT_X, r.y * UNIT_Y, r.w * UNIT_X, r.h * UNIT_Y};
}

static MenuRect row_rect(uint32_t row) {
    MenuRect r = kFirstRow;
    r.y += (float)row * ROW_STEP;
    return on_screen(r);
}

static bool load_picture(BannerSpan pages, const char *name, uint32_t *used, GxwTexture *out) {
    BannerSpan member;
    uint32_t size = 0, width = 0, height = 0;
    uint8_t *file = banner_u8_find_name(pages, name, &member) ? banner_unpack(member, &size) : NULL;
    uint8_t *pixels = file ? picture_decode((BannerSpan){file, size}, &width, &height) : NULL;
    free(file);
    const uint32_t across = (width + 3u) / 4u, bytes = across * ((height + 3u) / 4u) * 64u;
    uint8_t *guest = pixels && bytes <= ARENA_SIZE - *used ? wii_mem_range(ARENA_EA + *used, bytes) : NULL;
    if (guest) {
        memset(guest, 0, bytes);
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x) {
                const uint8_t *p = pixels + (y * width + x) * 4u;
                uint8_t *t = guest + (y / 4u * across + x / 4u) * 64u + (y % 4u * 4u + x % 4u) * 2u;
                t[0] = p[3];
                t[1] = p[0];
                t[32] = p[1];
                t[33] = p[2];
            }
        wii_dirty_mark(ARENA_EA + *used, bytes);
        *out = (GxwTexture){.ea = ARENA_EA + *used, .width = (uint16_t)width, .height = (uint16_t)height,
                            .format = FORMAT_RGBA8};
        *used += bytes;
    }
    free(pixels);
    return guest != NULL;
}

void settings_load(BannerSpan resources) {
    static const char *const names[PICTURES] = {"BG_common.gif",  "Tab_White_L.gif", "Btn_List03.gif",
                                                "List03_on.png", "Under.gif",       "Under_on.png"};
    BannerSpan member, pages = {0};
    uint32_t used = 0;
    uint8_t *data = NULL;
    s_settings.log_at_start = options_get(OPTION_LOG);
    if (resources.data && banner_u8_find_name(resources, "iplsetting.ash", &member))
        data = banner_unpack(member, &pages.size);
    pages.data = data;
    s_settings.loaded = data != NULL;
    for (uint32_t i = 0; s_settings.loaded && i < PICTURES; ++i)
        s_settings.loaded = load_picture(pages, names[i], &used, &s_settings.picture[i]);
    free(data);
    WHBLogPrintf("menu: settings pictures %s, %u bytes", s_settings.loaded ? "loaded" : "not available",
                 (unsigned)used);
}

void settings_unload(void) {
    uint8_t *arena = wii_mem_range(ARENA_EA, ARENA_SIZE);
    if (arena) memset(arena, 0, ARENA_SIZE);
    wii_dirty_mark(ARENA_EA, ARENA_SIZE);
}

static uint32_t fade(uint32_t color, float alpha) {
    return (color & 0xFFFFFF00u) | (uint32_t)((float)(color & 0xFFu) * alpha);
}

static void draw_button(GxWriter *w, MenuRect r, uint32_t picture, bool on, float alpha) {
    if (s_settings.loaded) {
        menu_image(w, &s_settings.picture[picture], r, fade(WHITE, alpha));
        if (on) menu_image(w, &s_settings.picture[picture + 1u], r, fade(WHITE, alpha));
        return;
    }
    menu_panel(w, r, 20.0f, fade(LINE, alpha));
    const MenuRect inner = {r.x + 4.0f, r.y + 4.0f, r.w - 8.0f, r.h - 8.0f};
    menu_panel(w, inner, 16.0f, fade(on ? 0xBFE6F7FFu : WHITE, alpha));
}

static void draw_text(GxWriter *w, MenuRect r, uint32_t color, const char *text) {
    menu_text(w, r.x + r.w / 2.0f, r.y + r.h / 2.0f + TEXT_DOWN, TEXT_SIZE, r.w - 50.0f, TEXT_CENTER, color, text);
}

static void draw_setting(GxWriter *w, MenuRect r, uint32_t color, const Setting *setting) {
    const uint32_t value = options_get(setting->option);
    const float baseline = r.y + r.h / 2.0f + TEXT_DOWN, room = r.w - 2.0f * TEXT_INDENT;
    char text[48];
    const bool later = setting->option == OPTION_LOG && value != s_settings.log_at_start;
    snprintf(text, sizeof text, "%s%s", setting->values[value], later ? " (next start)" : "");
    menu_text(w, r.x + TEXT_INDENT, baseline, TEXT_SIZE, room * NAME_SHARE, TEXT_LEFT, color, setting->name);
    menu_text(w, r.x + r.w - TEXT_INDENT, baseline, TEXT_SIZE, room * (1.0f - NAME_SHARE), TEXT_RIGHT, color, text);
}

void settings_draw(GxWriter *w, float alpha, int32_t focus) {
    const MenuRect screen = {0, 0, MENU_WIDTH, MENU_HEIGHT}, title = on_screen(kTitle), back = on_screen(kBack);
    if (s_settings.loaded) {
        menu_image(w, &s_settings.picture[PIC_BACKGROUND], screen, fade(WHITE, alpha));
        menu_image(w, &s_settings.picture[PIC_TITLE], title, fade(WHITE, alpha));
    } else {
        menu_rect(w, screen, fade(0x101010FFu, alpha));
        menu_rect(w, title, fade(WHITE, alpha));
    }
    menu_text(w, title.x + 14.0f, title.y + title.h / 2.0f + TEXT_DOWN - 1.0f, TEXT_SIZE, title.w - 40.0f, TEXT_LEFT,
              fade(INK, alpha), "Ristretto Settings");

    for (int32_t i = 0; i < (int32_t)ROWS; ++i) {
        const MenuRect r = row_rect((uint32_t)i);
        const bool used = i < COUNT;
        draw_button(w, r, PIC_ROW, used && focus == i, used ? alpha : alpha * EMPTY_ALPHA);
        if (used) draw_setting(w, r, fade(INK, alpha), &kSettings[i]);
    }

    draw_button(w, back, PIC_BACK, focus == SETTINGS_BACK, alpha);
    draw_text(w, back, fade(INK, alpha), "Back");
    menu_text(w, MENU_WIDTH - title.x, back.y + back.h / 2.0f + TEXT_DOWN, VERSION_SIZE, screen.w / 2.0f, TEXT_RIGHT,
              fade(WHITE, alpha), "Version " RISTRETTO_VERSION " (" RISTRETTO_COMMIT ")");
}

static bool inside(MenuRect r, float x, float y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

int32_t settings_at(float x, float y) {
    if (inside(on_screen(kBack), x, y)) return SETTINGS_BACK;
    for (int32_t i = 0; i < COUNT; ++i)
        if (inside(row_rect((uint32_t)i), x, y)) return i;
    return SETTINGS_NOTHING;
}

int32_t settings_next(int32_t from, int32_t step) {
    if (from == SETTINGS_NOTHING) return 0;
    const int32_t at = (from == SETTINGS_BACK ? COUNT : from) + step;
    return at >= COUNT ? SETTINGS_BACK : at < 0 ? 0 : at;
}

void settings_step(int32_t item, int32_t step) {
    if (item >= 0 && item < COUNT) options_step(kSettings[item].option, step);
}
