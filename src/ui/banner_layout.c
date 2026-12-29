// Heavily adapted from the Wii Banner Player as found in USB Loader GX. All copyright belongs to those
// listed below.
//
// Copyright (c) 2010 - Wii Banner Player Project
// Copyright (c) 2012 - Dimok
//
// This software is provided 'as-is', without any express or implied warranty. In no event will the
// authors be held liable for any damages arising from the use of this software.
//
// Permission is granted to anyone to use this software for any purpose, including commercial
// applications, and to alter it and redistribute it freely, subject to the following restrictions:
//
// 1. The origin of this software must not be misrepresented; you must not claim that you wrote the
// original software. If you use this software in a product, an acknowledgment in the product
// documentation would be appreciated but is not required.
//
// 2. Altered source versions must be plainly marked as such, and must not be misrepresented as being
// the original software.
//
// 3. This notice may not be removed or altered from any source distribution.

#include "ui/banner_layout.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

#define MAX_PANES     512u
#define MAX_MATERIALS 512u
#define MAX_TEXTURES  512u
#define MAX_TRACKS    8192u
#define MAX_DEPTH     32u
#define MAX_COORDS    8u
#define NO_TEXTURE    0xFFFFu

enum { PANE_VISIBLE = 1, PANE_PASSES_ALPHA = 2, PANE_KEEPS_SHAPE = 4 };

typedef struct {
    char    name[17];
    uint8_t flags, align_x, align_y, alpha;
    bool    hidden;
    float   value[10];
    int16_t child, next;
    bool     quad;
    uint8_t  coords;
    uint16_t material;
    uint8_t  colors[16];
    const uint8_t *uv;
    uint8_t  frames;
    uint8_t  frame_flip[4];
    uint16_t frame_material[4];
} Pane;

typedef struct {
    uint8_t coord, map, scale_s, scale_t;
} IndirectStage;

typedef struct {
    char     name[21];
    int16_t  registers[3][4], constants[4][4];
    uint8_t  maps, srts, gens, indirect_srts, indirect_stages, stages;
    bool     has_channel, has_color, has_swap, has_alpha, has_blend;
    uint16_t texture[8];
    uint8_t  wrap[8][2];
    float    srt[15][5];
    uint8_t  gen[8][3];
    uint8_t  channel[2], color[4];
    uint8_t  swap[4];
    float    indirect_srt[3][5];
    IndirectStage indirect[4];
    uint8_t  stage[16][16];
    uint8_t  alpha[4], blend[4];
} Material;

typedef struct {
    char       name[64];
    GxwTexture image;
} Texture;

typedef struct {
    uint32_t type;
    uint16_t object;
    uint8_t  index, target, set;
    bool     material, step;
    uint16_t count;
    const uint8_t *keys;
} Track;

struct BannerLayout {
    Pane     *panes;
    Material *materials;
    Texture  *textures;
    Track    *tracks;
    uint32_t num_panes, num_materials, num_textures, num_tracks;
    uint16_t *swaps[2];
    uint32_t  num_swaps[2];
    float     length[2];
    int16_t   first;
};

typedef struct {
    const uint8_t *p;
    uint32_t       size;
} Bytes;

static bool within(Bytes b, uint32_t at, uint32_t len) {
    return at <= b.size && len <= b.size - at;
}

static uint32_t be16(const uint8_t *p) {
    return (uint32_t)p[0] << 8 | p[1];
}

static uint32_t be32(const uint8_t *p) {
    return be16(p) << 16 | be16(p + 2);
}

static float bef(const uint8_t *p) {
    const uint32_t v = be32(p);
    float f;
    memcpy(&f, &v, sizeof f);
    return isfinite(f) ? f : 0.0f;
}

static uint8_t to_u8(float f) {
    return f > 255.0f ? 255 : f > 0.0f ? (uint8_t)(f + 0.5f) : 0;
}

static int16_t to_s10(float f) {
    return (int16_t)(f > 1023.0f ? 1023.0f : f < -1024.0f ? -1024.0f : f);
}

static uint32_t limit(uint32_t v, uint32_t most) {
    return v < most ? v : most;
}

static const char *string_at(Bytes b, uint32_t at) {
    return at < b.size && memchr(b.p + at, 0, b.size - at) ? (const char *)b.p + at : NULL;
}

static void load_image(GxwTexture *out, BannerSpan file, uint32_t ea) {
    const Bytes b = {file.data, file.size};
    if (!within(b, 0, 12) || be32(b.p) != 0x0020AF30u || be32(b.p + 4) == 0) return;
    const uint32_t list = be32(b.p + 8);
    if (!within(b, list, 8)) return;
    const uint32_t header = be32(b.p + list), palette = be32(b.p + list + 4);
    if (!within(b, header, 0x24)) return;
    const uint8_t *h = b.p + header;
    const uint32_t data = be32(h + 8), format = be32(h + 4);
    const uint32_t height = be16(h), width = be16(h + 2);
    if (!width || !height || width > 1024u || height > 1024u || format > 14u || data >= b.size) return;
    if ((uint64_t)width * height / 2u > b.size - data) return;
    GxwTexture t = {.ea = ea + data, .width = (uint16_t)width, .height = (uint16_t)height,
                    .format = (uint8_t)format, .max_lod = h[0x23] > 10u ? 10u : h[0x23]};
    if (format >= 8u && format <= 10u) {
        if (!palette || !within(b, palette, 12)) return;
        const uint8_t *p = b.p + palette;
        const uint32_t count = be16(p), at = be32(p + 8);
        if (!within(b, at, count * 2u)) return;
        t.palette_ea = ea + at;
        t.palette_count = (uint16_t)count;
        t.palette_format = (uint8_t)(be32(p + 4) & 3u);
    }
    *out = t;
}

