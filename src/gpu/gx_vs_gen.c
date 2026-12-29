// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_vs_gen.h"

#include <math.h>
#include <string.h>

#include "gpu/r700_emit.h"

#define MAX_CF      64u
#define MAX_SLOTS   128u
#define EXPORT_POS0 60u
#define TINY_LENGTH2 1e-16f
#define TINY_DIVISOR 1e-8f

enum { X, Y, Z, W };
enum { AF_NONE = GX_XF_AF_NONE, AF_SPEC = GX_XF_AF_SPEC, AF_SPOT = GX_XF_AF_SPOT };

// An operand
typedef struct {
    uint16_t sel;
    uint8_t  chan;
    bool     neg;
    bool     relative;
} Src;

#define ZERO    ((Src){.sel = R700_ALU_SRC_0})
#define ONE     ((Src){.sel = R700_ALU_SRC_1})
#define HALF    ((Src){.sel = R700_ALU_SRC_0_5})
#define PREV(c) ((Src){.sel = R700_ALU_SRC_PV, .chan = (uint8_t)(c)})
#define PREV_SCALAR ((Src){.sel = R700_ALU_SRC_PS})
#define NO_GPR  0xFFu

static Src gpr(uint32_t reg, uint32_t chan) { return (Src){.sel = (uint16_t)reg, .chan = (uint8_t)chan}; }
static Src uniform(uint32_t reg, uint32_t chan) { return gpr(R700_ALU_SRC_CFILE(reg), chan); }
static Src indexed(uint32_t reg, uint32_t chan) {
    Src s = uniform(reg, chan);
    s.relative = true;
    return s;
}
static Src neg(Src s) { s.neg = !s.neg; return s; }

// Code is built in units that fit in one ALU clause.
typedef struct {
    R700Program p;
    R700Inst64  clause[MAX_SLOTS];
    uint32_t    clause_slots;
    R700Inst64  unit[MAX_SLOTS];
    uint32_t    unit_slots;
    uint32_t    group_start;
    float       literal[4];
    uint32_t    literals;
    uint32_t    next_gpr;
    uint32_t    max_gpr;
    bool        failed;
} Gen;

static uint32_t alloc_gpr(Gen *g) {
    const uint32_t reg = g->next_gpr++;
    if (g->next_gpr > g->max_gpr) g->max_gpr = g->next_gpr;
    return reg;
}

static Src literal(Gen *g, float value) {
    for (uint32_t i = 0; i < g->literals; ++i)
        if (g->literal[i] == value) return (Src){.sel = R700_ALU_SRC_LITERAL, .chan = (uint8_t)i};
    if (g->literals == 4) {
        g->failed = true;
        return ZERO;
    }
    g->literal[g->literals] = value;
    return (Src){.sel = R700_ALU_SRC_LITERAL, .chan = (uint8_t)g->literals++};
}

static void push(Gen *g, R700Inst64 inst) {
    if (g->unit_slots == MAX_SLOTS) g->failed = true;
    else g->unit[g->unit_slots++] = inst;
}

static void op2(Gen *g, uint32_t op, uint32_t dst, uint32_t chan, Src a, Src b) {
    const bool write = dst != NO_GPR;
    R700Inst64 i = r700_alu_op2(op, write ? dst : 0, chan, a.sel, a.chan, a.neg, b.sel, b.chan,
                                b.neg, false, write, false);
    i.w0 |= (uint32_t)a.relative << 9 | (uint32_t)b.relative << 22;
    push(g, i);
}

static void op3(Gen *g, uint32_t op, uint32_t dst, uint32_t chan, Src a, Src b, Src c) {
    R700Inst64 i = r700_alu_op3(op, dst == NO_GPR ? 127 : dst, chan, a.sel, a.chan, a.neg, b.sel,
                                b.chan, b.neg, c.sel, c.chan, c.neg, false, false);
    i.w0 |= (uint32_t)a.relative << 9 | (uint32_t)b.relative << 22;
    i.w1 |= (uint32_t)c.relative << 9;
    push(g, i);
}

