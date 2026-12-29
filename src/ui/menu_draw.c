// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/menu_draw.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gpu/gx_thread.h"
#include "mem/wii_dirty.h"
#include "mem/wii_memory.h"
#include "ui/font.h"
#include "ui/wii_font.h"

#define ATLAS_EA     0x92F00000u
#define ATLAS_SIZE   1024u
#define ATLAS_BYTES  (ATLAS_SIZE * ATLAS_SIZE)
#define SPRITE       64u
#define GLYPHS_TOP   (SPRITE + 2u)
#define MAX_GLYPHS   1024u
#define MAX_TEXT     256u
#define FORMAT_I8    1u
#define ELLIPSIS     0x2026u
#define PIXELS_X     1.5f
#define PIXELS_Y     2.0f
#define XFB_EA       0x93500000u
#define XFB_STEP     0x000A0000u

enum { SPRITE_INSIDE, SPRITE_OUTSIDE, SPRITE_SOFT, SPRITES };
enum { STATE_UNKNOWN, STATE_PLAIN, STATE_MASK, STATE_IMAGE };

typedef struct {
    uint32_t key;
    uint16_t x, y, w, h;
    float    left, top, advance;
} Glyph;

static struct {
    uint8_t *atlas;
    Glyph    glyphs[MAX_GLYPHS];
    uint32_t count, shelf_x, shelf_y, shelf_h;
    uint32_t state, frame;
    WiiFont *font;
    uint8_t *font_file;
} s_draw;

static uint8_t *texel(uint32_t x, uint32_t y) {
    return s_draw.atlas + y / 4u * ATLAS_SIZE * 4u + x / 8u * 32u + y % 4u * 8u + x % 8u;
}

static void forget_glyphs(void) {
    memset(s_draw.glyphs, 0, sizeof s_draw.glyphs);
    s_draw.count = s_draw.shelf_x = s_draw.shelf_h = 0;
    s_draw.shelf_y = GLYPHS_TOP;
}

static void draw_sprites(void) {
    for (uint32_t y = 0; y < SPRITE; ++y)
        for (uint32_t x = 0; x < SPRITE; ++x) {
            const float dx = SPRITE - 0.5f - (float)x, dy = SPRITE - 0.5f - (float)y;
            const float distance = sqrtf(dx * dx + dy * dy);
            const float inside = fminf(fmaxf((float)SPRITE - 0.5f - distance, 0.0f), 1.0f);
            const float soft = fmaxf(1.0f - distance / (float)SPRITE, 0.0f);
            *texel(SPRITE_INSIDE * (SPRITE + 2u) + x, y) = (uint8_t)(inside * 255.0f);
            *texel(SPRITE_OUTSIDE * (SPRITE + 2u) + x, y) = (uint8_t)((1.0f - inside) * 255.0f);
            *texel(SPRITE_SOFT * (SPRITE + 2u) + x, y) = (uint8_t)(soft * soft * 255.0f);
        }
}

bool menu_draw_open(void) {
    s_draw.atlas = wii_mem_range(ATLAS_EA, ATLAS_BYTES);
    if (!s_draw.atlas || !ui_font()) return false;
    memset(s_draw.atlas, 0, ATLAS_BYTES);
    forget_glyphs();
    draw_sprites();
    wii_dirty_mark(ATLAS_EA, ATLAS_BYTES);
    return true;
}

bool menu_draw_use_font(uint8_t *file, uint32_t size) {
    s_draw.font = file ? wii_font_open((BannerSpan){file, size}) : NULL;
    if (s_draw.font) s_draw.font_file = file;
    else free(file);
    forget_glyphs();
    return s_draw.font != NULL;
}

void menu_draw_close(void) {
    wii_font_close(s_draw.font);
    free(s_draw.font_file);
    s_draw.font = NULL;
    s_draw.font_file = NULL;
    if (!s_draw.atlas) return;
    memset(s_draw.atlas, 0, ATLAS_BYTES);
    wii_dirty_mark(ATLAS_EA, ATLAS_BYTES);
}