static uint32_t find_texture(BannerLayout *l, BannerSpan archive, uint32_t ea, const char *name) {
    for (uint32_t i = 0; i < l->num_textures; ++i)
        if (strcmp(l->textures[i].name, name) == 0) return i;
    if (l->num_textures == MAX_TEXTURES || strlen(name) >= sizeof l->textures->name) return NO_TEXTURE;
    Texture *t = &l->textures[l->num_textures];
    memset(t, 0, sizeof *t);
    strcpy(t->name, name);
    char path[96] = "arc/timg/";
    strcat(path, name);
    BannerSpan file;
    if (banner_u8_find(archive, path, &file))
        load_image(&t->image, file, ea + (uint32_t)(file.data - archive.data));
    return l->num_textures++;
}

static void load_floats(float *out, const uint8_t *p, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) out[i] = bef(p + 4u * i);
}

static bool load_material(Material *m, Bytes b, const uint16_t *names, uint32_t num_names) {
    if (!within(b, 0, 64)) return false;
    memset(m, 0, sizeof *m);
    memcpy(m->name, b.p, 20);
    for (uint32_t i = 0; i < 12; ++i) m->registers[i / 4u][i % 4u] = to_s10((int16_t)be16(b.p + 20 + 2u * i));
    for (uint32_t i = 0; i < 16; ++i) m->constants[i / 4u][i % 4u] = b.p[44 + i];
    const uint32_t flags = be32(b.p + 60);
    const uint32_t maps = flags & 15u, srts = flags >> 4 & 15u, gens = flags >> 8 & 15u;
    m->has_swap = flags >> 12 & 1u;
    m->indirect_srts = flags >> 13 & 3u;
    const uint32_t indirect = flags >> 15 & 7u, stages = flags >> 18 & 31u;
    m->has_alpha = flags >> 23 & 1u;
    m->has_blend = flags >> 24 & 1u;
    m->has_channel = flags >> 25 & 1u;
    m->has_color = flags >> 27 & 1u;
    if (maps > 8u || gens > MAX_COORDS || indirect > 4u || stages > 16u) return false;
    m->maps = (uint8_t)maps;
    m->srts = (uint8_t)srts;
    m->gens = (uint8_t)gens;
    m->indirect_stages = (uint8_t)indirect;
    m->stages = (uint8_t)stages;

    const uint32_t size = 4u * maps + 20u * srts + 4u * gens + 4u * m->has_channel + 4u * m->has_color +
                          4u * m->has_swap + 20u * m->indirect_srts + 4u * indirect + 16u * stages +
                          4u * m->has_alpha + 4u * m->has_blend;
    if (!within(b, 64, size)) return false;
    const uint8_t *p = b.p + 64;
    for (uint32_t i = 0; i < maps; ++i, p += 4) {
        const uint32_t name = be16(p);
        m->texture[i] = name < num_names ? names[name] : NO_TEXTURE;
        m->wrap[i][0] = p[2] & 3u;
        m->wrap[i][1] = p[3] & 3u;
    }
    for (uint32_t i = 0; i < srts; ++i, p += 20) load_floats(m->srt[i], p, 5);
    for (uint32_t i = 0; i < gens; ++i, p += 4) memcpy(m->gen[i], p, 3);
    if (m->has_channel) memcpy(m->channel, p, 2), p += 4;
    memset(m->color, 0xFF, 4);
    if (m->has_color) memcpy(m->color, p, 4), p += 4;
    if (m->has_swap) memcpy(m->swap, p, 4), p += 4;
    for (uint32_t i = 0; i < m->indirect_srts; ++i, p += 20) load_floats(m->indirect_srt[i], p, 5);
    for (uint32_t i = 0; i < indirect; ++i, p += 4)
        m->indirect[i] = (IndirectStage){p[0] & 7u, p[1] & 7u, p[2] & 15u, p[3] & 15u};
    for (uint32_t i = 0; i < stages; ++i, p += 16) memcpy(m->stage[i], p, 16);
    if (m->has_alpha) memcpy(m->alpha, p, 4), p += 4;
    if (m->has_blend) memcpy(m->blend, p, 4);
    return true;
}

static void load_pane(Pane *pane, Bytes s, uint32_t magic) {
    memset(pane, 0, sizeof *pane);
    pane->child = pane->next = -1;
    if (!within(s, 0, 0x4C)) return;
    pane->flags = s.p[8];
    const uint32_t origin = limit(s.p[9], 8);
    pane->align_x = (uint8_t)(origin % 3u);
    pane->align_y = (uint8_t)(2u - origin / 3u);
    pane->alpha = s.p[10];
    memcpy(pane->name, s.p + 12, 16);
    load_floats(pane->value, s.p + 0x24, 10);

    uint32_t at = 0x4C;
    if (magic == FOURCC('w', 'n', 'd', '1')) {
        if (!within(s, at, 0x1C)) return;
        const uint32_t frames = s.p[at + 16], list = be32(s.p + at + 0x18);
        if ((frames == 1u || frames == 4u) && within(s, list, frames * 4u)) {
            for (uint32_t i = 0; i < frames; ++i) {
                const uint32_t frame = be32(s.p + list + 4u * i);
                if (!within(s, frame, 4)) return;
                pane->frame_material[i] = (uint16_t)be16(s.p + frame);
                pane->frame_flip[i] = s.p[frame + 2];
            }
            pane->frames = (uint8_t)frames;
        }
        at = be32(s.p + at + 0x14);
    } else if (magic != FOURCC('p', 'i', 'c', '1')) {
        // TODO: support drawing text here
        return;
    }
    if (!within(s, at, 20) || !within(s, at + 20u, s.p[at + 18] * 32u) || s.p[at + 18] > MAX_COORDS) return;
    memcpy(pane->colors, s.p + at, 16);
    pane->material = (uint16_t)be16(s.p + at + 16);
    pane->coords = s.p[at + 18];
    pane->uv = s.p + at + 20;
    pane->quad = true;
}

