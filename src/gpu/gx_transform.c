// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_transform.h"

#include <math.h>
#include <string.h>

#define BATCH 64u

enum { VCF_NONE = 0, VCF_DIRECT = 1, VCF_INDEX8 = 2, VCF_INDEX16 = 3 };

typedef uint32_t __attribute__((aligned(1), may_alias)) UnalignedU32;
typedef uint16_t __attribute__((aligned(1), may_alias)) UnalignedU16;
typedef uint32_t __attribute__((may_alias)) FloatBits;

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define BE16(p) __builtin_bswap16(*(const UnalignedU16 *)(p))
#define BE32(p) __builtin_bswap32(*(const UnalignedU32 *)(p))
#define PUT32(p, v) (*(UnalignedU32 *)(p) = __builtin_bswap32(v))
#else
#define BE16(p) (*(const UnalignedU16 *)(p))
#define BE32(p) (*(const UnalignedU32 *)(p))
#define PUT32(p, v) (*(UnalignedU32 *)(p) = (v))
#endif

typedef struct {
    uint8_t  vcf;
    uint8_t  fmt;
    uint8_t  comps;
    uint8_t  bytes;
    uint16_t offset;
    float    scale;
    const uint8_t *array;
    uint32_t stride;
    uint32_t base;
    bool     whole;
} Attribute;

typedef struct {
    union {
        struct {
            Attribute pos;
            Attribute normal[3];
            Attribute color[2];
            Attribute tex[8];
        };
        Attribute attr[14];
    };
    bool      all_whole;
    uint32_t  normal_attrs;
    uint8_t   tex_mtx_offset[8];
    bool      has_pos_mtx, has_tex_mtx[8];
    uint32_t  size;
} Layout;

static uint32_t component_bytes(uint32_t fmt) { return fmt <= 1 ? 1 : fmt <= 3 ? 2 : 4; }

static float dequantise(uint32_t fmt, uint32_t frac, bool byte_dequant) {
    if (fmt >= 4 || (fmt <= 1 && !byte_dequant)) return 1.0f;
    return 1.0f / (float)(1u << (frac & 31u));
}

static const float kNormalScale[4] = {1.0f / 128.0f, 1.0f / 64.0f, 1.0f / 32768.0f, 1.0f / 16384.0f};

static void place(Attribute *a, const GXTransformIn *in, uint32_t array, uint32_t *at) {
    a->offset = (uint16_t)*at;
    a->stride = in->arrays->stride[array];
    a->base = in->arrays->base[array];
    if (a->vcf >= VCF_INDEX8 && in->read) {
        const uint32_t last = a->vcf == VCF_INDEX8 ? 0xFFu : 0xFFFFu;
        a->array = in->read(in->user, a->base, last * a->stride + a->bytes);
        a->whole = a->array != NULL;
    }
    *at += a->vcf == VCF_DIRECT ? a->bytes : a->vcf == VCF_INDEX8 ? 1u : 2u;
}

static bool resolve_array(Attribute *a, const GXTransformIn *in, const uint8_t *const *src,
                          uint32_t n) {
    if (a->vcf < VCF_INDEX8 || a->whole) return true;
    if (!in->read) return false;
    uint32_t highest = 0;
    for (uint32_t v = 0; v < n; ++v) {
        const uint8_t *p = src[v] + a->offset;
        const uint32_t index = a->vcf == VCF_INDEX8 ? p[0] : BE16(p);
        if (index > highest) highest = index;
    }
    a->array = in->read(in->user, a->base, highest * a->stride + a->bytes);
    return a->array != NULL;
}

static bool build_layout(Layout *l, const GXTransformIn *in) {
    static const uint8_t kColorBytes[8] = {2, 3, 4, 2, 3, 4, 0, 0};
    const uint32_t lo = in->fifo->desc_lo, hi = in->fifo->desc_hi;
    const uint32_t g0 = in->fifo->vat[in->vat & 7].g0;
    const uint32_t g1 = in->fifo->vat[in->vat & 7].g1;
    const uint32_t g2 = in->fifo->vat[in->vat & 7].g2;
    const bool byte_dequant = (g0 >> 30) & 1;
    uint32_t at = 0;
    memset(l, 0, sizeof *l);

    l->has_pos_mtx = lo & 1u;
    at += l->has_pos_mtx;
    for (uint32_t t = 0; t < 8; ++t) {
        l->has_tex_mtx[t] = (lo >> (1 + t)) & 1u;
        l->tex_mtx_offset[t] = (uint8_t)at;
        at += l->has_tex_mtx[t];
    }

    Attribute *a = &l->pos;
    a->vcf = (lo >> 9) & 3;
    if (a->vcf == VCF_NONE) return false;
    a->fmt = (g0 >> 1) & 7;
    a->comps = (g0 & 1) ? 3 : 2;
    a->bytes = (uint8_t)(a->comps * component_bytes(a->fmt));
    a->scale = dequantise(a->fmt, (g0 >> 4) & 31, byte_dequant);
    place(a, in, GX_ARRAY_POSITION, &at);

    const uint32_t normal_vcf = (lo >> 11) & 3;
    if (normal_vcf != VCF_NONE) {
        const bool nbt = (g0 >> 9) & 1, index3 = (g0 >> 31) & 1;
        l->normal_attrs = nbt && index3 ? 3 : 1;
        for (uint32_t i = 0; i < l->normal_attrs; ++i) {
            a = &l->normal[i];
            a->vcf = (uint8_t)normal_vcf;
            a->fmt = (g0 >> 10) & 7;
            a->comps = nbt && !index3 ? 9 : 3;
            a->bytes = (uint8_t)(a->comps * component_bytes(a->fmt));
            a->scale = a->fmt < 4 ? kNormalScale[a->fmt] : 1.0f;
            place(a, in, GX_ARRAY_NORMAL, &at);
        }
    }
    for (uint32_t k = 0; k < 2; ++k) {
        a = &l->color[k];
        a->vcf = (lo >> (13 + 2 * k)) & 3;
        if (a->vcf == VCF_NONE) continue;
        a->fmt = (g0 >> (k ? 18 : 14)) & 7;
        a->bytes = kColorBytes[a->fmt];
        if (a->bytes == 0) return false;
        place(a, in, GX_ARRAY_COLOR0 + k, &at);
    }
    // Element count, format, and fraction of each texcoord in slot order.
    const uint32_t vat[8] = {g0 >> 21, g1, g1 >> 9, g1 >> 18,
                             ((g1 >> 27) & 15u) | (g2 & 31u) << 4, g2 >> 5, g2 >> 14, g2 >> 23};
    for (uint32_t t = 0; t < 8; ++t) {
        a = &l->tex[t];
        a->vcf = (hi >> (2 * t)) & 3;
        if (a->vcf == VCF_NONE) continue;
        a->comps = (vat[t] & 1) ? 2 : 1;
        a->fmt = (vat[t] >> 1) & 7;
        a->bytes = (uint8_t)(a->comps * component_bytes(a->fmt));
        a->scale = dequantise(a->fmt, (vat[t] >> 4) & 31, byte_dequant);
        place(a, in, GX_ARRAY_TEXCOORD0 + t, &at);
    }
    l->size = at;
    l->all_whole = true;
    for (uint32_t i = 0; i < sizeof l->attr / sizeof l->attr[0]; ++i)
        l->all_whole &= l->attr[i].vcf < VCF_INDEX8 || l->attr[i].whole;
    return true;
}

