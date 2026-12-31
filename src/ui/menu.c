// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/menu.h"

#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <vpad/input.h>
#include <whb/log.h>

#include "audio/audio_out.h"
#include "gpu/gx_thread.h"
#include "mem/wii_memory.h"
#include "ui/banner_sound.h"
#include "ui/game_art.h"
#include "ui/gx_writer.h"
#include "ui/menu_draw.h"
#include "ui/settings.h"
#include "ui/sound_archive.h"
#include "ui/wii_look.h"

#define RENDER_SCALE 2u
#define FRAME_US     16683u
#define WAIT_US      200u

#define COLUMNS      4u
#define GRID_ROWS    3u
#define PAGE         (COLUMNS * GRID_ROWS)
#define TILE_W       188.0f
#define TILE_H       106.0f
#define GAP_X        14.0f
#define GAP_Y        12.0f
#define GRID_X       ((MENU_WIDTH - COLUMNS * TILE_W - (COLUMNS - 1u) * GAP_X) / 2.0f)
#define GRID_Y       22.0f
#define TILE_RADIUS  10.0f
#define BAR_Y        384.0f

#define LIST_ROWS    8u
#define LIST_X       318.0f
#define LIST_Y       26.0f
#define LIST_ROW     38.0f

#define LAYOUT_W     608.0f
#define LAYOUT_H     456.0f
#define ICON_W       128.0f
#define ICON_H       96.0f
#define WIDE_SQUEEZE 0.75f

#define STICK_PUSHED    0.5f
#define POINTER_DEAD    0.15f
#define POINTER_SPEED   620.0f
#define POINTER_STAYS   4.0f
#define NAME_DELAY      0.35f
#define FEWEST_PAGES    4u
#define REPEAT_DELAY_MS 400u
#define REPEAT_MS       110u
#define SOUND_FRAMES    256u
#define START_FADE      1.2f
#define START_LIMIT     5.0f

#define BACKGROUND 0xEDEFF2FFu
#define BAR_COLOR  0xD9DEE5FFu
#define LINE_COLOR 0x34B6E4FFu
#define TILE_EMPTY 0xFFFFFFFFu
#define INK        0x3C4148FFu
#define FAINT      0x868D97FFu
#define WHITE      0xFFFFFFFFu

#define MUSIC        "WIPL_BGM_MENU"
#define SE_FOCUS     "WIPL_SE_CH_TARGETTING"
#define SE_NAME      "WIPL_SE_BALLOON"
#define SE_OPEN      "WIPL_SE_CH_SELECT"
#define SE_CLOSE     "WIPL_SE_CH_UNSELECT"
#define SE_PUSH      "WIPL_SE_BT_PUSH"
#define SE_DECIDE    "WIPL_SE_DECIDE"
#define SE_CANCEL    "WIPL_SE_CANCEL"
#define SE_WELCOME   "WIPL_SE_WII_START"
#define SE_START     "WIPL_SE_DECIDE"
#define SE_NEXT_PAGE "WIPL_SE_FL_PAGE_INC"
#define SE_LAST_PAGE "WIPL_SE_FL_PAGE_DEC"

enum { MOVE_LEFT = 1, MOVE_RIGHT = 2, MOVE_UP = 4, MOVE_DOWN = 8 };

static const MenuRect kBanner = {(MENU_WIDTH - 810.0f) / 2.0f, 12.0f, 810.0f, 456.0f};
#define BANNER_STRIP 0.232f
#define EDGE_FROM    0.9f
static const MenuRect kCover = {54.0f, 24.0f, 215.0f, 301.0f};
static const MenuRect kBack = {156.0f, 386.0f, 260.0f, 58.0f};
static const MenuRect kStart = {437.0f, 386.0f, 260.0f, 58.0f};

typedef struct {
    float x, y;
    bool  tapped;
} Touch;

static struct {
    const MenuGame *games;
    uint32_t count, selected;
    bool     list, open;
    bool     wii, help;
    LookPart focus;
    float    focus_since;
    uint32_t page_to, pages;
    float    hand_x, hand_y, hand_until;
    float    page;
    float    top;
    float    zoom;
    float    now, step;
    float   *icon_since;
    float    banner_since;
    BannerSound sound;
    bool     sound_ready, sound_playing;
    float    sound_part;
    float    sound_last[4][2];
    SoundArchive *sounds;
    uint8_t *sounds_data;
    bool     starting;
    float    start_since;
    float    owed;
    bool     named;
    bool     settings;
    float    settings_shown;
    int32_t  settings_focus;
    GxWriter writer;
    char     view_file[256];
} s_menu;

static const uint8_t *read_guest(void *user, uint32_t ea, uint32_t len) {
    (void)user;
    return wii_mem_range(ea, len);
}

static uint32_t fade(uint32_t color, float alpha) {
    return (color & 0xFFFFFF00u) | (uint32_t)((float)(color & 0xFFu) * fminf(fmaxf(alpha, 0.0f), 1.0f));
}

static float mix(float a, float b, float t) {
    return a + (b - a) * t;
}

static float approach(float from, float to, float rate) {
    const float next = mix(to, from, expf(-rate * s_menu.step));
    return fabsf(to - next) < 0.002f ? to : next;
}