static void end_group(Gen *g) {
    if (g->unit_slots == g->group_start) return;
    g->unit[g->unit_slots - 1].w0 |= 1u << 31;
    uint32_t bits[4] = {0};
    memcpy(bits, g->literal, sizeof bits);
    for (uint32_t i = 0; i < g->literals; i += 2) push(g, r700_alu_literal(bits[i], bits[i + 1]));
    g->group_start = g->unit_slots;
    g->literals = 0;
    memset(g->literal, 0, sizeof g->literal);
}

static void one2(Gen *g, uint32_t op, uint32_t dst, uint32_t chan, Src a, Src b) {
    op2(g, op, dst, chan, a, b);
    end_group(g);
}

static void end_clause(Gen *g) {
    if (g->clause_slots && !r700_prog_alu_clause(&g->p, g->clause, g->clause_slots, true))
        g->failed = true;
    g->clause_slots = 0;
}

static void end_unit(Gen *g) {
    end_group(g);
    if (g->clause_slots + g->unit_slots > MAX_SLOTS) end_clause(g);
    memcpy(g->clause + g->clause_slots, g->unit, g->unit_slots * sizeof g->unit[0]);
    g->clause_slots += g->unit_slots;
    g->unit_slots = g->group_start = 0;
}

static void dot4(Gen *g, uint32_t dst, uint32_t chan, const Src a[4], const Src b[4]) {
    for (uint32_t c = 0; c < 4; ++c) {
        Src s = a[c], t = b[c];
        R700Inst64 i = r700_alu_op2(R700_OP2_DOT4, dst == NO_GPR ? 0 : dst, c, s.sel, s.chan, s.neg,
                                    t.sel, t.chan, t.neg, false, dst != NO_GPR && c == chan, false);
        i.w0 |= (uint32_t)s.relative << 9 | (uint32_t)t.relative << 22;
        push(g, i);
    }
    end_group(g);
}

static void dot3(Gen *g, uint32_t dst, uint32_t chan, uint32_t a, bool a_uniform, uint32_t b) {
    Src s[4], t[4];
    for (uint32_t c = 0; c < 3; ++c) {
        s[c] = a_uniform ? uniform(a, c) : gpr(a, c);
        t[c] = gpr(b, c);
    }
    s[3] = t[3] = ZERO;
    dot4(g, dst, chan, s, t);
}

static void clamp01(Gen *g, uint32_t reg, uint32_t channels) {
    for (uint32_t c = 0; c < channels; ++c) op2(g, R700_OP2_MAX, reg, c, gpr(reg, c), ZERO);
    end_group(g);
    for (uint32_t c = 0; c < channels; ++c) op2(g, R700_OP2_MIN, reg, c, gpr(reg, c), ONE);
    end_group(g);
}

// Scale reg.xyz to unit length.
static void normalise(Gen *g, uint32_t reg) {
    dot3(g, NO_GPR, X, reg, false, reg);
    one2(g, R700_OP2_MAX, NO_GPR, X, PREV(X), literal(g, TINY_LENGTH2));
    one2(g, R700_OP2_RECIPSQRT_IEEE, NO_GPR, X, PREV(X), ZERO);
    for (uint32_t c = 0; c < 3; ++c) op2(g, R700_OP2_MUL, reg, c, gpr(reg, c), PREV_SCALAR);
    end_group(g);
}

static void load_address(Gen *g, Src index) {
    one2(g, R700_OP2_MOVA_FLOOR, NO_GPR, X, index, ZERO);
}

typedef struct {
    const GXVsKey *key;
    uint32_t index[3];     // attribute registers
    uint32_t pos, normal, color[2], tex[8];
    uint32_t raw_pos;
    uint32_t raw_normal;
    uint32_t view;
    uint32_t unit_normal;
} Inputs;

static Src matrix_index(const Inputs *in, uint32_t which) {
    const uint32_t word = which / 4u, chan = which % 4u;
    return word < in->key->index_words ? gpr(in->index[word], chan)
                                       : uniform(GX_VS_INDEX + word, chan);
}

static bool same_function(const XfLitChannel *a, const XfLitChannel *b) {
    return a->attnfunc == b->attnfunc && a->diffusefunc == b->diffusefunc;
}