static int find_pane(const BannerLayout *l, const char *name) {
    for (uint32_t i = 0; i < l->num_panes; ++i)
        if (strncmp(l->panes[i].name, name, 16) == 0) return (int)i;
    return -1;
}

static void choose_language(BannerLayout *l, Bytes file, uint32_t header, uint32_t sections,
                            const char *language) {
    bool found = false;
    for (uint32_t pass = 0; pass < 2; ++pass) {
        uint32_t at = header, depth = 0;
        for (uint32_t i = 0; i < sections; ++i) {
            const uint32_t magic = be32(file.p + at), size = be32(file.p + at + 4);
            const Bytes s = {file.p + at, size};
            at += size;
            if (magic == FOURCC('g', 'r', 's', '1')) ++depth;
            if (magic == FOURCC('g', 'r', 'e', '1') && depth) --depth;
            if (magic != FOURCC('g', 'r', 'p', '1') || !depth || size < 28u || s.p[8 + 2] == 0 ||
                s.p[8 + 3] != 0)
                continue;
            const bool match = memcmp(s.p + 8, language, 3) == 0;
            found |= match;
            if (match != (pass == 1)) continue;
            const uint32_t count = limit(be16(s.p + 24), (size - 28u) / 16u);
            for (uint32_t n = 0; n < count; ++n) {
                char name[17] = {0};
                memcpy(name, s.p + 28 + 16u * n, 16);
                const int pane = find_pane(l, name);
                if (pane < 0) continue;
                l->panes[pane].hidden = !match;
                if (match) l->panes[pane].flags |= PANE_VISIBLE;
            }
        }
    }
    if (!found && strcmp(language, "ENG") != 0) choose_language(l, file, header, sections, "ENG");
}

static bool load_brlyt(BannerLayout *l, BannerSpan archive, uint32_t ea, BannerSpan span,
                       const char *language) {
    const Bytes file = {span.data, span.size};
    if (!within(file, 0, 16) || be32(file.p) != FOURCC('R', 'L', 'Y', 'T')) return false;
    const uint32_t header = be16(file.p + 12), sections = be16(file.p + 14);
    uint16_t names[MAX_TEXTURES];
    uint32_t num_names = 0;
    int16_t parent[MAX_DEPTH], last[MAX_DEPTH], made = -1;
    uint32_t depth = 0;
    parent[0] = last[0] = -1;

    uint32_t at = header;
    for (uint32_t i = 0; i < sections; ++i) {
        if (!within(file, at, 8)) return false;
        const uint32_t magic = be32(file.p + at), size = be32(file.p + at + 4);
        if (size < 8u || !within(file, at, size)) return false;
        const Bytes s = {file.p + at, size};
        at += size;

        switch (magic) {
        case FOURCC('t', 'x', 'l', '1'):
            if (!within(s, 0, 12)) return false;
            num_names = limit(be16(s.p + 8), MAX_TEXTURES);
            if (!within(s, 12, num_names * 8u)) return false;
            for (uint32_t n = 0; n < num_names; ++n) {
                const char *name = string_at(s, 12u + be32(s.p + 12 + 8u * n));
                names[n] = (uint16_t)(name ? find_texture(l, archive, ea, name) : NO_TEXTURE);
            }
            break;
        case FOURCC('m', 'a', 't', '1'):
            if (!within(s, 0, 12) || l->num_materials) return false;
            l->num_materials = limit(be16(s.p + 8), MAX_MATERIALS);
            if (!within(s, 12, l->num_materials * 4u)) return false;
            for (uint32_t n = 0; n < l->num_materials; ++n) {
                const uint32_t offset = be32(s.p + 12 + 4u * n);
                if (offset > size || !load_material(&l->materials[n], (Bytes){s.p + offset, size - offset},
                                                    names, num_names))
                    return false;
            }
            break;
        case FOURCC('p', 'a', 'n', '1'):
        case FOURCC('b', 'n', 'd', '1'):
        case FOURCC('p', 'i', 'c', '1'):
        case FOURCC('w', 'n', 'd', '1'):
        case FOURCC('t', 'x', 't', '1'):
            if (l->num_panes == MAX_PANES) return false;
            load_pane(&l->panes[l->num_panes], s, magic);
            made = (int16_t)l->num_panes++;
            if (last[depth] >= 0) l->panes[last[depth]].next = made;
            else if (parent[depth] >= 0) l->panes[parent[depth]].child = made;
            else l->first = made;
            last[depth] = made;
            break;
        case FOURCC('p', 'a', 's', '1'):
            if (made < 0 || depth + 1u == MAX_DEPTH) return false;
            parent[++depth] = made;
            last[depth] = -1;
            break;
        case FOURCC('p', 'a', 'e', '1'):
            if (depth == 0) return false;
            made = parent[depth--];
            break;
        }
    }
    choose_language(l, file, header, sections, language);
    return true;
}