static void element_pointers(const Attribute *a, const uint8_t *const *src, uint32_t n,
                             const uint8_t *out[BATCH]) {
    const uint32_t offset = a->offset, stride = a->stride;
    const uint8_t *array = a->array;
    if (a->vcf == VCF_DIRECT)
        for (uint32_t v = 0; v < n; ++v) out[v] = src[v] + offset;
    else if (a->vcf == VCF_INDEX8)
        for (uint32_t v = 0; v < n; ++v) out[v] = array + src[v][offset] * stride;
    else
        for (uint32_t v = 0; v < n; ++v) out[v] = array + BE16(src[v] + offset) * stride;
}

static void decode_vector(const Attribute *a, const uint8_t *const *elements, uint32_t n,
                          float *out, uint32_t width) {
    const uint32_t comps = a->comps;
    const float scale = a->scale;
    switch (a->fmt) {
    case 0:
        for (uint32_t v = 0; v < n; ++v, out += width)
            for (uint32_t c = 0; c < comps; ++c) out[c] = (float)elements[v][c] * scale;
        break;
    case 1:
        for (uint32_t v = 0; v < n; ++v, out += width)
            for (uint32_t c = 0; c < comps; ++c) out[c] = (float)(int8_t)elements[v][c] * scale;
        break;
    case 2:
        for (uint32_t v = 0; v < n; ++v, out += width)
            for (uint32_t c = 0; c < comps; ++c)
                out[c] = (float)(uint16_t)BE16(elements[v] + 2 * c) * scale;
        break;
    case 3:
        for (uint32_t v = 0; v < n; ++v, out += width)
            for (uint32_t c = 0; c < comps; ++c)
                out[c] = (float)(int16_t)BE16(elements[v] + 2 * c) * scale;
        break;
    default:
        for (uint32_t v = 0; v < n; ++v, out += width) {
            FloatBits *bits = (FloatBits *)out;
            const uint8_t *p = elements[v];
            bits[0] = BE32(p);
            if (comps > 1) bits[1] = BE32(p + 4);
            for (uint32_t c = 2; c < comps; ++c) bits[c] = BE32(p + 4 * c);
        }
        break;
    }
}

static float g_unit8[256], g_unit6[64], g_unit5[32], g_unit4[16];

static void init_tables(void) {
    if (g_unit4[15] != 0.0f) return;
    for (uint32_t i = 0; i < 256; ++i) g_unit8[i] = (float)i / 255.0f;
    for (uint32_t i = 0; i < 64; ++i) g_unit6[i] = (float)(i << 2 | i >> 4) / 255.0f;
    for (uint32_t i = 0; i < 32; ++i) g_unit5[i] = (float)(i << 3 | i >> 2) / 255.0f;
    for (uint32_t i = 0; i < 16; ++i) g_unit4[i] = (float)i / 15.0f;
}

