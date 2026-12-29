// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/tev_shader_gen.h"

#include <string.h>

#include "gpu/r700_emit.h"

// Reserve 48 CF slots so bodies start at byte 0x180.
// This is enough for 16 stages plus the reg init clause and the export.
#define TEV_PS_MAX_CF 128

#define TEV_PS_REG_CFILE_BASE 0u

#define TEV_PS_PV_GPR 127u
#define TEV_PS_ALPHA_GPR 126u
#define TEV_PS_IND_MTX_CFILE_BASE 10u
#define TEV_PS_FOG_COLOR_CFILE 16u
#define TEV_PS_FOG_PARAM_CFILE 17u

// A 2D texture is sampled with coordinates (x, y, 0, x).
static const uint8_t kCoord2D[4] = {R700_SEL_X, R700_SEL_Y, R700_SEL_0, R700_SEL_X};
static const uint8_t kSelXYZW[4] = {R700_CHAN_X, R700_CHAN_Y, R700_CHAN_Z, R700_CHAN_W};

// GPR allocation for a generated program.
typedef struct {
    uint32_t ras[2];        // rasterised colours 0 and 1
    bool     has_ras1;
    uint32_t coord_gpr[8];  // interpolant GPR per texcoord index
    bool     coord_used[8];
    uint32_t ind_sample[4];
    bool     ind_used[4];
    uint32_t coord_tmp;
    uint32_t ind_offset;    // scratch for the indirect unit
    uint32_t texel;
    uint32_t bump;
    bool     has_bump;
    uint32_t ncoord;
    uint32_t reg[4];        // PREV, C0, C1, C2
    uint32_t low[4];
    uint32_t low_mask;
    uint32_t loaded;        // registers (numbered as in TevConfig.wide) no longer in the cfile only
    uint32_t tex;
    uint32_t tex_reg[GX_TEV_MAX_STAGES];
    uint32_t early;         // stages whose texture is sampled before any combiner runs
    uint32_t sampled;
    uint32_t active[GX_TEV_MAX_STAGES];
    uint32_t konst;         // current-stage konst colour
    uint32_t fixed;         // post-TEV fixed-function scratch
    uint32_t blend_source;  // source one alpha for destination alpha override
    uint32_t num_gprs;
    uint32_t fog_coord;
} TevPsAlloc;

#define HALF_COLOR 1u
#define HALF_ALPHA 2u

#define MAX_EARLY_SAMPLES 4u

// Fields of a stage's indirect control.
#define IND_STAGE(ind)       ((ind) & 3u)
#define IND_FORMAT(ind)      (((ind) >> 2) & 3u)
#define IND_BIAS(ind)        (((ind) >> 4) & 7u)
#define IND_BUMP(ind)        (((ind) >> 7) & 3u)
#define IND_MATRIX(ind)      (((ind) >> 9) & 3u)
#define IND_MATRIX_KIND(ind) (((ind) >> 11) & 3u)
#define IND_WRAP(ind, ch)    (((ind) >> (13u + 3u * (ch))) & 7u)
#define IND_ADD_PREVIOUS     (1u << 20)
#define IND_SAMPLING         (3u << 7 | 3u << 9 | 3u << 11)

static uint32_t stage_indirect(const TevConfig *cfg, uint32_t s)
{
    const uint32_t ind = cfg->stage[s].indirect;
    return IND_STAGE(ind) < cfg->num_ind_stages ? ind : ind & ~IND_SAMPLING;
}

static bool stage_samples_indirect(const TevConfig *cfg, uint32_t s)
{
    const uint32_t ind = stage_indirect(cfg, s);
    return IND_MATRIX(ind) || IND_BUMP(ind);
}

static bool uses_add_previous(const TevConfig *cfg)
{
    for (uint32_t s = 0; s < cfg->num_stages; ++s)
        if (cfg->stage[s].indirect & IND_ADD_PREVIOUS) return true;
    return false;
}

// Whether stage `s` works on its coordinate in texels rather than sampling at it directly.
static bool stage_in_texels(const TevConfig *cfg, uint32_t s)
{
    const uint32_t ind = stage_indirect(cfg, s);
    if (uses_add_previous(cfg)) return true;
    return cfg->stage[s].tex_enable && (IND_MATRIX(ind) || IND_WRAP(ind, 0) || IND_WRAP(ind, 1));
}

static uint32_t texcoord_mask(const TevConfig *cfg)
{
    uint32_t used = 0;
    for (uint32_t s = 0; s < cfg->num_stages; ++s) {
        if (cfg->stage[s].tex_enable || stage_in_texels(cfg, s))
            used |= 1u << (cfg->stage[s].texcoord & 7u);
        if (stage_samples_indirect(cfg, s))
            used |= 1u << (cfg->indirect_stage[IND_STAGE(cfg->stage[s].indirect)].texcoord & 7u);
    }
    return used;
}

static uint32_t list_bits(uint32_t mask, uint8_t out[8])
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < 8; ++i)
        if (mask >> i & 1u) out[n++] = (uint8_t)i;
    return n;
}

uint32_t tev_shader_gen_texcoords(const TevConfig *cfg, uint8_t slots[8])
{
    return list_bits(texcoord_mask(cfg), slots);
}

uint32_t tev_shader_gen_texmaps(const TevConfig *cfg, uint8_t maps[8])
{
    uint32_t used = 0;
    for (uint32_t s = 0; s < cfg->num_stages; ++s) {
        if (cfg->stage[s].tex_enable) used |= 1u << (cfg->stage[s].texmap & 7u);
        if (stage_samples_indirect(cfg, s))
            used |= 1u << (cfg->indirect_stage[IND_STAGE(cfg->stage[s].indirect)].texmap & 7u);
    }
    return list_bits(used, maps);
}

static uint32_t color_reads(uint32_t sel)
{
    return sel < 8u ? 1u << sel : 0u;
}

static uint32_t alpha_reads(uint32_t sel)
{
    return sel < 4u ? 2u << (2u * sel) : 0u;
}

typedef struct {
    enum { TERM_VALUE, TERM_INPUT, TERM_PREVIOUS } kind;
    uint8_t sel;
    bool    low;
    bool    neg;
    float   value;
} Term;

typedef struct {
    enum { STEP_MOV, STEP_ADD, STEP_MUL, STEP_MULADD } op;
    Term term[3];
} Step;

// The colour or alpha half of an arithmetic stage.
typedef struct {
    Step     step[4];
    uint32_t count;
    uint32_t dest;
    bool     clamp;
} Half;

static Term value_term(float value)
{
    return (Term){.kind = TERM_VALUE, .value = value};
}

static Term negate(Term t, bool negated)
{
    if (!negated) return t;
    if (t.kind == TERM_VALUE) t.value = -t.value;
    else t.neg = !t.neg;
    return t;
}

static bool is_value(Term t, float value)
{
    return t.kind == TERM_VALUE && t.value == value;
}

static Term input_term(const TevStage *st, bool alpha, uint8_t sel, bool low)
{
    const uint8_t ksel = alpha ? st->kasel : st->kcsel;
    const bool konst = sel == (alpha ? GX_CA_KONST : GX_CC_KONST);
    const bool ras = alpha ? sel == GX_CA_RASA : sel == GX_CC_RASC || sel == GX_CC_RASA;
    if (sel == (alpha ? GX_CA_ZERO : GX_CC_ZERO) || (ras && st->colorchan == GX_RAS_ZERO))
        return value_term(0.0f);
    if (!st->tex_enable && (alpha ? sel == GX_CA_TEXA : sel == GX_CC_TEXC || sel == GX_CC_TEXA))
        return value_term(1.0f);
    if (!alpha && sel == GX_CC_ONE) return value_term(1.0f);
    if (!alpha && sel == GX_CC_HALF) return value_term(0.5f);
    if (konst && ksel <= 7) return value_term((float)(8 - ksel) / 8.0f);
    if (konst && ksel < (alpha ? 16 : 12)) return value_term(0.0f);
    return (Term){.kind = TERM_INPUT, .sel = sel, .low = low};
}

static float scale_value(uint8_t s)
{
    switch (s) {
        case GX_TS_2: return 2.0f;
        case GX_TS_4: return 4.0f;
        case GX_TS_HALF: return 0.5f;
        default: return 1.0f;
    }
}

static float bias_value(uint8_t b)
{
    switch (b) {
        case GX_TB_ADDHALF: return 128.0f / 255.0f;
        case GX_TB_SUBHALF: return -128.0f / 255.0f;
        default: return 0.0f;  // GX_TB_ZERO
    }
}

// scale * (d +- (a + c * (b - a)) + bias).
static Half plan_half(const TevStage *st, bool alpha)
{
    const TevCombiner *cb = alpha ? &st->alpha : &st->color;
    const Term a = input_term(st, alpha, cb->a, true), b = input_term(st, alpha, cb->b, true);
    const Term c = input_term(st, alpha, cb->c, true), previous = {.kind = TERM_PREVIOUS};
    Term d = input_term(st, alpha, cb->d, false);
    const float scale = scale_value(cb->scale);
    float offset = bias_value(cb->bias) * scale;
    const bool sub = cb->op == GX_TEV_SUB;
    Half h = {.dest = cb->dest, .clamp = cb->clamp};
#define STEP(kind, ...) h.step[h.count++] = (Step){kind, {__VA_ARGS__}}

    if (d.kind == TERM_VALUE) {
        offset += d.value * scale;
        d = value_term(0.0f);
        if (scale == 1.0f) {
            d.value = offset;
            offset = 0.0f;
        }
    }
    bool rescale = scale != 1.0f || offset != 0.0f;
    const bool no_d = is_value(d, 0.0f);
    const bool same = a.kind == b.kind && a.sel == b.sel && a.value == b.value;

    if (is_value(c, 0.0f) || is_value(c, 1.0f) || same) {
        const Term x = negate(is_value(c, 1.0f) ? b : a, sub);
        const bool no_x = is_value(x, 0.0f);
        if (!no_x && !no_d) {
            STEP(STEP_ADD, d, x);
        } else if (rescale) {
            STEP(STEP_MULADD, no_x ? d : x, value_term(scale), value_term(offset));
            rescale = false;
        } else {
            STEP(STEP_MOV, no_x ? d : x);
        }
    } else if (is_value(a, 0.0f)) {
        if (no_d) STEP(STEP_MUL, negate(c, sub), b);
        else      STEP(STEP_MULADD, negate(c, sub), b, d);
    } else {
        Term p = c, q = previous;
        if (is_value(b, 0.0f)) {
            p = negate(c, true);
            q = a;
        } else if (a.kind == TERM_VALUE && b.kind == TERM_VALUE) {
            q = value_term(b.value - a.value);
        } else {
            STEP(STEP_ADD, b, negate(a, true));
        }
        STEP(STEP_MULADD, negate(p, sub && no_d), q, negate(a, sub && no_d));
        if (!no_d) STEP(STEP_ADD, d, negate(previous, sub));
    }
    if (rescale) STEP(STEP_MULADD, previous, value_term(scale), value_term(offset));
#undef STEP
    return h;
}

static bool compares(const TevStage *st, bool alpha)
{
    return (alpha ? st->alpha.bias : st->color.bias) == GX_TB_COMPARE;
}

static uint32_t half_reads(const TevStage *st, bool alpha, bool low_only)
{
    const TevCombiner *c = &st->color, *a = &st->alpha;
    uint32_t reads = 0;
    if (compares(st, alpha)) {
        reads = color_reads(c->a) | color_reads(c->b);
        if (alpha) {
            reads |= alpha_reads(a->a) | alpha_reads(a->b) | alpha_reads(a->c);
            if (!low_only) reads |= alpha_reads(a->d);
        } else {
            reads |= color_reads(c->c);
            if (!low_only) reads |= color_reads(c->d);
        }
        return reads;
    }
    const Half h = plan_half(st, alpha);
    for (uint32_t i = 0; i < h.count; ++i)
        for (uint32_t t = 0; t < 3; ++t) {
            const Term *term = &h.step[i].term[t];
            if (term->kind == TERM_INPUT && (term->low || !low_only))
                reads |= alpha ? alpha_reads(term->sel) : color_reads(term->sel);
        }
    return reads;
}

static uint32_t stage_low_reads(const TevStage *st)
{
    return half_reads(st, false, true) | half_reads(st, true, true);
}

static uint32_t half_dest(const TevStage *st, bool alpha)
{
    return alpha ? 2u << (2u * st->alpha.dest) : 1u << (2u * st->color.dest);
}