static bool load_brlan(BannerLayout *l, BannerSpan archive, uint32_t ea, BannerSpan span, uint8_t set) {
    const Bytes file = {span.data, span.size};
    if (!within(file, 0, 16) || be32(file.p) != FOURCC('R', 'L', 'A', 'N')) return false;
    uint32_t at = be16(file.p + 12);
    for (uint32_t left = be16(file.p + 14); left; --left) {
        if (!within(file, at, 8)) return false;
        const uint32_t size = be32(file.p + at + 4);
        if (size < 8u || !within(file, at, size)) return false;
        const Bytes s = {file.p + at, size};
        at += size;
        if (be32(s.p) != FOURCC('p', 'a', 'i', '1') || size < 20u) continue;
        l->length[set] += (float)be16(s.p + 8);

        const uint32_t files = be16(s.p + 12), objects = be16(s.p + 14), entries = be32(s.p + 16);
        if (!within(s, 20, files * 4u) || !within(s, entries, objects * 4u)) return false;
        if (files && !l->swaps[set]) {
            l->swaps[set] = malloc(files * sizeof *l->swaps[set]);
            if (!l->swaps[set]) return false;
            l->num_swaps[set] = files;
            for (uint32_t i = 0; i < files; ++i) {
                const char *name = string_at(s, 20u + be32(s.p + 20 + 4u * i));
                l->swaps[set][i] = (uint16_t)(name ? find_texture(l, archive, ea, name) : NO_TEXTURE);
            }
        }

        for (uint32_t i = 0; i < objects; ++i) {
            const uint32_t object = be32(s.p + entries + 4u * i);
            if (!within(s, object, 24) || !within(s, object + 24u, s.p[object + 20] * 4u)) return false;
            char name[21] = {0};
            memcpy(name, s.p + object, 20);
            const bool material = s.p[object + 21] != 0;
            int found = -1;
            if (!material) found = find_pane(l, name);
            else
                for (uint32_t m = 0; m < l->num_materials && found < 0; ++m)
                    if (strcmp(l->materials[m].name, name) == 0) found = (int)m;
            if (found < 0) continue;

            for (uint32_t t = 0; t < s.p[object + 20]; ++t) {
                const uint32_t tag = object + be32(s.p + object + 24 + 4u * t);
                if (!within(s, tag, 8) || !within(s, tag + 8u, s.p[tag + 4] * 4u)) return false;
                for (uint32_t k = 0; k < s.p[tag + 4]; ++k) {
                    const uint32_t key = tag + be32(s.p + tag + 8 + 4u * k);
                    if (!within(s, key, 12)) return false;
                    const uint8_t *h = s.p + key;
                    const uint32_t count = be16(h + 4);
                    if (count == 0 || h[2] < 1u || h[2] > 2u) continue;
                    if (!within(s, key + 12u, count * (h[2] == 1u ? 8u : 12u))) return false;
                    if (l->num_tracks == MAX_TRACKS) return true;
                    l->tracks[l->num_tracks++] = (Track){
                        .type = be32(s.p + tag), .object = (uint16_t)found, .index = h[0], .target = h[1],
                        .set = set, .material = material, .step = h[2] == 1u, .count = (uint16_t)count,
                        .keys = h + 12};
                }
            }
        }
    }
    return true;
}

static bool find_animation(BannerSpan archive, const char *name, const char *const *endings,
                           BannerSpan *out) {
    for (; *endings; ++endings) {
        char path[64] = "arc/anim/";
        strcat(path, name);
        strcat(path, *endings);
        if (banner_u8_find(archive, path, out)) return true;
    }
    return false;
}

static BannerLayout *load(BannerSpan archive, uint32_t ea, const char *name, const char *start_name,
                          const char *const *start, const char *loop_name, const char *const *loop,
                          const char *language) {
    char path[64] = "arc/blyt/";
    strcat(path, name);
    strcat(path, ".brlyt");
    BannerSpan file;
    if (!banner_u8_find(archive, path, &file)) return NULL;

    BannerLayout *l = calloc(1, sizeof *l);
    if (!l) return NULL;
    l->first = -1;
    l->panes = malloc(MAX_PANES * sizeof *l->panes);
    l->materials = malloc(MAX_MATERIALS * sizeof *l->materials);
    l->textures = malloc(MAX_TEXTURES * sizeof *l->textures);
    l->tracks = malloc(MAX_TRACKS * sizeof *l->tracks);
    bool ok = l->panes && l->materials && l->textures && l->tracks &&
              load_brlyt(l, archive, ea, file, language);
    if (ok && start_name && find_animation(archive, start_name, start, &file)) ok = load_brlan(l, archive, ea, file, 0);
    if (ok && loop_name && find_animation(archive, loop_name, loop, &file)) ok = load_brlan(l, archive, ea, file, 1);
    if (!ok) {
        banner_layout_free(l);
        return NULL;
    }
    void *fit;
    if ((fit = realloc(l->panes, (l->num_panes + 1u) * sizeof *l->panes))) l->panes = fit;
    if ((fit = realloc(l->materials, (l->num_materials + 1u) * sizeof *l->materials))) l->materials = fit;
    if ((fit = realloc(l->textures, (l->num_textures + 1u) * sizeof *l->textures))) l->textures = fit;
    if ((fit = realloc(l->tracks, (l->num_tracks + 1u) * sizeof *l->tracks))) l->tracks = fit;
    banner_layout_set_frame(l, 0.0f);
    return l;
}

BannerLayout *banner_layout_load(BannerSpan archive, uint32_t ea, const char *name, const char *language) {
    static const char *const start[] = {"_Start.brlan", "_In.brlan", NULL};
    static const char *const loop[] = {".brlan", "_Loop.brlan", "_Rso0.brlan", NULL};
    return load(archive, ea, name, name, start, name, loop, language);
}

