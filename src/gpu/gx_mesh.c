// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_mesh.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include "gpu/gx_guest_sum.h"
#include "gpu/gx_prim.h"
#include "gpu/gx_stream.h"

#define ENTRIES       4096u
#define SLOTS         8192u
#define BUDGET        (128u * 1024u * 1024u)
#define MIN_VERTICES  24u
#define MAX_VERTICES  0xFFFFu
#define MAX_CHANGES   3u       // after which a list is taken to be rewritten constantly
#define RETRY_FRAMES  600u
#define UNUSED_FRAMES 300u
#define ARRAYS        12u

typedef struct {
    uint32_t       ea, size;
    uint32_t       desc_lo, desc_hi;
    uint32_t       vat[3];
    uint32_t       base[ARRAYS], stride[ARRAYS];
    uint8_t        matrices[9];
    uint8_t        zero[3];
    GXGatherFormat format;
} MeshKey;

typedef enum { MESH_SEEN, MESH_BUILT, MESH_REFUSED } MeshState;

typedef struct {
    MeshKey    key;
    uint32_t   hash;
    MeshState  state;
    uint32_t   changes;
    uint32_t   frame;
    uint32_t   last_used;
    uint32_t   bytes;
    GXMesh     mesh;
    GXGuestSum list_sum;
    uint32_t   num_sources;
    uint32_t   source_ea[GX_TRANSFORM_MAX_SOURCES];
    GXGuestSum source_sum[GX_TRANSFORM_MAX_SOURCES];
} Entry;

static Entry   *s_entry;
static uint32_t s_count;
static uint16_t s_slot[SLOTS];
static uint32_t s_bytes;

static uint32_t hash_words(const void *data, uint32_t size) {
    const uint32_t *words = data;
    uint32_t hash = 0x9E3779B9u;
    for (uint32_t i = 0; i < size / 4u; ++i) hash = ((hash << 5 | hash >> 27) ^ words[i]) * 0x9E3779B1u;
    return hash ^ hash >> 15;
}

static void make_key(MeshKey *key, const GXTransformIn *in, const GXGatherFormat *format,
                     uint32_t ea, uint32_t size) {
    _Static_assert(sizeof(MeshKey) % 4u == 0, "keys are hashed by word");
    memset(key, 0, sizeof *key);
    key->ea = ea;
    key->size = size;
    key->desc_lo = in->fifo->desc_lo;
    key->desc_hi = in->fifo->desc_hi;
    memcpy(key->vat, &in->fifo->vat[in->vat & 7u], sizeof key->vat);
    const uint32_t uses = (key->desc_lo >> 9 & 0xFFu) | key->desc_hi << 8;
    for (uint32_t i = 0; i < ARRAYS; ++i) {
        if ((uses >> (2u * i) & 3u) < 2u) continue;
        key->base[i] = in->arrays->base[i];
        key->stride[i] = in->arrays->stride[i];
    }
    if (format->index_words) {
        key->matrices[0] = in->pos_mtx;
        memcpy(key->matrices + 1, in->tex_mtx, 8);
    }
    memcpy(&key->format, format, sizeof *format);
}

static void release(Entry *e) {
    gx_stream_retire(e->mesh.vertices);
    memset(&e->mesh, 0, sizeof e->mesh);
    s_bytes -= e->bytes;
    e->bytes = 0;
}

static void link_entry(uint32_t index) {
    uint32_t at = s_entry[index].hash & (SLOTS - 1u);
    while (s_slot[at]) at = (at + 1u) & (SLOTS - 1u);
    s_slot[at] = (uint16_t)(index + 1u);
}

// Forget what has not been drawn for a while.
static void prune(uint32_t frame) {
    const uint32_t before = s_count;
    for (uint32_t pass = 0; pass < 2; ++pass) {
        uint32_t kept = 0;
        for (uint32_t i = 0; i < s_count; ++i) {
            if (pass == 1 || frame - s_entry[i].last_used > UNUSED_FRAMES) {
                release(&s_entry[i]);
                continue;
            }
            if (kept != i) s_entry[kept] = s_entry[i];
            ++kept;
        }
        s_count = kept;
        if (s_count <= before * 3u / 4u && s_bytes <= BUDGET * 3u / 4u) break;
    }
    memset(s_slot, 0, sizeof s_slot);
    for (uint32_t i = 0; i < s_count; ++i) link_entry(i);
}

static Entry *find_entry(const MeshKey *key, uint32_t frame) {
    if (!s_entry) {
        s_entry = malloc(ENTRIES * sizeof *s_entry);
        if (!s_entry) return NULL;
    }
    const uint32_t hash = hash_words(key, sizeof *key);
    for (uint32_t at = hash & (SLOTS - 1u); s_slot[at]; at = (at + 1u) & (SLOTS - 1u)) {
        Entry *e = &s_entry[s_slot[at] - 1u];
        if (e->hash == hash && memcmp(&e->key, key, sizeof *key) == 0) return e;
    }
    if (s_count == ENTRIES || s_bytes > BUDGET) prune(frame);
    Entry *e = &s_entry[s_count];
    memset(e, 0, sizeof *e);
    e->key = *key;
    e->hash = hash;
    e->frame = e->last_used = frame;
    link_entry(s_count++);
    return e;
}

typedef struct {
    GXPrimitive    prim;
    uint32_t       num_vertices;
    const uint8_t *vertices;
} Run;