static bool half_is_idle(const TevStage *st, bool alpha, uint32_t wide)
{
    if (compares(st, alpha)) return false;
    const Half h = plan_half(st, alpha);
    const Term *t = &h.step[0].term[0];
    if (h.count != 1 || h.step[0].op != STEP_MOV || t->kind != TERM_INPUT || t->neg ||
        (alpha ? alpha_reads(t->sel) : color_reads(t->sel)) != half_dest(st, alpha))
        return false;
    return !(wide & half_dest(st, alpha)) || (!t->low && !h.clamp);
}

static bool half_selects(const TevStage *st, bool alpha, uint8_t color_sel, uint8_t alpha_sel)
{
    const TevCombiner *c = &st->color, *a = &st->alpha;
    const bool color_compared = c->a == color_sel || c->b == color_sel;
    if (!alpha) return color_compared || c->c == color_sel || c->d == color_sel;
    return a->a == alpha_sel || a->b == alpha_sel || a->c == alpha_sel || a->d == alpha_sel ||
           (compares(st, true) && color_compared);
}

static bool half_uses_texture(const TevStage *st, bool alpha)
{
    return half_selects(st, alpha, GX_CC_TEXC, GX_CA_TEXA) ||
           half_selects(st, alpha, GX_CC_TEXA, GX_CA_TEXA);
}

// Whether the combiner can leave bytes 0...255.
static bool leaves_byte(const TevCombiner *c, uint32_t zero, bool wide_d)
{
    if (c->clamp) return false;
    if (c->bias == GX_TB_COMPARE) return wide_d || (c->d != zero && c->c != zero);
    if (c->bias != GX_TB_ZERO || c->scale == GX_TS_2 || c->scale == GX_TS_4) return true;
    if (c->a == zero && (c->b == zero || c->c == zero)) return wide_d;
    return c->d != zero || c->op == GX_TEV_SUB;
}

static bool overflows(const TevCombiner *c, uint32_t zero, bool wide_d)
{
    if (c->clamp) return false;
    if (c->bias == GX_TB_COMPARE) return wide_d && c->c != zero;
    const bool no_blend = c->a == zero && (c->b == zero || c->c == zero);
    const float bias = c->bias == GX_TB_ADDHALF ? 128.0f : c->bias == GX_TB_SUBHALF ? -128.0f : 0.0f;
    float low = wide_d ? -1024.0f : 0.0f, high = wide_d ? 1023.0f : c->d == zero ? 0.0f : 255.0f;
    if (!no_blend && c->op == GX_TEV_SUB) low -= 255.0f;
    else if (!no_blend) high += 255.0f;
    const float scale = scale_value(c->scale);
    return (low + bias) * scale < -1024.0f || (high + bias) * scale > 1023.0f;
}

static uint32_t overflowing_halves(const TevStage *st, uint32_t wide)
{
    return (overflows(&st->color, GX_CC_ZERO, wide & color_reads(st->color.d)) ? HALF_COLOR : 0u) |
           (overflows(&st->alpha, GX_CA_ZERO, wide & alpha_reads(st->alpha.d)) ? HALF_ALPHA : 0u);
}

static uint32_t wide_after_stage(const TevStage *st, uint32_t wide)
{
    const uint32_t color = 1u << (2u * st->color.dest), alpha = 2u << (2u * st->alpha.dest);
    const bool color_wide = leaves_byte(&st->color, GX_CC_ZERO,
                                        wide & color_reads(st->color.d));
    const bool alpha_wide = leaves_byte(&st->alpha, GX_CA_ZERO, wide & alpha_reads(st->alpha.d));
    wide &= ~(color | alpha);
    return wide | (color_wide ? color : 0u) | (alpha_wide ? alpha : 0u);
}

static uint32_t output_bits(const TevConfig *cfg)
{
    const TevStage *last = &cfg->stage[cfg->num_stages - 1u];
    return 1u << (2u * last->color.dest) | 2u << (2u * last->alpha.dest);
}

uint8_t tev_shader_gen_wide_inputs(const TevConfig *cfg)
{
    uint32_t used = 0;
    for (uint32_t bit = 0; bit < 8; ++bit) {
        if (!(cfg->wide >> bit & 1u)) continue;
        uint32_t with = 1u << bit, without = 0;
        for (uint32_t s = 0; s < cfg->num_stages; ++s) {
            const TevStage *st = &cfg->stage[s];
            if (((with ^ without) & stage_low_reads(st)) ||
                overflowing_halves(st, with) != overflowing_halves(st, without) ||
                half_is_idle(st, false, with) != half_is_idle(st, false, without) ||
                half_is_idle(st, true, with) != half_is_idle(st, true, without))
                used |= 1u << bit;
            with = wide_after_stage(&cfg->stage[s], with);
            without = wide_after_stage(&cfg->stage[s], without);
        }
        if ((with ^ without) & output_bits(cfg)) used |= 1u << bit;
    }
    return (uint8_t)used;
}

static uint32_t f32_bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static bool uses_ras1(const TevConfig *cfg)
{
    for (uint32_t s = 0; s < cfg->num_stages; ++s)
        if (cfg->stage[s].colorchan == GX_RAS_COLOR1)
            return true;
    return false;
}

// One resolved ALU operand.
typedef struct { uint32_t sel; uint32_t chan; } AluSrc;

bool tev_shader_gen_reads_depth(const TevConfig *cfg)
{
    return cfg->pixel.fog_type != 0 || (cfg->pixel.ztex_export && cfg->pixel.ztex_op == 1);
}

static bool stage_uses_konst(const TevStage *st)
{
    const TevCombiner *c = &st->color;
    const TevCombiner *al = &st->alpha;
    if (c->a == GX_CC_KONST || c->b == GX_CC_KONST || c->c == GX_CC_KONST ||
        c->d == GX_CC_KONST)
        return true;
    return al->a == GX_CA_KONST || al->b == GX_CA_KONST ||
           al->c == GX_CA_KONST || al->d == GX_CA_KONST;
}

static bool applies_ztexture(const TevConfig *cfg)
{
    return cfg->pixel.ztex_op != 0 && (cfg->pixel.fog_type != 0 || cfg->pixel.ztex_export);
}

static uint32_t plan_stages(const TevConfig *cfg, TevPsAlloc *a)
{
    uint32_t wide[GX_TEV_MAX_STAGES], out_of_range = cfg->wide;
    for (uint32_t s = 0; s < cfg->num_stages; ++s) {
        wide[s] = out_of_range;
        out_of_range = wide_after_stage(&cfg->stage[s], out_of_range);
    }
    uint32_t live = output_bits(cfg), touched = live;
    for (uint32_t s = cfg->num_stages; s-- > 0;) {
        const TevStage *st = &cfg->stage[s];
        uint32_t written = 0, read = 0;
        for (uint32_t alpha = 0; alpha < 2; ++alpha) {
            if (!(live & half_dest(st, alpha)) || half_is_idle(st, alpha, wide[s])) continue;
            a->active[s] |= alpha ? HALF_ALPHA : HALF_COLOR;
            written |= half_dest(st, alpha);
            read |= half_reads(st, alpha, false);
            if (st->tex_enable && half_uses_texture(st, alpha)) a->sampled |= 1u << s;
        }
        live = (live & ~written) | read;
        touched |= written | read;
    }
    if (applies_ztexture(cfg) && cfg->stage[cfg->num_stages - 1u].tex_enable)
        a->sampled |= 1u << (cfg->num_stages - 1u);
    return touched;
}

static uint32_t active_low_reads(const TevConfig *cfg, const TevPsAlloc *a, uint32_t s)
{
    const TevStage *st = &cfg->stage[s];
    return (a->active[s] & HALF_COLOR ? half_reads(st, false, true) : 0u) |
           (a->active[s] & HALF_ALPHA ? half_reads(st, true, true) : 0u);
}

// Give each sample a register.
static uint32_t plan_samples(const TevConfig *cfg, TevPsAlloc *a, uint32_t next)
{
    uint32_t held = 0;
    for (uint32_t s = 0; s < cfg->num_stages; ++s) {
        const TevStage *st = &cfg->stage[s];
        if (!(a->sampled >> s & 1u) || stage_in_texels(cfg, s) || (cfg->rescaled >> s & 1u)) continue;
        uint32_t first = 0;
        while (first < s && !((a->early >> first & 1u) && cfg->stage[first].texmap == st->texmap &&
                              cfg->stage[first].texcoord == st->texcoord))
            ++first;
        if (first == s) {
            if (held == MAX_EARLY_SAMPLES) continue;
            ++held;
        }
        a->tex_reg[s] = first < s ? a->tex_reg[first] : next++;
        a->early |= 1u << s;
    }
    if (a->sampled & ~a->early) a->tex = next++;
    for (uint32_t s = 0; s < cfg->num_stages; ++s)
        if (!(a->early >> s & 1u)) a->tex_reg[s] = a->tex;
    return next;
}

static void plan_alloc(const TevConfig *cfg, TevPsAlloc *a)
{
    memset(a, 0, sizeof(*a));
    a->ras[0] = 0;
    a->has_ras1 = uses_ras1(cfg);

    const uint32_t coords = texcoord_mask(cfg);
    bool any_coord_math = false, any_indirect = false;
    for (uint32_t tc = 0; tc < 8; ++tc) a->coord_used[tc] = coords >> tc & 1u;
    for (uint32_t s = 0; s < cfg->num_stages; ++s) {
        const uint32_t ind = stage_indirect(cfg, s);
        any_coord_math |= stage_in_texels(cfg, s) || (cfg->rescaled >> s & 1u);
        if (!stage_samples_indirect(cfg, s)) continue;
        a->ind_used[IND_STAGE(ind)] = true;
        any_indirect = true;
        a->has_bump |= IND_BUMP(ind) != 0;
    }
    uint32_t next = 1;
    if (a->has_ras1) a->ras[1] = next++;
    for (uint32_t tc = 0; tc < 8; ++tc)
        if (a->coord_used[tc]) { a->coord_gpr[tc] = next++; a->ncoord++; }

    if (tev_shader_gen_reads_depth(cfg)) a->fog_coord = next++;

    const uint32_t touched = plan_stages(cfg, a);
    for (uint32_t i = 0; i < 4; ++i)
        if (i == 0 || touched >> (2u * i) & 3u) a->reg[i] = next++;
    bool konst = false;
    for (uint32_t s = 0; s < cfg->num_stages; ++s)
        konst |= a->active[s] && stage_uses_konst(&cfg->stage[s]);
    if (konst) a->konst = next++;
    a->num_gprs = plan_samples(cfg, a, next);
    for (uint32_t i = 0; i < 4; ++i)
        if (a->ind_used[i]) a->ind_sample[i] = a->num_gprs++;
    if (any_coord_math || any_indirect) {
        a->coord_tmp = a->num_gprs++;
        a->ind_offset = a->num_gprs++;
        a->texel = a->num_gprs++;
    }
    if (a->has_bump) a->bump = a->num_gprs++;
    uint32_t wide = cfg->wide, low = 0;
    for (uint32_t s = 0; s < cfg->num_stages; ++s) {
        low |= wide & active_low_reads(cfg, a, s);
        wide = wide_after_stage(&cfg->stage[s], wide);
    }
    for (uint32_t i = 0; i < 4; ++i)
        if (low >> (2u * i) & 3u) a->low[i] = a->num_gprs++;
    if (cfg->pixel.alpha_test_enable || cfg->pixel.fog_type != 0 || cfg->pixel.ztex_export)
        a->fixed = a->num_gprs++;
    if (cfg->pixel.dst_alpha_enable)
        a->blend_source = a->num_gprs++;
}

// Colour-combiner input select to operand for output channel ch (0..2).
static AluSrc resolve_cc(const TevPsAlloc *a, uint8_t sel, uint32_t ch)
{
    AluSrc r = {R700_ALU_SRC_0, 0};
    switch (sel) {
        case GX_CC_CPREV: r.sel = a->reg[0]; r.chan = ch; break;
        case GX_CC_APREV: r.sel = a->reg[0]; r.chan = 3; break;
        case GX_CC_C0:    r.sel = a->reg[1]; r.chan = ch; break;
        case GX_CC_A0:    r.sel = a->reg[1]; r.chan = 3; break;
        case GX_CC_C1:    r.sel = a->reg[2]; r.chan = ch; break;
        case GX_CC_A1:    r.sel = a->reg[2]; r.chan = 3; break;
        case GX_CC_C2:    r.sel = a->reg[3]; r.chan = ch; break;
        case GX_CC_A2:    r.sel = a->reg[3]; r.chan = 3; break;
        case GX_CC_ONE:   r.sel = R700_ALU_SRC_1;   r.chan = 0; break;
        case GX_CC_HALF:  r.sel = R700_ALU_SRC_0_5; r.chan = 0; break;
        case GX_CC_KONST: r.sel = a->konst; r.chan = ch; break;
        case GX_CC_ZERO:  r.sel = R700_ALU_SRC_0;   r.chan = 0; break;
        default: break;
    }
    return r;
}