// dst.chan = the light's intensity, given its direction in dir.xyz, the squared distance in dir.w,
// and N.L in dot.x.
static void light_factor(Gen *g, const Inputs *in, const XfLitChannel *ch, uint32_t light,
                         uint32_t dir, uint32_t dot, uint32_t dst, uint32_t chan) {
    const uint32_t row = GX_VS_LIGHT + light * GX_VS_LIGHT_ROWS;
    const bool spec = ch->attnfunc == AF_SPEC, spot = ch->attnfunc == AF_SPOT;
    const bool diffuse = ch->diffusefunc != GX_XF_DF_NONE;
    if (spec || spot) {
        dot3(g, NO_GPR, X, row + 5u, true, spec ? in->unit_normal : dir);
        one2(g, R700_OP2_MAX, dot, Y, PREV(X), ZERO);
        if (spec) {
            op3(g, R700_OP3_CNDGE, dot, Y, gpr(dot, X), gpr(dot, Y), ZERO);
            end_group(g);
        }
        op3(g, R700_OP3_MULADD, NO_GPR, X, uniform(row + 1u, Z), gpr(dot, Y), uniform(row + 1u, Y));
        end_group(g);
        op3(g, R700_OP3_MULADD, NO_GPR, X, gpr(dot, Y), PREV(X), uniform(row + 1u, X));
        end_group(g);
        one2(g, R700_OP2_MAX, dot, Z, PREV(X), ZERO);
        if (spec) {
            const uint32_t k = row + (diffuse ? 3u : 2u);
            op3(g, R700_OP3_MULADD, NO_GPR, X, uniform(k, Z), gpr(dot, Y), uniform(k, Y));
            end_group(g);
            op3(g, R700_OP3_MULADD, dot, W, gpr(dot, Y), PREV(X), uniform(k, X));
            end_group(g);
        } else {
            const uint32_t k = row + 2u;
            one2(g, R700_OP2_MAX, NO_GPR, X, gpr(dir, W), literal(g, TINY_LENGTH2));
            one2(g, R700_OP2_RECIPSQRT_IEEE, NO_GPR, X, PREV(X), ZERO);
            one2(g, R700_OP2_MUL, NO_GPR, X, gpr(dir, W), PREV_SCALAR);
            op3(g, R700_OP3_MULADD, NO_GPR, X, uniform(k, Y), PREV(X), uniform(k, X));
            end_group(g);
            op3(g, R700_OP3_MULADD, dot, W, uniform(k, Z), gpr(dir, W), PREV(X));
            end_group(g);
        }
        op2(g, R700_OP2_MAX, NO_GPR, X, gpr(dot, W), neg(gpr(dot, W)));
        end_group(g);
        op2(g, R700_OP2_ADD, dot, Y, PREV(X), literal(g, -TINY_DIVISOR));
        end_group(g);
        one2(g, R700_OP2_RECIP_IEEE, NO_GPR, X, gpr(dot, W), ZERO);
        op2(g, R700_OP2_MUL, NO_GPR, X, gpr(dot, Z), PREV_SCALAR);
        op3(g, R700_OP3_CNDGT, NO_GPR, Y, gpr(dot, Z), ONE, ZERO);
        end_group(g);
        op3(g, R700_OP3_CNDGT, dst, chan, gpr(dot, Y), PREV(X), PREV(Y));
        end_group(g);
    } else {
        one2(g, R700_OP2_MOV, dst, chan, ONE, ZERO);
    }
    if (diffuse) {
        if (ch->diffusefunc != GX_XF_DF_SIGN)
            op2(g, R700_OP2_MAX, NO_GPR, X, gpr(dot, X), ZERO);
        else
            op2(g, R700_OP2_MOV, NO_GPR, X, gpr(dot, X), ZERO);
        end_group(g);
        one2(g, R700_OP2_MUL, dst, chan, gpr(dst, chan), PREV(X));
    }
}