BannerLayout *banner_layout_load_named(BannerSpan archive, uint32_t ea, const char *name,
                                       const char *animation, const char *language) {
    static const char *const ending[] = {".brlan", NULL};
    return load(archive, ea, name, NULL, NULL, animation, ending, language);
}

void banner_layout_free(BannerLayout *l) {
    if (!l) return;
    free(l->panes);
    free(l->materials);
    free(l->textures);
    free(l->tracks);
    free(l->swaps[0]);
    free(l->swaps[1]);
    free(l);
}

static uint32_t key_before(const Track *t, uint32_t stride, float frame) {
    uint32_t low = 0, high = t->count;
    while (high - low > 1u) {
        const uint32_t middle = (low + high) / 2u;
        if (bef(t->keys + middle * stride) <= frame) low = middle;
        else high = middle;
    }
    return low;
}

static float curve(const Track *t, float frame) {
    const uint32_t i = key_before(t, 12, frame);
    const uint8_t *a = t->keys + 12u * i, *b = a + 12;
    const float from = bef(a), span = i + 1u < t->count ? bef(b) - from : 0.0f;
    if (frame <= from || span < 0.01f) return bef(a + 4);
    const float x = (frame - from) / span, x2 = x * x, x3 = x2 * x;
    const float value = bef(a + 8) * span * (x + x3 - 2.0f * x2) + bef(b + 8) * span * (x3 - x2) +
                        bef(a + 4) * (1.0f + 2.0f * x3 - 3.0f * x2) + bef(b + 4) * (3.0f * x2 - 2.0f * x3);
    return isfinite(value) ? value : 0.0f;
}

static void animate_pane(Pane *p, const Track *t, float value) {
    if (t->type == FOURCC('R', 'L', 'P', 'A') && t->target < 10u) p->value[t->target] = value;
    else if (t->type == FOURCC('R', 'L', 'V', 'C') && t->target < 16u) p->colors[t->target] = to_u8(value);
    else if (t->type == FOURCC('R', 'L', 'V', 'C') && t->target == 16u) p->alpha = to_u8(value);
}

static void animate_material(Material *m, const Track *t, float value) {
    if (t->type == FOURCC('R', 'L', 'T', 'S') && t->index < m->srts && t->target < 5u) {
        m->srt[t->index][t->target] = value;
    } else if (t->type == FOURCC('R', 'L', 'I', 'M') && t->index < m->indirect_srts && t->target < 5u) {
        m->indirect_srt[t->index][t->target] = value;
    } else if (t->type == FOURCC('R', 'L', 'M', 'C')) {
        if (t->target < 4u) m->color[t->target] = to_u8(value);
        else if (t->target < 16u) m->registers[t->target / 4u - 1u][t->target % 4u] = to_s10(value);
        else if (t->target < 32u) m->constants[t->target / 4u - 4u][t->target % 4u] = to_u8(value);
    }
}

static void apply_track(BannerLayout *l, const Track *t, float frame) {
    if (!t->step) {
        const float value = curve(t, frame);
        if (t->material) animate_material(&l->materials[t->object], t, value);
        else animate_pane(&l->panes[t->object], t, value);
        return;
    }
    const uint32_t value = be16(t->keys + 8u * key_before(t, 8, frame) + 4);
    if (!t->material && t->type == FOURCC('R', 'L', 'V', 'I')) {
        uint8_t *flags = &l->panes[t->object].flags;
        *flags = (uint8_t)((*flags & ~PANE_VISIBLE) | (value ? PANE_VISIBLE : 0));
    } else if (t->material && t->type == FOURCC('R', 'L', 'T', 'P') && t->index < 8u &&
               value < l->num_swaps[t->set]) {
        l->materials[t->object].texture[t->index] = l->swaps[t->set][value];
    }
}

void banner_layout_set_frame(BannerLayout *l, float frame) {
    uint8_t set = 0;
    if (l->length[1] > 0.0f && frame >= l->length[0]) {
        set = 1;
        frame = fmodf(frame - l->length[0], l->length[1]);
    }
    for (uint32_t i = 0; i < l->num_tracks; ++i) {
        if (l->tracks[i].set == set) apply_track(l, &l->tracks[i], frame);
    }
}

void banner_layout_pose(BannerLayout *l, const char *object, float frame) {
    for (uint32_t i = 0; i < l->num_tracks; ++i) {
        const Track *t = &l->tracks[i];
        const char *name = t->material ? l->materials[t->object].name : l->panes[t->object].name;
        if (t->set == 1u && strcmp(name, object) == 0) apply_track(l, t, frame);
    }
}

void banner_layout_show(BannerLayout *l, const char *pane, bool visible) {
    const int at = find_pane(l, pane);
    if (at >= 0) l->panes[at].hidden = !visible;
    if (at >= 0 && visible) l->panes[at].flags |= PANE_VISIBLE;
}

void banner_layout_move(BannerLayout *l, const char *pane, float x, float y) {
    const int at = find_pane(l, pane);
    if (at < 0) return;
    l->panes[at].value[0] = x;
    l->panes[at].value[1] = y;
}

void banner_layout_resize(BannerLayout *l, const char *pane, float w, float h) {
    const int at = find_pane(l, pane);
    if (at < 0) return;
    l->panes[at].value[8] = w;
    l->panes[at].value[9] = h;
}

void banner_layout_retexture(BannerLayout *l, const char *material, const char *texture) {
    uint32_t found = 0;
    while (found < l->num_textures && strcmp(l->textures[found].name, texture) != 0) ++found;
    if (found == l->num_textures) return;
    for (uint32_t i = 0; i < l->num_materials; ++i)
        if (strcmp(l->materials[i].name, material) == 0 && l->materials[i].maps)
            l->materials[i].texture[0] = (uint16_t)found;
}

