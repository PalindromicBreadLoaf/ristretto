// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/banner_archive.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define IMET_MAGIC   0x494D4554u
#define IMET_AT      0x40u
#define IMET_NAMES   0x5Cu
#define IMET_SIZE    0x600u
#define IMD5_MAGIC   0x494D4435u
#define IMD5_SIZE    0x20u
#define LZ77_MAGIC   0x4C5A3737u
#define LZ77_PLAIN   0x10u
#define ASH_MAGIC    0x415348u
#define ASH_HEADER   12u
#define U8_MAGIC     0x55AA382Du
#define U8_NODE      12u
#define UNPACK_LIMIT (16u * 1024u * 1024u)
#define ENGLISH      1u

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static bool find(BannerSpan archive, const char *path, bool any_folder, BannerSpan *out) {
    if (archive.size < 0x20u || be32(archive.data) != U8_MAGIC) return false;
    const uint32_t root = be32(archive.data + 4);
    if (root > archive.size - U8_NODE) return false;
    const uint8_t *nodes = archive.data + root;
    const uint32_t room = archive.size - root, count = be32(nodes + 8);
    if (count == 0 || count > room / U8_NODE) return false;
    const char *names = (const char *)nodes + count * U8_NODE;
    const uint32_t names_size = room - count * U8_NODE;

    uint32_t i = 1, end = count;
    while (i < end) {
        const uint8_t *node = nodes + i * U8_NODE;
        const uint32_t name_at = be32(node) & 0x00FFFFFFu, value = be32(node + 8);
        const char *slash = strchr(path, '/');
        const uint32_t len = slash ? (uint32_t)(slash - path) : (uint32_t)strlen(path);
        const bool folder = node[0] != 0;
        const bool match = name_at < names_size && len < names_size - name_at &&
                           strncasecmp(names + name_at, path, len) == 0 && names[name_at + len] == 0;
        if (folder && (value <= i || value > end)) return false;
        if (match && folder && slash) {
            path = slash + 1;
            end = value;
            ++i;
        } else if (match && !folder && !slash) {
            const uint32_t at = be32(node + 4);
            if (at > archive.size || value > archive.size - at) return false;
            *out = (BannerSpan){archive.data + at, value};
            return true;
        } else {
            i = folder && !any_folder ? value : i + 1u;
        }
    }
    return false;
}

bool banner_u8_find(BannerSpan archive, const char *path, BannerSpan *out) {
    return find(archive, path, false, out);
}

bool banner_u8_find_name(BannerSpan archive, const char *name, BannerSpan *out) {
    return find(archive, name, true, out);
}

static bool has_imet(BannerSpan opening) {
    return opening.size > IMET_SIZE && be32(opening.data + IMET_AT) == IMET_MAGIC;
}

bool banner_open(BannerSpan opening, BannerSpan *archive) {
    if (!has_imet(opening)) return false;
    *archive = (BannerSpan){opening.data + IMET_SIZE, opening.size - IMET_SIZE};
    return true;
}

static uint32_t put_utf8(char *out, uint32_t c) {
    if (c < 0x80u) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800u) {
        out[0] = (char)(0xC0u | c >> 6);
        out[1] = (char)(0x80u | (c & 0x3Fu));
        return 2;
    }
    out[0] = (char)(0xE0u | c >> 12);
    out[1] = (char)(0x80u | (c >> 6 & 0x3Fu));
    out[2] = (char)(0x80u | (c & 0x3Fu));
    return 3;
}

bool banner_title(BannerSpan opening, uint32_t language, char *out, uint32_t out_size) {
    if (!has_imet(opening) || out_size == 0) return false;
    const uint8_t *names = opening.data + IMET_NAMES;
    if (language >= BANNER_LANGUAGES) language = ENGLISH;
    const uint8_t *name = names + language * BANNER_NAME_CHARS * 2u;
    if (name[0] == 0 && name[1] == 0) name = names + ENGLISH * BANNER_NAME_CHARS * 2u;

    uint32_t used = 0;
    for (uint32_t line = 0; line < 2; ++line) {
        for (uint32_t i = 0; i < BANNER_NAME_CHARS / 2u && used + 4u < out_size; ++i) {
            const uint8_t *p = name + (line * (BANNER_NAME_CHARS / 2u) + i) * 2u;
            const uint32_t c = (uint32_t)p[0] << 8 | p[1];
            if (c == 0) break;
            if (line && i == 0 && used) out[used++] = '\n';
            used += put_utf8(out + used, c);
        }
    }
    out[used] = 0;
    return used != 0;
}