// Work out one colour channel in `out`.
static void lit_channel(Gen *g, const Inputs *in, uint32_t chan, uint32_t vertex_color, uint32_t out) {
    const XfLitChannel *cc = &in->key->color[chan], *ac = &in->key->alpha[chan];
    const uint32_t keep = g->next_gpr;
    const uint32_t acc = alloc_gpr(g), dir = alloc_gpr(g), dot = alloc_gpr(g), factor = alloc_gpr(g);
    const uint32_t ambient = GX_VS_COLOR + 2u + chan, material = GX_VS_COLOR + chan;

    for (uint32_t c = 0; c < 4; ++c) {
        const XfLitChannel *ch = c < 3 ? cc : ac;
        const bool vertex = ch->ambsource == GX_XF_AMBSRC_VTX;
        const Src color = !vertex ? uniform(ambient, c)
                        : vertex_color == NO_GPR ? ONE : gpr(vertex_color, c);
        op2(g, R700_OP2_MOV, acc, c, ch->enablelighting ? color : ONE, ZERO);
    }
    end_group(g);
    end_unit(g);

    const uint32_t rgb_mask = cc->enablelighting ? cc->light_mask : 0;
    const uint32_t a_mask = ac->enablelighting ? ac->light_mask : 0;
    for (uint32_t li = 0; li < GX_XF_NUM_LIGHTS; ++li) {
        const bool rgb = rgb_mask >> li & 1u, alpha = a_mask >> li & 1u;
        if (!rgb && !alpha) continue;
        const uint32_t row = GX_VS_LIGHT + li * GX_VS_LIGHT_ROWS;
        for (uint32_t c = 0; c < 3; ++c)
            op2(g, R700_OP2_ADD, dir, c, uniform(row + 4u, c), neg(gpr(in->view, c)));
        end_group(g);
        dot3(g, dir, W, dir, false, dir);
        one2(g, R700_OP2_MAX, NO_GPR, X, gpr(dir, W), literal(g, TINY_LENGTH2));
        one2(g, R700_OP2_RECIPSQRT_IEEE, NO_GPR, X, PREV(X), ZERO);
        for (uint32_t c = 0; c < 3; ++c) op2(g, R700_OP2_MUL, dir, c, gpr(dir, c), PREV_SCALAR);
        op2(g, R700_OP2_ADD, NO_GPR, W, gpr(dir, W), literal(g, -TINY_LENGTH2));
        end_group(g);
        for (uint32_t c = 0; c < 3; ++c)
            op3(g, R700_OP3_CNDGT, dir, c, PREV(W), gpr(dir, c), gpr(in->unit_normal, c));
        end_group(g);
        dot3(g, dot, X, dir, false, in->unit_normal);
        end_unit(g);

        const bool shared = rgb && alpha && same_function(cc, ac);
        if (rgb) light_factor(g, in, cc, li, dir, dot, factor, X);
        end_unit(g);
        if (alpha && !shared) light_factor(g, in, ac, li, dir, dot, factor, W);
        end_unit(g);
        if (rgb)
            for (uint32_t c = 0; c < 3; ++c)
                op3(g, R700_OP3_MULADD, acc, c, uniform(row, c), gpr(factor, X), gpr(acc, c));
        if (alpha)
            op3(g, R700_OP3_MULADD, acc, W, uniform(row, W), gpr(factor, shared ? X : W), gpr(acc, W));
        end_group(g);
        end_unit(g);
    }
    clamp01(g, acc, 4);
    for (uint32_t c = 0; c < 4; ++c) {
        const XfLitChannel *ch = c < 3 ? cc : ac;
        const Src color = ch->matsource != GX_XF_MATSRC_VTX ? uniform(material, c)
                        : vertex_color == NO_GPR ? ONE : gpr(vertex_color, c);
        op2(g, R700_OP2_MUL, out, c, color, gpr(acc, c));
    }
    end_unit(g);
    g->next_gpr = keep;
}