static uint8_t scale_alpha(uint32_t a, uint32_t b) {
    return (uint8_t)(a * b / 255u);
}

static void rotation(float degrees, float *c, float *s) {
    const float radians = degrees * (3.14159265f / 180.0f);
    *c = cosf(radians);
    *s = sinf(radians);
}

static void default_stages(const Material *m, GxWriter *w, uint32_t *count) {
    static const uint8_t weight[8] = {0x1F, 0x1B, 0x17, 0x13, 0x1E, 0x1A, 0x16, 0x12};
    uint32_t n = 0;
    GxwCombiner c = {.clamp = 1}, a = {.clamp = 1};
#define STAGE(coord, color, ca, cb, cc, cd, aa, ab, ac, ad) do {                     \
        gxw_tev_order(w, n, coord, coord, color);                                    \
        c.in[0] = ca, c.in[1] = cb, c.in[2] = cc, c.in[3] = cd;                      \
        a.in[0] = aa, a.in[1] = ab, a.in[2] = ac, a.in[3] = ad;                      \
        gxw_tev_color(w, n, &c);                                                     \
        gxw_tev_alpha(w, n, &a, 0, 0);                                               \
        gxw_bp(w, (uint8_t)(0x10u + n), 0);                                          \
        ++n;                                                                         \
    } while (0)
    if (m->maps == 0) {
        STAGE(GXW_NONE, 4, 15, 4, 10, 15, 7, 2, 5, 7);
    } else if (m->maps == 1) {
        STAGE(0, GXW_NONE, 2, 4, 8, 15, 1, 2, 4, 7);
    } else if (m->maps == 2) {
        STAGE(0, GXW_NONE, 15, 15, 15, 8, 7, 7, 7, 4);
        gxw_tev_konst(w, n, 0x1F, 0x1F);
        STAGE(1, GXW_NONE, 8, 0, 14, 15, 4, 0, 6, 7);
    } else {
        for (uint32_t i = 0; i < m->maps; ++i) {
            gxw_tev_konst(w, n, weight[i], weight[i]);
            STAGE(i, GXW_NONE, 15, 8, 14, i ? 0 : 15, 7, 4, 6, i ? 0 : 7);
        }
        STAGE(GXW_NONE, GXW_NONE, 2, 4, 0, 15, 1, 2, 0, 7);
    }
    if (m->maps) STAGE(GXW_NONE, 4, 15, 0, 10, 15, 7, 0, 5, 7);
#undef STAGE
    *count = n;
}

static void own_stages(const Material *m, GxWriter *w) {
    for (uint32_t i = 0; i < m->stages; ++i) {
        const uint8_t *s = m->stage[i];
        gxw_tev_order(w, i, s[0], s[3] & 1u ? GXW_NONE : s[2], s[1]);
        GxwCombiner c[2];
        for (uint32_t k = 0; k < 2; ++k) {
            const uint8_t *p = s + 4 + 4u * k;
            c[k] = (GxwCombiner){.in = {p[0] & 15u, p[0] >> 4, p[1] & 15u, p[1] >> 4},
                                 .op = p[2] & 15u, .bias = p[2] >> 4 & 3u, .scale = p[2] >> 6,
                                 .clamp = p[3] & 1u, .dest = p[3] >> 1 & 3u, .konst = p[3] >> 3};
        }
        gxw_tev_konst(w, i, c[0].konst, c[1].konst);
        gxw_tev_color(w, i, &c[0]);
        gxw_tev_alpha(w, i, &c[1], s[3] >> 1 & 3u, s[3] >> 3 & 3u);
        const uint32_t stage = s[12] & 3u, matrix = s[13] >> 3 & 15u, bias = s[13] & 7u;
        const uint32_t wrap_t = s[14] >> 3 & 7u, wrap_s = s[14] & 7u;
        const uint32_t bump = s[15] >> 4 & 3u, lod = s[15] >> 3 & 1u, previous = s[15] >> 2 & 1u;
        gxw_bp(w, (uint8_t)(0x10u + i), stage | (s[15] & 3u) << 2 | bias << 4 | bump << 7 | matrix << 9 |
                                        wrap_s << 13 | wrap_t << 16 | lod << 19 | previous << 20);
    }
}

static void indirect_stages(const Material *m, GxWriter *w) {
    for (uint32_t i = 0; i < m->indirect_srts; ++i) {
        const float *v = m->indirect_srt[i];
        float c, s;
        rotation(v[2], &c, &s);
        const float matrix[2][3] = {{v[3] * c, v[4] * -s, v[0]}, {v[3] * s, v[4] * c, v[1]}};
        gxw_indirect_matrix(w, i, matrix);
    }
    uint32_t order = 0, scale[2] = {0, 0};
    for (uint32_t i = 0; i < m->indirect_stages; ++i) {
        const IndirectStage *stage = &m->indirect[i];
        order |= (stage->map | (uint32_t)stage->coord << 3) << 6u * i;
        scale[i / 2u] |= (stage->scale_s | (uint32_t)stage->scale_t << 4) << 8u * (i & 1u);
    }
    if (!m->indirect_stages) return;
    gxw_bp(w, 0x27, order);
    gxw_bp(w, 0x25, scale[0]);
    gxw_bp(w, 0x26, scale[1]);
}

static uint32_t coords_read(const Material *m) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < m->gens; ++i) {
        const uint32_t source = m->gen[i][1];
        if (source >= 4u && source < 4u + MAX_COORDS && source - 3u > count) count = source - 3u;
    }
    return count;
}