// Resolve including the swap-tabled texture and rasterised inputs.
static AluSrc resolve_cc_full(const TevConfig *cfg, const TevPsAlloc *a,
                              uint32_t s, uint8_t sel, uint32_t ch)
{
    const TevStage *st = &cfg->stage[s];
    const uint8_t *tsw = cfg->swap[st->tswap];
    const uint8_t *rsw = cfg->swap[st->rswap];
    bool ras_zero = st->colorchan == GX_RAS_ZERO;
    uint32_t ras = st->colorchan == GX_RAS_COLOR1 && a->has_ras1 ? a->ras[1] : a->ras[0];
    const uint32_t tex = st->tex_enable ? a->tex : R700_ALU_SRC_1;
    AluSrc r;
    switch (sel) {
        case GX_CC_TEXC: r.sel = tex; r.chan = tsw[ch]; return r;
        case GX_CC_TEXA: r.sel = tex; r.chan = tsw[3];  return r;
        case GX_CC_RASC:
            if (st->colorchan == 5 || st->colorchan == 6) {
                r.sel = a->bump; r.chan = st->colorchan == 6 ? R700_CHAN_Y : R700_CHAN_X;
            } else if (ras_zero) { r.sel = R700_ALU_SRC_0; r.chan = 0; }
            else          { r.sel = ras; r.chan = rsw[ch]; }
            return r;
        case GX_CC_RASA:
            if (st->colorchan == 5 || st->colorchan == 6) {
                r.sel = a->bump; r.chan = st->colorchan == 6 ? R700_CHAN_Y : R700_CHAN_X;
            } else if (ras_zero) { r.sel = R700_ALU_SRC_0; r.chan = 0; }
            else          { r.sel = ras; r.chan = rsw[3]; }
            return r;
        default: return resolve_cc(a, sel, ch);
    }
}

// Alpha combiner input select to operand.
static AluSrc resolve_ca(const TevConfig *cfg, const TevPsAlloc *a, uint32_t s,
                         uint8_t sel)
{
    const TevStage *st = &cfg->stage[s];
    const uint8_t *tsw = cfg->swap[st->tswap];
    const uint8_t *rsw = cfg->swap[st->rswap];
    bool ras_zero = st->colorchan == GX_RAS_ZERO;
    uint32_t ras = st->colorchan == GX_RAS_COLOR1 && a->has_ras1 ? a->ras[1] : a->ras[0];
    AluSrc r = {R700_ALU_SRC_0, 0};
    switch (sel) {
        case GX_CA_APREV: r.sel = a->reg[0]; r.chan = 3; break;
        case GX_CA_A0:    r.sel = a->reg[1]; r.chan = 3; break;
        case GX_CA_A1:    r.sel = a->reg[2]; r.chan = 3; break;
        case GX_CA_A2:    r.sel = a->reg[3]; r.chan = 3; break;
        case GX_CA_TEXA:  r.sel = st->tex_enable ? a->tex : R700_ALU_SRC_1; r.chan = tsw[3]; break;
        case GX_CA_RASA:
            if (st->colorchan == 5 || st->colorchan == 6) {
                r.sel = a->bump; r.chan = st->colorchan == 6 ? R700_CHAN_Y : R700_CHAN_X;
            } else if (!ras_zero) { r.sel = ras; r.chan = rsw[3]; }
            break;
        case GX_CA_KONST: r.sel = a->konst; r.chan = 3; break;
        case GX_CA_ZERO:  break;
        default: break;
    }
    return r;
}

// Resolve a konst select for one output channel.
static AluSrc resolve_konst(uint8_t ksel, uint32_t ch, bool alpha,
                            uint32_t lit_chan, float *frac, bool *need_lit)
{
    AluSrc r = {R700_ALU_SRC_0, 0};
    if (ksel <= 7) {  // constant fraction (8-ksel)/8
        *frac = (float)(8 - ksel) / 8.0f;
        *need_lit = true;
        r.sel = R700_ALU_SRC_LITERAL;
        r.chan = lit_chan;
        return r;
    }
    if (!alpha && ksel >= 12 && ksel <= 15) {  // K0..K3 rgb
        r.sel = R700_ALU_SRC_CFILE(TEV_PS_KONST_CFILE_BASE + (ksel - 12));
        r.chan = ch;
        return r;
    }
    if (ksel >= 16 && ksel <= 31) {  // K0..K3 single channel R/G/B/A
        uint32_t idx = (ksel - 16) & 3u;
        uint32_t src_chan = (ksel - 16) >> 2;  // 0=R,1=G,2=B,3=A
        r.sel = R700_ALU_SRC_CFILE(TEV_PS_KONST_CFILE_BASE + idx);
        r.chan = src_chan;
        return r;
    }
    return r;
}

// Append the four channel konst materialisation group into buf.
static uint32_t emit_konst_group(const TevStage *st, const TevPsAlloc *a,
                                 R700Inst64 *buf)
{
    uint32_t n = 0;
    float cfrac = 0.0f, afrac = 0.0f;
    bool color_lit = false, alpha_lit = false;
    AluSrc csrc[3];
    for (uint32_t ch = 0; ch < 3; ++ch)
        csrc[ch] = resolve_konst(st->kcsel, ch, false, R700_CHAN_X, &cfrac, &color_lit);
    AluSrc asrc = resolve_konst(st->kasel, 3, true, R700_CHAN_X, &afrac, &alpha_lit);

    for (uint32_t ch = 0; ch < 4; ++ch) {
        AluSrc s = (ch < 3) ? csrc[ch] : asrc;
        buf[n++] = r700_alu_op2(R700_OP2_MOV, a->konst, ch,
                                s.sel, s.chan, false,
                                R700_ALU_SRC_0, 0, false,
                                false, true, ch >= 2);
        if (ch == 2 && color_lit) buf[n++] = r700_alu_literal(f32_bits(cfrac), 0);
    }
    if (alpha_lit) buf[n++] = r700_alu_literal(f32_bits(afrac), 0);
    return n;
}

static AluSrc low_byte(const TevPsAlloc *a, AluSrc src)
{
    for (uint32_t i = 0; i < 4; ++i)
        if (src.sel == a->reg[i] && a->low_mask >> (2u * i + (src.chan == R700_CHAN_W)) & 1u)
            src.sel = a->low[i];
    return src;
}

static AluSrc resolve_cc_low(const TevConfig *cfg, const TevPsAlloc *a, uint32_t s, uint8_t sel,
                             uint32_t ch)
{
    return low_byte(a, resolve_cc_full(cfg, a, s, sel, ch));
}

static AluSrc resolve_ca_low(const TevConfig *cfg, const TevPsAlloc *a, uint32_t s, uint8_t sel)
{
    return low_byte(a, resolve_ca(cfg, a, s, sel));
}

static uint32_t emit_low_byte(uint32_t dst, uint32_t src, uint32_t mask, R700Inst64 *buf)
{
    uint32_t n = 0, last = 0;
    for (uint32_t ch = 0; ch < 4; ++ch)
        if (mask >> ch & 1u) last = ch;
#define EACH_CHANNEL(inst) \
    for (uint32_t ch = 0; ch < 4; ++ch) \
        if (mask >> ch & 1u) buf[n++] = (inst)
    EACH_CHANNEL(r700_alu_op3(R700_OP3_MULADD, dst, ch, src, ch, false,
                              R700_ALU_SRC_LITERAL, R700_CHAN_X, false,
                              R700_ALU_SRC_LITERAL, R700_CHAN_Y, false, false, ch == last));
    buf[n++] = r700_alu_literal(f32_bits(255.0f / 256.0f), f32_bits(0.5f / 256.0f));
    EACH_CHANNEL(r700_alu_op2(R700_OP2_FRACT, dst, ch, dst, ch, false, R700_ALU_SRC_0, 0, false,
                              false, true, ch == last));
    EACH_CHANNEL(r700_alu_op2(R700_OP2_MUL, dst, ch, dst, ch, false,
                              R700_ALU_SRC_LITERAL, R700_CHAN_X, false, false, true, ch == last));
    buf[n++] = r700_alu_literal(f32_bits(256.0f), 0);
    EACH_CHANNEL(r700_alu_op2(R700_OP2_FLOOR, dst, ch, dst, ch, false, R700_ALU_SRC_0, 0, false,
                              false, true, ch == last));
    EACH_CHANNEL(r700_alu_op2(R700_OP2_MUL, dst, ch, dst, ch, false,
                              R700_ALU_SRC_LITERAL, R700_CHAN_X, false, false, true, ch == last));
    buf[n++] = r700_alu_literal(f32_bits(1.0f / 255.0f), 0);
#undef EACH_CHANNEL
    return n;
}

static uint32_t channel_mask(uint32_t bits)
{
    return (bits & 1u ? 7u : 0u) | (bits & 2u ? 8u : 0u);
}

static uint32_t emit_saturate(uint32_t reg, uint32_t mask, R700Inst64 *buf)
{
    static const float kLimit[2] = {-1024.0f / 255.0f, 1023.0f / 255.0f};
    uint32_t n = 0;
    for (uint32_t i = 0; i < 2; ++i) {
        for (uint32_t ch = 0; ch < 4; ++ch)
            if (mask >> ch & 1u)
                buf[n++] = r700_alu_op2(i ? R700_OP2_MIN : R700_OP2_MAX, reg, ch, reg, ch, false,
                                        R700_ALU_SRC_LITERAL, R700_CHAN_X, false, false, true,
                                        mask >> ch == 1u);
        buf[n++] = r700_alu_literal(f32_bits(kLimit[i]), 0);
    }
    return n;
}

static uint32_t emit_result(const TevConfig *cfg, const TevPsAlloc *a, uint32_t wide,
                            R700Inst64 *buf)
{
    const TevStage *last = &cfg->stage[cfg->num_stages - 1u];
    const uint32_t from[2] = {last->color.dest, last->alpha.dest};
    uint32_t n = 0;
    for (uint32_t half = 0; half < 2; ++half) {
        const uint32_t src = a->reg[from[half]];
        if (wide >> (2u * from[half] + half) & 1u) {
            n += emit_low_byte(a->reg[0], src, channel_mask(1u << half), buf + n);
        } else if (from[half] != 0) {
            const uint32_t first = half ? 3u : 0u, end = half ? 4u : 3u;
            for (uint32_t ch = first; ch < end; ++ch)
                buf[n++] = r700_alu_op2(R700_OP2_MOV, a->reg[0], ch, src, ch, false,
                                        R700_ALU_SRC_0, 0, false, false, true, ch + 1u == end);
        }
    }
    return n;
}

static uint32_t emit_load(TevPsAlloc *a, uint32_t bits, R700Inst64 *buf)
{
    uint32_t n = 0;
    bits &= ~a->loaded;
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t mask = channel_mask(bits >> (2u * i));
        for (uint32_t ch = 0; ch < 4; ++ch)
            if (mask >> ch & 1u)
                buf[n++] = r700_alu_op2(R700_OP2_MOV, a->reg[i], ch,
                                        R700_ALU_SRC_CFILE(TEV_PS_REG_CFILE_BASE + i), ch, false,
                                        R700_ALU_SRC_0, 0, false, false, true, mask >> ch == 1u);
    }
    a->loaded |= bits;
    return n;
}

typedef struct {
    float    value[4];
    uint32_t count;
} Literals;