void menu_draw_invalidate(void) {
    s_draw.state = STATE_UNKNOWN;
}

void menu_draw_begin(GxWriter *w) {
    if (s_draw.shelf_y > ATLAS_SIZE - 200u || s_draw.count > MAX_GLYPHS * 3u / 4u) forget_glyphs();
    gxw_begin_frame(w, MENU_WIDTH, MENU_HEIGHT);
    menu_draw_invalidate();
}

void menu_draw_end(GxWriter *w, uint32_t background) {
    const uint32_t ea = XFB_EA + (s_draw.frame++ & 1u) * XFB_STEP;
    gxw_end_frame(w, ea, background >> 8);
    gx_thread_set_display(ea, 480, false);
}

void menu_clip(GxWriter *w, MenuRect r) {
    const float left = fminf(fmaxf(r.x, 0.0f), MENU_WIDTH), top = fminf(fmaxf(r.y, 0.0f), MENU_HEIGHT);
    const float right = fminf(fmaxf(r.x + r.w, left), MENU_WIDTH);
    const float bottom = fminf(fmaxf(r.y + r.h, top), MENU_HEIGHT);
    const uint32_t x0 = (uint32_t)(left * 0.75f + 0.5f), x1 = (uint32_t)(right * 0.75f + 0.5f);
    const uint32_t y0 = (uint32_t)(top + 0.5f), y1 = (uint32_t)(bottom + 0.5f);
    gxw_scissor(w, x0, y0, x1 > x0 ? x1 - x0 : 1u, y1 > y0 ? y1 - y0 : 1u);
}