static void apply_material(const BannerLayout *l, const Material *m, GxWriter *w, uint8_t alpha) {
    uint8_t color[4];
    memcpy(color, m->color, 4);
    color[3] = scale_alpha(color[3], alpha);
    gxw_channel(w, !m->has_channel || m->channel[0], !m->has_channel || m->channel[1], color);

    for (uint32_t i = 0; i < m->gens; ++i) {
        const uint32_t row = m->gen[i][2] <= GXW_IDENTITY ? m->gen[i][2] : GXW_IDENTITY;
        const uint32_t srt = row >= 30u ? (row - 30u) / 3u : m->srts;
        gxw_texgen(w, i, m->gen[i][0] == 0, limit(m->gen[i][1], 11), row);
        if (m->gen[i][0] != 1u || row == GXW_IDENTITY || srt >= m->srts) continue;
        const float *v = m->srt[srt];
        float c, s;
        rotation(v[2], &c, &s);
        float t[2][4] = {{v[3] * c, v[4] * -s, 0, 0}, {v[3] * s, v[4] * c, 0, 0}};
        t[0][3] = -0.5f * (t[0][0] + t[0][1]) + v[0] + 0.5f;
        t[1][3] = -0.5f * (t[1][0] + t[1][1]) + v[1] + 0.5f;
        gxw_texture_matrix(w, row, t);
    }
    for (uint32_t i = 0; i < m->maps; ++i) {
        const Texture *t = m->texture[i] < l->num_textures ? &l->textures[m->texture[i]] : NULL;
        if (t && t->image.ea) gxw_texture(w, i, &t->image, m->wrap[i][0], m->wrap[i][1]);
    }
    for (uint32_t i = 0; i < 3; ++i) gxw_tev_register(w, i + 1u, false, m->registers[i]);
    for (uint32_t i = 0; i < 4; ++i) gxw_tev_register(w, i, true, m->constants[i]);

    static const uint8_t plain[4] = {0xE4, 0xC0, 0xD5, 0xEA};
    for (uint32_t i = 0; i < 4; ++i) {
        const uint8_t s = m->has_swap ? m->swap[i] : plain[i];
        gxw_tev_swap(w, i, (const uint8_t[4]){s & 3u, s >> 2 & 3u, s >> 4 & 3u, s >> 6});
    }
    uint32_t stages = m->stages;
    if (stages) own_stages(m, w);
    else default_stages(m, w, &stages);
    indirect_stages(m, w);
    gxw_modes(w, m->gens, coords_read(m), stages, m->indirect_stages);

    if (m->has_alpha) gxw_alpha_compare(w, m->alpha[0] & 15u, m->alpha[2], m->alpha[1], m->alpha[0] >> 4, m->alpha[3]);
    else gxw_alpha_compare(w, 7, 0, 0, 7, 0);
    if (m->has_blend) gxw_blend(w, m->blend[0], m->blend[1], m->blend[2], m->blend[3]);
    else gxw_blend(w, 1, 4, 5, 15);
}

static bool has_images(const BannerLayout *l, const Material *m) {
    for (uint32_t i = 0; i < m->maps; ++i)
        if (m->texture[i] >= l->num_textures || !l->textures[m->texture[i]].image.ea) return false;
    return true;
}

static void multiply(const float a[3][4], const float b[3][4], float out[3][4]) {
    for (uint32_t r = 0; r < 3; ++r)
        for (uint32_t c = 0; c < 4; ++c)
            out[r][c] = a[r][0] * b[0][c] + a[r][1] * b[1][c] + a[r][2] * b[2][c] + (c == 3 ? a[r][3] : 0.0f);
}

static void draw_frame(const BannerLayout *l, const Pane *p, GxWriter *w, const float m[3][4], uint8_t alpha,
                       float *border_w, float *border_h) {
    static const uint8_t mirrored[4] = {0, 1, 2, 4};    // top left, top right, bottom left, bottom right
    const float width = p->value[8], height = p->value[9];
    const float left = -0.5f * p->align_x * width, bottom = -0.5f * p->align_y * height;
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t part = p->frames == 4u ? i : 0u;
        if (p->frame_material[part] >= l->num_materials) return;
        const Material *material = &l->materials[p->frame_material[part]];
        if (!material->maps || !has_images(l, material)) return;
        const GxwTexture *image = &l->textures[material->texture[0]].image;
        const float corner_w = image->width, corner_h = image->height;
        *border_w = corner_w;
        *border_h = corner_h;
        const float w0 = i == 0 || i == 3 ? width - corner_w : corner_w;
        const float h0 = i == 0 || i == 3 ? corner_h : height - corner_h;
        const float x = i == 1 || i == 3 ? left + width - w0 : left;
        const float top = bottom + height - (i >= 2 ? height - h0 : 0.0f);
        const uint8_t flip = p->frames == 4u ? p->frame_flip[i] : mirrored[i];
        const bool flip_u = flip == 1u || flip == 4u, flip_v = flip == 2u || flip == 4u;
        const float span_u = w0 / corner_w, span_v = h0 / corner_h;
        const bool right_end = i == 1 || i == 3, low_end = i >= 2;
        const float u0 = right_end ? 1.0f - span_u : 0.0f, v0 = low_end ? 1.0f - span_v : 0.0f;
        apply_material(l, material, w, alpha);
        gxw_position_matrix(w, m);
        GxwVertex v[4];
        static const uint8_t around[4] = {0, 1, 3, 2};
        for (uint32_t k = 0; k < 4; ++k) {
            const float s = around[k] & 1u ? 1.0f : 0.0f, t = around[k] & 2u ? 1.0f : 0.0f;
            const float u = u0 + s * span_u, q = v0 + t * span_v;
            v[k].x = x + s * w0;
            v[k].y = top - t * h0;
            v[k].z = 0.0f;
            memset(v[k].color, 0xFF, 3);
            v[k].color[3] = alpha;
            for (uint32_t g = 0; g < coords_read(material); ++g) {
                v[k].uv[g][0] = flip_u ? 1.0f - u : u;
                v[k].uv[g][1] = flip_v ? 1.0f - q : q;
            }
        }
        gxw_quad(w, v, coords_read(material));
    }
}