static bool term_source(const TevConfig *cfg, const TevPsAlloc *a, uint32_t s, const Term *t,
                        uint32_t ch, bool konst_loaded, Literals *literals, AluSrc *out, bool *neg)
{
    const TevStage *st = &cfg->stage[s];
    const bool alpha = ch == R700_CHAN_W;
    *neg = t->neg;
    if (t->kind == TERM_PREVIOUS) {
        *out = (AluSrc){R700_ALU_SRC_PV, ch};
        return true;
    }
    if (t->kind == TERM_VALUE) {
        const float size = t->value < 0.0f ? -t->value : t->value;
        *neg = t->value < 0.0f;
        *out = (AluSrc){size == 0.0f ? R700_ALU_SRC_0 : size == 1.0f ? R700_ALU_SRC_1
                                                                     : R700_ALU_SRC_0_5, 0};
        if (size == 0.0f || size == 1.0f || size == 0.5f) return true;
        uint32_t i = 0;
        while (i < literals->count && literals->value[i] != size) ++i;
        if (i == 4) return false;
        if (i == literals->count) literals->value[literals->count++] = size;
        *out = (AluSrc){R700_ALU_SRC_LITERAL, i};
        return true;
    }
    if (!konst_loaded && t->sel == (alpha ? GX_CA_KONST : GX_CC_KONST)) {
        float fraction;
        bool literal = false;
        *out = resolve_konst(alpha ? st->kasel : st->kcsel, ch, alpha, 0, &fraction, &literal);
        return !literal;
    }
    const uint32_t reg = alpha ? alpha_reads(t->sel) : color_reads(t->sel);
    *out = alpha ? resolve_ca(cfg, a, s, t->sel) : resolve_cc_full(cfg, a, s, t->sel, ch);
    if (t->low) *out = low_byte(a, *out);
    if (reg && !(reg & a->loaded))
        out->sel = R700_ALU_SRC_CFILE(TEV_PS_REG_CFILE_BASE + (alpha ? t->sel : t->sel / 2u));
    return true;
}

// Run one or both halves side by side so that they finish in the same group.
static uint32_t emit_halves(const TevConfig *cfg, uint32_t s, const TevPsAlloc *a, uint32_t halves,
                            bool konst_loaded, R700Inst64 *buf)
{
    static const uint32_t kOp2[] = {[STEP_MOV] = R700_OP2_MOV, [STEP_ADD] = R700_OP2_ADD,
                                    [STEP_MUL] = R700_OP2_MUL};
    const Half half[2] = {plan_half(&cfg->stage[s], false), plan_half(&cfg->stage[s], true)};
    uint32_t groups = 0, n = 0;
    for (uint32_t h = 0; h < 2; ++h)
        if ((halves >> h & 1u) && half[h].count > groups) groups = half[h].count;
    for (uint32_t g = 0; g < groups; ++g) {
        Literals literals = {.count = 0};
        uint32_t slots = 0;
        for (uint32_t ch = 0; ch < 4; ++ch) {
            const Half *h = &half[ch == R700_CHAN_W];
            if (!(halves >> (ch == R700_CHAN_W) & 1u) || g + h->count < groups) continue;
            const uint32_t at = g + h->count - groups;
            const Step *step = &h->step[at];
            const bool final = at + 1u == h->count;
            const uint32_t dst = final ? a->reg[h->dest] : TEV_PS_PV_GPR;
            AluSrc src[3] = {{R700_ALU_SRC_0, 0}, {R700_ALU_SRC_0, 0}, {R700_ALU_SRC_0, 0}};
            bool neg[3] = {false};
            const uint32_t terms = step->op == STEP_MOV ? 1 : step->op == STEP_MULADD ? 3 : 2;
            for (uint32_t t = 0; t < terms; ++t)
                if (!term_source(cfg, a, s, &step->term[t], ch, konst_loaded, &literals, &src[t],
                                 &neg[t]))
                    return 0;
            buf[n + slots++] = step->op == STEP_MULADD
                ? r700_alu_op3(R700_OP3_MULADD, dst, ch, src[0].sel, src[0].chan, neg[0],
                               src[1].sel, src[1].chan, neg[1], src[2].sel, src[2].chan, neg[2],
                               final && h->clamp, false)
                : r700_alu_op2(kOp2[step->op], dst, ch, src[0].sel, src[0].chan, neg[0],
                               src[1].sel, src[1].chan, neg[1], final && h->clamp, true, false);
        }
        n += slots;
        buf[n - 1u].w0 |= 1u << 31;
        for (uint32_t i = 0; i < literals.count; i += 2)
            buf[n++] = r700_alu_literal(f32_bits(literals.value[i]),
                                        i + 1u < literals.count ? f32_bits(literals.value[i + 1u]) : 0);
    }
    return r700_alu_schedule(buf, n) ? n : 0;
}

static uint32_t emit_arith(const TevConfig *cfg, uint32_t s, const TevPsAlloc *a, uint32_t halves,
                           bool konst_loaded, R700Inst64 *buf)
{
    uint32_t n = emit_halves(cfg, s, a, halves, konst_loaded, buf);
    if (n || halves != (HALF_COLOR | HALF_ALPHA)) return n;
    n = emit_halves(cfg, s, a, HALF_COLOR, konst_loaded, buf);
    if (!n) return 0;
    const uint32_t alpha = emit_halves(cfg, s, a, HALF_ALPHA, konst_loaded, buf + n);
    return alpha ? n + alpha : 0;
}

static uint32_t emit_raw_diff(R700Inst64 *buf, const AluSrc ta[3], const AluSrc tb[3],
                          AluSrc ta_a, AluSrc tb_a, uint8_t mode, bool alpha_a8,
                          bool *per_channel)
{
    uint32_t n = 0;
    *per_channel = false;

    if (alpha_a8) {  // A8
        buf[n++] = r700_alu_op2(R700_OP2_ADD, TEV_PS_PV_GPR, R700_CHAN_X,
                                ta_a.sel, ta_a.chan, false,
                                tb_a.sel, tb_a.chan, true, false, true, true);
        return n;
    }
    if (mode == 0) {  // R8
        buf[n++] = r700_alu_op2(R700_OP2_ADD, TEV_PS_PV_GPR, R700_CHAN_X,
                                ta[0].sel, ta[0].chan, false,
                                tb[0].sel, tb[0].chan, true, false, true, true);
        return n;
    }
    if (mode == 3) {  // RGB8
        for (uint32_t ch = 0; ch < 3; ++ch)
            buf[n++] = r700_alu_op2(R700_OP2_ADD, TEV_PS_PV_GPR, ch,
                                    ta[ch].sel, ta[ch].chan, false,
                                    tb[ch].sel, tb[ch].chan, true,
                                    false, true, ch == 2);
        *per_channel = true;
        return n;
    }
    // GR16 / BGR24
    static const float kPlace[3] = {1.0f, 256.0f, 65536.0f};
    for (uint32_t side = 0; side < 2; ++side) {
        const AluSrc *term = side ? tb : ta;
        for (uint32_t ch = 1; ch <= mode; ++ch) {
            const AluSrc sum = ch == 1 ? term[0] : (AluSrc){TEV_PS_PV_GPR, side};
            buf[n++] = r700_alu_op3(R700_OP3_MULADD, TEV_PS_PV_GPR, side,
                                    term[ch].sel, term[ch].chan, false,
                                    R700_ALU_SRC_LITERAL, R700_CHAN_X, false,
                                    sum.sel, sum.chan, false, false, true);
            buf[n++] = r700_alu_literal(f32_bits(kPlace[ch]), 0);
        }
    }
    // PV.x = packed(a) - packed(b)
    buf[n++] = r700_alu_op2(R700_OP2_ADD, TEV_PS_PV_GPR, R700_CHAN_X,
                            TEV_PS_PV_GPR, R700_CHAN_X, false,
                            TEV_PS_PV_GPR, R700_CHAN_Y, true, false, true, true);
    return n;
}

static uint32_t emit_diff(R700Inst64 *buf, const AluSrc ta[3], const AluSrc tb[3],
                          AluSrc ta_a, AluSrc tb_a, uint8_t mode, bool alpha_a8,
                          bool *per_channel)
{
    uint32_t n = emit_raw_diff(buf, ta, tb, ta_a, tb_a, mode, alpha_a8, per_channel);
    const uint32_t channels = *per_channel ? 3 : 1;
    for (uint32_t ch = 0; ch < channels; ++ch)
        buf[n++] = r700_alu_op3(R700_OP3_MULADD, TEV_PS_PV_GPR, ch, R700_ALU_SRC_PV, ch, false,
                                R700_ALU_SRC_LITERAL, R700_CHAN_X, false, R700_ALU_SRC_0_5, 0,
                                false, false, ch + 1u == channels);
    buf[n++] = r700_alu_literal(f32_bits(255.0f), 0);
    for (uint32_t ch = 0; ch < channels; ++ch)
        buf[n++] = r700_alu_op2(R700_OP2_FLOOR, TEV_PS_PV_GPR, ch, R700_ALU_SRC_PV, ch, false,
                                R700_ALU_SRC_0, 0, false, false, true, ch + 1u == channels);
    return n;
}

// GX comparison combiner
static uint32_t emit_color_compare(const TevConfig *cfg, uint32_t s,
                                   const TevPsAlloc *a, R700Inst64 *buf)
{
    const TevCombiner *cc = &cfg->stage[s].color;
    uint32_t cnd = (cc->op == GX_TEV_SUB) ? R700_OP3_CNDE : R700_OP3_CNDGT;
    AluSrc ta[3], tb[3];
    for (uint32_t ch = 0; ch < 3; ++ch) {
        ta[ch] = resolve_cc_low(cfg, a, s, cc->a, ch);
        tb[ch] = resolve_cc_low(cfg, a, s, cc->b, ch);
    }
    AluSrc unused = {R700_ALU_SRC_0, 0};
    bool per_channel;
    uint32_t n = emit_diff(buf, ta, tb, unused, unused, cc->scale, false,
                           &per_channel);
    for (uint32_t ch = 0; ch < 3; ++ch) {  // sel.ch = compare ? c.ch : 0
        AluSrc cv = resolve_cc_low(cfg, a, s, cc->c, ch);
        uint32_t dchan = per_channel ? ch : R700_CHAN_X;
        buf[n++] = r700_alu_op3(cnd, TEV_PS_PV_GPR, ch,
                                R700_ALU_SRC_PV, dchan, false,
                                cv.sel, cv.chan, false,
                                R700_ALU_SRC_0, 0, false, false, ch == 2);
    }
    uint32_t dst = a->reg[cc->dest];
    for (uint32_t ch = 0; ch < 3; ++ch) {  // dest.ch = d.ch + sel.ch
        AluSrc dv = resolve_cc_full(cfg, a, s, cc->d, ch);
        buf[n++] = r700_alu_op2(R700_OP2_ADD, dst, ch,
                                R700_ALU_SRC_PV, ch, false,
                                dv.sel, dv.chan, false, cc->clamp, true, ch == 2);
    }
    return n;
}

// GX comparison combiner for alpha
static uint32_t emit_alpha_compare(const TevConfig *cfg, uint32_t s,
                                   const TevPsAlloc *a, R700Inst64 *buf)
{
    const TevCombiner *cc = &cfg->stage[s].color;
    const TevCombiner *ca = &cfg->stage[s].alpha;
    uint32_t cnd = (ca->op == GX_TEV_SUB) ? R700_OP3_CNDE : R700_OP3_CNDGT;
    bool a8 = ca->scale == 3;
    AluSrc ta[3], tb[3];
    for (uint32_t ch = 0; ch < 3; ++ch) {
        ta[ch] = resolve_cc_low(cfg, a, s, cc->a, ch);
        tb[ch] = resolve_cc_low(cfg, a, s, cc->b, ch);
    }
    AluSrc ta_a = resolve_ca_low(cfg, a, s, ca->a);
    AluSrc tb_a = resolve_ca_low(cfg, a, s, ca->b);
    bool per_channel;
    uint32_t n = emit_diff(buf, ta, tb, ta_a, tb_a, ca->scale, a8, &per_channel);

    AluSrc cv = resolve_ca_low(cfg, a, s, ca->c);  // sel.w = compare ? c.a : 0
    buf[n++] = r700_alu_op3(cnd, TEV_PS_PV_GPR, R700_CHAN_W,
                            R700_ALU_SRC_PV, R700_CHAN_X, false,
                            cv.sel, cv.chan, false,
                            R700_ALU_SRC_0, 0, false, false, true);
    AluSrc dv = resolve_ca(cfg, a, s, ca->d);  // dest.w = d.a + sel.w
    buf[n++] = r700_alu_op2(R700_OP2_ADD, TEV_PS_ALPHA_GPR, R700_CHAN_W,
                            R700_ALU_SRC_PV, R700_CHAN_W, false,
                            dv.sel, dv.chan, false, ca->clamp, true, true);
    return n;
}