static void use(GxWriter *w, uint32_t state, const GxwTexture *image) {
    static const float identity[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    static const uint8_t white[4] = {255, 255, 255, 255}, straight[4] = {0, 1, 2, 3};
    static const GxwTexture atlas = {.ea = ATLAS_EA, .width = ATLAS_SIZE, .height = ATLAS_SIZE,
                                     .format = FORMAT_I8};
    if (s_draw.state == state && state != STATE_IMAGE) return;
    s_draw.state = state;
    const bool textured = state != STATE_PLAIN;
    gxw_position_matrix(w, identity);
    gxw_channel(w, true, true, white);
    gxw_modes(w, textured, textured, 1, 0);
    if (textured) {
        gxw_texgen(w, 0, false, 4, GXW_IDENTITY);
        gxw_texture(w, 0, state == STATE_MASK ? &atlas : image, 0, 0);
    }
    gxw_tev_swap(w, 0, straight);
    gxw_tev_order(w, 0, textured ? 0 : GXW_NONE, textured ? 0 : GXW_NONE, 4);
    GxwCombiner color = {.in = {15, 15, 15, 10}, .clamp = 1}, alpha = {.in = {7, 7, 7, 5}, .clamp = 1};
    if (state == STATE_IMAGE) color = (GxwCombiner){.in = {15, 8, 10, 15}, .clamp = 1};
    if (textured) alpha = (GxwCombiner){.in = {7, 4, 5, 7}, .clamp = 1};
    gxw_tev_color(w, 0, &color);
    gxw_tev_alpha(w, 0, &alpha, 0, 0);
    gxw_bp(w, 0x10, 0);
    gxw_alpha_compare(w, 7, 0, 0, 7, 0);
    gxw_blend(w, 1, 4, 5, 0);
}

static void quad(GxWriter *w, float x0, float y0, float x1, float y1, float s0, float t0, float s1, float t1,
                 uint32_t color, uint32_t texgens) {
    const uint8_t c[4] = {(uint8_t)(color >> 24), (uint8_t)(color >> 16), (uint8_t)(color >> 8), (uint8_t)color};
    const float corners[4][4] = {{x0, y0, s0, t0}, {x1, y0, s1, t0}, {x1, y1, s1, t1}, {x0, y1, s0, t1}};
    GxwVertex v[4];
    for (uint32_t i = 0; i < 4; ++i) {
        v[i].x = corners[i][0];
        v[i].y = corners[i][1];
        v[i].z = 0.0f;
        memcpy(v[i].color, c, 4);
        v[i].uv[0][0] = corners[i][2];
        v[i].uv[0][1] = corners[i][3];
    }
    gxw_quad(w, v, texgens);
}

void menu_rect(GxWriter *w, MenuRect r, uint32_t color) {
    use(w, STATE_PLAIN, NULL);
    quad(w, r.x, r.y, r.x + r.w, r.y + r.h, 0, 0, 0, 0, color, 0);
}

void menu_image(GxWriter *w, const GxwTexture *image, MenuRect r, uint32_t color) {
    use(w, STATE_IMAGE, image);
    quad(w, r.x, r.y, r.x + r.w, r.y + r.h, 0, 0, 1, 1, color, 1);
}

static void sliced(GxWriter *w, uint32_t sprite, MenuRect r, float radius, uint32_t color, bool corners_only) {
    use(w, STATE_MASK, NULL);
    const float left = (float)(sprite * (SPRITE + 2u)) + 0.5f, scale = 1.0f / (float)ATLAS_SIZE;
    const float s[2] = {left * scale, (left + SPRITE - 1.0f) * scale};
    const float t[2] = {0.5f * scale, (SPRITE - 0.5f) * scale};
    const float x[4] = {r.x, r.x + radius, r.x + r.w - radius, r.x + r.w};
    const float y[4] = {r.y, r.y + radius, r.y + r.h - radius, r.y + r.h};
    static const uint8_t from[4] = {0, 1, 1, 0};
    for (uint32_t row = 0; row < 3; ++row)
        for (uint32_t col = 0; col < 3; ++col) {
            if (corners_only && (row == 1 || col == 1)) continue;
            quad(w, x[col], y[row], x[col + 1], y[row + 1], s[from[col]], t[from[row]], s[from[col + 1]],
                 t[from[row + 1]], color, 1);
        }
}

void menu_panel(GxWriter *w, MenuRect r, float radius, uint32_t color) {
    sliced(w, SPRITE_INSIDE, r, radius, color, false);
}

void menu_round_off(GxWriter *w, MenuRect r, float radius, uint32_t color) {
    sliced(w, SPRITE_OUTSIDE, r, radius, color, true);
}

void menu_glow(GxWriter *w, MenuRect r, float spread, uint32_t color) {
    const MenuRect around = {r.x - spread, r.y - spread, r.w + 2.0f * spread, r.h + 2.0f * spread};
    sliced(w, SPRITE_SOFT, around, 2.0f * spread, color, false);
}

static bool place(const uint8_t *from, int32_t pitch, uint32_t w, uint32_t h, Glyph *g) {
    if (s_draw.shelf_x + w + 1u > ATLAS_SIZE) {
        s_draw.shelf_x = 0;
        s_draw.shelf_y += s_draw.shelf_h + 1u;
        s_draw.shelf_h = 0;
    }
    if (w >= ATLAS_SIZE || s_draw.shelf_y + h + 1u > ATLAS_SIZE) return false;
    for (uint32_t y = 0; y <= h; ++y)
        for (uint32_t x = 0; x <= w; ++x)
            *texel(s_draw.shelf_x + x, s_draw.shelf_y + y) =
                y < h && x < w ? from[(int32_t)y * pitch + (int32_t)x] : 0;
    wii_dirty_mark(ATLAS_EA + s_draw.shelf_y / 4u * ATLAS_SIZE * 4u, (h / 4u + 2u) * ATLAS_SIZE * 4u);
    g->x = (uint16_t)s_draw.shelf_x;
    g->y = (uint16_t)s_draw.shelf_y;
    g->w = (uint16_t)w;
    g->h = (uint16_t)h;
    s_draw.shelf_x += w + 1u;
    if (h > s_draw.shelf_h) s_draw.shelf_h = h;
    return true;
}

static const Glyph *find_glyph(uint32_t c, float size) {
    static const Glyph blank;
    const uint32_t key = (c & 0x1FFFFFu) << 8 | ((uint32_t)size & 0xFFu);
    uint32_t at = key * 2654435761u >> 22;
    while (s_draw.glyphs[at].key && s_draw.glyphs[at].key != key) at = (at + 1u) & (MAX_GLYPHS - 1u);
    Glyph *g = &s_draw.glyphs[at];
    if (g->key) return g;
    if (s_draw.count + 1u >= MAX_GLYPHS) return &blank;

    Glyph made = {.key = key};
    WiiGlyph wii;
    if (s_draw.font && wii_font_glyph(s_draw.font, c, size * PIXELS_X, size * PIXELS_Y, &wii)) {
        if (!place(wii.coverage, (int32_t)wii.width, wii.width, wii.height, &made)) return &blank;
        made.left = wii.left / PIXELS_X;
        made.top = wii.top / PIXELS_Y;
        made.advance = wii.advance / PIXELS_X;
    } else {
        FT_Face face = ui_font();
        FT_Set_Pixel_Sizes(face, (FT_UInt)(size * PIXELS_X + 0.5f), (FT_UInt)(size * PIXELS_Y + 0.5f));
        if (FT_Load_Char(face, c, FT_LOAD_RENDER)) return &blank;
        const FT_GlyphSlot slot = face->glyph;
        if (!place(slot->bitmap.buffer, slot->bitmap.pitch, slot->bitmap.width, slot->bitmap.rows, &made)) return &blank;
        made.left = (float)slot->bitmap_left / PIXELS_X;
        made.top = (float)slot->bitmap_top / PIXELS_Y;
        made.advance = (float)slot->advance.x / 64.0f / PIXELS_X;
    }
    *g = made;
    ++s_draw.count;
    return g;
}

float menu_text_width(const char *text, float size) {
    float width = 0.0f;
    while (*text) width += find_glyph(ui_next_char(&text), size)->advance;
    return width;
}

void menu_text_zoomed(GxWriter *w, float x, float baseline, float size, float zoom, float limit, MenuAlign align,
                      uint32_t color, const char *text) {
    uint32_t chars[MAX_TEXT], count = 0;
    float width = 0.0f;
    while (*text && count < MAX_TEXT - 1u) {
        const uint32_t c = ui_next_char(&text);
        chars[count] = c == '\n' ? ' ' : c;
        width += find_glyph(chars[count++], size)->advance;
    }
    if (width > limit) {
        width += find_glyph(ELLIPSIS, size)->advance;
        while (count && width > limit) width -= find_glyph(chars[--count], size)->advance;
        chars[count++] = ELLIPSIS;
    }
    if (align != TEXT_LEFT) x -= (align == TEXT_CENTER ? width * 0.5f : width) * zoom;

    use(w, STATE_MASK, NULL);
    const float scale = 1.0f / (float)ATLAS_SIZE;
    for (uint32_t i = 0; i < count; ++i) {
        const Glyph *g = find_glyph(chars[i], size);
        if (g->w) {
            float left = x + g->left * zoom, top = baseline - g->top * zoom;
            if (zoom == 1.0f) {
                left = roundf(left * PIXELS_X) / PIXELS_X;
                top = roundf(top * PIXELS_Y) / PIXELS_Y;
            }
            quad(w, left, top, left + g->w * zoom / PIXELS_X, top + g->h * zoom / PIXELS_Y, g->x * scale, g->y * scale,
                 (g->x + g->w) * scale, (g->y + g->h) * scale, color, 1);
        }
        x += g->advance * zoom;
    }
}

void menu_text(GxWriter *w, float x, float baseline, float size, float limit, MenuAlign align, uint32_t color,
               const char *text) {
    menu_text_zoomed(w, x, baseline, size, 1.0f, limit, align, color, text);
}
