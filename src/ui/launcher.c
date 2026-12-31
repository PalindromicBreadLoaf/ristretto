// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/launcher.h"

#include "disc/disc.h"
#include "gpu/gx_thread.h"
#include "gpu/xfb_present.h"
#include "mem/wii_memory.h"
#include "ui/font.h"
#include "ui/menu.h"

#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <vpad/input.h>
#include <whb/log.h>

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define WIDTH      640u
#define HEIGHT     480u
#define MARGIN     40u
#define ROW_HEIGHT 32u
#define ROWS_TOP   92u
#define ROWS       10u
#define MAX_GAMES  256u
#define FRAME_MS   16u
#define REPEAT_DELAY_MS 400u
#define REPEAT_MS       90u
#define STICK_PUSHED    0.5f

#define LAST_GAME_FILE "/wiiu/apps/ristretto/last-game.txt"

enum { BLACK = 0x000000, BACKGROUND = 0x14161C, BAR = 0x2F4A7A, WHITE = 0xF2F2F2, GREY = 0x9AA0AC };

static MenuGame s_games[MAX_GAMES];
static uint32_t s_count;
static uint8_t *s_pixels;    // RGBA

static bool ui_open(void) {
    if (!s_pixels) s_pixels = malloc(WIDTH * HEIGHT * 4u);
    return s_pixels && ui_font();
}

static void fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    for (uint32_t row = y; row < y + h && row < HEIGHT; ++row)
        for (uint32_t col = x; col < x + w && col < WIDTH; ++col) {
            uint8_t *p = s_pixels + (row * WIDTH + col) * 4u;
            p[0] = (uint8_t)(color >> 16);
            p[1] = (uint8_t)(color >> 8);
            p[2] = (uint8_t)color;
            p[3] = 0xFF;
        }
}

static void draw_text(uint32_t x, uint32_t baseline, uint32_t size, uint32_t color, const char *text) {
    FT_Face face = ui_font();
    FT_Set_Pixel_Sizes(face, 0, size);
    int32_t pen = (int32_t)x;
    while (*text && pen < (int32_t)(WIDTH - MARGIN)) {
        if (FT_Load_Char(face, ui_next_char(&text), FT_LOAD_RENDER)) continue;
        const FT_GlyphSlot glyph = face->glyph;
        const FT_Bitmap *bitmap = &glyph->bitmap;
        for (uint32_t row = 0; row < bitmap->rows; ++row)
            for (uint32_t col = 0; col < bitmap->width; ++col) {
                const int32_t px = pen + glyph->bitmap_left + (int32_t)col;
                const int32_t py = (int32_t)baseline - glyph->bitmap_top + (int32_t)row;
                if (px < 0 || py < 0 || px >= (int32_t)WIDTH || py >= (int32_t)HEIGHT) continue;
                const int32_t alpha = bitmap->buffer[(int32_t)row * bitmap->pitch + (int32_t)col];
                uint8_t *p = s_pixels + ((uint32_t)py * WIDTH + (uint32_t)px) * 4u;
                for (uint32_t i = 0; i < 3; ++i) {
                    const int32_t want = (int32_t)(color >> (16u - 8u * i) & 0xFFu);
                    p[i] = (uint8_t)(p[i] + (want - p[i]) * alpha / 255);
                }
            }
        pen += (int32_t)(glyph->advance.x >> 6);
    }
}

static void show(void) {
    uint8_t *xfb = wii_mem_range(LAUNCHER_XFB_EA, WIDTH * HEIGHT * 2u);
    if (!xfb) return;
    xfb_rgba_to_yuv422(s_pixels, WIDTH, HEIGHT, WIDTH * 4u, xfb, WIDTH * 2u);
    gx_thread_set_display(LAUNCHER_XFB_EA, HEIGHT, false);
}

void launcher_failure(const char *title, const char *detail) {
    WHBLogPrintf("launcher: %s. %s", title, detail);
    if (!ui_open()) return;
    fill(0, 0, WIDTH, HEIGHT, BACKGROUND);
    draw_text(MARGIN, 230, 26, WHITE, title);
    draw_text(MARGIN, 264, 16, GREY, detail);
    draw_text(MARGIN, HEIGHT - 32u, 15, GREY, "Press HOME to close Ristretto.");
    gx_thread_set_narrow(false);
    show();
}

static void show_black(void) {
    if (!ui_open()) return;
    fill(0, 0, WIDTH, HEIGHT, BLACK);
    show();
}

static void draw_list(uint32_t selected, uint32_t top) {
    char line[96];
    fill(0, 0, WIDTH, HEIGHT, BACKGROUND);
    draw_text(MARGIN, 58, 28, WHITE, "Ristretto");
    snprintf(line, sizeof line, "%u / %u", (unsigned)(selected + 1u), (unsigned)s_count);
    draw_text(WIDTH - MARGIN - 70u, 58, 16, GREY, line);
    for (uint32_t i = 0; i < ROWS && top + i < s_count; ++i) {
        const DiscSummary *disc = &s_games[top + i].disc;
        const bool on = top + i == selected;
        const uint32_t y = ROWS_TOP + i * ROW_HEIGHT;
        if (on) fill(MARGIN - 12u, y, WIDTH - 2u * MARGIN + 24u, ROW_HEIGHT, BAR);
        draw_text(MARGIN, y + 22u, 18, on ? WHITE : GREY, disc->title);
    }
    snprintf(line, sizeof line, "%s   A: start   HOME: quit", s_games[selected].disc.game_id);
    draw_text(MARGIN, HEIGHT - 32u, 15, GREY, line);
    show();
}