// Emit one stage's combiner into the ALU body buffer.
static uint32_t emit_stage(const TevConfig *cfg, uint32_t s, TevPsAlloc *a, R700Inst64 *buf)
{
    const TevStage *st = &cfg->stage[s];
    const uint32_t halves = a->active[s];
    const bool ccmp = (halves & HALF_COLOR) && compares(st, false);
    const bool acmp = (halves & HALF_ALPHA) && compares(st, true);
    uint32_t n = 0, reads = 0, written = 0;
    for (uint32_t h = 0; h < 2; ++h)
        if (halves >> h & 1u) {
            reads |= half_reads(st, h, false);
            written |= half_dest(st, h);
        }
    if (halves && !ccmp && !acmp) n = emit_arith(cfg, s, a, halves, false, buf);
    if (halves && n == 0) {
        n = emit_load(a, reads, buf);
        if (stage_uses_konst(st)) n += emit_konst_group(st, a, buf + n);
        if (acmp) n += emit_alpha_compare(cfg, s, a, buf + n);
        if (ccmp) n += emit_color_compare(cfg, s, a, buf + n);
        const uint32_t rest = halves & ~((ccmp ? HALF_COLOR : 0u) | (acmp ? HALF_ALPHA : 0u));
        if (rest) n += emit_arith(cfg, s, a, rest, true, buf + n);
        if (acmp)
            buf[n++] = r700_alu_op2(R700_OP2_MOV, a->reg[st->alpha.dest], R700_CHAN_W,
                                    TEV_PS_ALPHA_GPR, R700_CHAN_W, false,
                                    R700_ALU_SRC_0, 0, false, false, true, true);
    }
    a->loaded |= written;
    return n;
}

// Write dst.xy = a.xy * b
static uint32_t emit_scale_xy(R700Inst64 *buf, uint32_t dst, uint32_t src, uint32_t scale,
                              uint32_t chan)
{
    for (uint32_t ch = 0; ch < 2; ++ch)
        buf[ch] = r700_alu_op2(R700_OP2_MUL, dst, ch, src, ch, false, scale, chan + ch, false,
                               false, true, ch == 1);
    return 2;
}

// Round to the 1/128 texel steps the WiiU counts coordinates in.
static uint32_t emit_snap_xy(R700Inst64 *buf, uint32_t gpr)
{
    uint32_t n = 0;
    for (uint32_t ch = 0; ch < 2; ++ch)
        buf[n++] = r700_alu_op3(R700_OP3_MULADD, gpr, ch, gpr, ch, false,
                                R700_ALU_SRC_LITERAL, R700_CHAN_X, false,
                                R700_ALU_SRC_0_5, 0, false, false, ch == 1);
    buf[n++] = r700_alu_literal(f32_bits(128.0f), 0);
    for (uint32_t ch = 0; ch < 2; ++ch)
        buf[n++] = r700_alu_op2(R700_OP2_FLOOR, gpr, ch, gpr, ch, false, R700_ALU_SRC_0, 0, false,
                                false, true, ch == 1);
    for (uint32_t ch = 0; ch < 2; ++ch)
        buf[n++] = r700_alu_op2(R700_OP2_MUL, gpr, ch, gpr, ch, false,
                                R700_ALU_SRC_LITERAL, R700_CHAN_X, false, false, true, ch == 1);
    buf[n++] = r700_alu_literal(f32_bits(1.0f / 128.0f), 0);
    return n;
}

static const uint8_t kIndirectChan[3] = {R700_CHAN_W, R700_CHAN_Z, R700_CHAN_Y};

static uint32_t emit_bump_alpha(uint32_t ind, const TevPsAlloc *a, R700Inst64 *buf)
{
    static const float kRange[4] = {256.0f, 8.0f, 16.0f, 32.0f};
    const uint32_t sample = a->ind_sample[IND_STAGE(ind)];
    const float range = kRange[IND_FORMAT(ind)];
    uint32_t n = 0;
    buf[n++] = r700_alu_op3(R700_OP3_MULADD, a->bump, R700_CHAN_X,
                            sample, kIndirectChan[IND_BUMP(ind) - 1u], false,
                            R700_ALU_SRC_LITERAL, R700_CHAN_X, false,
                            R700_ALU_SRC_0_5, 0, false, false, true);
    buf[n++] = r700_alu_literal(f32_bits(255.0f), 0);
    buf[n++] = r700_alu_op2(R700_OP2_FLOOR, a->bump, R700_CHAN_X, a->bump, R700_CHAN_X, false,
                            R700_ALU_SRC_0, 0, false, false, true, true);
    buf[n++] = r700_alu_op2(R700_OP2_MUL, a->bump, R700_CHAN_X, a->bump, R700_CHAN_X, false,
                            R700_ALU_SRC_LITERAL, R700_CHAN_X, false, false, true, true);
    buf[n++] = r700_alu_literal(f32_bits(1.0f / range), 0);
    buf[n++] = r700_alu_op2(R700_OP2_FRACT, a->bump, R700_CHAN_X, a->bump, R700_CHAN_X, false,
                            R700_ALU_SRC_0, 0, false, false, true, true);
    buf[n++] = r700_alu_op2(R700_OP2_MUL, a->bump, R700_CHAN_X, a->bump, R700_CHAN_X, false,
                            R700_ALU_SRC_LITERAL, R700_CHAN_X, false, false, true, true);
    buf[n++] = r700_alu_literal(f32_bits(32.0f), 0);
    buf[n++] = r700_alu_op2(R700_OP2_FLOOR, a->bump, R700_CHAN_X, a->bump, R700_CHAN_X, false,
                            R700_ALU_SRC_0, 0, false, false, true, true);
    buf[n++] = r700_alu_op2(R700_OP2_MUL, a->bump, R700_CHAN_Y, a->bump, R700_CHAN_X, false,
                            R700_ALU_SRC_LITERAL, R700_CHAN_X, false, false, true, true);
    buf[n++] = r700_alu_literal(f32_bits(0.25f), 0);
    buf[n++] = r700_alu_op2(R700_OP2_FLOOR, a->bump, R700_CHAN_Y, a->bump, R700_CHAN_Y, false,
                            R700_ALU_SRC_0, 0, false, false, true, true);
    buf[n++] = r700_alu_op2(R700_OP2_MUL, a->bump, R700_CHAN_X, a->bump, R700_CHAN_X, false,
                            R700_ALU_SRC_LITERAL, R700_CHAN_X, false, false, true, true);
    buf[n++] = r700_alu_literal(f32_bits(8.0f / 255.0f), 0);
    buf[n++] = r700_alu_op3(R700_OP3_MULADD, a->bump, R700_CHAN_Y,
                            a->bump, R700_CHAN_Y, false,
                            R700_ALU_SRC_LITERAL, R700_CHAN_X, false,
                            a->bump, R700_CHAN_X, false, false, true);
    buf[n++] = r700_alu_literal(f32_bits(1.0f / 255.0f), 0);
    return n;
}

// coord_tmp.xy = the indirect offset of a stage in texels.
static uint32_t emit_indirect_offset(uint32_t ind, uint32_t coord, uint32_t size,
                                     const TevPsAlloc *a, R700Inst64 *buf)
{
    static const float kShift[4] = {1.0f, 1.0f / 8.0f, 1.0f / 16.0f, 1.0f / 32.0f};
    const uint32_t sample = a->ind_sample[IND_STAGE(ind)], v = a->ind_offset;
    const uint32_t format = IND_FORMAT(ind), bias = IND_BIAS(ind), kind = IND_MATRIX_KIND(ind);
    const uint32_t row = TEV_PS_IND_MTX_CFILE_BASE + (IND_MATRIX(ind) - 1u) * 2u;
    uint32_t n = 0;

    // v = the biased S, T, and U.
    for (uint32_t ch = 0; ch < 3; ++ch)
        buf[n++] = r700_alu_op3(R700_OP3_MULADD, v, ch, sample, kIndirectChan[ch], false,
                                R700_ALU_SRC_LITERAL, R700_CHAN_X, false,
                                R700_ALU_SRC_0_5, 0, false, false, ch == 2);
    buf[n++] = r700_alu_literal(f32_bits(255.0f), 0);
    for (uint32_t ch = 0; ch < 3; ++ch)
        buf[n++] = r700_alu_op2(R700_OP2_FLOOR, v, ch, v, ch, false, R700_ALU_SRC_0, 0, false,
                                false, true, ch == 2);
    if (format != 0) {
        for (uint32_t ch = 0; ch < 3; ++ch)
            buf[n++] = r700_alu_op2(R700_OP2_MUL, v, ch, v, ch, false,
                                    R700_ALU_SRC_LITERAL, R700_CHAN_X, false,
                                    false, true, ch == 2);
        buf[n++] = r700_alu_literal(f32_bits(kShift[format]), 0);
        for (uint32_t ch = 0; ch < 3; ++ch)
            buf[n++] = r700_alu_op2(R700_OP2_FLOOR, v, ch, v, ch, false, R700_ALU_SRC_0, 0, false,
                                    false, true, ch == 2);
    }
    if (bias != 0) {
        for (uint32_t ch = 0; ch < 3; ++ch)
            buf[n++] = r700_alu_op2(R700_OP2_ADD, v, ch, v, ch, false,
                                    bias >> ch & 1u ? R700_ALU_SRC_LITERAL : R700_ALU_SRC_0, 0,
                                    false, false, true, ch == 2);
        buf[n++] = r700_alu_literal(f32_bits(format == 0 ? -128.0f : 1.0f), 0);
    }

    if (kind == 0) {
        for (uint32_t term = 0; term < 3; ++term)
            for (uint32_t ch = 0; ch < 2; ++ch)
                buf[n++] = r700_alu_op3(R700_OP3_MULADD, TEV_PS_PV_GPR, ch, v, term, false,
                                        R700_ALU_SRC_CFILE(row + ch), term, false,
                                        term ? R700_ALU_SRC_PV : R700_ALU_SRC_0, term ? ch : 0,
                                        false, false, ch == 1);
        for (uint32_t ch = 0; ch < 2; ++ch)
            buf[n++] = r700_alu_op2(R700_OP2_MUL, a->coord_tmp, ch, R700_ALU_SRC_PV, ch, false,
                                    R700_ALU_SRC_CFILE(row), R700_CHAN_W, false,
                                    false, true, ch == 1);
        return n;
    }
    n += emit_scale_xy(buf + n, a->coord_tmp, coord, R700_ALU_SRC_CFILE(size), R700_CHAN_X);
    const uint32_t by = kind == 1 ? R700_CHAN_X : R700_CHAN_Y;
    for (uint32_t ch = 0; ch < 2; ++ch)
        buf[n++] = r700_alu_op2(R700_OP2_MUL, a->coord_tmp, ch, a->coord_tmp, ch, false,
                                v, by, false, false, true, ch == 1);
    for (uint32_t ch = 0; ch < 2; ++ch)
        buf[n++] = r700_alu_op2(R700_OP2_MUL, a->coord_tmp, ch, a->coord_tmp, ch, false,
                                R700_ALU_SRC_CFILE(row), R700_CHAN_W, false, false, true, ch == 1);
    for (uint32_t ch = 0; ch < 2; ++ch)
        buf[n++] = r700_alu_op2(R700_OP2_MUL, a->coord_tmp, ch, a->coord_tmp, ch, false,
                                R700_ALU_SRC_LITERAL, R700_CHAN_X, false, false, true, ch == 1);
    buf[n++] = r700_alu_literal(f32_bits(kind == 3 ? 0.0f : 1.0f / 256.0f), 0);
    return n;
}