static void texgen(Gen *g, const Inputs *in, uint32_t t, const uint32_t *lit, uint32_t out) {
    const GXVsKey *key = in->key;
    const bool keep_q = key->keep_q >> t & 1u;
    if (t >= key->num_texgens) {
        const bool present = in->tex[t] != NO_GPR;
        for (uint32_t c = 0; c < 2; ++c)
            op2(g, R700_OP2_MUL, out, c, present ? gpr(in->tex[t], c) : ZERO,
                uniform(GX_VS_SCALE + 1u + t / 4u, t % 4u));
        op2(g, R700_OP2_MOV, out, Z, ONE, ZERO);
        end_unit(g);
        return;
    }
    const XfTexMtxInfo *info = &key->texgen[t];
    if (info->texgentype != GX_XF_TG_REGULAR) {
        const uint32_t from = lit[info->texgentype == GX_XF_TG_COLOR1];
        op2(g, R700_OP2_MOV, out, X, gpr(from, X), ZERO);
        op2(g, R700_OP2_MOV, out, Y, gpr(from, Y), ZERO);
        op2(g, R700_OP2_MOV, out, Z, ONE, ZERO);
        end_unit(g);
        return;
    }

    const uint32_t keep = g->next_gpr;
    const uint32_t tmp = alloc_gpr(g);
    const bool stq = info->projection == GX_XF_TEX_STQ;
    Src source[4] = {ZERO, ZERO, ONE, ONE};
    if (info->sourcerow == 0) {
        for (uint32_t c = 0; c < 3; ++c) source[c] = gpr(in->raw_pos, c);
    } else if (info->sourcerow == 1) {
        for (uint32_t c = 0; c < 3; ++c)
            source[c] = in->raw_normal == NO_GPR ? ZERO : gpr(in->raw_normal, c);
    } else if (info->sourcerow >= 5 && info->sourcerow < 13) {
        const uint32_t a = info->sourcerow - 5u;
        if (in->tex[a] == NO_GPR) {
            source[0] = source[1] = ZERO;
        } else {
            for (uint32_t c = 0; c < 2; ++c) {
                op2(g, R700_OP2_MUL, tmp, c, gpr(in->tex[a], c),
                    uniform(GX_VS_SCALE + 1u + a / 4u, a % 4u));
                source[c] = gpr(tmp, c);
            }
            end_group(g);
        }
    }
    if (info->inputform == 0) source[2] = ONE;

    load_address(g, matrix_index(in, t + 1u));
    for (uint32_t r = 0; r < (stq ? 3u : 2u); ++r) {
        Src m[4];
        for (uint32_t c = 0; c < 4; ++c) m[c] = indexed(GX_VS_POSITION + r, c);
        dot4(g, out, r, m, source);
    }
    if (!stq) one2(g, R700_OP2_MOV, out, Z, ONE, ZERO);
    end_unit(g);

    if (key->dual_tex && key->post[t].normalize) normalise(g, out);
    if (key->dual_tex) {
        for (uint32_t c = 0; c < 3; ++c) op2(g, R700_OP2_MOV, tmp, c, gpr(out, c), ZERO);
        end_group(g);
        const Src from[4] = {gpr(tmp, X), gpr(tmp, Y), gpr(tmp, Z), ONE};
        for (uint32_t r = 0; r < 3; ++r) {
            Src m[4];
            for (uint32_t c = 0; c < 4; ++c) m[c] = uniform(GX_VS_POST + ((key->post[t].index + r) & 63u), c);
            dot4(g, out, r, m, from);
        }
        end_unit(g);
    }
    if (stq || key->dual_tex) {
        for (uint32_t c = 0; c < 2; ++c) op2(g, R700_OP2_MUL, NO_GPR, c, gpr(out, c), HALF);
        end_group(g);
        for (uint32_t c = 0; c < 2; ++c) op2(g, R700_OP2_MAX, NO_GPR, c, PREV(c), neg(ONE));
        end_group(g);
        for (uint32_t c = 0; c < 2; ++c) op2(g, R700_OP2_MIN, NO_GPR, c, PREV(c), ONE);
        end_group(g);
        for (uint32_t c = 0; c < 2; ++c)
            op3(g, R700_OP3_CNDE, out, c, gpr(out, Z), PREV(c), gpr(out, c));
        if (keep_q) op3(g, R700_OP3_CNDE, out, Z, gpr(out, Z), ONE, gpr(out, Z));
    }
    end_unit(g);
    g->next_gpr = keep;
}