static bool has_extension(const char *name, const char *extension) {
    const size_t len = strlen(name), want = strlen(extension);
    return len > want && strcasecmp(name + len - want, extension) == 0;
}

static void scan(const char *folder, uint32_t depth) {
    DIR *dir = opendir(folder);
    if (!dir) return;
    for (struct dirent *e; (e = readdir(dir)) && s_count < MAX_GAMES;) {
        if (e->d_name[0] == '.') continue;
        MenuGame *game = &s_games[s_count];
        const int len = snprintf(game->path, sizeof game->path, "%s/%s", folder, e->d_name);
        if (len < 0 || (size_t)len >= sizeof game->path) continue;
        if (has_extension(e->d_name, ".wbfs") || has_extension(e->d_name, ".iso")) {
            if (disc_summarise(game->path, &game->disc)) ++s_count;
            else WHBLogPrintf("launcher: %s is not a Wii disc", game->path);
        } else if (depth && e->d_type == DT_DIR) {
            char inner[sizeof game->path];
            memcpy(inner, game->path, sizeof inner);
            scan(inner, depth - 1u);
        }
    }
    closedir(dir);
}

static int by_title(const void *a, const void *b) {
    return strcasecmp(((const MenuGame *)a)->disc.title, ((const MenuGame *)b)->disc.title);
}

static uint32_t last_game(const char *file) {
    char path[256] = {0};
    FILE *f = fopen(file, "r");
    if (!f) return 0;
    if (!fgets(path, sizeof path, f)) path[0] = 0;
    fclose(f);
    for (uint32_t i = 0; i < s_count; ++i)
        if (strcmp(s_games[i].path, path) == 0) return i;
    return 0;
}

static void remember_game(const char *file, const char *path) {
    FILE *f = fopen(file, "w");
    if (!f) return;
    fputs(path, f);
    fclose(f);
}

static int32_t read_move(const VPADStatus *pad) {
    static int32_t held;
    static OSTime next;
    int32_t move = 0;
    if ((pad->hold & VPAD_BUTTON_UP) || pad->leftStick.y > STICK_PUSHED) move = -1;
    if ((pad->hold & VPAD_BUTTON_DOWN) || pad->leftStick.y < -STICK_PUSHED) move = 1;
    const OSTime now = OSGetTime();
    if (move && move == held && now < next) return 0;
    next = now + (OSTime)OSMillisecondsToTicks(move == held ? REPEAT_MS : REPEAT_DELAY_MS);
    held = move;
    return move;
}

static LauncherResult start_game(const char *last, uint32_t selected, char *path, size_t path_size) {
    const MenuGame *game = &s_games[selected];
    snprintf(path, path_size, "%s", game->path);
    remember_game(last, path);
    WHBLogPrintf("launcher: starting %s (%s)", game->disc.title, path);
    show_black();
    return LAUNCHER_PICKED;
}

LauncherResult launcher_run(const char *sd, bool (*running)(void), char *path, size_t path_size) {
    char folder[256], last[256];
    if (!ui_open()) WHBLogPrint("launcher: no system font");
    s_count = 0;
    snprintf(folder, sizeof folder, "%s/wiiu/apps/ristretto", sd);
    scan(folder, 0);
    snprintf(folder, sizeof folder, "%s/wbfs", sd);
    scan(folder, 1);
    WHBLogPrintf("launcher: %u games", (unsigned)s_count);
    if (s_count == 0 || !ui_font()) return LAUNCHER_NO_GAMES;
    qsort(s_games, s_count, sizeof *s_games, by_title);

    snprintf(last, sizeof last, "%s" LAST_GAME_FILE, sd);
    uint32_t selected = last_game(last), top = 0;
    snprintf(folder, sizeof folder, "%s/wiiu/apps/ristretto/cache", sd);
    switch (menu_run(s_games, s_count, folder, running, &selected)) {
    case MENU_PICKED: return start_game(last, selected, path, path_size);
    case MENU_CLOSED: return LAUNCHER_CLOSED;
    case MENU_FAILED: WHBLogPrint("launcher: failed to init graphics"); break;
    }
    bool redraw = true;
    while (running()) {
        if (redraw) {
            if (selected < top) top = selected;
            if (selected >= top + ROWS) top = selected - ROWS + 1u;
            draw_list(selected, top);
            redraw = false;
        }
        VPADStatus pad;
        VPADReadError error;
        if (VPADRead(VPAD_CHAN_0, &pad, 1, &error) > 0 && error == VPAD_READ_SUCCESS) {
            if (pad.trigger & VPAD_BUTTON_A) {
                return start_game(last, selected, path, path_size);
            }
            const int32_t move = read_move(&pad);
            if (move) {
                selected = (selected + s_count + (uint32_t)move) % s_count;
                redraw = true;
            }
        }
        OSSleepTicks(OSMillisecondsToTicks(FRAME_MS));
    }
    return LAUNCHER_CLOSED;
}