// coord_tmp.xy = where stage `s` samples.
static uint32_t emit_stage_coordinate(const TevConfig *cfg, uint32_t s, const TevPsAlloc *a,
                                      R700Inst64 *buf)
{
    const TevStage *st = &cfg->stage[s];
    const uint32_t ind = stage_indirect(cfg, s), coord = a->coord_gpr[st->texcoord & 7u];
    const uint32_t size = GX_TEV_PS_SCALE_CFILE + (st->texcoord & 7u);
    const uint32_t map = GX_TEV_PS_SCALE_CFILE + (st->texmap & 7u);
    uint32_t n = 0;
    if (!stage_in_texels(cfg, s)) {
        if (!st->tex_enable || !(cfg->rescaled >> s & 1u)) return 0;
        n += emit_scale_xy(buf + n, a->coord_tmp, coord, R700_ALU_SRC_CFILE(size), R700_CHAN_X);
        n += emit_scale_xy(buf + n, a->coord_tmp, a->coord_tmp, R700_ALU_SRC_CFILE(map), R700_CHAN_Z);
        return n;
    }

    const bool offset = IND_MATRIX(ind) != 0;
    if (offset) n += emit_indirect_offset(ind, coord, size, a, buf + n);

    const uint32_t w = a->ind_offset;
    n += emit_scale_xy(buf + n, w, coord, R700_ALU_SRC_CFILE(size), R700_CHAN_X);
    n += emit_snap_xy(buf + n, w);
    if (IND_WRAP(ind, 0) || IND_WRAP(ind, 1)) {
        float period[2], inverse[2];
        for (uint32_t ch = 0; ch < 2; ++ch) {
            const uint32_t wrap = IND_WRAP(ind, ch);
            period[ch] = wrap == 0 ? 1.0f : wrap >= 6 ? 0.0f : 512.0f / (float)(1u << wrap);
            inverse[ch] = period[ch] != 0.0f ? 1.0f / period[ch] : 0.0f;
        }
        n += emit_scale_xy(buf + n, w, w, R700_ALU_SRC_LITERAL, R700_CHAN_X);
        buf[n++] = r700_alu_literal(f32_bits(inverse[0]), f32_bits(inverse[1]));
        for (uint32_t ch = 0; ch < 2; ++ch)
            buf[n++] = r700_alu_op2(IND_WRAP(ind, ch) ? R700_OP2_FRACT : R700_OP2_MOV, w, ch,
                                    w, ch, false, R700_ALU_SRC_0, 0, false, false, true, ch == 1);
        n += emit_scale_xy(buf + n, w, w, R700_ALU_SRC_LITERAL, R700_CHAN_X);
        buf[n++] = r700_alu_literal(f32_bits(period[0]), f32_bits(period[1]));
    }
    if (ind & IND_ADD_PREVIOUS)
        for (uint32_t ch = 0; ch < 2; ++ch)
            buf[n++] = r700_alu_op2(R700_OP2_ADD, w, ch, w, ch, false, a->texel, ch, false,
                                    false, true, ch == 1);
    for (uint32_t ch = 0; ch < 2; ++ch)
        buf[n++] = r700_alu_op2(R700_OP2_ADD, a->texel, ch, w, ch, false,
                                offset ? a->coord_tmp : R700_ALU_SRC_0, offset ? ch : 0, false,
                                false, true, ch == 1);
    if (st->tex_enable) {
        for (uint32_t ch = 0; ch < 2; ++ch)
            buf[n++] = r700_alu_op2(R700_OP2_ADD, a->coord_tmp, ch, a->texel, ch, false,
                                    R700_ALU_SRC_LITERAL, R700_CHAN_X, false, false, true, ch == 1);
        buf[n++] = r700_alu_literal(f32_bits(1.0f / 256.0f), 0);
        n += emit_scale_xy(buf + n, a->coord_tmp, a->coord_tmp, R700_ALU_SRC_CFILE(map), R700_CHAN_Z);
    }
    return n;
}

// Materialise one GX compare result as 0.0 or 1.0.
static uint32_t emit_alpha_compare_result(uint8_t comp, uint32_t dst_chan,
                                          const TevPsAlloc *a, R700Inst64 *buf)
{
    const uint32_t alpha = a->fixed;
    const uint32_t ref = R700_ALU_SRC_CFILE(TEV_PS_PIXEL_CFILE_BASE);
    const uint32_t ref_chan = dst_chan;
    switch (comp & 7u) {
    case 0: // NEVER
        buf[0] = r700_alu_op2(R700_OP2_MOV, a->fixed, dst_chan,
                              R700_ALU_SRC_0, 0, false, R700_ALU_SRC_0, 0, false,
                              false, true, true);
        return 1;
    case 1: // LESS
    case 2: // EQUAL
    case 3: // LEQUAL
    case 4: // GREATER
    case 5: // NOT_EQUAL
    case 6: // GEQUAL
        break;
    default: // ALWAYS
        buf[0] = r700_alu_op2(R700_OP2_MOV, a->fixed, dst_chan,
                              R700_ALU_SRC_1, 0, false, R700_ALU_SRC_0, 0, false,
                              false, true, true);
        return 1;
    }
    buf[0] = r700_alu_op2(R700_OP2_ADD, TEV_PS_PV_GPR, R700_CHAN_X,
                          alpha, R700_CHAN_W, false, ref, ref_chan, true,
                          false, false, true);
    if ((comp & 7u) == 1)
        buf[1] = r700_alu_op3(R700_OP3_CNDGE, a->fixed, dst_chan,
                              R700_ALU_SRC_PV, R700_CHAN_X, false,
                              R700_ALU_SRC_0, 0, false, R700_ALU_SRC_1, 0, false,
                              false, true);
    else if ((comp & 7u) == 2)
        buf[1] = r700_alu_op3(R700_OP3_CNDE, a->fixed, dst_chan,
                              R700_ALU_SRC_PV, R700_CHAN_X, false,
                              R700_ALU_SRC_1, 0, false, R700_ALU_SRC_0, 0, false,
                              false, true);
    else if ((comp & 7u) == 3)
        buf[1] = r700_alu_op3(R700_OP3_CNDGT, a->fixed, dst_chan,
                              R700_ALU_SRC_PV, R700_CHAN_X, false,
                              R700_ALU_SRC_0, 0, false, R700_ALU_SRC_1, 0, false,
                              false, true);
    else if ((comp & 7u) == 4)
        buf[1] = r700_alu_op3(R700_OP3_CNDGT, a->fixed, dst_chan,
                              R700_ALU_SRC_PV, R700_CHAN_X, false,
                              R700_ALU_SRC_1, 0, false, R700_ALU_SRC_0, 0, false,
                              false, true);
    else if ((comp & 7u) == 5)
        buf[1] = r700_alu_op3(R700_OP3_CNDE, a->fixed, dst_chan,
                              R700_ALU_SRC_PV, R700_CHAN_X, false,
                              R700_ALU_SRC_0, 0, false, R700_ALU_SRC_1, 0, false,
                              false, true);
    else
        buf[1] = r700_alu_op3(R700_OP3_CNDGE, a->fixed, dst_chan,
                              R700_ALU_SRC_PV, R700_CHAN_X, false,
                              R700_ALU_SRC_1, 0, false, R700_ALU_SRC_0, 0, false,
                              false, true);
    return 2;
}

static uint32_t emit_alpha_test(const TevConfig *cfg, const TevPsAlloc *a, R700Inst64 *buf)
{
    if (!cfg->pixel.alpha_test_enable) return 0;
    uint32_t n = 0;
    buf[n++] = r700_alu_op3(R700_OP3_MULADD, a->fixed, R700_CHAN_W, a->reg[0], R700_CHAN_W, false,
                            R700_ALU_SRC_LITERAL, R700_CHAN_X, false, R700_ALU_SRC_0_5, 0, false,
                            false, true);
    buf[n++] = r700_alu_literal(f32_bits(255.0f), 0);
    buf[n++] = r700_alu_op2(R700_OP2_FLOOR, a->fixed, R700_CHAN_W, a->fixed, R700_CHAN_W, false,
                            R700_ALU_SRC_0, 0, false, false, true, true);
    if ((cfg->pixel.alpha_op & 3u) == 0) {
        static const struct { uint32_t op; bool ref_first; } kFails[8] = {
            [1] = {R700_OP2_KILLGE, false}, [2] = {R700_OP2_KILLNE, false},
            [3] = {R700_OP2_KILLGT, false}, [4] = {R700_OP2_KILLGE, true},
            [5] = {R700_OP2_KILLE, false},  [6] = {R700_OP2_KILLGT, true},
        };
        const uint32_t ref = R700_ALU_SRC_CFILE(TEV_PS_PIXEL_CFILE_BASE), first = n;
        for (uint32_t i = 0; i < 2; ++i) {
            const uint32_t comp = (i ? cfg->pixel.alpha_comp1 : cfg->pixel.alpha_comp0) & 7u;
            const bool swap = kFails[comp].ref_first;
            if (comp == 7) continue;    // ALWAYS
            if (comp == 0)              // NEVER
                buf[n++] = r700_alu_op2(R700_OP2_KILLE, TEV_PS_PV_GPR, i, R700_ALU_SRC_0, 0, false,
                                        R700_ALU_SRC_0, 0, false, false, false, false);
            else
                buf[n++] = r700_alu_op2(kFails[comp].op, TEV_PS_PV_GPR, i,
                                        swap ? ref : a->fixed, swap ? i : R700_CHAN_W, false,
                                        swap ? a->fixed : ref, swap ? R700_CHAN_W : i, false,
                                        false, false, false);
        }
        if (n == first) return 0;
        buf[n - 1u].w0 |= 1u << 31;
        return n;
    }
    n += emit_alpha_compare_result(cfg->pixel.alpha_comp0, R700_CHAN_X, a, buf + n);
    n += emit_alpha_compare_result(cfg->pixel.alpha_comp1, R700_CHAN_Y, a, buf + n);
    const uint32_t op = cfg->pixel.alpha_op & 3u;
    if (op < 2) {   // AND, OR
        buf[n++] = r700_alu_op2(op == 0 ? R700_OP2_MUL : R700_OP2_MAX, a->fixed, R700_CHAN_Z,
                                a->fixed, R700_CHAN_X, false, a->fixed, R700_CHAN_Y, false,
                                false, true, true);
    } else {        // XOR, XNOR
        buf[n++] = r700_alu_op2(R700_OP2_ADD, TEV_PS_PV_GPR, R700_CHAN_X,
                                a->fixed, R700_CHAN_X, false, a->fixed, R700_CHAN_Y, true,
                                false, false, true);
        const uint32_t equal = op == 3 ? R700_ALU_SRC_1 : R700_ALU_SRC_0;
        const uint32_t differ = op == 3 ? R700_ALU_SRC_0 : R700_ALU_SRC_1;
        buf[n++] = r700_alu_op3(R700_OP3_CNDE, a->fixed, R700_CHAN_Z,
                                R700_ALU_SRC_PV, R700_CHAN_X, false,
                                equal, 0, false, differ, 0, false, false, true);
    }
    buf[n++] = r700_alu_op2(R700_OP2_KILLE, TEV_PS_PV_GPR, R700_CHAN_X,
                            a->fixed, R700_CHAN_Z, false, R700_ALU_SRC_0, 0, false,
                            false, false, true);
    return n;
}

static uint32_t emit_output_format(const TevConfig *cfg, const TevPsAlloc *a, R700Inst64 *buf)
{
    if (!cfg->pixel.dst_alpha_enable) return 0;
    uint32_t n = 0;
    for (uint32_t ch = 0; ch < 4; ++ch)
        buf[n++] = r700_alu_op2(R700_OP2_MOV, a->blend_source, ch,
                                a->reg[0], R700_CHAN_W, false,
                                R700_ALU_SRC_0, 0, false, false, true, ch == 3);
    buf[n++] = r700_alu_op2(R700_OP2_MOV, a->reg[0], R700_CHAN_W,
                            R700_ALU_SRC_CFILE(TEV_PS_PIXEL_CFILE_BASE), R700_CHAN_Z,
                            false, R700_ALU_SRC_0, 0, false, false, true, true);
    return n;
}

// TODO: apply the viewport's depth range
static uint32_t emit_fog_depth(const TevConfig *cfg, const TevPsAlloc *a, R700Inst64 *buf)
{
    if (!tev_shader_gen_reads_depth(cfg)) return 0;
    uint32_t n = 0;
    buf[n++] = r700_alu_op2(R700_OP2_RECIP_IEEE, TEV_PS_PV_GPR, R700_CHAN_X,
                            a->fog_coord, R700_CHAN_W, false, R700_ALU_SRC_0, 0, false,
                            false, false, true);
    buf[n++] = r700_alu_op2(R700_OP2_MUL, a->fixed, R700_CHAN_W,
                            a->fog_coord, R700_CHAN_Z, false, R700_ALU_SRC_PS, 0, false,
                            false, true, true);
    buf[n++] = r700_alu_op3(R700_OP3_MULADD, a->fixed, R700_CHAN_W,
                            a->fixed, R700_CHAN_W, false, R700_ALU_SRC_0_5, 0, false,
                            R700_ALU_SRC_0_5, 0, false, true, true);
    return n;
}

