// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/picture.h"

#include <png.h>
#include <stdlib.h>
#include <string.h>

#define SIDE_LIMIT 2048u
#define CODES      4096u
#define NO_CODE    CODES

typedef struct {
    BannerSpan file;
    uint32_t   at, block;
    uint32_t   bits, count;
} GifBits;

static bool gif_code(GifBits *b, uint32_t width, uint32_t *code) {
    while (b->count < width) {
        if (b->block == 0) {
            if (b->at >= b->file.size) return false;
            b->block = b->file.data[b->at++];
            if (b->block == 0) return false;
        }
        if (b->at >= b->file.size) return false;
        b->bits |= (uint32_t)b->file.data[b->at++] << b->count;
        b->count += 8u;
        --b->block;
    }
    *code = b->bits & ((1u << width) - 1u);
    b->bits >>= width;
    b->count -= width;
    return true;
}

// Fills `out` with palette entries.
static bool gif_pixels(GifBits *b, uint32_t root, uint8_t *out, uint32_t size) {
    static const uint32_t kMaxWidth = 12;
    uint16_t *before = malloc(CODES * sizeof *before);
    uint8_t *last = malloc(CODES), *text = malloc(CODES + 1u);
    const uint32_t clear = 1u << root, end = clear + 1u;
    uint32_t next = end + 1u, width = root + 1u, previous = NO_CODE, first = 0, done = 0, code = 0;
    bool ok = before && last && text;
    while (ok && done < size) {
        if (!gif_code(b, width, &code) || code == end) break;
        if (code == clear) {
            next = end + 1u;
            width = root + 1u;
            previous = NO_CODE;
            continue;
        }
        if (previous == NO_CODE ? code >= clear : code > next || (code == next && next >= CODES)) {
            ok = false;
            break;
        }
        uint32_t len = 0, walk = code;
        if (code == next) {
            text[len++] = (uint8_t)first;
            walk = previous;
        }
        for (; walk > end; walk = before[walk]) text[len++] = last[walk];
        first = walk;
        text[len++] = (uint8_t)walk;
        if (previous != NO_CODE && next < CODES) {
            before[next] = (uint16_t)previous;
            last[next++] = (uint8_t)first;
            if (next == 1u << width && width < kMaxWidth) ++width;
        }
        previous = code;
        while (len && done < size) out[done++] = text[--len];
    }
    free(before);
    free(last);
    free(text);
    return ok && done == size;
}

static uint8_t *decode_gif(BannerSpan f, uint32_t *width, uint32_t *height) {
    if (f.size < 13u) return NULL;
    uint32_t at = 13, colors = 0, transparent = 256;
    const uint8_t *palette = NULL;
    if (f.data[10] & 0x80u) {
        colors = 2u << (f.data[10] & 7u);
        palette = f.data + at;
        at += colors * 3u;
    }
    while (at < f.size && f.data[at] == 0x21u) {
        if (f.size - at >= 8u && f.data[at + 1] == 0xF9u && (f.data[at + 3] & 1u)) transparent = f.data[at + 6];
        at += 2;
        while (at < f.size && f.data[at]) at += f.data[at] + 1u;
        ++at;
    }
    if (at >= f.size || f.size - at < 11u || f.data[at] != 0x2Cu) return NULL;
    const uint8_t *d = f.data + at;
    const uint32_t w = d[5] | (uint32_t)d[6] << 8, h = d[7] | (uint32_t)d[8] << 8;
    const bool interlaced = d[9] & 0x40u;
    at += 10;
    if (d[9] & 0x80u) {
        colors = 2u << (d[9] & 7u);
        palette = f.data + at;
        at += colors * 3u;
    }
    if (!palette || at >= f.size || w == 0 || h == 0 || w > SIDE_LIMIT || h > SIDE_LIMIT || f.data[at] < 2u ||
        f.data[at] > 8u || interlaced)
        return NULL;
    GifBits bits = {.file = f, .at = at + 1u};
    uint8_t *out = malloc(w * h * 4u);
    uint8_t *indices = out ? out + w * h * 3u : NULL;
    if (!out || !gif_pixels(&bits, f.data[at], indices, w * h)) {
        free(out);
        return NULL;
    }
    for (uint32_t i = 0; i < w * h; ++i) {
        const uint32_t index = indices[i];
        const uint8_t *c = index < colors ? palette + index * 3u : palette;
        const uint8_t pixel[4] = {c[0], c[1], c[2], index == transparent ? 0 : 255};
        memcpy(out + i * 4u, pixel, 4);
    }
    *width = w;
    *height = h;
    return out;
}

static uint8_t *decode_png(BannerSpan file, uint32_t *width, uint32_t *height) {
    png_image image = {.version = PNG_IMAGE_VERSION};
    uint8_t *out = NULL;
    if (png_image_begin_read_from_memory(&image, file.data, file.size) && image.width <= SIDE_LIMIT &&
        image.height <= SIDE_LIMIT) {
        image.format = PNG_FORMAT_RGBA;
        out = malloc(PNG_IMAGE_SIZE(image));
        if (out && !png_image_finish_read(&image, NULL, out, 0, NULL)) {
            free(out);
            out = NULL;
        }
    }
    png_image_free(&image);
    *width = image.width;
    *height = image.height;
    return out;
}

uint8_t *picture_decode(BannerSpan file, uint32_t *width, uint32_t *height) {
    if (file.size > 6u && memcmp(file.data, "GIF8", 4) == 0) return decode_gif(file, width, height);
    return decode_png(file, width, height);
}

bool picture_selftest(void) {
    static const uint8_t gif[] = {
        'G', 'I', 'F', '8', '9', 'a', 3, 0, 2, 0, 0x80, 0, 0, 255, 0, 0, 9, 9, 9,
        0x21, 0xF9, 4, 1, 0, 0, 1, 0, 0x2C, 0, 0, 0, 0, 3, 0, 2, 0, 0, 2, 3, 0x44, 0x6C, 0x05, 0, 0x3B,
    };
    uint32_t w = 0, h = 0;
    uint8_t *out = picture_decode((BannerSpan){gif, sizeof gif}, &w, &h);
    bool ok = out && w == 3 && h == 2;
    for (uint32_t i = 0; ok && i < 6; ++i) ok = out[i * 4u + 3u] == (i & 1u ? 0 : 255) && out[i * 4u] == (i & 1u ? 9 : 255);
    free(out);
    return ok && !picture_decode((BannerSpan){gif, 38}, &w, &h);
}
