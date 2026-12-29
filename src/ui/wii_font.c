// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/wii_font.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define FONT_MAGIC  0x52464E41u    // "RFNA"
#define GLYPHS_TAG  0x54474C50u    // "TGLP"
#define WIDTHS_TAG  0x43574448u    // "CWDH"
#define MAP_TAG     0x434D4150u    // "CMAP"
#define MAX_SHEETS  256u
#define MAX_MAPS    64u
#define PACKED      0x8000u
#define FORMAT_I4   0u
#define CELL_LIMIT  64u
#define NO_GLYPH    0xFFFFu
#define NATURAL     31.5f

enum { MAP_RANGE, MAP_TABLE, MAP_PAIRS };

struct WiiFont {
    BannerSpan file, widths, maps[MAX_MAPS];
    uint32_t map_count, first_width;
    uint32_t cell_w, cell_h, baseline;
    uint32_t sheet_size, sheet_count, columns, rows, sheet_w, sheet_h;
    BannerSpan packed[MAX_SHEETS];
    uint8_t *sheets[MAX_SHEETS];
    bool     bad[MAX_SHEETS];
    uint8_t  coverage[WII_FONT_SIDE * WII_FONT_SIDE];
};

static uint32_t be16(const uint8_t *p) {
    return (uint32_t)p[0] << 8 | p[1];
}

static uint32_t be32(const uint8_t *p) {
    return be16(p) << 16 | be16(p + 2);
}

static const uint8_t *bytes(BannerSpan s, uint64_t at, uint32_t len) {
    return at <= s.size && len <= s.size - at ? s.data + at : NULL;
}