static uint32_t attribute_count(const GXVsKey *key) {
    return key->index_words + 1u + (key->has_normal ? 1u : 0u) + (key->has_color[0] ? 1u : 0u) +
           (key->has_color[1] ? 1u : 0u) + (uint32_t)__builtin_popcount(key->tex_attributes);
}

void gx_vs_gen_set_attributes(GXVsKey *key, const GXGatherFormat *format) {
    key->index_words = format->index_words;
    key->has_normal = format->has_normal;
    memcpy(key->has_color, format->has_color, sizeof key->has_color);
    key->tex_attributes = format->tex;
}

bool gx_vs_gen_key(GXVsKey *key, const XfConfig *xf, GXGatherNeeds *needs) {
    memset(needs, 0, sizeof *needs);
    key->num_chans = (uint8_t)(xf->num_color_chans > 2 ? 2 : xf->num_color_chans);
    key->num_texgens = (uint8_t)(xf->num_texgens > 8 ? 8 : xf->num_texgens);
    key->dual_tex = xf->dual_tex_enable;
    bool lit1 = key->emit_color1;
    for (uint32_t k = 0; k < key->num_texcoords; ++k) {
        const uint32_t t = key->slot[k];
        if (t >= key->num_texgens) {
            needs->tex |= (uint8_t)(1u << t);
            continue;
        }
        const XfTexMtxInfo *info = &xf->texmtx[t];
        if (info->texgentype == GX_XF_TG_EMBOSSMAP) return false;
        if (info->texgentype == GX_XF_TG_REGULAR && (info->sourcerow == 3 || info->sourcerow == 4))
            return false;
        lit1 |= info->texgentype == GX_XF_TG_COLOR1;
        key->texgen[t] = (XfTexMtxInfo){.texgentype = info->texgentype};
        if (info->texgentype != GX_XF_TG_REGULAR) continue;
        key->texgen[t].projection = info->projection;
        key->texgen[t].inputform = info->inputform;
        key->texgen[t].sourcerow = info->sourcerow;
        if (info->sourcerow == 1) needs->normal = true;
        if (info->sourcerow >= 5 && info->sourcerow < 13)
            needs->tex |= (uint8_t)(1u << (info->sourcerow - 5u));
        if (key->dual_tex) key->post[t] = xf->postmtx[t];
    }
    for (uint32_t k = 0; k < (lit1 ? 2u : 1u); ++k) {
        if (k >= key->num_chans) {
            needs->color[k] = true;
            continue;
        }
        const XfLitChannel *from[2] = {&xf->color_chan[k], &xf->alpha_chan[k]};
        XfLitChannel *to[2] = {&key->color[k], &key->alpha[k]};
        for (uint32_t i = 0; i < 2; ++i) {
            to[i]->matsource = from[i]->matsource;
            needs->color[k] |= from[i]->matsource == GX_XF_MATSRC_VTX ||
                               (from[i]->enablelighting && from[i]->ambsource == GX_XF_AMBSRC_VTX);
            if (!from[i]->enablelighting) continue;
            to[i]->enablelighting = 1;
            to[i]->ambsource = from[i]->ambsource;
            to[i]->light_mask = from[i]->light_mask;
            if (!from[i]->light_mask) continue;
            needs->normal = true;
            to[i]->diffusefunc = from[i]->diffusefunc;
            to[i]->attnfunc = from[i]->attnfunc == GX_XF_AF_DIR ? GX_XF_AF_NONE : from[i]->attnfunc;
        }
    }
    needs->color[0] |= needs->color[1];
    return true;
}

static bool uses_normals(const GXVsKey *key) {
    for (uint32_t k = 0; k < 2; ++k)
        if (key->color[k].light_mask || key->alpha[k].light_mask) return true;
    return false;
}