static bool inside(MenuRect r, float x, float y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static const char *title_of(uint32_t game) {
    const char *title = game_art_title(game);
    return title ? title : s_menu.games[game].disc.title;
}

static Art art_of(ArtKind kind, uint32_t game) {
    return game_art_get(kind, game, s_menu.games[game].path, s_menu.games[game].disc.game_id);
}

static MenuRect tile_rect(uint32_t game) {
    if (s_menu.wii) return wii_look_tile(game, s_menu.page);
    const uint32_t cell = game % PAGE;
    return (MenuRect){GRID_X + (float)(cell % COLUMNS) * (TILE_W + GAP_X) +
                          ((float)(game / PAGE) - s_menu.page) * MENU_WIDTH,
                      GRID_Y + (float)(cell / COLUMNS) * (TILE_H + GAP_Y), TILE_W, TILE_H};
}

static MenuRect row_rect(uint32_t game) {
    return (MenuRect){LIST_X, LIST_Y + ((float)game - s_menu.top) * LIST_ROW, MENU_WIDTH - LIST_X - 28.0f,
                      LIST_ROW - 4.0f};
}

static void draw_layout(BannerLayout *layout, MenuRect r, float shown_w, float shown_h, float seconds,
                        float alpha) {
    const float view[3][4] = {{r.w / shown_w, 0, 0, r.x + r.w / 2.0f},
                              {0, r.h / shown_h, 0, r.y + r.h / 2.0f},
                              {0, 0, 1, 0}};
    GxWriter *w = &s_menu.writer;
    menu_clip(w, r);
    menu_rect(w, r, fade(0x000000FFu, alpha));
    banner_layout_set_frame(layout, seconds * 60.0f);
    banner_layout_draw(layout, w, view, WIDE_SQUEEZE, (uint8_t)(alpha * 255.0f));
    menu_draw_invalidate();
    menu_clip(w, (MenuRect){0, 0, MENU_WIDTH, MENU_HEIGHT});
}

static void draw_stand_in(uint32_t game, MenuRect r, float size, float alpha) {
    GxWriter *w = &s_menu.writer;
    const Art cover = art_of(ART_COVER, game);
    if (cover.state == ART_READY) {
        const float height = r.h - 12.0f, width = height * 160.0f / 224.0f;
        menu_image(w, &cover.cover, (MenuRect){r.x + 8.0f, r.y + 6.0f, width, height}, fade(WHITE, alpha));
        menu_text(w, r.x + width + 18.0f, r.y + r.h / 2.0f + size / 3.0f, size, r.w - width - 28.0f, TEXT_LEFT,
                  fade(INK, alpha), title_of(game));
    } else {
        menu_text(w, r.x + r.w / 2.0f, r.y + r.h / 2.0f + size / 3.0f, size, r.w - 20.0f, TEXT_CENTER,
                  fade(INK, alpha), title_of(game));
    }
}

static void draw_tile(uint32_t game) {
    GxWriter *w = &s_menu.writer;
    const MenuRect r = tile_rect(game);
    const bool selected = game == s_menu.selected;
    if (selected) menu_glow(w, r, 12.0f, fade(LINE_COLOR, 0.75f + 0.25f * sinf(s_menu.now * 4.0f)));
    menu_panel(w, (MenuRect){r.x - 3.0f, r.y - 3.0f, r.w + 6.0f, r.h + 6.0f}, TILE_RADIUS + 3.0f,
               selected ? LINE_COLOR : 0xC3C9D1FFu);
    menu_panel(w, r, TILE_RADIUS, TILE_EMPTY);
    const Art icon = art_of(ART_ICON, game);
    if (icon.state == ART_READY) {
        float *since = &s_menu.icon_since[game];
        if (*since < 0.0f) *since = s_menu.now;
        const float age = s_menu.now - *since;
        draw_layout(icon.layout, r, ICON_W, ICON_H, age, fminf(age * 4.0f, 1.0f));
        menu_round_off(w, r, TILE_RADIUS, selected ? LINE_COLOR : 0xC3C9D1FFu);
    } else {
        s_menu.icon_since[game] = -1.0f;
        if (icon.state == ART_MISSING) draw_stand_in(game, r, 13.0f, 1.0f);
    }
}

static void draw_bar(const char *hints) {
    GxWriter *w = &s_menu.writer;
    menu_rect(w, (MenuRect){0, BAR_Y, MENU_WIDTH, MENU_HEIGHT - BAR_Y}, BAR_COLOR);
    menu_rect(w, (MenuRect){0, BAR_Y, MENU_WIDTH, 2.0f}, LINE_COLOR);
    menu_text(w, MENU_WIDTH / 2.0f, BAR_Y + 42.0f, 24.0f, MENU_WIDTH - 220.0f, TEXT_CENTER, INK,
              title_of(s_menu.selected));
    menu_text(w, MENU_WIDTH / 2.0f, BAR_Y + 74.0f, 14.0f, MENU_WIDTH - 60.0f, TEXT_CENTER, FAINT, hints);
    OSCalendarTime time;
    OSTicksToCalendarTime(OSGetTime(), &time);
    char text[32];
    snprintf(text, sizeof text, "%02d:%02d", (int)time.tm_hour, (int)time.tm_min);
    menu_text(w, 28.0f, BAR_Y + 42.0f, 20.0f, 100.0f, TEXT_LEFT, FAINT, text);
    snprintf(text, sizeof text, "%u / %u", (unsigned)(s_menu.selected + 1u), (unsigned)s_menu.count);
    menu_text(w, MENU_WIDTH - 28.0f, BAR_Y + 42.0f, 16.0f, 100.0f, TEXT_RIGHT, FAINT, text);
}

static void draw_grid(void) {
    s_menu.page = approach(s_menu.page, (float)(s_menu.selected / PAGE), 12.0f);
    const uint32_t from = (uint32_t)s_menu.page, to = (uint32_t)ceilf(s_menu.page);
    for (uint32_t i = from * PAGE; i < s_menu.count && i < (to + 1u) * PAGE; ++i)
        if (i != s_menu.selected) draw_tile(i);
    if (s_menu.selected / PAGE >= from && s_menu.selected / PAGE <= to) draw_tile(s_menu.selected);
    draw_bar(s_menu.count > PAGE ? "A  Open     Y  List     X  Settings     L / R  Page     HOME  Quit"
                                 : "A  Open     Y  List     X  Settings     HOME  Quit");
}

static bool selected_in_view(void) {
    return s_menu.selected / PAGE == s_menu.page_to;
}

static bool draw_channel_icon(uint32_t game, MenuRect r) {
    if (game >= s_menu.count) return false;
    const Art icon = art_of(ART_ICON, game);
    float *since = &s_menu.icon_since[game];
    if (icon.state != ART_READY) {
        *since = -1.0f;
        if (icon.state == ART_WAITING) return false;
        menu_rect(&s_menu.writer, r, TILE_EMPTY);
        draw_stand_in(game, r, 13.0f, 1.0f);
        return true;
    }
    if (*since < 0.0f) *since = s_menu.now;
    draw_layout(icon.layout, r, ICON_W, ICON_H, s_menu.now - *since, 1.0f);
    return true;
}

static float zoomed(void) {
    return s_menu.zoom * s_menu.zoom * (3.0f - 2.0f * s_menu.zoom);
}

static void draw_banner(MenuRect r, float t);

static bool draw_channel(uint32_t game, MenuRect r) {
    if (s_menu.zoom == 0.0f || game != s_menu.selected) return draw_channel_icon(game, r);
    draw_channel_icon(game, r);
    draw_banner(r, zoomed());
    return true;
}

static LookZoom zoom_to_tile(void) {
    const MenuRect r = tile_rect(s_menu.selected);
    const float t = zoomed(), sx = mix(1.0f, MENU_WIDTH / r.w, t), sy = mix(1.0f, MENU_HEIGHT / r.h, t);
    const float x = r.x + r.w / 2.0f, y = r.y + r.h / 2.0f;
    return (LookZoom){sx, sy, mix(x, MENU_WIDTH / 2.0f, t) - x * sx, mix(y, MENU_HEIGHT / 2.0f, t) - y * sy};
}

static void draw_wii_grid(void) {
    GxWriter *w = &s_menu.writer;
    s_menu.page = approach(s_menu.page, (float)s_menu.page_to, 9.0f);
    const LookZoom zoom = zoom_to_tile();
    wii_look_grid(w, zoom, s_menu.page, s_menu.pages, draw_channel);
    const bool still = s_menu.zoom == 0.0f && fabsf(s_menu.page - (float)s_menu.page_to) < 0.01f;
    const bool on_tile = still && s_menu.focus == LOOK_TILE && selected_in_view();
    const float age = s_menu.now - s_menu.focus_since;
    if (on_tile) wii_look_ring(w, tile_rect(s_menu.selected), age);
    wii_look_buttons(w, zoom, s_menu.page_to > 0, s_menu.page_to + 1u < s_menu.pages);
    const bool named = on_tile && age > NAME_DELAY;
    if (named && !s_menu.named) sound_archive_effect(s_menu.sounds, SE_NAME);
    s_menu.named = named;
    if (named)
        wii_look_name(w, tile_rect(s_menu.selected), age - NAME_DELAY, title_of(s_menu.selected));
}

static void draw_help(void) {
    static const char *const lines[][2] = {
        {"D-Pad / Left Stick", "Choose a channel"}, {"Right Stick", "Move pointer"},
        {"A / Touch", "Open/Start channel"}, {"B", "Go back"}, {"L / R", "Change page"},
        {"Y / SD Card", "Show games as a list rather than grid"}, {"X / Wii", "Open settings"},
        {"HOME", "Return to the Wii U Menu"},
    };
    GxWriter *w = &s_menu.writer;
    const MenuRect r = {146.0f, 66.0f, 561.0f, 336.0f};
    menu_rect(w, (MenuRect){0, 0, MENU_WIDTH, MENU_HEIGHT}, 0x00000070u);
    menu_panel(w, (MenuRect){r.x - 3.0f, r.y - 3.0f, r.w + 6.0f, r.h + 6.0f}, 21.0f, LINE_COLOR);
    menu_panel(w, r, 18.0f, 0xF7F8FAFFu);
    menu_text(w, r.x + r.w / 2.0f, r.y + 42.0f, 25.0f, r.w, TEXT_CENTER, INK, "Ristretto");
    for (uint32_t i = 0; i < sizeof lines / sizeof lines[0]; ++i) {
        const float y = r.y + 84.0f + (float)i * 31.0f;
        menu_text(w, r.x + 36.0f, y, 18.0f, 200.0f, TEXT_LEFT, FAINT, lines[i][0]);
        menu_text(w, r.x + 236.0f, y, 18.0f, 300.0f, TEXT_LEFT, INK, lines[i][1]);
    }
}

static void draw_list(void) {
    GxWriter *w = &s_menu.writer;
    float target = (float)s_menu.selected - (float)(LIST_ROWS / 2u);
    const float last = s_menu.count > LIST_ROWS ? (float)(s_menu.count - LIST_ROWS) : 0.0f;
    target = fminf(fmaxf(target, 0.0f), last);
    s_menu.top = approach(s_menu.top, target, 14.0f);

    if (s_menu.wii) {
        wii_look_background(w);
        wii_look_buttons(w, (LookZoom){1, 1, 0, 0}, false, false);
    }
    const MenuRect cover = kCover;
    const Art art = art_of(ART_COVER, s_menu.selected);
    menu_glow(w, cover, 10.0f, 0x00000050u);
    menu_rect(w, cover, TILE_EMPTY);
    if (art.state == ART_READY) menu_image(w, &art.cover, cover, WHITE);
    else menu_text(w, cover.x + cover.w / 2.0f, cover.y + cover.h / 2.0f, 16.0f, cover.w - 24.0f, TEXT_CENTER, FAINT,
                   art.state == ART_WAITING ? "Loading\u2026" : title_of(s_menu.selected));

    menu_clip(w, (MenuRect){LIST_X - 20.0f, LIST_Y - 4.0f, MENU_WIDTH, LIST_ROWS * LIST_ROW + 4.0f});
    const uint32_t first = (uint32_t)s_menu.top;
    for (uint32_t i = first; i < s_menu.count && i <= first + LIST_ROWS; ++i) {
        const MenuRect r = row_rect(i);
        const bool on = i == s_menu.selected;
        if (on) menu_panel(w, r, 8.0f, LINE_COLOR);
        menu_text(w, r.x + 16.0f, r.y + 24.0f, 19.0f, r.w - 110.0f, TEXT_LEFT, on ? WHITE : INK, title_of(i));
        menu_text(w, r.x + r.w - 14.0f, r.y + 23.0f, 13.0f, 80.0f, TEXT_RIGHT, on ? WHITE : FAINT,
                  s_menu.games[i].disc.game_id);
    }
    menu_clip(w, (MenuRect){0, 0, MENU_WIDTH, MENU_HEIGHT});
    if (!s_menu.wii) draw_bar("A  Open     Y  Grid     X  Settings     HOME  Quit");
}

static void draw_button(MenuRect r, const char *text, bool strong, float alpha) {
    GxWriter *w = &s_menu.writer;
    menu_panel(w, r, 27.0f, fade(LINE_COLOR, alpha));
    menu_panel(w, (MenuRect){r.x + 3.0f, r.y + 3.0f, r.w - 6.0f, r.h - 6.0f}, 24.0f,
               fade(strong ? LINE_COLOR : WHITE, alpha));
    menu_text(w, r.x + r.w / 2.0f, r.y + 37.0f, 22.0f, r.w - 20.0f, TEXT_CENTER, fade(strong ? WHITE : INK, alpha), text);
}

static void draw_banner(MenuRect r, float t) {
    GxWriter *w = &s_menu.writer;
    if (s_menu.wii) {
        menu_rect(w, r, fade(TILE_EMPTY, t));
    } else {
        menu_rect(w, kBanner, fade(BACKGROUND, t));
        menu_glow(w, r, 14.0f, fade(0x00000060u, t));
        menu_panel(w, r, 14.0f, fade(TILE_EMPTY, t));
    }
    const Art art = art_of(ART_BANNER, s_menu.selected);
    if (art.state == ART_READY) {
        if (s_menu.banner_since < 0.0f) {
            s_menu.banner_since = s_menu.now;
            s_menu.sound_ready = banner_sound_open(&s_menu.sound, art.sound);
            s_menu.sound_part = 0.0f;
            memset(s_menu.sound_last, 0, sizeof s_menu.sound_last);
        }
        const float age = s_menu.now - s_menu.banner_since;
        draw_layout(art.layout, r, LAYOUT_W, LAYOUT_H, age, t);
    } else if (art.state == ART_MISSING) {
        draw_stand_in(s_menu.selected, r, 24.0f, t);
    }
    if (s_menu.wii) {
        wii_look_channel(w, r, t, s_menu.list ? t : fmaxf((t - EDGE_FROM) / (1.0f - EDGE_FROM), 0.0f));
        return;
    }
    if (art.state == ART_READY) {
        const float strip = r.h * BANNER_STRIP;
        menu_rect(w, (MenuRect){r.x, r.y + r.h - strip, r.w, strip}, fade(BAR_COLOR, t));
        menu_rect(w, (MenuRect){r.x, r.y + r.h - strip, r.w, 2.0f}, fade(LINE_COLOR, t));
        menu_round_off(w, r, 14.0f, fade(BACKGROUND, t));
    }
    draw_button(kBack, "B  Back", false, t);
    draw_button(kStart, "A  Start", true, t);
}

static void draw_opened(void) {
    const float t = zoomed();
    if (s_menu.wii) {
        if (s_menu.list || s_menu.zoom == 1.0f) draw_banner((MenuRect){0, 0, MENU_WIDTH, MENU_HEIGHT}, t);
        return;
    }
    const MenuRect from = s_menu.list ? kCover : tile_rect(s_menu.selected), to = kBanner;
    draw_banner((MenuRect){mix(from.x, to.x, t), mix(from.y, to.y, t), mix(from.w, to.w, t), mix(from.h, to.h, t)}, t);
}

static void mix_banner(float *mix, uint32_t frames) {
    const float gain = s_menu.starting ? fmaxf(1.0f - (s_menu.now - s_menu.start_since) / START_FADE, 0.0f) : 1.0f;
    const float step = (float)s_menu.sound.rate / (float)SOUND_ARCHIVE_RATE;
    for (uint32_t i = 0; i < frames; ++i) {
        for (s_menu.sound_part += step; s_menu.sound_part >= 1.0f; s_menu.sound_part -= 1.0f) {
            int16_t next[2];
            banner_sound_read(&s_menu.sound, next, 1);
            memmove(s_menu.sound_last[0], s_menu.sound_last[1], 3u * sizeof s_menu.sound_last[0]);
            s_menu.sound_last[3][0] = (float)next[1] / 32768.0f;
            s_menu.sound_last[3][1] = (float)next[0] / 32768.0f;
        }
        for (uint32_t c = 0; c < 2; ++c) {
            const float h[4] = {s_menu.sound_last[0][c], s_menu.sound_last[1][c], s_menu.sound_last[2][c],
                                s_menu.sound_last[3][c]};
            *mix++ += gain * sound_between(h, s_menu.sound_part);
        }
    }
}

static void play_sound(void) {
    static float mix[SOUND_FRAMES * 2u];
    static int16_t samples[SOUND_FRAMES * 2u];
    if (!s_menu.sound_playing) return;
    sound_archive_hold_music(s_menu.sounds, s_menu.open);
    const bool banner = s_menu.open && s_menu.sound_ready;
    s_menu.owed += s_menu.step * (float)SOUND_ARCHIVE_RATE;
    while (s_menu.owed >= 1.0f) {
        const uint32_t part = s_menu.owed < (float)SOUND_FRAMES ? (uint32_t)s_menu.owed : SOUND_FRAMES;
        memset(mix, 0, part * 2u * sizeof *mix);
        if (s_menu.sounds) sound_archive_read(s_menu.sounds, mix, part);
        if (banner) mix_banner(mix, part);
        for (uint32_t i = 0; i < part; ++i)
            for (uint32_t c = 0; c < 2; ++c)
                samples[2u * i + 1u - c] = (int16_t)(fminf(fmaxf(mix[2u * i + c], -1.0f), 1.0f) * 32767.0f);
        audio_out_write(samples, part);
        s_menu.owed -= (float)part;
    }
}

static void open_sound(BannerSpan resources) {
    BannerSpan file, sounds = {0};
    if (resources.data && banner_u8_find_name(resources, "IplSound.brsar", &file))
        s_menu.sounds_data = banner_unpack(file, &sounds.size);
    sounds.data = s_menu.sounds_data;
    if (sounds.data) s_menu.sounds = sound_archive_open(sounds);
    const bool music = sound_archive_music(s_menu.sounds, MUSIC);
    sound_archive_effect(s_menu.sounds, SE_WELCOME);
    audio_out_set_rate(SOUND_ARCHIVE_RATE);
    s_menu.sound_playing = audio_out_init();
    WHBLogPrintf("menu: music %s, sound %s", music ? "found" : "not available", s_menu.sound_playing ? "on" : "off");
}

static void close_sound(void) {
    if (s_menu.sound_playing) audio_out_shutdown();
    sound_archive_close(s_menu.sounds);
    free(s_menu.sounds_data);
}

static uint32_t read_moves(const VPADStatus *pad) {
    static uint32_t held;
    static OSTime next;
    uint32_t move = 0;
    if ((pad->hold & VPAD_BUTTON_LEFT) || pad->leftStick.x < -STICK_PUSHED) move |= MOVE_LEFT;
    if ((pad->hold & VPAD_BUTTON_RIGHT) || pad->leftStick.x > STICK_PUSHED) move |= MOVE_RIGHT;
    if ((pad->hold & VPAD_BUTTON_UP) || pad->leftStick.y > STICK_PUSHED) move |= MOVE_UP;
    if ((pad->hold & VPAD_BUTTON_DOWN) || pad->leftStick.y < -STICK_PUSHED) move |= MOVE_DOWN;
    const OSTime now = OSGetTime();
    if (move && move == held && now < next) return 0;
    next = now + (OSTime)OSMillisecondsToTicks(move == held ? REPEAT_MS : REPEAT_DELAY_MS);
    held = move;
    return move;
}

static Touch read_touch(const VPADStatus *pad) {
    static bool down;
    Touch touch = {0};
    VPADTouchData at;
    const bool now_down = pad->tpNormal.touched && pad->tpNormal.validity == VPAD_VALID;
    if (now_down && !down) {
        VPADGetTPCalibratedPoint(VPAD_CHAN_0, &at, &pad->tpNormal);
        touch = (Touch){(float)at.x * MENU_WIDTH / 1280.0f, (float)at.y * MENU_HEIGHT / 720.0f, true};
    }
    down = now_down;
    return touch;
}

static void set_focus(LookPart focus) {
    if (focus == s_menu.focus) return;
    s_menu.focus_since = s_menu.now;
    s_menu.focus = focus;
    if (focus != LOOK_NONE) sound_archive_effect(s_menu.sounds, SE_FOCUS);
}

static void focus_quietly(LookPart focus) {
    s_menu.focus_since = s_menu.now;
    s_menu.focus = focus;
}

static void open_banner(void) {
    s_menu.open = true;
    focus_quietly(LOOK_START);
    sound_archive_effect(s_menu.sounds, SE_OPEN);
    s_menu.banner_since = -1.0f;
    s_menu.sound_ready = false;
}

static void close_banner(void) {
    s_menu.open = false;
    focus_quietly(LOOK_TILE);
    sound_archive_effect(s_menu.sounds, SE_CLOSE);
}

static void open_settings(void) {
    s_menu.settings = true;
    s_menu.settings_focus = settings_next(SETTINGS_NOTHING, 1);
    sound_archive_effect(s_menu.sounds, SE_PUSH);
}

static void focus_setting(int32_t item) {
    if (item == s_menu.settings_focus) return;
    s_menu.settings_focus = item;
    if (item != SETTINGS_NOTHING) sound_archive_effect(s_menu.sounds, SE_FOCUS);
}

static void press_setting(int32_t item) {
    if (item == SETTINGS_NOTHING) return;
    sound_archive_effect(s_menu.sounds, item == SETTINGS_BACK ? SE_CANCEL : SE_DECIDE);
    if (item == SETTINGS_BACK) s_menu.settings = false;
    else settings_step(item, 1);
}

static void step_setting(int32_t item, int32_t step) {
    if (item == SETTINGS_NOTHING || item == SETTINGS_BACK) return;
    sound_archive_effect(s_menu.sounds, SE_DECIDE);
    settings_step(item, step);
}

static void move_selection(uint32_t moves, uint32_t trigger) {
    int32_t to = (int32_t)s_menu.selected;
    const int32_t count = (int32_t)s_menu.count;
    if (s_menu.list) {
        if (moves & MOVE_UP) to = (to + count - 1) % count;
        if (moves & MOVE_DOWN) to = (to + 1) % count;
        if (trigger & VPAD_BUTTON_L) to -= (int32_t)LIST_ROWS;
        if (trigger & VPAD_BUTTON_R) to += (int32_t)LIST_ROWS;
    } else {
        if (moves & MOVE_LEFT) --to;
        if (moves & MOVE_RIGHT) ++to;
        if ((moves & MOVE_UP) && to % (int32_t)PAGE >= (int32_t)COLUMNS) to -= (int32_t)COLUMNS;
        if ((moves & MOVE_DOWN) && to % (int32_t)PAGE < (int32_t)(PAGE - COLUMNS) &&
            (to / (int32_t)COLUMNS + 1) * (int32_t)COLUMNS < count)
            to += (int32_t)COLUMNS;
        if (trigger & VPAD_BUTTON_L) to -= (int32_t)PAGE;
        if (trigger & VPAD_BUTTON_R) to += (int32_t)PAGE;
    }
    to = to < 0 ? 0 : to >= count ? count - 1 : to;
    if ((uint32_t)to != s_menu.selected) sound_archive_effect(s_menu.sounds, SE_FOCUS);
    s_menu.selected = (uint32_t)to;
}

static bool press(LookPart part);

static void tap(Touch touch, bool *start) {
    if (s_menu.open) {
        if (inside(kStart, touch.x, touch.y)) *start = true;
        if (inside(kBack, touch.x, touch.y)) close_banner();
        return;
    }
    if (s_menu.wii) {
        const LookPart part = wii_look_part_at(touch.x, touch.y, false);
        if (part == LOOK_WII || part == LOOK_SD || part == LOOK_MAIL) {
            press(part);
            return;
        }
    }
    if (touch.y >= BAR_Y) return;
    for (uint32_t i = 0; i < s_menu.count; ++i) {
        if (!inside(s_menu.list ? row_rect(i) : tile_rect(i), touch.x, touch.y)) continue;
        if (!s_menu.list || i == s_menu.selected) open_banner();
        else sound_archive_effect(s_menu.sounds, SE_FOCUS);
        s_menu.selected = i;
        return;
    }
}

static void save_view(void) {
    FILE *f = fopen(s_menu.view_file, "w");
    if (!f) return;
    fputs(s_menu.list ? "list" : "grid", f);
    fclose(f);
}

static void load_view(void) {
    char view[8] = {0};
    FILE *f = fopen(s_menu.view_file, "r");
    if (!f) return;
    if (fgets(view, sizeof view, f)) s_menu.list = strncmp(view, "list", 4) == 0;
    fclose(f);
}

static void toggle_list(void) {
    s_menu.list = !s_menu.list;
    s_menu.page_to = s_menu.selected / PAGE;
    s_menu.page = (float)s_menu.page_to;
    focus_quietly(LOOK_TILE);
    sound_archive_effect(s_menu.sounds, SE_PUSH);
    save_view();
}

static void select_tile(uint32_t game) {
    if (game == s_menu.selected) return;
    s_menu.focus_since = s_menu.now;
    s_menu.selected = game;
    if (s_menu.focus == LOOK_TILE) sound_archive_effect(s_menu.sounds, SE_FOCUS);
}

static void turn_page(int32_t by) {
    const int32_t to = (int32_t)s_menu.page_to + by;
    if (to < 0 || to >= (int32_t)s_menu.pages) return;
    s_menu.page_to = (uint32_t)to;
    if ((uint32_t)to * PAGE < s_menu.count) {
        s_menu.focus_since = s_menu.now;
        s_menu.selected = (uint32_t)to * PAGE;
    }
    sound_archive_effect(s_menu.sounds, by < 0 ? SE_LAST_PAGE : SE_NEXT_PAGE);
}

static bool press(LookPart part) {
    switch (part) {
    case LOOK_TILE:
        if (selected_in_view() && s_menu.zoom == 0.0f) open_banner();
        break;
    case LOOK_WII: open_settings(); break;
    case LOOK_SD: toggle_list(); break;
    case LOOK_MAIL:
        s_menu.help = true;
        sound_archive_effect(s_menu.sounds, SE_PUSH);
        break;
    case LOOK_LEFT: turn_page(-1); break;
    case LOOK_RIGHT: turn_page(1); break;
    case LOOK_BACK: close_banner(); break;
    case LOOK_START: return true;
    default: break;
    }
    return false;
}

static LookPart point_at(float x, float y) {
    const LookPart part = wii_look_part_at(x, y, s_menu.open);
    const bool exists = part != LOOK_NONE && (part != LOOK_LEFT || s_menu.page_to > 0) &&
                        (part != LOOK_RIGHT || s_menu.page_to + 1u < s_menu.pages);
    if (exists || s_menu.open) return part;
    for (uint32_t i = s_menu.page_to * PAGE; i < s_menu.count && i < (s_menu.page_to + 1u) * PAGE; ++i) {
        if (!inside(wii_look_tile(i, (float)s_menu.page_to), x, y)) continue;
        select_tile(i);
        return LOOK_TILE;
    }
    return LOOK_NONE;
}

static void move_focus(uint32_t moves) {
    static const LookPart row[] = {LOOK_WII, LOOK_SD, LOOK_MAIL};
    if (s_menu.open) {
        if (moves & MOVE_LEFT) set_focus(LOOK_BACK);
        else if (moves & MOVE_RIGHT) set_focus(LOOK_START);
        else if (s_menu.focus != LOOK_BACK) set_focus(LOOK_START);
        return;
    }
    for (uint32_t i = 0; i < 3; ++i) {
        if (s_menu.focus != row[i]) continue;
        if (moves & MOVE_UP) set_focus(LOOK_TILE);
        else if ((moves & MOVE_LEFT) && i > 0) set_focus(row[i - 1u]);
        else if ((moves & MOVE_RIGHT) && i < 2) set_focus(row[i + 1u]);
        return;
    }
    if (s_menu.focus != LOOK_TILE || !selected_in_view()) {
        s_menu.page_to = s_menu.selected / PAGE;
        set_focus(LOOK_TILE);
        return;
    }
    const uint32_t before = s_menu.selected, column = before % COLUMNS;
    move_selection(moves, 0);
    if (s_menu.selected != before) s_menu.focus_since = s_menu.now;
    else if (moves & MOVE_DOWN) set_focus(column == 0 ? LOOK_WII : column == 1 ? LOOK_SD : LOOK_MAIL);
    s_menu.page_to = s_menu.selected / PAGE;
}

static bool move_pointer(const VPADStatus *pad, uint32_t moves) {
    if (!s_menu.wii) return false;
    const float x = pad->rightStick.x, y = pad->rightStick.y;
    if (x * x + y * y > POINTER_DEAD * POINTER_DEAD) {
        s_menu.hand_until = s_menu.now + POINTER_STAYS;
        s_menu.hand_x = fminf(fmaxf(s_menu.hand_x + x * POINTER_SPEED * s_menu.step, 0.0f), MENU_WIDTH);
        s_menu.hand_y = fminf(fmaxf(s_menu.hand_y - y * POINTER_SPEED * s_menu.step, 0.0f), MENU_HEIGHT);
    }
    if (moves) s_menu.hand_until = 0.0f;
    return s_menu.now < s_menu.hand_until;
}

static void settings_input(const VPADStatus *pad, uint32_t moves, Touch touch) {
    if (move_pointer(pad, moves)) focus_setting(settings_at(s_menu.hand_x, s_menu.hand_y));
    else if (s_menu.settings_focus == SETTINGS_NOTHING) focus_setting(settings_next(SETTINGS_NOTHING, 1));
    if (moves & MOVE_UP) focus_setting(settings_next(s_menu.settings_focus, -1));
    if (moves & MOVE_DOWN) focus_setting(settings_next(s_menu.settings_focus, 1));
    if (moves & MOVE_LEFT) step_setting(s_menu.settings_focus, -1);
    else if (moves & MOVE_RIGHT) step_setting(s_menu.settings_focus, 1);
    if (touch.tapped) {
        s_menu.hand_until = 0.0f;
        s_menu.settings_focus = settings_at(touch.x, touch.y);
        press_setting(s_menu.settings_focus);
    } else if (pad->trigger & (VPAD_BUTTON_B | VPAD_BUTTON_X)) {
        press_setting(SETTINGS_BACK);
    } else if (pad->trigger & VPAD_BUTTON_A) {
        press_setting(s_menu.settings_focus);
    }
}

static bool wii_input(const VPADStatus *pad, uint32_t moves, Touch touch) {
    if (s_menu.help) {
        if ((pad->trigger & (VPAD_BUTTON_A | VPAD_BUTTON_B)) || touch.tapped) {
            s_menu.help = false;
            sound_archive_effect(s_menu.sounds, SE_CANCEL);
        }
        return false;
    }
    const bool pointing = move_pointer(pad, moves);
    if (moves) move_focus(moves);
    if (pointing) set_focus(point_at(s_menu.hand_x, s_menu.hand_y));
    else if (s_menu.focus == LOOK_NONE) set_focus(s_menu.open ? LOOK_START : LOOK_TILE);

    if (touch.tapped) {
        s_menu.hand_until = 0.0f;
        const LookPart part = point_at(touch.x, touch.y);
        if (part == LOOK_NONE) return false;
        focus_quietly(part);
        return press(part);
    }
    if (s_menu.open) {
        if (pad->trigger & VPAD_BUTTON_B) return press(LOOK_BACK);
    } else {
        if (pad->trigger & (VPAD_BUTTON_L | VPAD_BUTTON_MINUS)) turn_page(-1);
        if (pad->trigger & (VPAD_BUTTON_R | VPAD_BUTTON_PLUS)) turn_page(1);
        if (pad->trigger & VPAD_BUTTON_Y) toggle_list();
        if (pad->trigger & VPAD_BUTTON_X) open_settings();
        if (s_menu.settings) return false;
    }
    return (pad->trigger & VPAD_BUTTON_A) && press(s_menu.focus);
}

static bool handle_input(void) {
    VPADStatus pad;
    VPADReadError error;
    if (VPADRead(VPAD_CHAN_0, &pad, 1, &error) <= 0 || error != VPAD_READ_SUCCESS) return false;
    const uint32_t moves = read_moves(&pad);
    const Touch touch = read_touch(&pad);
    if (s_menu.settings) {
        settings_input(&pad, moves, touch);
        return false;
    }
    if (s_menu.wii && (!s_menu.list || s_menu.open || s_menu.help)) return wii_input(&pad, moves, touch);
    bool start = false;
    if (s_menu.open) {
        if (pad.trigger & VPAD_BUTTON_A) start = true;
        else if (pad.trigger & VPAD_BUTTON_B) close_banner();
    } else {
        if (pad.trigger & VPAD_BUTTON_Y) toggle_list();
        if (pad.trigger & VPAD_BUTTON_X) {
            open_settings();
            return false;
        }
        if ((pad.trigger & VPAD_BUTTON_A) && s_menu.zoom == 0.0f) open_banner();
        else move_selection(moves, pad.trigger);
    }
    if (touch.tapped) tap(touch, &start);
    return start;
}

static void draw_frame(void) {
    GxWriter *w = &s_menu.writer;
    menu_draw_begin(w);
    if (s_menu.wii) wii_look_update(s_menu.now, s_menu.help || s_menu.settings ? LOOK_NONE : s_menu.focus);
    s_menu.settings_shown = approach(s_menu.settings_shown, s_menu.settings ? 1.0f : 0.0f, 14.0f);
    s_menu.zoom = approach(s_menu.zoom, s_menu.open ? 1.0f : 0.0f, 14.0f);
    if (s_menu.zoom < 1.0f && s_menu.settings_shown < 1.0f) {
        if (s_menu.list) draw_list();
        else if (s_menu.wii) draw_wii_grid();
        else draw_grid();
    }
    if (s_menu.zoom > 0.0f) draw_opened();
    if (s_menu.help) draw_help();
    if (s_menu.settings_shown > 0.0f) settings_draw(w, s_menu.settings_shown, s_menu.settings_focus);
    if (s_menu.wii && s_menu.now < s_menu.hand_until && !s_menu.starting) wii_look_hand(w, s_menu.hand_x, s_menu.hand_y);
    if (s_menu.starting)
        menu_rect(w, (MenuRect){0, 0, MENU_WIDTH, MENU_HEIGHT}, fade(0x000000FFu, (s_menu.now - s_menu.start_since) / START_FADE));
    menu_draw_end(w, s_menu.wii ? WII_LOOK_BACKGROUND : BACKGROUND);
}

MenuResult menu_run(const MenuGame *games, uint32_t count, const char *cache, bool (*running)(void),
                    uint32_t *selected) {
    static const GXDrawCallbacks callbacks = {.read_guest = read_guest};
    memset(&s_menu, 0, sizeof s_menu);
    s_menu.games = games;
    s_menu.count = count;
    s_menu.selected = *selected;
    s_menu.page = (float)(s_menu.selected / PAGE);
    s_menu.icon_since = malloc(count * sizeof *s_menu.icon_since);
    if (!s_menu.icon_since) return MENU_FAILED;
    for (uint32_t i = 0; i < count; ++i) s_menu.icon_since[i] = -1.0f;
    const bool drawing = menu_draw_open() && gx_thread_begin_drawing(&callbacks, RENDER_SCALE);
    if (!drawing || !game_art_start(cache, count)) {
        gx_thread_end_drawing();
        free(s_menu.icon_since);
        return MENU_FAILED;
    }
    snprintf(s_menu.view_file, sizeof s_menu.view_file, "%s/view.txt", cache);
    load_view();
    BannerSpan resources = {0};
    uint8_t *data = wii_look_load(&resources);
    s_menu.wii = wii_look_open(resources);
    settings_load(resources);
    if (s_menu.wii) {
        uint32_t font_size = 0;
        uint8_t *font = wii_look_load_font(&font_size);
        WHBLogPrintf("menu: Wii font %s", menu_draw_use_font(font, font_size) ? "loaded" : "not available");
    }
    open_sound(resources);
    free(data);
    s_menu.focus = LOOK_TILE;
    s_menu.page_to = s_menu.selected / PAGE;
    s_menu.pages = (count + PAGE - 1u) / PAGE;
    if (s_menu.pages < FEWEST_PAGES) s_menu.pages = FEWEST_PAGES;
    s_menu.hand_x = MENU_WIDTH / 2.0f;
    s_menu.hand_y = MENU_HEIGHT / 2.0f;
    gxw_init(&s_menu.writer, gx_thread_push, NULL);

    const OSTime began = OSGetTime();
    OSTime last = began, next = began;
    MenuResult result = MENU_CLOSED;
    while (running()) {
        const OSTime now = OSGetTime();
        if (now < next || gx_thread_busy()) {
            OSSleepTicks(OSMicrosecondsToTicks(WAIT_US));
            continue;
        }
        next += (OSTime)OSMicrosecondsToTicks(FRAME_US);
        if (next < now) next = now;
        s_menu.step = fminf((float)OSTicksToMicroseconds(now - last) * 1e-6f, 0.1f);
        s_menu.now += s_menu.step;
        last = now;
        game_art_frame();
        if (!s_menu.starting && handle_input()) {
            s_menu.starting = true;
            s_menu.start_since = s_menu.now;
            sound_archive_effect(s_menu.sounds, SE_START);
        }
        const float starting = s_menu.now - s_menu.start_since;
        if (s_menu.starting && starting > 0.0f && (starting > START_LIMIT || !sound_archive_busy(s_menu.sounds))) {
            result = MENU_PICKED;
            break;
        }
        draw_frame();
        play_sound();
    }
    close_sound();
    *selected = s_menu.selected;
    if (result == MENU_PICKED) gx_thread_end_drawing();
    game_art_stop();
    wii_look_close();
    settings_unload();
    menu_draw_close();
    free(s_menu.icon_since);
    return result;
}