static uint32_t emit_fog(const TevConfig *cfg, const TevPsAlloc *a, R700Inst64 *buf)
{
    const uint32_t type = cfg->pixel.fog_type;
    if (type == 0) return 0;
    const uint32_t param = R700_ALU_SRC_CFILE(TEV_PS_FOG_PARAM_CFILE);
    uint32_t n = 0;
    if (cfg->pixel.fog_ortho) {     // fixed.x = clamp(A * z - C)
        buf[n++] = r700_alu_op3(R700_OP3_MULADD, a->fixed, R700_CHAN_X,
                                a->fixed, R700_CHAN_W, false, param, R700_CHAN_X, false,
                                param, R700_CHAN_Y, true, true, true);
    } else {                        // fixed.x = clamp(A / (B - z * 2^-shift) - C)
        buf[n++] = r700_alu_op3(R700_OP3_MULADD, a->fixed, R700_CHAN_X,
                                a->fixed, R700_CHAN_W, true, param, R700_CHAN_W, false,
                                param, R700_CHAN_Z, false, false, true);
        buf[n++] = r700_alu_op2(R700_OP2_RECIP_IEEE, TEV_PS_PV_GPR, R700_CHAN_X,
                                a->fixed, R700_CHAN_X, false, R700_ALU_SRC_0, 0, false,
                                false, false, true);
        buf[n++] = r700_alu_op3(R700_OP3_MULADD, a->fixed, R700_CHAN_X,
                                R700_ALU_SRC_PS, 0, false, param, R700_CHAN_X, false,
                                param, R700_CHAN_Y, true, true, true);
    }
    if (type >= 4) {
        if (type >= 6)
            buf[n++] = r700_alu_op2(R700_OP2_ADD, a->fixed, R700_CHAN_X,
                                    R700_ALU_SRC_1, 0, false, a->fixed, R700_CHAN_X, true,
                                    false, true, true);
        if (type & 1u)
            buf[n++] = r700_alu_op2(R700_OP2_MUL, a->fixed, R700_CHAN_X,
                                    a->fixed, R700_CHAN_X, false, a->fixed, R700_CHAN_X, false,
                                    false, true, true);
        buf[n++] = r700_alu_op2(R700_OP2_MUL, a->fixed, R700_CHAN_X,
                                a->fixed, R700_CHAN_X, false,
                                R700_ALU_SRC_LITERAL, R700_CHAN_X, false, false, true, true);
        buf[n++] = r700_alu_literal(f32_bits(-8.0f), 0);
        buf[n++] = r700_alu_op2(R700_OP2_EXP_IEEE, a->fixed, R700_CHAN_X,
                                a->fixed, R700_CHAN_X, false, R700_ALU_SRC_0, 0, false,
                                false, true, true);
        if (type < 6)
            buf[n++] = r700_alu_op2(R700_OP2_ADD, a->fixed, R700_CHAN_X,
                                    R700_ALU_SRC_1, 0, false, a->fixed, R700_CHAN_X, true,
                                    false, true, true);
    }
    // PREV = lerp(PREV, fog colour, fixed.x)
    for (uint32_t ch = 0; ch < 3; ++ch)
        buf[n++] = r700_alu_op2(R700_OP2_ADD, TEV_PS_PV_GPR, ch,
                                R700_ALU_SRC_CFILE(TEV_PS_FOG_COLOR_CFILE), ch, false,
                                a->reg[0], ch, true, false, false, ch == 2);
    for (uint32_t ch = 0; ch < 3; ++ch)
        buf[n++] = r700_alu_op3(R700_OP3_MULADD, a->reg[0], ch,
                                R700_ALU_SRC_PV, ch, false, a->fixed, R700_CHAN_X, false,
                                a->reg[0], ch, false, false, ch == 2);
    return n;
}

// Replace or offset the pixel's depth with the last stage's texture read as a 24-bit integer.
static uint32_t emit_ztexture(const TevConfig *cfg, const TevPsAlloc *a, R700Inst64 *buf)
{
    if (!applies_ztexture(cfg)) return 0;
    static const float kWeight[3][4] = {
        {0.0f, 0.0f, 0.0f, 1.0f},           // Z8
        {1.0f, 0.0f, 0.0f, 256.0f},         // Z16
        {65536.0f, 256.0f, 1.0f, 0.0f},     // Z24
    };
    const float *weight = kWeight[cfg->pixel.ztex_format < 2 ? cfg->pixel.ztex_format : 2];
    const bool add = cfg->pixel.ztex_op == 1;
    uint32_t n = 0;
    buf[n++] = r700_alu_op2(R700_OP2_ADD, TEV_PS_PV_GPR, R700_CHAN_W,
                            add ? a->fixed : R700_ALU_SRC_0, add ? R700_CHAN_W : 0, false,
                            R700_ALU_SRC_CFILE(TEV_PS_FOG_COLOR_CFILE), R700_CHAN_W, false,
                            false, false, true);
    for (uint32_t ch = 0; ch < 4; ++ch) {
        buf[n++] = r700_alu_op3(R700_OP3_MULADD, a->fixed, R700_CHAN_W,
                                a->tex, ch, false, R700_ALU_SRC_LITERAL, R700_CHAN_X, false,
                                R700_ALU_SRC_PV, R700_CHAN_W, false, false, true);
        buf[n++] = r700_alu_literal(f32_bits(weight[ch] * 255.0f / 16777216.0f), 0);
    }
    return n;
}

// ALU work gathered into as few clauses as possible.
typedef struct {
    R700Program p;
    R700Inst64  body[R700_PROG_MAX_CLAUSE];
    uint32_t    slots;
} PsWriter;

static bool flush_alu(PsWriter *w)
{
    const uint32_t slots = w->slots;
    w->slots = 0;
    return slots == 0 || r700_prog_alu_clause(&w->p, w->body, slots, true);
}

static bool add_alu(PsWriter *w, const R700Inst64 *body, uint32_t slots)
{
    if (slots > R700_PROG_MAX_CLAUSE) return false;
    if (w->slots + slots > R700_PROG_MAX_CLAUSE && !flush_alu(w)) return false;
    memcpy(w->body + w->slots, body, slots * sizeof(*body));
    w->slots += slots;
    return true;
}

static bool add_tex(PsWriter *w, const R700Inst128 *body, uint32_t count)
{
    return flush_alu(w) && r700_prog_tex_clause(&w->p, body, count, true, true);
}

size_t tev_shader_gen_ps(uint8_t *buf, size_t cap, const TevConfig *cfg)
{
    if (!buf || !cfg || cfg->num_stages == 0 ||
        cfg->num_stages > GX_TEV_MAX_STAGES)
        return 0;

    TevPsAlloc a;
    plan_alloc(cfg, &a);

    PsWriter w = {.slots = 0};
    if (!r700_prog_begin(&w.p, buf, cap, TEV_PS_MAX_CF)) return 0;
    R700Inst64 body[2u * R700_PROG_MAX_CLAUSE];
    uint32_t n;

    for (uint32_t tc = 0; tc < 8; ++tc) {
        if (!a.coord_used[tc] || !(cfg->projected >> tc & 1u)) continue;
        body[0] = r700_alu_op2(R700_OP2_RECIP_IEEE, TEV_PS_PV_GPR, R700_CHAN_X,
                               a.coord_gpr[tc], R700_CHAN_Z, false, R700_ALU_SRC_0, 0, false,
                               false, false, true);
        for (uint32_t ch = 0; ch < 2; ++ch)
            body[1 + ch] = r700_alu_op2(R700_OP2_MUL, a.coord_gpr[tc], ch, a.coord_gpr[tc], ch,
                                        false, R700_ALU_SRC_PS, 0, false, false, true, ch == 1);
        if (!add_alu(&w, body, 3)) return 0;
    }

    if (uses_add_previous(cfg)) {
        for (uint32_t ch = 0; ch < 2; ++ch)
            body[ch] = r700_alu_op2(R700_OP2_MOV, a.texel, ch, R700_ALU_SRC_0, 0, false,
                                    R700_ALU_SRC_0, 0, false, false, true, ch == 1);
        if (!add_alu(&w, body, 2)) return 0;
    }

    for (uint32_t i = 0; i < 4; ++i) {
        if (!a.ind_used[i]) continue;
        const TevIndirectStage *is = &cfg->indirect_stage[i];
        const uint32_t tc = is->texcoord & 7u, map = is->texmap & 7u;
        n = emit_scale_xy(body, a.ind_offset, a.coord_gpr[tc],
                          R700_ALU_SRC_CFILE(GX_TEV_PS_SCALE_CFILE + tc), R700_CHAN_X);
        n += emit_scale_xy(body + n, a.ind_offset, a.ind_offset, R700_ALU_SRC_LITERAL, R700_CHAN_X);
        body[n++] = r700_alu_literal(f32_bits(1.0f / (float)(1u << is->scale_s)),
                                     f32_bits(1.0f / (float)(1u << is->scale_t)));
        n += emit_scale_xy(body + n, a.ind_offset, a.ind_offset,
                           R700_ALU_SRC_CFILE(GX_TEV_PS_SCALE_CFILE + map), R700_CHAN_Z);
        if (!add_alu(&w, body, n)) return 0;
        R700Inst128 tex = r700_tex_sample(map, map, a.ind_offset, a.ind_sample[i], kCoord2D, kSelXYZW);
        if (!add_tex(&w, &tex, 1)) return 0;
    }

    R700Inst128 early[MAX_EARLY_SAMPLES];
    uint32_t num_early = 0;
    for (uint32_t s = 0; s < cfg->num_stages; ++s) {
        const TevStage *st = &cfg->stage[s];
        bool taken = !(a.early >> s & 1u);
        for (uint32_t before = 0; before < s; ++before)
            taken |= (a.early >> before & 1u) && a.tex_reg[before] == a.tex_reg[s];
        if (!taken)
            early[num_early++] = r700_tex_sample(st->texmap, st->texmap, a.coord_gpr[st->texcoord & 7u],
                                                 a.tex_reg[s], kCoord2D, kSelXYZW);
    }
    if (num_early && !add_tex(&w, early, num_early)) return 0;

    uint32_t wide = cfg->wide;
    for (uint32_t s = 0; s < cfg->num_stages; ++s) {
        const TevStage *st = &cfg->stage[s];
        const uint32_t ind = stage_indirect(cfg, s);
        if (IND_BUMP(ind)) {
            n = emit_bump_alpha(ind, &a, body);
            if (!add_alu(&w, body, n)) return 0;
        }
        n = emit_stage_coordinate(cfg, s, &a, body);
        if (n && !add_alu(&w, body, n)) return 0;
        a.tex = a.tex_reg[s];
        if ((a.sampled & ~a.early) >> s & 1u) {
            R700Inst128 tex = r700_tex_sample(st->texmap, st->texmap,
                                              n ? a.coord_tmp : a.coord_gpr[st->texcoord & 7u],
                                              a.tex, kCoord2D, kSelXYZW);
            if (!add_tex(&w, &tex, 1)) return 0;
        }
        a.low_mask = wide & active_low_reads(cfg, &a, s);
        n = emit_load(&a, a.low_mask, body);
        for (uint32_t i = 0; i < 4; ++i)
            if (a.low_mask >> (2u * i) & 3u)
                n += emit_low_byte(a.low[i], a.reg[i], channel_mask(a.low_mask >> (2u * i)), body + n);
        if (n && !add_alu(&w, body, n)) return 0;
        const uint32_t overflowing = overflowing_halves(st, wide) & a.active[s];
        wide = wide_after_stage(st, wide);
        n = emit_stage(cfg, s, &a, body);
        if (a.active[s] && n == 0) return 0;
        if (!add_alu(&w, body, n)) return 0;
        n = 0;
        if (overflowing & HALF_COLOR) n += emit_saturate(a.reg[st->color.dest], 7u, body);
        if (overflowing & HALF_ALPHA) n += emit_saturate(a.reg[st->alpha.dest], 8u, body + n);
        if (n && !add_alu(&w, body, n)) return 0;
    }

    n = emit_load(&a, output_bits(cfg), body);
    n += emit_result(cfg, &a, wide, body + n);
    if (n && !add_alu(&w, body, n)) return 0;

    n = emit_alpha_test(cfg, &a, body);
    if (n && !add_alu(&w, body, n)) return 0;
    // KILL instructions must finish their clause.
    if (n && !flush_alu(&w)) return 0;
    n = emit_fog_depth(cfg, &a, body);
    if (n && !add_alu(&w, body, n)) return 0;
    n = emit_ztexture(cfg, &a, body);
    if (n && !add_alu(&w, body, n)) return 0;
    n = emit_fog(cfg, &a, body);
    if (n && !add_alu(&w, body, n)) return 0;
    n = emit_output_format(cfg, &a, body);
    if (n && !add_alu(&w, body, n)) return 0;

    if (!flush_alu(&w)) return 0;

    const bool two = cfg->pixel.dst_alpha_enable, depth = cfg->pixel.ztex_export;
    r700_prog_cf(&w.p, r700_cf_export(R700_EXPORT_PIXEL, 0, a.reg[0], kSelXYZW, !two && !depth,
                                    true, two || depth ? R700_CF_EXPORT : R700_CF_EXPORT_DONE));
    if (two)
        r700_prog_cf(&w.p, r700_cf_export(R700_EXPORT_PIXEL, 1, a.blend_source, kSelXYZW, !depth,
                                        true, depth ? R700_CF_EXPORT : R700_CF_EXPORT_DONE));
    if (depth) {
        static const uint8_t kDepth[4] = {R700_CHAN_W, 7, 7, 7};   // the rest masked
        r700_prog_cf(&w.p, r700_cf_export(R700_EXPORT_PIXEL, R700_EXPORT_DEPTH, a.fixed, kDepth,
                                        true, true, R700_CF_EXPORT_DONE));
    }
    return r700_prog_finalize(&w.p);
}