size_t gx_vs_gen(uint8_t *buf, size_t cap, const GXVsKey *key, Gx2VsShape *shape) {
    static Gen gen;
    Gen *g = &gen;
    memset(g, 0, sizeof *g);
    if (!buf || !key || !shape || !r700_prog_begin(&g->p, buf, cap, MAX_CF)) return 0;
    r700_prog_cf(&g->p, r700_cf(0, R700_CF_CALL_FS, 0, false, false, false));

    Inputs in = {.key = key, .normal = NO_GPR, .raw_normal = NO_GPR, .color = {NO_GPR, NO_GPR}};
    g->next_gpr = g->max_gpr = 1;
    for (uint32_t i = 0; i < 3; ++i) in.index[i] = i < key->index_words ? alloc_gpr(g) : NO_GPR;
    in.pos = alloc_gpr(g);
    if (key->has_normal) in.normal = alloc_gpr(g);
    for (uint32_t k = 0; k < 2; ++k)
        if (key->has_color[k]) in.color[k] = alloc_gpr(g);
    for (uint32_t t = 0; t < 8; ++t)
        in.tex[t] = key->tex_attributes >> t & 1u ? alloc_gpr(g) : NO_GPR;

    in.raw_pos = in.pos;
    for (uint32_t c = 0; c < 3; ++c)
        op2(g, R700_OP2_MUL, in.raw_pos, c, gpr(in.pos, c), uniform(GX_VS_SCALE, X));
    end_group(g);
    load_address(g, matrix_index(&in, 0));
    in.view = alloc_gpr(g);
    const Src from[4] = {gpr(in.raw_pos, X), gpr(in.raw_pos, Y), gpr(in.raw_pos, Z), ONE};
    for (uint32_t r = 0; r < 3; ++r) {
        Src m[4];
        for (uint32_t c = 0; c < 4; ++c) m[c] = indexed(GX_VS_POSITION + r, c);
        dot4(g, in.view, r, m, from);
    }
    end_unit(g);

    const uint32_t clip = alloc_gpr(g);
    for (uint32_t c = 0; c < 4; ++c)
        op2(g, R700_OP2_MUL, NO_GPR, c, gpr(in.view, X), uniform(GX_VS_PROJECTION, c));
    end_group(g);
    for (uint32_t r = 1; r < 3; ++r) {
        for (uint32_t c = 0; c < 4; ++c)
            op3(g, R700_OP3_MULADD, NO_GPR, c, gpr(in.view, r), uniform(GX_VS_PROJECTION + r, c),
                PREV(c));
        end_group(g);
    }
    for (uint32_t c = 0; c < 4; ++c)
        op2(g, R700_OP2_ADD, clip, c, uniform(GX_VS_PROJECTION + 3u, c), PREV(c));
    end_unit(g);

    if (key->has_normal) {
        in.raw_normal = in.normal;
        for (uint32_t c = 0; c < 3; ++c)
            op2(g, R700_OP2_MUL, in.normal, c, gpr(in.normal, c), uniform(GX_VS_SCALE, Y));
        end_unit(g);
    }
    if (uses_normals(key)) {
        in.unit_normal = alloc_gpr(g);
        if (key->has_normal) {
            one2(g, R700_OP2_MUL, NO_GPR, X, matrix_index(&in, 0), literal(g, 1.0f / 32.0f));
            one2(g, R700_OP2_FRACT, NO_GPR, X, PREV(X), ZERO);
            one2(g, R700_OP2_MUL, NO_GPR, X, PREV(X), literal(g, 32.0f));
            load_address(g, PREV(X));
            const Src n[4] = {gpr(in.normal, X), gpr(in.normal, Y), gpr(in.normal, Z), ZERO};
            for (uint32_t r = 0; r < 3; ++r) {
                Src m[4];
                for (uint32_t c = 0; c < 4; ++c) m[c] = indexed(GX_VS_NORMAL + r, c);
                dot4(g, in.unit_normal, r, m, n);
            }
            normalise(g, in.unit_normal);
        } else {
            op2(g, R700_OP2_MOV, in.unit_normal, X, ZERO, ZERO);
            op2(g, R700_OP2_MOV, in.unit_normal, Y, ZERO, ZERO);
            op2(g, R700_OP2_MOV, in.unit_normal, Z, ONE, ZERO);
        }
        end_unit(g);
    }

    bool need1 = key->emit_color1;
    for (uint32_t k = 0; k < key->num_texcoords; ++k)
        need1 |= key->slot[k] < key->num_texgens &&
                 key->texgen[key->slot[k]].texgentype == GX_XF_TG_COLOR1;
    uint32_t lit[2] = {NO_GPR, NO_GPR};
    for (uint32_t k = 0; k < (need1 ? 2u : 1u); ++k) {
        const uint32_t vertex = in.color[k] != NO_GPR ? in.color[k] : in.color[0];
        lit[k] = alloc_gpr(g);
        if (k < key->num_chans) {
            lit_channel(g, &in, k, vertex, lit[k]);
            continue;
        }
        for (uint32_t c = 0; c < 4; ++c)
            op2(g, R700_OP2_MOV, lit[k], c, vertex == NO_GPR ? ONE : gpr(vertex, c), ZERO);
        end_unit(g);
    }

    uint32_t coord[8] = {0};
    for (uint32_t k = 0; k < key->num_texcoords; ++k) {
        coord[k] = alloc_gpr(g);
        texgen(g, &in, key->slot[k], lit, coord[k]);
    }
    end_clause(g);

    static const uint8_t kXYZW[4] = {R700_CHAN_X, R700_CHAN_Y, R700_CHAN_Z, R700_CHAN_W};
    static const uint8_t kXY00[4] = {R700_CHAN_X, R700_CHAN_Y, R700_SEL_0, R700_SEL_0};
    static const uint8_t kXYZ0[4] = {R700_CHAN_X, R700_CHAN_Y, R700_CHAN_Z, R700_SEL_0};
    r700_prog_cf(&g->p, r700_cf_export(R700_EXPORT_POS, EXPORT_POS0, clip, kXYZW, false, true,
                                       R700_CF_EXPORT_DONE));
    const uint32_t params = 1u + (key->emit_color1 ? 1u : 0u) + key->num_texcoords +
                            (key->emit_fog ? 1u : 0u);
    for (uint32_t i = 0; i < params; ++i) {
        const uint32_t colors = key->emit_color1 ? 2u : 1u;
        const bool last = i + 1u == params, is_tex = i >= colors && i < colors + key->num_texcoords;
        const uint32_t reg = i < colors ? lit[i] : is_tex ? coord[i - colors] : clip;
        const uint8_t *sel = !is_tex ? kXYZW
                           : key->keep_q >> key->slot[i - colors] & 1u ? kXYZ0 : kXY00;
        r700_prog_cf(&g->p, r700_cf_export(R700_EXPORT_PARAM, i, reg, sel, last, false,
                                           last ? R700_CF_EXPORT_DONE : R700_CF_EXPORT));
    }
    if (g->failed) return 0;

    memset(shape, 0, sizeof *shape);
    shape->num_gprs = g->max_gpr;
    shape->stack_size = 1;
    shape->num_inputs = attribute_count(key);
    for (uint32_t i = 0; i < shape->num_inputs; ++i) shape->input_semantics[i] = (uint8_t)i;
    shape->num_exports = params;
    for (uint32_t i = 0; i < params; ++i) shape->export_semantics[i] = (uint8_t)i;
    return r700_prog_finalize(&g->p);
}

static void rgba_row(uint32_t rgba, float out[4]) {
    for (uint32_t c = 0; c < 4; ++c) out[c] = (float)(rgba >> (24u - 8u * c) & 0xFFu) / 255.0f;
}

void gx_vs_gen_light_rows(const XfLight *light, float out[GX_VS_LIGHT_ROWS][4]) {
    memset(out, 0, GX_VS_LIGHT_ROWS * sizeof out[0]);
    rgba_row(light->color, out[0]);
    const float *d = light->distatt;
    const float len2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    const float inv = len2 > TINY_LENGTH2 ? 1.0f / sqrtf(len2) : 0.0f;
    for (uint32_t c = 0; c < 3; ++c) {
        out[1][c] = light->cosatt[c];
        out[2][c] = d[c];
        out[3][c] = d[c] * inv;
        out[4][c] = light->pos[c];
        out[5][c] = light->dir[c];
    }
}

void gx_vs_gen_color_rows(const XfConfig *xf, float out[4][4]) {
    for (uint32_t k = 0; k < 2; ++k) {
        rgba_row(xf->mat_color[k], out[k]);
        rgba_row(xf->amb_color[k], out[2 + k]);
    }
}