static bool unpack_huffman(BannerSpan in, uint8_t *out, uint32_t want) {
    if (in.size < 6u || in.data[0] != 0x28u) return false;
    const uint32_t base = 4, root = base + 1u, tree_end = base + ((uint32_t)in.data[base] + 1u) * 2u;
    uint32_t node = root, done = 0;
    for (uint32_t at = tree_end; done < want; at += 4u) {
        const uint8_t *p = bytes(in, at, 4);
        if (!p) return false;
        const uint32_t word = (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
        for (uint32_t bit = 32; bit-- && done < want;) {
            const uint32_t right = word >> bit & 1u, value = in.data[node];
            node = (node & ~1u) + ((value & 0x3Fu) + 1u) * 2u + right;
            if (node >= tree_end || node >= in.size) return false;
            if (value & (right ? 0x40u : 0x80u)) {
                out[done++] = in.data[node];
                node = root;
            }
        }
    }
    return true;
}

static bool read_glyphs(WiiFont *f, BannerSpan body) {
    const uint8_t *g = bytes(body, 0, 24);
    if (!g) return false;
    f->cell_w = g[0];
    f->cell_h = g[1];
    f->baseline = g[2];
    f->sheet_size = be32(g + 4);
    f->sheet_count = be16(g + 8);
    f->columns = be16(g + 12);
    f->rows = be16(g + 14);
    f->sheet_w = be16(g + 16);
    f->sheet_h = be16(g + 18);
    // TODO: other formats of sheets.
    if (be16(g + 10) != (PACKED | FORMAT_I4) || f->sheet_count == 0 || f->sheet_count > MAX_SHEETS ||
        f->cell_w == 0 || f->cell_h == 0 || f->cell_w > CELL_LIMIT || f->cell_h > CELL_LIMIT || f->columns == 0 ||
        f->rows == 0 || f->columns * (f->cell_w + 1u) + 1u > f->sheet_w + 1u ||
        f->rows * (f->cell_h + 1u) + 1u > f->sheet_h + 1u || (f->sheet_w | f->sheet_h) & 7u || f->sheet_w > 1024u ||
        f->sheet_h > 1024u || f->sheet_size != f->sheet_w * f->sheet_h / 2u)
        return false;
    uint64_t at = be32(g + 20);
    for (uint32_t i = 0; i < f->sheet_count; ++i) {
        const uint8_t *size = bytes(f->file, at, 4);
        const uint8_t *data = size ? bytes(f->file, at + 4u, be32(size)) : NULL;
        if (!data) return false;
        f->packed[i] = (BannerSpan){data, be32(size)};
        at += 4u + (uint64_t)be32(size);
    }
    return true;
}

WiiFont *wii_font_open(BannerSpan file) {
    const uint8_t *head = bytes(file, 0, 16);
    WiiFont *f = head && be32(head) == FONT_MAGIC ? calloc(1, sizeof *f) : NULL;
    if (!f) return NULL;
    f->file = file;
    bool glyphs = false;
    uint64_t at = be16(head + 12);
    for (uint32_t left = be16(head + 14); left; --left) {
        const uint8_t *block = bytes(file, at, 8);
        const uint32_t size = block ? be32(block + 4) : 0;
        if (size < 8u || !bytes(file, at, size)) break;
        const BannerSpan body = {block + 8, size - 8u};
        switch (be32(block)) {
        case GLYPHS_TAG: glyphs = read_glyphs(f, body); break;
        case WIDTHS_TAG:
            if (body.size < 8u || f->widths.data) break;
            f->first_width = be16(body.data);
            f->widths = (BannerSpan){body.data + 8, body.size - 8u};
            break;
        case MAP_TAG:
            if (body.size >= 12u && f->map_count < MAX_MAPS) f->maps[f->map_count++] = body;
            break;
        default: break;
        }
        at += size;
    }
    if (glyphs && f->widths.data && f->map_count) return f;
    wii_font_close(f);
    return NULL;
}

void wii_font_close(WiiFont *f) {
    if (!f) return;
    for (uint32_t i = 0; i < MAX_SHEETS; ++i) free(f->sheets[i]);
    free(f);
}

static uint32_t find(const WiiFont *f, uint32_t c) {
    for (uint32_t i = 0; i < f->map_count; ++i) {
        const BannerSpan m = f->maps[i];
        const uint32_t first = be16(m.data), last = be16(m.data + 2), kind = be16(m.data + 4);
        if (c < first || c > last) continue;
        const uint8_t *p = bytes(m, kind == MAP_TABLE ? 12u + 2u * (uint64_t)(c - first) : 12u, 2);
        if (!p) continue;
        uint32_t glyph = NO_GLYPH;
        if (kind == MAP_RANGE) glyph = be16(p) + c - first;
        if (kind == MAP_TABLE) glyph = be16(p);
        for (uint32_t pair = 0; kind == MAP_PAIRS && pair < be16(p) && glyph == NO_GLYPH; ++pair) {
            const uint8_t *q = bytes(m, 14u + 4u * (uint64_t)pair, 4);
            if (!q) break;
            if (be16(q) == c) glyph = be16(q + 2);
        }
        if (glyph < NO_GLYPH) return glyph;
    }
    return NO_GLYPH;
}

static const uint8_t *open_sheet(WiiFont *f, uint32_t i) {
    if (i >= f->sheet_count || f->bad[i]) return NULL;
    if (f->sheets[i]) return f->sheets[i];
    f->sheets[i] = malloc(f->sheet_size);
    if (f->sheets[i] && unpack_huffman(f->packed[i], f->sheets[i], f->sheet_size)) return f->sheets[i];
    free(f->sheets[i]);
    f->sheets[i] = NULL;
    f->bad[i] = true;
    return NULL;
}

static float cubic(float x) {
    x = fabsf(x);
    if (x < 1.0f) return (1.5f * x - 2.5f) * x * x + 1.0f;
    return x < 2.0f ? ((-0.5f * x + 2.5f) * x - 4.0f) * x + 2.0f : 0.0f;
}

static void resample(const float *in, uint32_t from, uint32_t in_step, float *out, uint32_t to, uint32_t out_step,
                     float scale) {
    const float wide = scale < 1.0f ? 1.0f / scale : 1.0f;
    for (uint32_t i = 0; i < to; ++i) {
        const float middle = ((float)i + 0.5f) / scale - 0.5f;
        float sum = 0.0f, weights = 0.0f;
        for (int32_t k = (int32_t)ceilf(middle - 2.0f * wide); (float)k <= middle + 2.0f * wide; ++k) {
            const float weight = cubic(((float)k - middle) / wide);
            weights += weight;
            if (k >= 0 && k < (int32_t)from) sum += weight * in[(uint32_t)k * in_step];
        }
        out[i * out_step] = weights > 0.0f ? sum / weights : 0.0f;
    }
}

bool wii_font_glyph(WiiFont *f, uint32_t c, float size_x, float size_y, WiiGlyph *out) {
    const uint32_t glyph = find(f, c), per_sheet = f->columns * f->rows;
    if (glyph == NO_GLYPH || glyph < f->first_width) return false;
    const uint8_t *width = bytes(f->widths, 3u * (uint64_t)(glyph - f->first_width), 3);
    const uint8_t *sheet = open_sheet(f, glyph / per_sheet);
    if (!width || !sheet) return false;
    const float scale_x = size_x / NATURAL, scale_y = size_y / NATURAL;
    const uint32_t from_w = width[1] < f->cell_w ? width[1] : f->cell_w, from_h = f->cell_h;
    const uint32_t w = (uint32_t)ceilf((float)from_w * scale_x), h = (uint32_t)ceilf((float)from_h * scale_y);
    if (!(scale_x > 0.05f && scale_y > 0.05f) || w > WII_FONT_SIDE || h > WII_FONT_SIDE) return false;

    static float cell[CELL_LIMIT * CELL_LIMIT], part[WII_FONT_SIDE * CELL_LIMIT], column[WII_FONT_SIDE];
    const uint32_t x0 = glyph % per_sheet % f->columns * (f->cell_w + 1u) + 1u;
    const uint32_t y0 = glyph % per_sheet / f->columns * (f->cell_h + 1u) + 1u;
    for (uint32_t y = 0; y < from_h; ++y)
        for (uint32_t x = 0; x < from_w; ++x) {
            const uint32_t sx = x0 + x, sy = y0 + y;
            float *to = &cell[y * from_w + x];
            *to = 0.0f;
            if (sx >= f->sheet_w || sy >= f->sheet_h) continue;
            const uint8_t pair = sheet[sy / 8u * f->sheet_w * 4u + sx / 8u * 32u + sy % 8u * 4u + sx % 8u / 2u];
            *to = (float)(sx & 1u ? pair & 15u : pair >> 4) / 15.0f;
        }
    for (uint32_t y = 0; y < from_h; ++y) resample(cell + y * from_w, from_w, 1, part + y * w, w, 1, scale_x);

    const float steep = fmaxf(sqrtf(scale_x * scale_y), 1.0f);
    uint32_t top = h, bottom = 0;
    for (uint32_t x = 0; x < w; ++x) {
        resample(part + x, from_h, w, column, h, 1, scale_y);
        for (uint32_t y = 0; y < h; ++y) {
            const float value = fminf(fmaxf((column[y] - 0.5f) * steep + 0.5f, 0.0f), 1.0f);
            f->coverage[y * w + x] = (uint8_t)(value * 255.0f + 0.5f);
            if (f->coverage[y * w + x] == 0) continue;
            if (y < top) top = y;
            if (y >= bottom) bottom = y + 1u;
        }
    }
    const bool empty = bottom <= top;
    *out = (WiiGlyph){.width = empty ? 0 : w, .height = empty ? 0 : bottom - top,
                      .left = (float)(int8_t)width[0] * scale_x, .top = (float)f->baseline * scale_y - (float)top,
                      .advance = (float)width[2] * scale_x, .coverage = f->coverage + top * w};
    return true;
}