void tev_shader_gen_ps_shape(const TevConfig *cfg, Gx2PsShape *out)
{
    memset(out, 0, sizeof(*out));
    TevPsAlloc a;
    plan_alloc(cfg, &a);

    out->input_semantics[0] = 0;  // rasterised colour 0
    uint32_t inputs = 1;
    if (a.has_ras1) out->input_semantics[inputs++] = 1;
    for (uint32_t tc = 0; tc < 8; ++tc)
        if (a.coord_used[tc]) {
            out->input_semantics[inputs] = (uint8_t)inputs;  // consecutive param ids
            ++inputs;
        }
    if (tev_shader_gen_reads_depth(cfg)) {
        out->input_semantics[inputs] = (uint8_t)inputs;
        ++inputs;
    }
    out->num_inputs = inputs;
    out->num_gprs = a.num_gprs;
    out->stack_size = 0;
    out->num_color_exports = cfg->pixel.dst_alpha_enable ? 2 : 1;
    out->uses_kill = cfg->pixel.alpha_test_enable;
    out->exports_depth = cfg->pixel.ztex_export;
}

// Self test

static uint32_t rd_le32(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

// Walk the CF section
static bool walk_cf(const uint8_t *prog, size_t size, uint32_t *tex_clauses,
                    uint32_t *alu_clauses, uint32_t *export_gpr)
{
    *tex_clauses = *alu_clauses = 0;
    *export_gpr = 0xFFFFFFFFu;
    for (size_t i = 0;; ++i) {
        if ((i + 1) * 8 > size) return false;
        uint32_t w0 = rd_le32(prog + i * 8);
        uint32_t w1 = rd_le32(prog + i * 8 + 4);

        if (w1 & (1u << 29)) {          // CF_ALU
            ++*alu_clauses;
            continue;
        }
        uint32_t inst = (w1 >> 23) & 0x7Fu;
        if (inst == R700_CF_TEX) {
            ++*tex_clauses;
        } else if (inst == R700_CF_EXPORT_DONE) {
            if (((w0 >> 13) & 3u) == R700_EXPORT_PIXEL)
                *export_gpr = (w0 >> 15) & 0x7Fu;
        }
        if (w1 & (1u << 21)) return true;  // END_OF_PROGRAM
    }
}

bool tev_shader_gen_selftest(void)
{
    static uint8_t ps[8192];

    // PREV = TEXC * RASC, alpha likewise.
    TevConfig cfg;
    gx_tev_reset(&cfg);
    cfg.num_stages = 1;
    TevStage *s0 = &cfg.stage[0];
    s0->color = (TevCombiner){.a = GX_CC_ZERO, .b = GX_CC_RASC, .c = GX_CC_TEXC,
                              .d = GX_CC_ZERO, .bias = GX_TB_ZERO, .op = GX_TEV_ADD,
                              .clamp = true, .scale = GX_TS_1, .dest = GX_TEVOUT_PREV};
    s0->alpha = (TevCombiner){.a = GX_CA_ZERO, .b = GX_CA_RASA, .c = GX_CA_TEXA,
                              .d = GX_CA_ZERO, .bias = GX_TB_ZERO, .op = GX_TEV_ADD,
                              .clamp = true, .scale = GX_TS_1, .dest = GX_TEVOUT_PREV};
    s0->tex_enable = true;
    s0->texmap = 0;
    s0->texcoord = 0;
    s0->colorchan = GX_RAS_COLOR0;

    size_t n = tev_shader_gen_ps(ps, sizeof(ps), &cfg);
    if (n == 0) return false;

    uint32_t tex_c, alu_c, exp_gpr;
    if (!walk_cf(ps, n, &tex_c, &alu_c, &exp_gpr)) return false;
    if (tex_c != 1 || alu_c != 1) return false;

    Gx2PsShape shape;
    tev_shader_gen_ps_shape(&cfg, &shape);
    // R0 colour + R1 texcoord interpolants
    if (shape.num_inputs != 2) return false;
    if (shape.num_gprs != 4) return false;
    if (exp_gpr != 2) return false;          // PREV lives at R2 here

    Gx2PsRegs pr;
    if (!gx2_ps_regs(&pr, &shape)) return false;

    s0->colorchan = GX_RAS_COLOR1;
    n = tev_shader_gen_ps(ps, sizeof(ps), &cfg);
    if (n == 0 || !walk_cf(ps, n, &tex_c, &alu_c, &exp_gpr)) return false;
    tev_shader_gen_ps_shape(&cfg, &shape);
    if (shape.num_inputs != 3 || shape.input_semantics[0] != 0 ||
        shape.input_semantics[1] != 1 || shape.input_semantics[2] != 2 ||
        shape.num_gprs != 5 || exp_gpr != 3)
        return false;
    if (!gx2_ps_regs(&pr, &shape)) return false;

    // A three-stage config with konst + two textures must build and grow.
    gx_tev_reset(&cfg);
    cfg.num_stages = 3;
    for (uint32_t s = 0; s < 3; ++s) {
        TevStage *st = &cfg.stage[s];
        st->color = (TevCombiner){.a = GX_CC_CPREV, .b = GX_CC_TEXC, .c = GX_CC_KONST,
                                  .d = GX_CC_ZERO, .bias = GX_TB_ADDHALF,
                                  .op = GX_TEV_ADD, .clamp = true, .scale = GX_TS_2,
                                  .dest = GX_TEVOUT_PREV};
        st->alpha = (TevCombiner){.a = GX_CA_APREV, .b = GX_CA_TEXA, .c = GX_CA_KONST,
                                  .d = GX_CA_ZERO, .bias = GX_TB_ZERO, .op = GX_TEV_ADD,
                                  .clamp = true, .scale = GX_TS_1, .dest = GX_TEVOUT_PREV};
        st->tex_enable = true;
        st->texmap = (uint8_t)s;
        st->texcoord = (uint8_t)(s & 1u);
        st->colorchan = GX_RAS_COLOR0;
        st->kcsel = 12;  // K0 rgb
        st->kasel = 28;  // K0 alpha
    }
    n = tev_shader_gen_ps(ps, sizeof(ps), &cfg);
    if (n == 0) return false;
    if (!walk_cf(ps, n, &tex_c, &alu_c, &exp_gpr)) return false;
    if (tex_c != 1 || alu_c != 1) return false;

    tev_shader_gen_ps_shape(&cfg, &shape);
    if (shape.num_inputs != 3) return false;      // colour + 2 texcoords
    if (exp_gpr != 3) return false;               // PREV at R3
    if (shape.num_gprs != 8) return false;        // 3 interpolants + PREV + konst + 3 samples
    if (!gx2_ps_regs(&pr, &shape)) return false;

    gx_tev_reset(&cfg);
    cfg.num_stages = 1;
    TevStage *sc = &cfg.stage[0];
    sc->color = (TevCombiner){.a = GX_CC_TEXC, .b = GX_CC_CPREV, .c = GX_CC_C0,
                              .d = GX_CC_CPREV, .bias = GX_TB_COMPARE,
                              .op = GX_TEV_ADD /*GT*/, .clamp = true,
                              .scale = 1 /*GR16*/, .dest = GX_TEVOUT_PREV};
    sc->alpha = (TevCombiner){.a = GX_CA_TEXA, .b = GX_CA_APREV, .c = GX_CA_A0,
                              .d = GX_CA_APREV, .bias = GX_TB_COMPARE,
                              .op = GX_TEV_SUB /*EQ*/, .clamp = true,
                              .scale = 3 /*A8*/, .dest = GX_TEVOUT_PREV};
    sc->tex_enable = true;
    sc->texmap = 0;
    sc->texcoord = 0;
    sc->colorchan = GX_RAS_COLOR0;

    n = tev_shader_gen_ps(ps, sizeof(ps), &cfg);
    if (n == 0) return false;
    if (!walk_cf(ps, n, &tex_c, &alu_c, &exp_gpr)) return false;
    if (tex_c != 1 || alu_c != 1) return false;
    if (exp_gpr != 2) return false;               // PREV at R2

    cfg.pixel.alpha_test_enable = true;
    cfg.pixel.alpha_comp0 = 6;  // GEQUAL
    cfg.pixel.alpha_comp1 = 1;  // LESS
    cfg.pixel.alpha_op = 2;     // XOR
    cfg.pixel.alpha_ref0 = 0x40;
    cfg.pixel.alpha_ref1 = 0xC0;
    n = tev_shader_gen_ps(ps, sizeof(ps), &cfg);
    if (n == 0 || !walk_cf(ps, n, &tex_c, &alu_c, &exp_gpr)) return false;
    if (tex_c != 1 || alu_c != 1 || exp_gpr != 2) return false;
    tev_shader_gen_ps_shape(&cfg, &shape);
    if (shape.num_gprs != 6 || shape.num_color_exports != 1) return false;

    cfg.pixel.alpha_test_enable = false;
    cfg.pixel.rgba6 = true;
    cfg.pixel.dst_alpha_enable = true;
    cfg.pixel.dst_alpha = 0x80;
    n = tev_shader_gen_ps(ps, sizeof(ps), &cfg);
    if (n == 0 || !walk_cf(ps, n, &tex_c, &alu_c, &exp_gpr)) return false;
    if (tex_c != 1 || alu_c != 1 || exp_gpr != 5) return false;
    tev_shader_gen_ps_shape(&cfg, &shape);
    if (shape.num_gprs != 6 || shape.num_color_exports != 2) return false;

    gx_tev_reset(&cfg);
    cfg.num_stages = 1;
    cfg.stage[0].tex_enable = true;
    cfg.stage[0].texmap = 1;
    cfg.stage[0].texcoord = 0;
    cfg.stage[0].colorchan = 5;
    cfg.stage[0].indirect = 2u | (3u << 7) | (1u << 9);
    cfg.indirect_stage[2] = (TevIndirectStage){.texmap = 3, .texcoord = 1};
    cfg.num_ind_stages = 3;
    cfg.pixel.fog_type = 2;
    cfg.pixel.ztex_op = 1;
    n = tev_shader_gen_ps(ps, sizeof(ps), &cfg);
    if (n == 0 || !walk_cf(ps, n, &tex_c, &alu_c, &exp_gpr)) return false;
    tev_shader_gen_ps_shape(&cfg, &shape);
    if (tex_c != 2 || shape.num_inputs != 4 || shape.input_semantics[3] != 3 ||
        shape.num_gprs < 9 || !gx2_ps_regs(&pr, &shape))
        return false;

    gx_tev_reset(&cfg);
    cfg.stage[0].alpha = (TevCombiner){.a = GX_CA_KONST, .b = GX_CA_ZERO, .c = GX_CA_ZERO,
                                       .d = GX_CA_KONST, .bias = GX_TB_ADDHALF};
    cfg.stage[0].color.clamp = true;
    if (wide_after_stage(&cfg.stage[0], 0) != 2u) return false;
    cfg.stage[0].alpha.clamp = true;
    if (wide_after_stage(&cfg.stage[0], 0) != 0u) return false;
    cfg.wide = 1u << GX_CC_C0;
    cfg.stage[0].color = (TevCombiner){.a = GX_CC_ZERO, .b = GX_CC_ZERO, .c = GX_CC_ZERO,
                                       .d = GX_CC_C0, .clamp = true};
    if (tev_shader_gen_wide_inputs(&cfg) != 0) return false;
    cfg.stage[0].color.a = GX_CC_C0;
    if (tev_shader_gen_wide_inputs(&cfg) != 1u << GX_CC_C0) return false;

    return true;
}
