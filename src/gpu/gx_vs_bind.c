// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_vs_bind.h"

#include <string.h>

#include <gx2/enum.h>
#include <gx2/utils.h>
#include <gx2/shaders.h>

#include "gpu/gx_stream.h"

#define TABLE_SIZE    1024u
#define PROGRAMS_CAP  512u
#define PROGRAM_BYTES 16384u
#define ROW_GAP       4u

typedef struct {
    GXVsKey        key;
    GXGatherFormat format;
} ProgramKey;

typedef struct {
    bool             used;
    uint32_t         hash;
    ProgramKey       key;
    Gx2VertexProgram program;
} Entry;

static Entry    s_table[TABLE_SIZE];
static uint32_t s_entries;

static float s_rows[GX_VS_REGISTERS][4];
static bool  s_row_dirty[GX_VS_REGISTERS];
static bool  s_any_dirty;

static GX2AttribFormat attribute_format(const GXGatherAttribute *a) {
    static const uint32_t kPair[5] = {
        GX2_ATTRIB_TYPE_8_8, GX2_ATTRIB_TYPE_8_8 | GX2_ATTRIB_FLAG_SIGNED,
        GX2_ATTRIB_TYPE_16_16, GX2_ATTRIB_TYPE_16_16 | GX2_ATTRIB_FLAG_SIGNED,
        GX2_ATTRIB_TYPE_32_32_FLOAT};
    static const uint32_t kTriple[5] = {
        GX2_ATTRIB_TYPE_8_8_8_8, GX2_ATTRIB_TYPE_8_8_8_8 | GX2_ATTRIB_FLAG_SIGNED,
        GX2_ATTRIB_TYPE_16_16_16_16, GX2_ATTRIB_TYPE_16_16_16_16 | GX2_ATTRIB_FLAG_SIGNED,
        GX2_ATTRIB_TYPE_32_32_32_FLOAT};
    if (a->format == GX_GATHER_COLOR) return GX2_ATTRIB_FORMAT_UNORM_8_8_8_8;
    if (a->format == GX_GATHER_INDEX)
        return (GX2AttribFormat)(GX2_ATTRIB_TYPE_8_8_8_8 | GX2_ATTRIB_FLAG_SCALED);
    return (GX2AttribFormat)((a->comps == 2 ? kPair : kTriple)[a->format] | GX2_ATTRIB_FLAG_SCALED);
}

static bool build(Entry *e) {
    static uint8_t code[PROGRAM_BYTES];
    Gx2VsShape shape;
    Gx2VsRegs regs;
    const size_t size = gx_vs_gen(code, sizeof code, &e->key.key, &shape);
    if (size == 0 || !gx2_vs_regs(&regs, &shape)) return false;
    const GXGatherFormat *f = &e->key.format;
    GX2AttribStream streams[sizeof f->attr / sizeof f->attr[0]];
    for (uint32_t i = 0; i < f->count; ++i) {
        const GXGatherAttribute *a = &f->attr[i];
        streams[i] = (GX2AttribStream){
            .location = i, .buffer = 0, .offset = a->offset, .format = attribute_format(a),
            .type = GX2_ATTRIB_INDEX_PER_VERTEX, .aluDivisor = 0,
            .mask = GX2_SEL_MASK(GX2_SQ_SEL_X, GX2_SQ_SEL_Y,
                                 a->comps > 2 ? GX2_SQ_SEL_Z : GX2_SQ_SEL_0,
                                 a->comps > 3 ? GX2_SQ_SEL_W : GX2_SQ_SEL_1),
            .endianSwap = GX2_ENDIAN_SWAP_DEFAULT};
    }
    return gx2_bind_build_vertex(&e->program, code, size, &regs, streams, f->count);
}

static uint32_t hash_key(const ProgramKey *key) {
    const uint8_t *bytes = (const uint8_t *)key;
    uint32_t hash = 0x811C9DC5u;
    for (uint32_t i = 0; i < sizeof *key; ++i) hash = (hash ^ bytes[i]) * 0x01000193u;
    return hash;
}

static void retire_all(void) {
    for (uint32_t i = 0; i < TABLE_SIZE; ++i) {
        if (!s_table[i].used) continue;
        gx_stream_retire(s_table[i].program.vs_program);
        gx_stream_retire(s_table[i].program.fs_program);
    }
    memset(s_table, 0, sizeof s_table);
    s_entries = 0;
}

const Gx2VertexProgram *gx_vs_program(const GXVsKey *key, const GXGatherFormat *format) {
    ProgramKey wanted;
    memset(&wanted, 0, sizeof wanted);
    memcpy(&wanted.key, key, sizeof *key);
    memcpy(&wanted.format, format, sizeof *format);
    memset(wanted.format.scale, 0, sizeof wanted.format.scale);
    const uint32_t hash = hash_key(&wanted);
    if (s_entries == PROGRAMS_CAP) {
        uint32_t at = hash & (TABLE_SIZE - 1u);
        while (s_table[at].used && memcmp(&s_table[at].key, &wanted, sizeof wanted) != 0)
            at = (at + 1u) & (TABLE_SIZE - 1u);
        if (!s_table[at].used) retire_all();
    }
    for (uint32_t at = hash & (TABLE_SIZE - 1u);; at = (at + 1u) & (TABLE_SIZE - 1u)) {
        Entry *e = &s_table[at];
        if (e->used && (e->hash != hash || memcmp(&e->key, &wanted, sizeof wanted) != 0)) continue;
        if (!e->used) {
            e->used = true;
            e->hash = hash;
            e->key = wanted;
            ++s_entries;
            if (!build(e)) memset(&e->program, 0, sizeof e->program);
        }
        return e->program.vs_program ? &e->program : NULL;
    }
}

void gx_vs_free_programs(void) {
    for (uint32_t i = 0; i < TABLE_SIZE; ++i) gx2_bind_free_vertex(&s_table[i].program);
    memset(s_table, 0, sizeof s_table);
    s_entries = 0;
}

void gx_vs_set_rows(uint32_t first, const float (*rows)[4], uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        if (memcmp(s_rows[first + i], rows[i], sizeof rows[i]) == 0) continue;
        memcpy(s_rows[first + i], rows[i], sizeof rows[i]);
        s_row_dirty[first + i] = s_any_dirty = true;
    }
}

void gx_vs_touch_rows(void) {
    memset(s_row_dirty, true, sizeof s_row_dirty);
    s_any_dirty = true;
}

void gx_vs_upload_rows(void) {
    if (!s_any_dirty) return;
    s_any_dirty = false;
    for (uint32_t r = 0; r < GX_VS_REGISTERS;) {
        if (!s_row_dirty[r]) {
            ++r;
            continue;
        }
        const uint32_t first = r;
        uint32_t end = r + 1u;
        for (; r < GX_VS_REGISTERS && r < end + ROW_GAP; ++r) {
            if (!s_row_dirty[r]) continue;
            s_row_dirty[r] = false;
            end = r + 1u;
        }
        GX2SetVertexUniformReg(first * 4u, (end - first) * 4u, s_rows[first]);
    }
}