static void decode_color(uint32_t fmt, const uint8_t *const *elements, uint32_t n, float *out) {
    for (uint32_t v = 0; v < n; ++v, out += 4) {
        const uint8_t *p = elements[v];
        uint32_t bits;
        switch (fmt) {
        case 0:
            bits = BE16(p);
            out[0] = g_unit5[bits >> 11];
            out[1] = g_unit6[(bits >> 5) & 63];
            out[2] = g_unit5[bits & 31];
            out[3] = 1.0f;
            break;
        case 1:
        case 2:
            out[0] = g_unit8[p[0]];
            out[1] = g_unit8[p[1]];
            out[2] = g_unit8[p[2]];
            out[3] = 1.0f;
            break;
        case 3:
            bits = BE16(p);
            out[0] = g_unit4[bits >> 12];
            out[1] = g_unit4[(bits >> 8) & 15];
            out[2] = g_unit4[(bits >> 4) & 15];
            out[3] = g_unit4[bits & 15];
            break;
        case 4:
            bits = (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
            out[0] = g_unit6[bits >> 18];
            out[1] = g_unit6[(bits >> 12) & 63];
            out[2] = g_unit6[(bits >> 6) & 63];
            out[3] = g_unit6[bits & 63];
            break;
        default:
            out[0] = g_unit8[p[0]];
            out[1] = g_unit8[p[1]];
            out[2] = g_unit8[p[2]];
            out[3] = g_unit8[p[3]];
            break;
        }
    }
}

// 1/sqrt(x) for x > 0
static inline float reciprocal_sqrt(float x) {
#ifdef __PPC__
    double estimate;
    __asm__("frsqrte %0,%1" : "=d"(estimate) : "d"((double)x));
    float e = (float)estimate;
    const float half = 0.5f * x;
    e = e * (1.5f - half * e * e);
    e = e * (1.5f - half * e * e);
    return e;
#else
    return 1.0f / sqrtf(x);
#endif
}

#define TINY_LENGTH2 1e-16f

static inline float dot3(const float *a, const float *b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static inline void normalise(float v[3]) {
    const float len2 = dot3(v, v);
    const float inv = len2 > TINY_LENGTH2 ? reciprocal_sqrt(len2) : 0.0f;
    v[0] *= inv;
    v[1] *= inv;
    v[2] *= inv;
}

static void rgba_to_float(uint32_t w, float out[4]) {
    for (uint32_t c = 0; c < 4; ++c) out[c] = g_unit8[(w >> (24 - 8 * c)) & 0xFF];
}

static inline float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

static inline float divide_or_saturate(float n, float d) {
    if (fabsf(d) > 1e-8f) return n / d;
    return n > 0.0f ? 1.0f : 0.0f;
}

// Per-light intensity of a batch pre light colour application.
static void light_factors(const XfLight *light, const XfLitChannel *ch, uint32_t n,
                          const float *pos, const float *normal, uint32_t normal_width,
                          float *factor) {
    const float lx = light->pos[0], ly = light->pos[1], lz = light->pos[2];
    const uint32_t attn = ch->attnfunc, diffuse = ch->diffusefunc;
    const float *k = light->cosatt;
    float dist[3] = {light->distatt[0], light->distatt[1], light->distatt[2]};
    if (attn == GX_XF_AF_SPEC && diffuse != GX_XF_DF_NONE) normalise(dist);

    for (uint32_t v = 0; v < n; ++v, pos += 3, normal += normal_width) {
        float dir[3] = {lx - pos[0], ly - pos[1], lz - pos[2]};
        const float len2 = dot3(dir, dir);
        float inv = 0.0f;
        if (len2 > TINY_LENGTH2) {
            inv = reciprocal_sqrt(len2);
            dir[0] *= inv;
            dir[1] *= inv;
            dir[2] *= inv;
        } else {
            dir[0] = normal[0];
            dir[1] = normal[1];
            dir[2] = normal[2];
        }
        const float ndotl = dot3(dir, normal);
        float value = 1.0f;
        if (attn == GX_XF_AF_SPOT) {
            const float cosine = dot3(dir, light->dir);
            const float h = cosine > 0.0f ? cosine : 0.0f;
            const float num = k[0] + h * (k[1] + k[2] * h);
            value = divide_or_saturate(num > 0.0f ? num : 0.0f,
                                       dist[0] + dist[1] * (len2 * inv) + dist[2] * len2);
        } else if (attn == GX_XF_AF_SPEC) {
            float h = ndotl >= 0.0f ? dot3(light->dir, normal) : 0.0f;
            if (h < 0.0f) h = 0.0f;
            const float num = k[0] + h * (k[1] + k[2] * h);
            value = divide_or_saturate(num > 0.0f ? num : 0.0f,
                                       dist[0] + h * (dist[1] + dist[2] * h));
        }
        if (diffuse == GX_XF_DF_SIGN) value *= ndotl;
        else if (diffuse != GX_XF_DF_NONE) value *= ndotl > 0.0f ? ndotl : 0.0f;
        factor[v] = value;
    }
}

static void light_channel(const XfConfig *xf, uint32_t chan, uint32_t n, const float *pos,
                          const float *normal, uint32_t normal_width, const float *vertex_color,
                          float *out) {
    const XfLitChannel *cc = &xf->color_chan[chan], *ac = &xf->alpha_chan[chan];
    float material[4], ambient[4], acc[BATCH * 4], factor[BATCH];
    rgba_to_float(xf->mat_color[chan], material);
    rgba_to_float(xf->amb_color[chan], ambient);

    const bool rgb_ambient_vtx = cc->enablelighting && cc->ambsource == GX_XF_AMBSRC_VTX;
    const bool a_ambient_vtx = ac->enablelighting && ac->ambsource == GX_XF_AMBSRC_VTX;
    for (uint32_t c = 0; c < 3; ++c)
        if (!cc->enablelighting) ambient[c] = 1.0f;
    if (!ac->enablelighting) ambient[3] = 1.0f;
    for (uint32_t v = 0; v < n; ++v) {
        const float *vc = vertex_color + v * 4;
        const float *rgb = rgb_ambient_vtx ? vc : ambient;
        acc[v * 4 + 0] = rgb[0];
        acc[v * 4 + 1] = rgb[1];
        acc[v * 4 + 2] = rgb[2];
        acc[v * 4 + 3] = a_ambient_vtx ? vc[3] : ambient[3];
    }

    const bool same = cc->attnfunc == ac->attnfunc && cc->diffusefunc == ac->diffusefunc;
    const uint32_t rgb_lights = cc->enablelighting ? cc->light_mask : 0;
    const uint32_t a_lights = ac->enablelighting ? ac->light_mask : 0;
    for (uint32_t li = 0; li < GX_XF_NUM_LIGHTS; ++li) {
        const bool rgb = (rgb_lights >> li) & 1u, alpha = (a_lights >> li) & 1u;
        if (!rgb && !alpha) continue;
        const XfLight *light = &xf->lights[li];
        float color[4];
        rgba_to_float(light->color, color);
        if (rgb) {
            light_factors(light, cc, n, pos, normal, normal_width, factor);
            for (uint32_t v = 0; v < n; ++v) {
                acc[v * 4 + 0] += color[0] * factor[v];
                acc[v * 4 + 1] += color[1] * factor[v];
                acc[v * 4 + 2] += color[2] * factor[v];
            }
        }
        if (alpha && color[3] != 0.0f) {
            if (!rgb || !same) light_factors(light, ac, n, pos, normal, normal_width, factor);
            for (uint32_t v = 0; v < n; ++v) acc[v * 4 + 3] += color[3] * factor[v];
        }
    }

    const bool rgb_vtx = cc->matsource == GX_XF_MATSRC_VTX;
    const bool a_vtx = ac->matsource == GX_XF_MATSRC_VTX;
    for (uint32_t v = 0; v < n; ++v) {
        const float *vc = vertex_color + v * 4;
        const float *rgb = rgb_vtx ? vc : material;
        const float r = rgb[0], g = rgb[1], b = rgb[2], a = a_vtx ? vc[3] : material[3];
        out[v * 4 + 0] = r * clamp01(acc[v * 4 + 0]);
        out[v * 4 + 1] = g * clamp01(acc[v * 4 + 1]);
        out[v * 4 + 2] = b * clamp01(acc[v * 4 + 2]);
        out[v * 4 + 3] = a * clamp01(acc[v * 4 + 3]);
    }
}

typedef struct {
    float   raw_pos[BATCH * 3];
    float   pos[BATCH * 3];
    float   raw_normal[BATCH * 9];
    float   normal[BATCH * 9];
    float   raw_color[2][BATCH * 4];
    float   color[2][BATCH * 4];
    float   raw_tex[8][BATCH * 2];
    float   tex[8][BATCH * 3];
    uint8_t pos_mtx[BATCH];
    const uint8_t *elements[BATCH];
} Scratch;

static const float kZeroMatrix[12];

static void transform_positions(const XfConfig *xf, const uint8_t *index, bool per_vertex,
                                uint32_t n, const float *in, float *out) {
    const float *m = NULL;
    for (uint32_t v = 0; v < n; ++v, in += 3, out += 3) {
        if (v == 0 || per_vertex) {
            const uint32_t base = (index[v] & 0x3Fu) * 4u;
            m = base + 12u <= 256u ? &xf->pos_matrices[base] : kZeroMatrix;
        }
        const float x = in[0], y = in[1], z = in[2];
        out[0] = m[0] * x + m[1] * y + m[2] * z + m[3];
        out[1] = m[4] * x + m[5] * y + m[6] * z + m[7];
        out[2] = m[8] * x + m[9] * y + m[10] * z + m[11];
    }
}

static void transform_normals(const XfConfig *xf, const uint8_t *index, uint32_t n,
                              uint32_t vectors, const float *in, float *out) {
    for (uint32_t v = 0; v < n; ++v, in += 9, out += 9) {
        const uint32_t base = (index[v] & 31u) * 3u;
        const float *m = base + 9u <= 96u ? &xf->normal_matrices[base] : kZeroMatrix;
        for (uint32_t i = 0; i < vectors * 3; i += 3) {
            const float x = in[i], y = in[i + 1], z = in[i + 2];
            out[i + 0] = m[0] * x + m[1] * y + m[2] * z;
            out[i + 1] = m[3] * x + m[4] * y + m[5] * z;
            out[i + 2] = m[6] * x + m[7] * y + m[8] * z;
        }
        normalise(out);
    }
}

static uint32_t needed_texgens(const XfConfig *xf, const GXTransformFormat *format,
                               uint32_t count) {
    uint32_t need = 0;
    for (uint32_t t = count; t-- > 0;) {
        if (format->tex[t] != GX_TRANSFORM_ABSENT) need |= 1u << t;
        if ((need >> t & 1u) && xf->texmtx[t].texgentype == GX_XF_TG_EMBOSSMAP &&
            xf->texmtx[t].emboss_source < t)
            need |= 1u << xf->texmtx[t].emboss_source;
    }
    return need;
}

static void generate_texcoords(const GXTransformIn *in, const Layout *l, Scratch *s,
                               const uint8_t *const *src, uint32_t n, uint32_t tc, bool keep_q) {
    const XfConfig *xf = in->xf;
    const XfTexMtxInfo *info = &xf->texmtx[tc];
    float *out = s->tex[tc];

    if (info->texgentype == GX_XF_TG_EMBOSSMAP) {
        const float *light = xf->lights[info->emboss_light & 7u].pos;
        const float *from = s->tex[info->emboss_source & 7u];
        const bool valid = info->emboss_source < tc;
        for (uint32_t v = 0; v < n; ++v) {
            const float *p = s->pos + v * 3, *basis = s->normal + v * 9;
            float dir[3] = {light[0] - p[0], light[1] - p[1], light[2] - p[2]};
            normalise(dir);
            out[v * 3 + 0] = (valid ? from[v * 3 + 0] : 0.0f) + dot3(dir, basis + 3);
            out[v * 3 + 1] = (valid ? from[v * 3 + 1] : 0.0f) + dot3(dir, basis + 6);
            out[v * 3 + 2] = valid ? from[v * 3 + 2] : 0.0f;
        }
        return;
    }
    if (info->texgentype != GX_XF_TG_REGULAR) {
        const float *from = s->color[info->texgentype == GX_XF_TG_COLOR1];
        for (uint32_t v = 0; v < n; ++v) {
            out[v * 3 + 0] = from[v * 4 + 0];
            out[v * 3 + 1] = from[v * 4 + 1];
            out[v * 3 + 2] = 1.0f;
        }
        return;
    }

    static const float kConstant[3] = {0.0f, 0.0f, 1.0f};
    const float *coord = kConstant;
    uint32_t width = 0;
    bool two = true;
    switch (info->sourcerow) {
    case 0: coord = s->raw_pos; width = 3; two = false; break;
    case 1: coord = s->raw_normal; width = 9; two = false; break;
    case 3: coord = s->raw_normal + 3; width = 9; two = false; break;
    case 4: coord = s->raw_normal + 6; width = 9; two = false; break;
    default:
        if (info->sourcerow >= 5 && info->sourcerow < 13) {
            coord = s->raw_tex[info->sourcerow - 5u];
            width = 2;
        }
        break;
    }
    if (info->inputform == 0) two = true;

    const bool stq = info->projection == GX_XF_TEX_STQ;
    const bool per_vertex = l->has_tex_mtx[tc];
    const float *m = NULL;
    for (uint32_t v = 0; v < n; ++v, coord += width) {
        if (v == 0 || per_vertex) {
            const uint32_t index = per_vertex ? src[v][l->tex_mtx_offset[tc]] : in->tex_mtx[tc];
            const uint32_t base = (index & 0x3Fu) * 4u;
            m = base + 12u <= 256u ? &xf->pos_matrices[base] : NULL;
        }
        float *o = out + v * 3;
        if (!m) {
            o[0] = o[1] = 0.0f;
            o[2] = 1.0f;
            continue;
        }
        const float x = coord[0], y = coord[1];
        if (two) {
            o[0] = m[0] * x + m[1] * y + (m[2] + m[3]);
            o[1] = m[4] * x + m[5] * y + (m[6] + m[7]);
            o[2] = stq ? m[8] * x + m[9] * y + (m[10] + m[11]) : 1.0f;
        } else {
            const float z = coord[2];
            o[0] = m[0] * x + m[1] * y + m[2] * z + m[3];
            o[1] = m[4] * x + m[5] * y + m[6] * z + m[7];
            o[2] = stq ? m[8] * x + m[9] * y + m[10] * z + m[11] : 1.0f;
        }
    }

    if (xf->dual_tex_enable) {
        const XfPostMtxInfo *post = &xf->postmtx[tc];
        float pm[12];
        gx_xf_post_matrix(xf, post->index, pm);
        for (uint32_t v = 0; v < n; ++v) {
            float *o = out + v * 3;
            float t[3] = {o[0], o[1], o[2]};
            if (post->normalize) normalise(t);
            o[0] = pm[0] * t[0] + pm[1] * t[1] + pm[2] * t[2] + pm[3];
            o[1] = pm[4] * t[0] + pm[5] * t[1] + pm[6] * t[2] + pm[7];
            o[2] = pm[8] * t[0] + pm[9] * t[1] + pm[10] * t[2] + pm[11];
        }
    }
    // The Wii only halves and clamps a zero q rather than divide.
    for (uint32_t v = 0; v < n; ++v) {
        float *o = out + v * 3;
        if (o[2] != 0.0f) continue;
        for (uint32_t c = 0; c < 2; ++c) {
            const float half = o[c] * 0.5f;
            o[c] = half < -1.0f ? -1.0f : half > 1.0f ? 1.0f : half;
        }
        if (keep_q) o[2] = 1.0f;
    }
}

static bool channel_uses_normals(const XfConfig *xf, uint32_t chan) {
    return (xf->color_chan[chan].enablelighting && xf->color_chan[chan].light_mask) ||
           (xf->alpha_chan[chan].enablelighting && xf->alpha_chan[chan].light_mask);
}

static struct {
    bool              valid;
    GXTransformIn     in;
    GXTransformFormat format;
    Layout            layout;
    uint32_t          texgens;
    uint32_t          need_texgen;
    uint32_t          need_raw_tex;
    bool              need_color[2];
    bool              need_normal;
    bool              need_raw_normal;
    bool              need_basis;
    const uint8_t    *queued[BATCH];
    uint32_t          num_queued;
    uint8_t          *out;           // where the first queued vertex goes
    bool              gathering;
    GXGatherFormat    gather;
    uint32_t          bytes;
    Scratch           scratch;
} s_plan;

bool gx_transform_begin(const GXTransformIn *in, const GXTransformFormat *format) {
    gx_transform_flush();
    s_plan.valid = false;
    if (!in || !format || !in->fifo || !in->arrays || !in->xf || !in->tex_mtx) return false;
    init_tables();
    s_plan.in = *in;
    s_plan.format = *format;
    s_plan.gathering = false;
    s_plan.bytes = format->stride * (uint32_t)sizeof(float);
    Layout *l = &s_plan.layout;
    if (!build_layout(l, in)) return false;

    const XfConfig *xf = in->xf;
    s_plan.texgens = xf->num_texgens > 8 ? 8 : xf->num_texgens;
    s_plan.need_texgen = needed_texgens(xf, format, s_plan.texgens);

    bool *need_color = s_plan.need_color;
    bool need_raw_normal = false, need_normal = false, need_basis = false;
    uint32_t need_raw_tex = 0;
    for (uint32_t k = 0; k < 2; ++k) need_color[k] = format->color[k] != GX_TRANSFORM_ABSENT;
    for (uint32_t t = 0; t < 8; ++t) {
        if (t >= s_plan.texgens) {
            if (format->tex[t] != GX_TRANSFORM_ABSENT) need_raw_tex |= 1u << t;
            continue;
        }
        if (!(s_plan.need_texgen >> t & 1u)) continue;
        const XfTexMtxInfo *info = &xf->texmtx[t];
        if (info->texgentype == GX_XF_TG_EMBOSSMAP) need_normal = need_basis = true;
        else if (info->texgentype == GX_XF_TG_COLOR0) need_color[0] = true;
        else if (info->texgentype == GX_XF_TG_COLOR1) need_color[1] = true;
        else if (info->sourcerow == 1 || info->sourcerow == 3 || info->sourcerow == 4)
            need_raw_normal = true;
        else if (info->sourcerow >= 5 && info->sourcerow < 13)
            need_raw_tex |= 1u << (info->sourcerow - 5u);
    }
    for (uint32_t k = 0; k < 2; ++k)
        need_normal |= need_color[k] && k < xf->num_color_chans && channel_uses_normals(xf, k);
    s_plan.need_raw_normal = need_raw_normal;
    s_plan.need_normal = need_normal;
    s_plan.need_basis = need_basis;
    s_plan.need_raw_tex = need_raw_tex;

    Scratch *s = &s_plan.scratch;
    if (l->pos.comps == 2) memset(s->raw_pos, 0, sizeof s->raw_pos);
    if (need_normal || need_raw_normal) {
        memset(s->raw_normal, 0, sizeof s->raw_normal);
        memset(s->normal, 0, sizeof s->normal);
        if (!l->normal_attrs)
            for (uint32_t v = 0; v < BATCH; ++v) s->normal[v * 9 + 2] = 1.0f;
    }
    for (uint32_t t = 0; t < 8; ++t)
        if ((need_raw_tex >> t & 1u) && l->tex[t].comps != 2)
            memset(s->raw_tex[t], 0, sizeof s->raw_tex[t]);
    if (!l->color[0].vcf)
        for (uint32_t v = 0; v < BATCH * 4; ++v) s->raw_color[0][v] = 1.0f;
    if (!l->has_pos_mtx) memset(s->pos_mtx, in->pos_mtx, sizeof s->pos_mtx);
    s_plan.valid = true;
    return true;
}

static void store(const float *from, uint32_t from_step, uint32_t comps, uint32_t n, float *out,
                  uint32_t stride) {
    for (uint32_t v = 0; v < n; ++v, from += from_step, out += stride) {
        out[0] = from[0];
        out[1] = from[1];
        if (comps > 2) out[2] = from[2];
        if (comps > 3) out[3] = from[3];
    }
}

static void claim_lines(void *start, size_t size) {
#ifdef __PPC__
    const uintptr_t end = ((uintptr_t)start + size) & ~(uintptr_t)31;
    for (uintptr_t line = ((uintptr_t)start + 31u) & ~(uintptr_t)31; line < end; line += 32)
        __asm__ volatile("dcbz 0,%0" : : "r"(line) : "memory");
#else
    (void)start;
    (void)size;
#endif
}

static void run_batch(const uint8_t *const *src, uint32_t n, float *out) {
    const GXTransformIn *in = &s_plan.in;
    const GXTransformFormat *f = &s_plan.format;
    const XfConfig *xf = in->xf;
    const Layout *l = &s_plan.layout;
    Scratch *s = &s_plan.scratch;
    claim_lines(out, n * f->stride * sizeof(float));

    if (l->has_pos_mtx)
        for (uint32_t v = 0; v < n; ++v) s->pos_mtx[v] = src[v][0];
    element_pointers(&l->pos, src, n, s->elements);
    decode_vector(&l->pos, s->elements, n, s->raw_pos, 3);
    transform_positions(xf, s->pos_mtx, l->has_pos_mtx, n, s->raw_pos, s->pos);
    store(s->pos, 3, 3, n, out, f->stride);

    if (l->normal_attrs && (s_plan.need_normal || s_plan.need_raw_normal)) {
        for (uint32_t i = 0; i < l->normal_attrs; ++i) {
            element_pointers(&l->normal[i], src, n, s->elements);
            decode_vector(&l->normal[i], s->elements, n, s->raw_normal + i * 3, 9);
        }
        if (s_plan.need_normal)
            transform_normals(xf, s->pos_mtx, n, s_plan.need_basis ? 3 : 1, s->raw_normal,
                              s->normal);
    }

    for (uint32_t k = 0; k < 2; ++k) {
        const uint32_t from = l->color[k].vcf ? k : 0;
        if (l->color[k].vcf && (s_plan.need_color[k] || (k == 0 && s_plan.need_color[1]))) {
            element_pointers(&l->color[k], src, n, s->elements);
            decode_color(l->color[k].fmt, s->elements, n, s->raw_color[k]);
        }
        if (!s_plan.need_color[k]) continue;
        const float *color = s->raw_color[from];
        if (k < xf->num_color_chans) {
            light_channel(xf, k, n, s->pos, s->normal, 9, color, s->color[k]);
            color = s->color[k];
        } else {
            memcpy(s->color[k], color, n * 4 * sizeof(float));
        }
        if (f->color[k] != GX_TRANSFORM_ABSENT)
            store(color, 4, 4, n, out + f->color[k], f->stride);
    }

    for (uint32_t t = 0; t < 8; ++t) {
        if (!(s_plan.need_raw_tex >> t & 1u) || !l->tex[t].vcf) continue;
        element_pointers(&l->tex[t], src, n, s->elements);
        decode_vector(&l->tex[t], s->elements, n, s->raw_tex[t], 2);
    }
    for (uint32_t t = 0; t < 8; ++t) {
        const uint32_t comps = f->tex_comps[t];
        const bool wanted = f->tex[t] != GX_TRANSFORM_ABSENT;
        if (t < s_plan.texgens) {
            if (!(s_plan.need_texgen >> t & 1u)) continue;
            generate_texcoords(in, l, s, src, n, t, comps == 3);
            if (wanted) store(s->tex[t], 3, comps, n, out + f->tex[t], f->stride);
        } else if (wanted) {
            store(s->raw_tex[t], 2, 2, n, out + f->tex[t], f->stride);
            if (comps == 3)
                for (uint32_t v = 0; v < n; ++v) out[f->tex[t] + v * f->stride + 2] = 1.0f;
        }
    }
}

static void add_gathered(GXGatherFormat *f, uint32_t format, uint32_t comps) {
    f->attr[f->count++] = (GXGatherAttribute){
        .format = (uint8_t)format, .comps = (uint8_t)comps, .offset = f->stride};
    const uint32_t size = format >= GX_GATHER_INDEX ? 4u : format == GX_GATHER_F32 ? 4u * comps
                        : component_bytes(format) * comps;
    f->stride = (uint8_t)(f->stride + ((size + 3u) & ~3u));
}

bool gx_transform_begin_gather(const GXTransformIn *in, const GXGatherNeeds *needs,
                               GXGatherFormat *format) {
    gx_transform_flush();
    s_plan.valid = false;
    if (!in || !needs || !format || !in->fifo || !in->arrays || !in->tex_mtx) return false;
    s_plan.in = *in;
    Layout *l = &s_plan.layout;
    if (!build_layout(l, in)) return false;

    GXGatherFormat *f = &s_plan.gather;
    memset(f, 0, sizeof *f);
    for (uint32_t i = 0; i < 10; ++i) f->scale[i] = 1.0f;
    if (l->has_pos_mtx) f->index_words = 1;
    for (uint32_t t = 0; t < 8; ++t)
        if (l->has_tex_mtx[t]) f->index_words = (uint8_t)((t + 1u) / 4u + 1u);
    for (uint32_t i = 0; i < f->index_words; ++i) add_gathered(f, GX_GATHER_INDEX, 4);

#define COMPONENT_FORMAT(a) ((a)->fmt > GX_GATHER_F32 ? GX_GATHER_F32 : (a)->fmt)
    add_gathered(f, COMPONENT_FORMAT(&l->pos), 3);
    f->scale[0] = l->pos.scale;
    if (needs->normal && l->normal_attrs) {
        f->has_normal = 1;
        add_gathered(f, COMPONENT_FORMAT(&l->normal[0]), 3);
        f->scale[1] = l->normal[0].scale;
    }
    for (uint32_t k = 0; k < 2; ++k) {
        if (!needs->color[k] || !l->color[k].vcf) continue;
        f->has_color[k] = 1;
        add_gathered(f, GX_GATHER_COLOR, 4);
    }
    for (uint32_t t = 0; t < 8; ++t) {
        if (!(needs->tex >> t & 1u) || !l->tex[t].vcf) continue;
        f->tex |= (uint8_t)(1u << t);
        add_gathered(f, COMPONENT_FORMAT(&l->tex[t]), 2);
        f->scale[2 + t] = l->tex[t].scale;
    }
#undef COMPONENT_FORMAT
    *format = *f;
    s_plan.gathering = true;
    s_plan.bytes = f->stride;
    s_plan.valid = true;
    return true;
}

static void gather_vector(const Attribute *a, const uint8_t *const *elements, uint32_t n,
                          uint32_t width, uint8_t *out, uint32_t stride) {
    const uint32_t comps = a->comps < width ? a->comps : width;
    switch (component_bytes(a->fmt)) {
    case 1:
        for (uint32_t v = 0; v < n; ++v, out += stride) {
            const uint8_t *p = elements[v];
            uint32_t word = (uint32_t)p[0] << 24;
            if (comps > 1) word |= (uint32_t)p[1] << 16;
            if (comps > 2) word |= (uint32_t)p[2] << 8;
            PUT32(out, word);
        }
        break;
    case 2:
        for (uint32_t v = 0; v < n; ++v, out += stride) {
            const uint8_t *p = elements[v];
            PUT32(out, comps > 1 ? BE32(p) : (uint32_t)BE16(p) << 16);
            if (width > 2) PUT32(out + 4, comps > 2 ? (uint32_t)BE16(p + 4) << 16 : 0u);
        }
        break;
    default:
        for (uint32_t v = 0; v < n; ++v, out += stride) {
            const uint8_t *p = elements[v];
            PUT32(out, BE32(p));
            PUT32(out + 4, comps > 1 ? BE32(p + 4) : 0u);
            if (width > 2) PUT32(out + 8, comps > 2 ? BE32(p + 8) : 0u);
        }
        break;
    }
}

static void gather_color(uint32_t fmt, const uint8_t *const *elements, uint32_t n, uint8_t *out,
                         uint32_t stride) {
#define EXPAND5(v) (((v) & 31u) << 3 | ((v) & 31u) >> 2)
#define EXPAND6(v) (((v) & 63u) << 2 | ((v) & 63u) >> 4)
    for (uint32_t v = 0; v < n; ++v, out += stride) {
        const uint8_t *p = elements[v];
        uint32_t bits;
        switch (fmt) {
        case 0:
            bits = BE16(p);
            bits = EXPAND5(bits >> 11) << 24 | EXPAND6(bits >> 5) << 16 | EXPAND5(bits) << 8 | 0xFFu;
            break;
        case 1:
        case 2:
            bits = (uint32_t)BE16(p) << 16 | (uint32_t)p[2] << 8 | 0xFFu;
            break;
        case 3:
            bits = BE16(p);
            bits = ((bits & 0xF000u) << 12 | (bits & 0xF00u) << 8 | (bits & 0xF0u) << 4 | (bits & 0xFu)) * 17u;
            break;
        case 4:
            bits = (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
            bits = EXPAND6(bits >> 18) << 24 | EXPAND6(bits >> 12) << 16 | EXPAND6(bits >> 6) << 8 |
                   EXPAND6(bits);
            break;
        default:
            bits = BE32(p);
            break;
        }
        PUT32(out, bits);
    }
#undef EXPAND5
#undef EXPAND6
}

static void run_gather(const uint8_t *const *src, uint32_t n, uint8_t *out) {
    const GXGatherFormat *f = &s_plan.gather;
    const Layout *l = &s_plan.layout;
    const uint8_t **elements = s_plan.scratch.elements;
    const uint32_t stride = f->stride;
    const GXGatherAttribute *next = f->attr;
    claim_lines(out, n * stride);

    for (uint32_t word = 0; word < f->index_words; ++word, ++next) {
        uint32_t fixed = 0;
        uint8_t offset[4], shift[4], varying = 0;
        for (uint32_t c = 0; c < 4; ++c) {
            const uint32_t which = word * 4u + c;
            if (which > 8) break;
            const bool per_vertex = which ? l->has_tex_mtx[which - 1] : l->has_pos_mtx;
            if (!per_vertex) {
                const uint32_t index = which ? s_plan.in.tex_mtx[which - 1] : s_plan.in.pos_mtx;
                fixed |= index << (24u - 8u * c);
                continue;
            }
            offset[varying] = which ? l->tex_mtx_offset[which - 1] : 0;
            shift[varying++] = (uint8_t)(24u - 8u * c);
        }
        uint8_t *o = out + next->offset;
        for (uint32_t v = 0; v < n; ++v, o += stride) {
            uint32_t bits = fixed;
            for (uint32_t i = 0; i < varying; ++i) bits |= (src[v][offset[i]] & 63u) << shift[i];
            PUT32(o, bits);
        }
    }
    element_pointers(&l->pos, src, n, elements);
    gather_vector(&l->pos, elements, n, 3, out + next++->offset, stride);
    if (f->has_normal) {
        element_pointers(&l->normal[0], src, n, elements);
        gather_vector(&l->normal[0], elements, n, 3, out + next++->offset, stride);
    }
    for (uint32_t k = 0; k < 2; ++k) {
        if (!f->has_color[k]) continue;
        element_pointers(&l->color[k], src, n, elements);
        gather_color(l->color[k].fmt, elements, n, out + next++->offset, stride);
    }
    for (uint32_t t = 0; t < 8; ++t) {
        if (!(f->tex >> t & 1u)) continue;
        element_pointers(&l->tex[t], src, n, elements);
        gather_vector(&l->tex[t], elements, n, 2, out + next++->offset, stride);
    }
}

void gx_transform_flush(void) {
    const uint32_t n = s_plan.num_queued;
    if (n == 0) return;
    s_plan.num_queued = 0;
    Layout *l = &s_plan.layout;
    bool readable = true;
    if (!l->all_whole)
        for (uint32_t i = 0; i < sizeof l->attr / sizeof l->attr[0]; ++i)
            readable = readable && resolve_array(&l->attr[i], &s_plan.in, s_plan.queued, n);
    if (!readable) memset(s_plan.out, 0, n * s_plan.bytes);   // draws nothing
    else if (s_plan.gathering) run_gather(s_plan.queued, n, s_plan.out);
    else run_batch(s_plan.queued, n, (float *)s_plan.out);
    s_plan.out += n * s_plan.bytes;
}

bool gx_transform_add(const uint8_t *src, size_t src_bytes, uint32_t num_vertices, void *out) {
    const uint32_t size = s_plan.layout.size;
    if (!s_plan.valid || !src || !out || (size_t)size * num_vertices > src_bytes) return false;
    if (s_plan.num_queued == 0) s_plan.out = out;
    for (uint32_t v = 0; v < num_vertices; ++v, src += size) {
        s_plan.queued[s_plan.num_queued++] = src;
        if (s_plan.num_queued == BATCH) gx_transform_flush();
    }
    return true;
}

static bool gathers(uint32_t attribute) {
    const GXGatherFormat *f = &s_plan.gather;
    if (attribute == 0) return true;
    if (attribute < 4) return attribute == 1 && f->has_normal;
    if (attribute < 6) return f->has_color[attribute - 4];
    return f->tex >> (attribute - 6u) & 1u;
}

static struct {
    uint32_t low[GX_TRANSFORM_MAX_SOURCES], high[GX_TRANSFORM_MAX_SOURCES];
    bool     any;
} s_noted;

void gx_transform_note_sources(const uint8_t *src, uint32_t num_vertices) {
    if (!s_noted.any) memset(s_noted.low, 0xFF, sizeof s_noted.low);
    s_noted.any = true;
    for (uint32_t i = 0; i < GX_TRANSFORM_MAX_SOURCES; ++i) {
        const Attribute *a = &s_plan.layout.attr[i];
        if (a->vcf < VCF_INDEX8 || !gathers(i)) continue;
        const uint8_t *p = src + a->offset;
        for (uint32_t v = 0; v < num_vertices; ++v, p += s_plan.layout.size) {
            const uint32_t index = a->vcf == VCF_INDEX8 ? p[0] : BE16(p);
            if (index < s_noted.low[i]) s_noted.low[i] = index;
            if (index > s_noted.high[i]) s_noted.high[i] = index;
        }
    }
}

uint32_t gx_transform_take_sources(GXSourceRange out[GX_TRANSFORM_MAX_SOURCES]) {
    uint32_t count = 0;
    for (uint32_t i = 0; s_noted.any && i < GX_TRANSFORM_MAX_SOURCES; ++i) {
        const Attribute *a = &s_plan.layout.attr[i];
        if (s_noted.low[i] > s_noted.high[i]) continue;
        out[count++] = (GXSourceRange){
            .ea = a->base + s_noted.low[i] * a->stride,
            .size = (s_noted.high[i] - s_noted.low[i]) * a->stride + a->bytes};
    }
    memset(&s_noted, 0, sizeof s_noted);
    return count;
}

// Self test: random primitives must match the reference functions.

#define TEST_VERTS 70u

static uint32_t g_seed;
static uint32_t test_random(void) {
    g_seed = g_seed * 1664525u + 1013904223u;
    return g_seed >> 8;
}
static float test_float(void) { return (float)(test_random() % 2001u) / 500.0f - 2.0f; }

static uint8_t g_test_array[0x3000];

static const uint8_t *test_guest(void *user, uint32_t ea, uint32_t len) {
    (void)user;
    return ea + len <= sizeof g_test_array ? g_test_array + ea : NULL;
}

static void test_config(XfConfig *xf, GXFifoState *fifo) {
    gx_xf_reset(xf);
    gx_fifo_state_reset(fifo);
    for (uint32_t i = 0; i < 256; ++i) xf->pos_matrices[i] = test_float();
    for (uint32_t i = 0; i < 256; ++i) xf->post_matrices[i] = test_float();
    for (uint32_t i = 0; i < 96; ++i) xf->normal_matrices[i] = test_float();
    xf->num_color_chans = test_random() % 3;
    xf->num_texgens = test_random() % 9;
    xf->dual_tex_enable = test_random() & 1;
    for (uint32_t t = 0; t < 8; ++t) {
        XfTexMtxInfo *info = &xf->texmtx[t];
        info->projection = test_random() & 1;
        info->inputform = test_random() & 1;
        info->texgentype = test_random() % 4 ? GX_XF_TG_REGULAR : test_random() % 4;
        info->sourcerow = test_random() % 13;
        info->emboss_source = test_random() & 7;
        info->emboss_light = test_random() & 7;
        xf->postmtx[t].index = test_random() & 63;
        xf->postmtx[t].normalize = test_random() & 1;
    }
    for (uint32_t k = 0; k < 2; ++k) {
        xf->amb_color[k] = test_random() << 8 | (test_random() & 255);
        xf->mat_color[k] = test_random() << 8 | (test_random() & 255);
        XfLitChannel *ch[2] = {&xf->color_chan[k], &xf->alpha_chan[k]};
        for (uint32_t i = 0; i < 2; ++i) {
            ch[i]->matsource = test_random() & 1;
            ch[i]->ambsource = test_random() & 1;
            ch[i]->enablelighting = test_random() & 1;
            ch[i]->diffusefunc = test_random() % 3;
            ch[i]->attnfunc = test_random() & 3;
            ch[i]->light_mask = ch[i]->enablelighting ? test_random() & 255 : 0;
        }
    }
    for (uint32_t i = 0; i < GX_XF_NUM_LIGHTS; ++i) {
        XfLight *light = &xf->lights[i];
        light->color = test_random() << 8 | (test_random() & 255);
        for (uint32_t c = 0; c < 3; ++c) {
            light->cosatt[c] = test_float();
            light->distatt[c] = test_float() + 2.5f;
            light->pos[c] = test_float() * 10.0f;
            light->dir[c] = test_float();
        }
    }
    // Colour formats stop at 5 and component formats at 4.
    const uint32_t g0 = (test_random() & 1) | (test_random() % 5) << 1 | (test_random() % 12) << 4 |
                        (test_random() & 1) << 9 | (test_random() % 5) << 10 |
                        (test_random() % 6) << 14 | (test_random() % 6) << 18 |
                        (test_random() & 1) << 21 | (test_random() % 5) << 22 |
                        (test_random() % 12) << 25 | (test_random() & 3) << 30;
    uint32_t g1 = 1u << 31, g2 = test_random() % 12;
    for (uint32_t t = 0; t < 3; ++t)
        g1 |= ((test_random() & 1) | (test_random() % 5) << 1 | (test_random() % 12) << 4) << (9 * t);
    g1 = (g1 & 0x07FFFFFFu) | (test_random() & 1) << 27 | (test_random() % 5) << 28 | 1u << 31;
    for (uint32_t t = 0; t < 3; ++t)
        g2 |= ((test_random() & 1) | (test_random() % 5) << 1 | (test_random() % 12) << 4)
              << (5 + 9 * t);
    gx_fifo_apply_cp(fifo, GX_CP_VAT_A, g0);
    gx_fifo_apply_cp(fifo, GX_CP_VAT_A + 0x10, g1);
    gx_fifo_apply_cp(fifo, GX_CP_VAT_A + 0x20, g2);
    const uint32_t lo = (test_random() & 0x1FF) | (1 + test_random() % 3) << 9 |
                        (test_random() & 63) << 11;
    gx_fifo_apply_cp(fifo, GX_CP_VCD_LO, lo);
    gx_fifo_apply_cp(fifo, GX_CP_VCD_HI, test_random() & 0xFFFF);
}

static bool test_close(float a, float b) {
    if (a == b || (isnan(a) && isnan(b))) return true;
    const float scale = fabsf(a) + fabsf(b) + 1.0f;
    return !(fabsf(a - b) > scale * 2e-3f);
}

static bool test_reference(const GXTransformIn *in, const GXTransformFormat *f, const uint8_t *src,
                           size_t src_bytes, uint32_t n, const float *out) {
    static float pos[TEST_VERTS * 3], normal[TEST_VERTS * 9], color[2][TEST_VERTS * 4];
    static float tex[8][TEST_VERTS * 2];
    static uint8_t pmi[TEST_VERTS], tmi[8][TEST_VERTS];
    float *tex_ptr[8];
    uint8_t *tmi_ptr[8];
    memset(normal, 0, sizeof normal);
    memset(tex, 0, sizeof tex);
    for (uint32_t t = 0; t < 8; ++t) {
        tex_ptr[t] = tex[t];
        tmi_ptr[t] = tmi[t];
    }
    for (uint32_t i = 0; i < n * 4; ++i) color[0][i] = color[1][i] = 1.0f;
    GXVertexLayout layout;
    gx_vertex_layout(in->fifo, in->vat, &layout);
    if (!gx_vertex_load(in->fifo, in->vat, in->arrays, in->read, in->user, src, src_bytes, n,
                        pos, color[0], color[1], normal, tex_ptr, pmi, tmi_ptr))
        return false;
    for (uint32_t v = 0; v < n; ++v, out += f->stride) {
        const uint8_t mtx = layout.has_pos_mtx_idx ? pmi[v] : in->pos_mtx;
        float view[3], basis[9] = {0.0f, 0.0f, 1.0f}, in_color[2][4], lit[2][4], uv[8][2];
        float made[8][3] = {{0}};
        gx_xf_transform_position(in->xf, mtx, pos + v * 3, view);
        if (layout.has_normal) gx_xf_transform_normal(in->xf, mtx, normal + v * 9, basis);
        for (uint32_t k = 0; k < 2; ++k)
            memcpy(in_color[k], color[k && layout.has_color1] + v * 4, sizeof in_color[k]);
        memcpy(lit, in_color, sizeof lit);
        for (uint32_t k = 0; k < in->xf->num_color_chans; ++k)
            gx_xf_light_vertex(in->xf, k, view, basis, in_color, lit[k]);
        for (uint32_t t = 0; t < 8; ++t) memcpy(uv[t], tex[t] + v * 2, sizeof uv[t]);
        for (uint32_t t = 0; t < in->xf->num_texgens; ++t)
            gx_xf_generate_texcoord(in->xf, t, pos + v * 3, normal + v * 9, view, basis, lit, uv,
                                    layout.has_tex_mtx_idx[t] ? tmi[t][v] : in->tex_mtx[t], made,
                                    made[t]);
        for (uint32_t c = 0; c < 3; ++c)
            if (!test_close(out[c], view[c])) return false;
        for (uint32_t k = 0; k < 2; ++k)
            for (uint32_t c = 0; c < 4; ++c)
                if (!test_close(out[f->color[k] + c], lit[k][c])) return false;
        for (uint32_t t = 0; t < 8; ++t) {
            const float *got = out + f->tex[t];
            const float *want = t < in->xf->num_texgens ? made[t] : uv[t];
            if (!test_close(got[0], want[0]) || !test_close(got[1], want[1])) return false;
            if (f->tex_comps[t] == 3 && t < in->xf->num_texgens && want[2] != 0.0f &&
                !test_close(got[2], want[2]))
                return false;
        }
    }
    return true;
}

bool gx_transform_selftest(void) {
    static XfConfig xf;
    static uint8_t src[TEST_VERTS * 128 + 1];
    static float out[TEST_VERTS * 40];
    GXFifoState fifo;
    GXArrayTable arrays;
    g_seed = 1;
    for (uint32_t i = 0; i < sizeof g_test_array; ++i) g_test_array[i] = test_random() & 0x3F;
    for (uint32_t round = 0; round < 200; ++round) {
        test_config(&xf, &fifo);
        for (uint32_t i = 0; i < GX_ARRAY_COUNT; ++i) {
            arrays.base[i] = (test_random() % 64) * 4;
            arrays.stride[i] = (test_random() % 9) * 4;
        }
        uint8_t tex_mtx[8];
        for (uint32_t t = 0; t < 8; ++t) tex_mtx[t] = test_random() & 63;
        uint8_t *vertices = src + (round & 1);
        const uint32_t vcd = fifo.desc_lo >> 9 | fifo.desc_hi << 16;
        const uint32_t mask = vcd & (vcd >> 1) & 0x55555555u ? 1 : 0x3F;
        for (uint32_t i = 0; i < TEST_VERTS * 128; ++i) vertices[i] = test_random() & mask;
        const GXTransformIn in = {.fifo = &fifo, .arrays = &arrays, .read = test_guest, .xf = &xf,
                                  .pos_mtx = test_random() & 63, .tex_mtx = tex_mtx};
        GXTransformFormat format = {.stride = 11, .color = {3, 7}};
        for (uint32_t t = 0; t < 8; ++t) {
            format.tex[t] = format.stride;
            format.tex_comps[t] = 2 + (test_random() & 1);
            format.stride += format.tex_comps[t];
        }
        if (!gx_transform_begin(&in, &format)) return false;
        const size_t size = s_plan.layout.size;
        for (uint32_t i = 0; i < 2; ++i) {
            const uint32_t first = test_random() % TEST_VERTS;
            if (!gx_transform_add(vertices, first * size, first, out) ||
                !gx_transform_add(vertices + first * size, (TEST_VERTS - first) * size,
                                  TEST_VERTS - first, out + first * format.stride))
                return false;
            gx_transform_flush();
            if (!test_reference(&in, &format, vertices, TEST_VERTS * 128, TEST_VERTS, out))
                return false;
        }
    }
    return true;
}