static int next_run(const uint8_t *list, uint32_t size, uint8_t vat, uint32_t vertex_size,
                    uint32_t *at, Run *run) {
    while (*at < size && list[*at] == GX_OPCODE_NOP) ++*at;
    if (*at == size) return 0;
    const uint8_t op = list[*at];
    if (op < GX_OPCODE_PRIM_START || op > GX_OPCODE_PRIM_END || (op & 7u) != vat || size - *at < 3u)
        return -1;
    run->prim = (GXPrimitive)((op & 0x78u) >> 3);
    run->num_vertices = (uint32_t)list[*at + 1u] << 8 | list[*at + 2u];
    run->vertices = list + *at + 3u;
    if (run->num_vertices * vertex_size > size - *at - 3u) return -1;
    *at += 3u + run->num_vertices * vertex_size;
    return 1;
}

static bool build(Entry *e, const GXTransformIn *in, const uint8_t *list) {
    const uint32_t vertex_size = gx_fifo_vertex_size(in->fifo, in->vat);
    const uint8_t vat = in->vat & 7u;
    if (vertex_size == 0) return false;
    uint32_t at = 0, vertices = 0, prims = 0;
    GX2PrimitiveMode mode = GX2_PRIMITIVE_MODE_TRIANGLES;
    Run run;
    int more;
    while ((more = next_run(list, e->key.size, vat, vertex_size, &at, &run)) > 0) {
        if (prims++ && gx_prim_mode(run.prim) != mode) return false;
        mode = gx_prim_mode(run.prim);
        vertices += run.num_vertices;
        if (vertices > MAX_VERTICES) return false;
    }
    if (more < 0 || vertices < MIN_VERTICES) return false;

    const uint32_t stride = e->key.format.stride;
    const uint32_t index_at = (vertices * stride + 63u) & ~63u;
    const uint32_t bytes = index_at + vertices * 3u * (uint32_t)sizeof(uint16_t);
    uint8_t *memory = memalign(64, bytes);
    if (!memory) return false;
    uint16_t *indices = (uint16_t *)(memory + index_at);

    gx_transform_flush();
    uint32_t base = 0, count = 0;
    at = 0;
    while (next_run(list, e->key.size, vat, vertex_size, &at, &run) > 0) {
        gx_transform_note_sources(run.vertices, run.num_vertices);
        if (run.num_vertices &&
            !gx_transform_add(run.vertices, (size_t)run.num_vertices * vertex_size,
                              run.num_vertices, memory + base * stride))
            break;
        count = gx_prim_append_indices(indices, count, run.prim, base, run.num_vertices);
        base += run.num_vertices;
    }
    gx_transform_flush();

    GXSourceRange range[GX_TRANSFORM_MAX_SOURCES];
    e->num_sources = gx_transform_take_sources(range);
    bool readable = base == vertices && count != 0;
    for (uint32_t i = 0; i < e->num_sources; ++i) {
        const uint8_t *data = in->read(in->user, range[i].ea, range[i].size);
        readable = readable && data;
        if (!readable) break;
        e->source_ea[i] = range[i].ea;
        gx_guest_sum_take(&e->source_sum[i], range[i].ea, data, range[i].size);
    }
    if (!readable) {
        free(memory);
        return false;
    }
    gx_guest_sum_take(&e->list_sum, e->key.ea, list, e->key.size);
    gx_stream_flush(memory, bytes);
    e->mesh = (GXMesh){.vertices = memory, .indices = indices, .num_vertices = vertices,
                       .num_indices = count, .num_prims = prims, .stride = stride, .mode = mode};
    e->bytes = bytes;
    s_bytes += bytes;
    return true;
}

static bool unchanged(Entry *e, const GXTransformIn *in, const uint8_t *list) {
    if (!gx_guest_sum_check(&e->list_sum, e->key.ea, list, NULL)) return false;
    for (uint32_t i = 0; i < e->num_sources; ++i) {
        const uint8_t *data = in->read(in->user, e->source_ea[i], e->source_sum[i].size);
        if (!data || !gx_guest_sum_check(&e->source_sum[i], e->source_ea[i], data, NULL)) return false;
    }
    return true;
}

const GXMesh *gx_mesh_find(const GXTransformIn *in, const GXGatherFormat *format, uint32_t ea,
                           const uint8_t *list, uint32_t size, uint32_t frame) {
    MeshKey key;
    make_key(&key, in, format, ea, size);
    Entry *e = find_entry(&key, frame);
    if (!e) return NULL;
    e->last_used = frame;
    if (e->state == MESH_REFUSED) {
        if (e->changes < MAX_CHANGES || frame - e->frame < RETRY_FRAMES) return NULL;
        e->state = MESH_SEEN;
        e->changes = MAX_CHANGES - 1u;
        e->frame = frame;
    }
    if (e->state == MESH_BUILT && e->frame != frame) {
        e->frame = frame;
        if (!unchanged(e, in, list)) {
            release(e);
            e->state = ++e->changes < MAX_CHANGES ? MESH_SEEN : MESH_REFUSED;
            return NULL;
        }
    }
    if (e->state == MESH_SEEN) {
        if (e->frame == frame) return NULL;
        e->frame = frame;
        e->state = build(e, in, list) ? MESH_BUILT : MESH_REFUSED;
    }
    return e->state == MESH_BUILT ? &e->mesh : NULL;
}

void gx_mesh_free_all(void) {
    for (uint32_t i = 0; i < s_count; ++i) free(s_entry[i].mesh.vertices);
    free(s_entry);
    s_entry = NULL;
    s_count = s_bytes = 0;
    memset(s_slot, 0, sizeof s_slot);
}