static uint8_t *unpack_lz77(BannerSpan in, uint32_t *size) {
    if (in.size < 4u || in.data[0] != LZ77_PLAIN) return NULL;
    const uint32_t want = (uint32_t)in.data[1] | (uint32_t)in.data[2] << 8 | (uint32_t)in.data[3] << 16;
    if (want == 0 || want > UNPACK_LIMIT) return NULL;
    uint8_t *out = malloc(want);
    if (!out) return NULL;

    uint32_t at = 4, done = 0;
    while (done < want) {
        if (at >= in.size) goto damaged;
        uint32_t flags = in.data[at++];
        for (uint32_t bit = 0; bit < 8 && done < want; ++bit, flags <<= 1) {
            if (!(flags & 0x80u)) {
                if (at >= in.size) goto damaged;
                out[done++] = in.data[at++];
                continue;
            }
            if (in.size - at < 2u) goto damaged;
            uint32_t len = (in.data[at] >> 4) + 3u;
            const uint32_t back = ((in.data[at] & 0xFu) << 8 | in.data[at + 1]) + 1u;
            at += 2;
            if (back > done) goto damaged;
            for (; len && done < want; --len, ++done) out[done] = out[done - back];
        }
    }
    *size = want;
    return out;

damaged:
    free(out);
    return NULL;
}

typedef struct {
    BannerSpan in;
    uint32_t   at;
    bool       ended;
} AshBits;

typedef struct {
    uint32_t root, leaves;
    uint16_t child[2][1u << 12];
} AshTree;

static uint32_t ash_bits(AshBits *b, uint32_t count) {
    uint32_t value = 0;
    for (; count; --count, ++b->at) {
        if (b->at / 8u >= b->in.size) {
            b->ended = true;
            return 0;
        }
        value = value << 1 | (b->in.data[b->at / 8u] >> (7u - b->at % 8u) & 1u);
    }
    return value;
}

static bool ash_read_tree(AshBits *b, AshTree *tree, uint32_t width) {
    uint16_t open[1u << 11];
    uint32_t depth = 0, next = 1u << width;
    tree->leaves = next;
    for (;;) {
        if (ash_bits(b, 1)) {
            if (next >= 2u << width || depth >= sizeof open / sizeof open[0]) return false;
            open[depth++] = (uint16_t)next;
            tree->child[0][next++] = 0xFFFFu;
            continue;
        }
        uint32_t value = ash_bits(b, width);
        if (b->ended) return false;
        while (depth && tree->child[0][open[depth - 1u]] != 0xFFFFu) {
            const uint32_t node = open[--depth];
            tree->child[1][node] = (uint16_t)value;
            value = node;
        }
        if (depth == 0) {
            tree->root = value;
            return true;
        }
        tree->child[0][open[depth - 1u]] = (uint16_t)value;
    }
}

static uint32_t ash_symbol(AshBits *b, const AshTree *tree) {
    uint32_t value = tree->root;
    while (value >= tree->leaves && !b->ended) value = tree->child[ash_bits(b, 1)][value];
    return value;
}