static void draw_quad(const BannerLayout *l, const Pane *p, GxWriter *w, const float m[3][4], uint8_t alpha) {
    float border_w = 0.0f, border_h = 0.0f;
    if (p->frames) draw_frame(l, p, w, m, alpha, &border_w, &border_h);
    if (p->material >= l->num_materials) return;
    const Material *material = &l->materials[p->material];
    if (!has_images(l, material)) return;
    apply_material(l, material, w, alpha);
    gxw_position_matrix(w, m);

    const float left = -0.5f * p->align_x * p->value[8] + border_w;
    const float bottom = -0.5f * p->align_y * p->value[9] + border_h;
    const float width = fmaxf(p->value[8] - 2.0f * border_w, 0.0f);
    const float height = fmaxf(p->value[9] - 2.0f * border_h, 0.0f);
    GxwVertex v[4];
    static const uint8_t around[4] = {0, 1, 3, 2};    // stored as top left, top right, bottom left, bottom right
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t corner = around[i];
        v[i].x = left + (corner & 1u ? width : 0.0f);
        v[i].y = bottom + (corner & 2u ? 0.0f : height);
        v[i].z = 0.0f;
        memcpy(v[i].color, p->colors + 4u * corner, 4);
        v[i].color[3] = scale_alpha(v[i].color[3], alpha);
        for (uint32_t t = 0; t < coords_read(material); ++t) {
            const bool own = t < p->coords;
            v[i].uv[t][0] = own ? bef(p->uv + 32u * t + 8u * corner) : 0.0f;
            v[i].uv[t][1] = own ? bef(p->uv + 32u * t + 8u * corner + 4u) : 0.0f;
        }
    }
    gxw_quad(w, v, coords_read(material));
}

typedef struct {
    const BannerLayout *layout;
    GxWriter *w;
    uint8_t   fade;
    BannerHook hook;
    void      *user;
} Drawing;

static BannerPlace place_of(const Pane *p, const float m[3][4], uint8_t alpha) {
    const float middle_x = 0.5f * (1.0f - p->align_x) * p->value[8];
    const float middle_y = 0.5f * (1.0f - p->align_y) * p->value[9];
    const float w = fabsf(m[0][0]) * p->value[8], h = fabsf(m[1][1]) * p->value[9];
    return (BannerPlace){m[0][0] * middle_x + m[0][1] * middle_y + m[0][3] - w / 2.0f,
                         m[1][0] * middle_x + m[1][1] * middle_y + m[1][3] - h / 2.0f, w, h, alpha};
}

static void draw_panes(const Drawing *d, int16_t at, const float view[3][4], float squeeze, uint8_t parent,
                       bool inherit) {
    for (; at >= 0; at = d->layout->panes[at].next) {
        const Pane *p = &d->layout->panes[at];
        if (!(p->flags & PANE_VISIBLE) || p->hidden) continue;
        const uint8_t alpha = inherit ? scale_alpha(p->alpha, parent) : p->alpha;
        const bool shaped = (p->flags & PANE_KEEPS_SHAPE) && squeeze != 1.0f;

        float cx, sx, cy, sy, cz, sz;
        rotation(p->value[3], &cx, &sx);
        rotation(p->value[4], &cy, &sy);
        rotation(p->value[5], &cz, &sz);
        const float kx = p->value[6] * (shaped ? squeeze : 1.0f), ky = p->value[7];
        const float own[3][4] = {
            {cy * cz * kx, -cy * sz * ky, sy, p->value[0]},
            {(cx * sz + sx * sy * cz) * kx, (cx * cz - sx * sy * sz) * ky, -sx * cy, p->value[1]},
            {(sx * sz - cx * sy * cz) * kx, (sx * cz + cx * sy * sz) * ky, cx * cy, p->value[2]},
        };
        float m[3][4];
        multiply(view, own, m);
        if (p->quad && alpha) draw_quad(d->layout, p, d->w, m, scale_alpha(alpha, d->fade));
        if (d->hook) d->hook(d->user, p->name, place_of(p, m, scale_alpha(alpha, d->fade)));
        draw_panes(d, p->child, m, shaped ? 1.0f : squeeze, alpha,
                   inherit || (p->flags & PANE_PASSES_ALPHA));
    }
}

void banner_layout_draw(const BannerLayout *l, GxWriter *w, const float view[3][4], float squeeze,
                        uint8_t alpha) {
    banner_layout_draw_with(l, w, view, squeeze, alpha, NULL, NULL);
}

void banner_layout_draw_with(const BannerLayout *l, GxWriter *w, const float view[3][4], float squeeze,
                             uint8_t alpha, BannerHook hook, void *user) {
    static const float flip[3][4] = {{1, 0, 0, 0}, {0, -1, 0, 0}, {0, 0, 1, 0}};
    float m[3][4];
    multiply(view, flip, m);
    draw_panes(&(Drawing){l, w, alpha, hook, user}, l->first, m, squeeze, 0xFF, false);
}