static uint8_t *unpack_ash(BannerSpan in, uint32_t *size) {
    if (in.size < ASH_HEADER) return NULL;
    const uint32_t want = be32(in.data + 4) & 0x00FFFFFFu, second = be32(in.data + 8);
    if (want == 0 || want > UNPACK_LIMIT || second < ASH_HEADER || second > in.size) return NULL;
    uint8_t *out = malloc(want);
    AshTree *trees = malloc(2u * sizeof *trees);
    AshBits bytes = {.in = {in.data + ASH_HEADER, in.size - ASH_HEADER}};
    AshBits distances = {.in = {in.data + second, in.size - second}};
    bool ok = out && trees && ash_read_tree(&bytes, &trees[0], 9) && ash_read_tree(&distances, &trees[1], 11);
    for (uint32_t done = 0; ok && done < want;) {
        const uint32_t symbol = ash_symbol(&bytes, &trees[0]);
        if (symbol < 0x100u) {
            out[done++] = (uint8_t)symbol;
        } else {
            const uint32_t back = ash_symbol(&distances, &trees[1]) + 1u;
            ok = back <= done;
            for (uint32_t len = symbol - 0xFDu; ok && len && done < want; --len, ++done) out[done] = out[done - back];
        }
        ok = ok && !bytes.ended && !distances.ended;
    }
    free(trees);
    if (!ok) {
        free(out);
        return NULL;
    }
    *size = want;
    return out;
}

uint8_t *banner_unpack(BannerSpan member, uint32_t *size) {
    if (member.size > IMD5_SIZE && be32(member.data) == IMD5_MAGIC) {
        member.data += IMD5_SIZE;
        member.size -= IMD5_SIZE;
    }
    if (member.size > 8u && be32(member.data) == LZ77_MAGIC)
        return unpack_lz77((BannerSpan){member.data + 4, member.size - 4u}, size);
    if (member.size > ASH_HEADER && be32(member.data) >> 8 == ASH_MAGIC) return unpack_ash(member, size);
    if (member.size == 0 || member.size > UNPACK_LIMIT) return NULL;
    uint8_t *out = malloc(member.size);
    if (!out) return NULL;
    memcpy(out, member.data, member.size);
    *size = member.size;
    return out;
}

bool banner_archive_selftest(void) {
    static const uint8_t archive[] = {
        0x55, 0xAA, 0x38, 0x2D, 0, 0, 0, 0x20, 0, 0, 0, 0x3E, 0, 0, 0, 0x60,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4,        // root
        1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 3,        // "a"
        0, 0, 0, 3, 0, 0, 0, 0x60, 0, 0, 0, 2,     // "a/x"
        0, 0, 0, 3, 0, 0, 0, 0x62, 0, 0, 0, 1,     // "x"
        0, 'a', 0, 'x', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        7, 8, 9,
    };
    const BannerSpan whole = {archive, sizeof archive};
    BannerSpan found;
    if (!banner_u8_find(whole, "a/x", &found) || found.size != 2 || found.data[0] != 7) return false;
    if (!banner_u8_find(whole, "x", &found) || found.size != 1 || found.data[0] != 9) return false;
    if (banner_u8_find(whole, "a", &found) || banner_u8_find(whole, "a/y", &found)) return false;
    if (banner_u8_find((BannerSpan){archive, sizeof archive - 1u}, "x", &found)) return false;
    if (!banner_u8_find_name(whole, "x", &found) || found.data[0] != 7) return false;

    static const uint8_t packed[] = {'L', 'Z', '7', '7', 0x10, 8, 0, 0, 0x20, 'a', 'b', 0x30, 0x01};
    uint32_t size = 0;
    uint8_t *out = banner_unpack((BannerSpan){packed, sizeof packed}, &size);
    bool ok = out && size == 8 && memcmp(out, "abababab", 8) == 0;
    free(out);
    ok = ok && !banner_unpack((BannerSpan){packed, sizeof packed - 1u}, &size);

    // Tree {'a', {'b', copy 5}}, then a, b, copy.
    static const uint8_t ash[] = {'A', 'S', 'H', '0', 0, 0, 0, 7, 0, 0, 0, 17,
                                  0x8C, 0x31, 0x89, 0x02, 0x58, 0x00, 0x10};
    out = banner_unpack((BannerSpan){ash, sizeof ash}, &size);
    ok = ok && out && size == 7 && memcmp(out, "abababa", 7) == 0;
    free(out);
    return ok;
}
