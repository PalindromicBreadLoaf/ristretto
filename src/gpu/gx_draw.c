// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_draw.h"
#include "gpu/gx_mesh.h"
#include "gpu/gx_prim.h"
#include "gpu/gx_stream.h"
#include "gpu/tev_shader_gen.h"

#include <stdlib.h>
#include <string.h>

#include <coreinit/time.h>
#include <gx2/draw.h>
#include <gx2/enum.h>
#include <gx2/event.h>
#include <gx2/registers.h>
#include <gx2/sampler.h>
#include <gx2/shaders.h>
#include <gx2/state.h>
#include <gx2/utils.h>
#include <whb/log.h>

#define GX_DRAW_DRY_MAX 256

// state folding

static void issue_clear(GXDrawPipeline *p, const GXClearState *clear);
static void issue_copy(GXDrawPipeline *p, const GXCopyState *copy);
static void flush_batch(GXDrawPipeline *p);
static void flush_gpu_batch(GXDrawPipeline *p);
static void set_matrix_indices(const GXDrawPipeline *p);

static bool ztexture_sets_depth(const GXDrawPipeline *p) {
    return p->tev.pixel.ztex_op != 0 && !((p->render.zcompare >> 6) & 1u);
}

static void refresh_tev_pixel_state(GXDrawPipeline *p) {
    GXAlphaTestState alpha;
    gx_state_alpha_test(&p->render, &alpha);
    p->tev.pixel.alpha_test_enable = alpha.enable;
    p->tev.pixel.alpha_comp0 = (uint8_t)alpha.comp0;
    p->tev.pixel.alpha_comp1 = (uint8_t)alpha.comp1;
    p->tev.pixel.alpha_op = alpha.op;
    p->tev.pixel.alpha_ref0 = alpha.ref0;
    p->tev.pixel.alpha_ref1 = alpha.ref1;
    p->tev.pixel.efb_format = (uint8_t)gx_state_efb_format(&p->render);
    p->tev.pixel.rgba6 = p->tev.pixel.efb_format == GX_EFB_RGBA6_Z24;
    p->tev.pixel.dst_alpha_enable = ((p->render.constant_alpha >> 8) & 1u) &&
                                    ((p->render.blendmode >> 4) & 1u) &&
                                    p->tev.pixel.rgba6;
    p->tev.pixel.dst_alpha = (uint8_t)p->render.constant_alpha;
    p->tev.pixel.ztex_export = ztexture_sets_depth(p);
}

static void on_cp(void *user, uint8_t sub, uint32_t value) {
    GXDrawPipeline *p = user;
    const uint8_t group = sub & GX_CP_COMMAND_MASK;
    const uint8_t idx = sub & 0x0F;
    gx_transform_flush();
    p->batch.plan_dirty = true;
    if (group == GX_CP_MATINDEX_A || group == GX_CP_MATINDEX_B) flush_gpu_batch(p);
    switch (group) {
    case GX_CP_MATINDEX_A:
        // PosNormal[0:6], Tex0[6:6], Tex1[12:6], Tex2[18:6], Tex3[24:6].
        p->geom_mtx_index    = value & 0x3F;
        p->tex_mtx_index[0]  = (value >> 6)  & 0x3F;
        p->tex_mtx_index[1]  = (value >> 12) & 0x3F;
        p->tex_mtx_index[2]  = (value >> 18) & 0x3F;
        p->tex_mtx_index[3]  = (value >> 24) & 0x3F;
        set_matrix_indices(p);
        break;
    case GX_CP_MATINDEX_B:
        // Tex4[0:6], Tex5[6:6], Tex6[12:6], Tex7[18:6].
        p->tex_mtx_index[4]  = value & 0x3F;
        p->tex_mtx_index[5]  = (value >> 6)  & 0x3F;
        p->tex_mtx_index[6]  = (value >> 12) & 0x3F;
        p->tex_mtx_index[7]  = (value >> 18) & 0x3F;
        set_matrix_indices(p);
        break;
    case GX_CP_ARRAY_BASE:
        p->arr.base[idx] = value;
        break;
    case GX_CP_ARRAY_STRIDE:
        p->arr.stride[idx] = value;
        break;
    default:
        break;
    }
}

static void set_matrix_rows(uint32_t first, const float *matrix, uint32_t begin, uint32_t end) {
    gx_vs_set_rows(first + begin / 4u, (const float (*)[4])(matrix + (begin & ~3u)),
                   (end + 3u) / 4u - begin / 4u);
}

// Pass changes to transform unit memory on to the vertex programs.
static void set_transform_rows(const XfConfig *xf, uint32_t begin, uint32_t end) {
#define CLIP(from, to)                                                              \
    const uint32_t lo = begin > (from) ? begin - (from) : 0u;                       \
    const uint32_t hi = (end < (to) ? end : (to)) - (from);
    if (begin < XF_POSMATRICES_END) {
        const uint32_t hi = end < XF_POSMATRICES_END ? end : XF_POSMATRICES_END;
        set_matrix_rows(GX_VS_POSITION, xf->pos_matrices, begin, hi);
    }
    if (begin < XF_NORMALMATRICES_END && end > XF_NORMALMATRICES) {
        CLIP(XF_NORMALMATRICES, XF_NORMALMATRICES_END)
        for (uint32_t r = lo / 3u; r < (hi + 2u) / 3u; ++r) {
            const float *m = &xf->normal_matrices[r * 3u];
            const float row[1][4] = {{m[0], m[1], m[2], 0.0f}};
            gx_vs_set_rows(GX_VS_NORMAL + r, row, 1);
        }
    }
    if (begin < XF_POSTMATRICES_END && end > XF_POSTMATRICES) {
        CLIP(XF_POSTMATRICES, XF_POSTMATRICES_END)
        set_matrix_rows(GX_VS_POST, xf->post_matrices, lo, hi);
    }
    if (begin < XF_LIGHTS_END && end > XF_LIGHTS) {
        CLIP(XF_LIGHTS, XF_LIGHTS_END)
        for (uint32_t i = lo / 16u; i < (hi + 15u) / 16u; ++i) {
            float rows[GX_VS_LIGHT_ROWS][4];
            gx_vs_gen_light_rows(&xf->lights[i], rows);
            gx_vs_set_rows(GX_VS_LIGHT + i * GX_VS_LIGHT_ROWS, (const float (*)[4])rows,
                           GX_VS_LIGHT_ROWS);
        }
    }
#undef CLIP
    if (end <= XF_REGISTERS_START) return;
    float rows[4][4];
    gx_vs_gen_color_rows(xf, rows);
    gx_vs_set_rows(GX_VS_COLOR, (const float (*)[4])rows, 4);
    float projection[16];
    gx_xf_build_projection_cfile(xf, projection);
    set_matrix_rows(GX_VS_PROJECTION, projection, 0, 16);
}

static void set_matrix_indices(const GXDrawPipeline *p) {
    float rows[3][4] = {{(float)p->geom_mtx_index}};
    for (uint32_t t = 0; t < 8; ++t) rows[(t + 1u) / 4u][(t + 1u) % 4u] = (float)p->tex_mtx_index[t];
    gx_vs_set_rows(GX_VS_INDEX, (const float (*)[4])rows, 3);
}

static void load_xf(GXDrawPipeline *p, uint32_t address, uint32_t count, const uint8_t *data) {
    const uint32_t end = address + count;
    // Games often load what is already there.
    if (end <= XF_REGISTERS_END) {
        uint8_t *written = p->xf_written + address * 4u;
        if (memcmp(written, data, (size_t)count * 4u) == 0) return;
        memcpy(written, data, (size_t)count * 4u);
    }
    gx_transform_flush();
    if (end <= XF_REGISTERS_START) {
        flush_gpu_batch(p);
    } else if (address >= XF_SETCHAN0_AMBCOLOR && end <= XF_SETCHAN1_MATCOLOR + 1u) {
        flush_gpu_batch(p);
        p->batch.plan_dirty = true;
    } else {
        flush_batch(p);
        p->issue_dirty = true;
        const bool view_only = address >= XF_SETVIEWPORT && end <= XF_SETPROJECTION + 7u;
        if (!view_only) p->state_dirty = true;
    }
    gx_xf_apply_xf(&p->xf, (uint16_t)address, (uint8_t)count, data);
    set_transform_rows(&p->xf, address, end);
}

static void on_xf(void *user, uint16_t address, uint8_t count, const uint8_t *data) {
    load_xf(user, address, count, data);
}

static void on_indexed(void *user, uint8_t array, uint32_t index, uint16_t address,
                       uint8_t size) {
    GXDrawPipeline *p = user;
    if (!p->cb.read_guest || array >= GX_ARRAY_COUNT || size == 0) return;
    const uint32_t ea = p->arr.base[array] + index * p->arr.stride[array];
    const uint8_t *data = p->cb.read_guest(p->cb.user, ea, (uint32_t)size * 4u);
    if (data) load_xf(p, address, size, data);
}

static uint32_t masked_bp(GXDrawPipeline *p, uint8_t command, uint32_t value) {
    value = (p->bp[command] & ~p->bp_mask) | (value & p->bp_mask);
    p->bp[command] = value;
    p->bp_mask = command == GX_BP_MASK ? value : 0xFFFFFFu;
    return value;
}

// Registers that do something when written even with the value they already hold.
static bool bp_has_effect(uint8_t command) {
    return command == GX_BP_PE_DONE || command == GX_BP_PE_TOKEN || command == GX_BP_PE_TOKEN_INT ||
           (command >= GX_BP_TRIGGER_EFB_COPY && command < 0x80u);
}

static bool set_tev_color(GXDrawPipeline *p, uint8_t command, uint32_t value) {
    const uint8_t wide = p->tev.wide;
    gx_tev_apply_bp(&p->tev, command, value);
    if (p->tev.wide != wide) return false;
    const uint32_t i = (command >> 1) & 3u;
    const bool konst = (value >> 23) & 1u;
    const uint32_t row = konst ? 4u + i : i;
    memcpy(p->ps_cfile[row], konst ? p->tev.konst[i] : p->tev.color[i], sizeof p->ps_cfile[row]);
    p->stale_colors |= (uint8_t)(1u << row);
    return true;
}

static void on_bp(void *user, uint8_t command, uint32_t value) {
    GXDrawPipeline *p = user;
    const uint32_t previous = p->bp[command];
    value = masked_bp(p, command, value);
    if (p->bp_written[command] && value == previous && !bp_has_effect(command)) return;
    p->bp_written[command] = true;
    flush_batch(p);
    if (command >= GX_BP_TEV_COLOR && command < GX_BP_TEV_COLOR + 8u && set_tev_color(p, command, value))
        return;
    if (command != GX_BP_PE_DONE && command != GX_BP_PE_TOKEN && command != GX_BP_PE_TOKEN_INT)
        p->state_dirty = p->issue_dirty = true;
    gx_state_apply_bp(&p->render, command, value);
    gx_tev_apply_bp(&p->tev, command, value);
    if (command < 0x80u || command > 0xBFu) {   // anything but a texture unit
        refresh_tev_pixel_state(p);
        p->tev_dirty = true;
    }
    gx_texture_cache_apply_bp(&p->texture, command, value);
    GXCopyState copy;
    if (gx_state_take_copy(&p->render, &copy) && !p->dry_run)
        issue_copy(p, &copy);
    GXClearState clear;
    if (gx_state_take_clear(&p->render, &clear) && !p->dry_run)
        issue_clear(p, &clear);
    if (p->cb.notify_bp)
        p->cb.notify_bp(p->cb.user, command, value);
}

static const uint8_t *resolve_dl(void *user, uint32_t addr, uint32_t size) {
    GXDrawPipeline *p = user;
    if (!p->cb.read_guest) return NULL;
    return p->cb.read_guest(p->cb.user, addr, size);
}

// shader signature

// Texture units and texgens decide how the TEV must treat its coordinates.
static void refresh_coordinates(GXDrawPipeline *p) {
    TevConfig *tev = &p->tev;
    gx_tev_limit_texcoords(tev, p->bp[GX_BP_GENMODE] & 15u);
    uint8_t projected = 0;
    for (uint32_t i = 0; i < 8; ++i) {
        const uint32_t image0 = p->texture.unit[i].image0;
        tev->map_size[i][0] = (float)((image0 & 0x3FFu) + 1u);
        tev->map_size[i][1] = (float)(((image0 >> 10) & 0x3FFu) + 1u);
        const XfTexMtxInfo *info = &p->xf.texmtx[i];
        if (i < p->xf.num_texgens && info->texgentype == GX_XF_TG_REGULAR &&
            info->projection == GX_XF_TEX_STQ)
            projected |= (uint8_t)(1u << i);
    }
    uint16_t rescaled = 0;
    for (uint32_t s = 0; s < tev->num_stages; ++s) {
        const TevStage *st = &tev->stage[s];
        if (!st->tex_enable) continue;
        float *size = tev->coord_size[st->texcoord & 7u];
        const float *map = tev->map_size[st->texmap & 7u];
        if (!p->bp_written[GX_BP_COORD_SIZE + 2u * (st->texcoord & 7u)]) memcpy(size, map, 2 * sizeof *size);
        if (size[0] != map[0] || size[1] != map[1]) rescaled |= (uint16_t)(1u << s);
    }
    if (projected != tev->projected || rescaled != tev->rescaled) p->tev_dirty = true;
    tev->projected = projected;
    tev->rescaled = rescaled;
}

static void build_sig(const GXDrawPipeline *p, GXDrawShaderSig *out) {
    memset(out, 0, sizeof(*out));
    out->valid = true;
    out->num_stages = p->tev.num_stages;
    memcpy(out->stage, p->tev.stage, (size_t)out->num_stages * sizeof(out->stage[0]));
    memcpy(out->swap, p->tev.swap, sizeof(out->swap));
    const TevPixelState *pixel = &p->tev.pixel;
    if (pixel->alpha_test_enable) {
        out->pixel.alpha_test_enable = true;
        out->pixel.alpha_comp0 = pixel->alpha_comp0;
        out->pixel.alpha_comp1 = pixel->alpha_comp1;
        out->pixel.alpha_op = pixel->alpha_op;
    }
    out->pixel.dst_alpha_enable = pixel->dst_alpha_enable;
    out->pixel.fog_type = pixel->fog_type;
    if (pixel->fog_type) out->pixel.fog_ortho = pixel->fog_ortho;
    if (pixel->fog_type || pixel->ztex_export) {
        out->pixel.ztex_export = pixel->ztex_export;
        out->pixel.ztex_format = pixel->ztex_format;
        out->pixel.ztex_op = pixel->ztex_op;
    }
    memcpy(out->indirect_stage, p->tev.indirect_stage, sizeof(out->indirect_stage));
    for (uint32_t s = 0; s < out->num_stages; ++s)
        if (out->stage[s].colorchan == GX_RAS_COLOR1)
            out->has_color1 = true;
    out->num_ind_stages = p->tev.num_ind_stages;
    out->projected = p->tev.projected;
    out->wide = tev_shader_gen_wide_inputs(&p->tev);
    out->rescaled = p->tev.rescaled;
    out->num_texcoords = tev_shader_gen_texcoords(&p->tev, out->tex_slot);
}

static bool sig_equal(const GXDrawShaderSig *a, const GXDrawShaderSig *b) {
    if (!a->valid || !b->valid ||
        a->has_color1 != b->has_color1 || a->num_ind_stages != b->num_ind_stages ||
        a->projected != b->projected || a->rescaled != b->rescaled || a->wide != b->wide ||
        a->num_stages != b->num_stages || a->num_texcoords != b->num_texcoords) {
        return false;
    }
    return memcmp(a->stage, b->stage, (size_t)a->num_stages * sizeof(a->stage[0])) == 0 &&
           memcmp(a->swap, b->swap, sizeof(a->swap)) == 0 &&
           memcmp(&a->pixel, &b->pixel, sizeof(a->pixel)) == 0 &&
           memcmp(a->indirect_stage, b->indirect_stage, sizeof(a->indirect_stage)) == 0 &&
           memcmp(a->tex_slot, b->tex_slot, a->num_texcoords) == 0 &&
           memcmp(a->texgen, b->texgen, a->num_texcoords * sizeof(a->texgen[0])) == 0;
}

static uint32_t sig_hash(const GXDrawShaderSig *sig) {
    _Static_assert(sizeof(*sig) % 4u == 0, "signatures are hashed by word");
    const uint8_t *bytes = (const uint8_t *)sig;
    uint32_t hash = 0x811C9DC5u;
    for (uint32_t i = 0; i < sizeof(*sig); i += 4u) {
        uint32_t word;
        memcpy(&word, bytes + i, sizeof word);
        hash = ((hash << 5 | hash >> 27) ^ word) * 0x9E3779B1u;
    }
    return hash;
}

static int cache_slot_for(GXDrawPipeline *p, const GXDrawShaderSig *sig) {
    const uint32_t hash = sig_hash(sig);
    int slot = -1;
    for (uint32_t i = 0; i < p->shader_cache_count; ++i) {
        GXDrawShaderCacheEntry *entry = &p->shader_cache[i];
        if (p->shader_cache_hash[i] != hash || !sig_equal(&entry->sig, sig)) continue;
        entry->last_used = ++p->shader_cache_clock;
        p->shader_cache_hits++;
        return (int)i;
    }
    if (p->shader_cache_count < GX_DRAW_SHADER_CACHE_CAP) {
        slot = (int)p->shader_cache_count++;
    } else {
        uint32_t oldest = UINT32_MAX;
        for (uint32_t i = 0; i < GX_DRAW_SHADER_CACHE_CAP; ++i) {
            if (p->shader_cache[i].last_used >= oldest) continue;
            oldest = p->shader_cache[i].last_used;
            slot = (int)i;
        }
    }

    p->shader_cache_misses++;
    GXDrawShaderCacheEntry *entry = &p->shader_cache[slot];
    if (entry->sig.valid) {
        gx_stream_retire(entry->bound.vs_program);
        gx_stream_retire(entry->bound.ps_program);
        gx_stream_retire(entry->bound.fs_program);
        p->shader_cache_evictions++;
    }
    memset(&entry->bound, 0, sizeof(entry->bound));
    entry->sig = *sig;
    p->shader_cache_hash[slot] = hash;
    entry->last_used = ++p->shader_cache_clock;
    return slot;
}

static void vertex_format(const GXDrawShaderSig *sig, GXTransformFormat *out) {
    memset(out, GX_TRANSFORM_ABSENT, sizeof *out);
    out->color[0] = 3;
    out->stride = 7;
    if (sig->has_color1) {
        out->color[1] = out->stride;
        out->stride += 4;
    }
    for (uint32_t k = 0; k < sig->num_texcoords; ++k) {
        const uint8_t slot = sig->tex_slot[k];
        out->tex[slot] = out->stride;
        out->tex_comps[slot] = sig->projected >> slot & 1u ? 3 : 2;
        out->stride += out->tex_comps[slot];
    }
}

static void add_attribute(GX2AttribStream *attribs, uint32_t *count, uint32_t offset,
                          uint32_t comps) {
    static const GX2AttribFormat kFormat[5] = {
        [2] = GX2_ATTRIB_FORMAT_FLOAT_32_32,
        [3] = GX2_ATTRIB_FORMAT_FLOAT_32_32_32,
        [4] = GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32,
    };
    attribs[*count] = (GX2AttribStream){
        .location = *count, .buffer = 0, .offset = offset * (uint32_t)sizeof(float),
        .format = kFormat[comps], .type = GX2_ATTRIB_INDEX_PER_VERTEX, .aluDivisor = 0,
        .mask = GX2_SEL_MASK(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, comps > 2 ? GX2_SQ_SEL_Z : GX2_SQ_SEL_0,
                             comps > 3 ? GX2_SQ_SEL_W : GX2_SQ_SEL_1),
        .endianSwap = GX2_ENDIAN_SWAP_DEFAULT};
    ++*count;
}

static bool build_cached_shader(GXDrawPipeline *p, const GXDrawShaderSig *sig,
                                uint32_t ntc, int slot) {
    GXTransformFormat format;
    vertex_format(sig, &format);
    GX2AttribStream attribs[3 + 8];
    uint32_t na = 0;
    add_attribute(attribs, &na, 0, 3);
    for (uint32_t k = 0; k < 2; ++k)
        if (format.color[k] != GX_TRANSFORM_ABSENT) add_attribute(attribs, &na, format.color[k], 4);
    for (uint32_t k = 0; k < ntc; ++k)
        add_attribute(attribs, &na, format.tex[sig->tex_slot[k]], format.tex_comps[sig->tex_slot[k]]);

    GXDrawShaderCacheEntry *entry = &p->shader_cache[slot];
    return gx2_bind_build_tev_ex(&entry->bound, &p->tev, true, sig->texgen, attribs, na);
}

// GX2 helpers

static float g_dry[GX_DRAW_DRY_MAX * 27];

static bool bind_efb(GXDrawPipeline *p) {
    if (p->efb_bound) return true;
    p->efb_bound = gx_efb_bind(&p->efb);
    p->issue_dirty = true;
    gx_vs_touch_rows();
    return p->efb_bound;
}

static const GXDrawShaderCacheEntry *current_shader(GXDrawPipeline *p) {
    if (p->tev_dirty) {
        GXDrawShaderSig sig;
        build_sig(p, &sig);
        const uint32_t misses = p->shader_cache_misses;
        p->shader = cache_slot_for(p, &sig);
        if (p->shader_cache_misses != misses)
            build_cached_shader(p, &sig, sig.num_texcoords, p->shader);
        gx_tev_build_ps_cfile(&p->tev, p->ps_cfile);
        p->tev_dirty = false;
    }
    const GXDrawShaderCacheEntry *entry = &p->shader_cache[p->shader];
    return entry->bound.valid ? entry : NULL;
}

static void apply_render_state(GXDrawPipeline *p) {
    GXDepthState depth;
    GXBlendState blend;
    GXCullState cull;
    GXViewportState viewport;
    GXScissorState scissor;
    gx_state_depth(&p->render, &depth);
    gx_state_blend(&p->render, &blend);
    gx_state_cull(&p->render, &cull);
    gx_state_viewport(&p->render, p->xf.viewport, &viewport);
    gx_state_scissor(&p->render, &scissor);
    if (p->flat_depth) viewport.near_z = viewport.far_z = p->flat_depth_value;

    GX2SetDepthOnlyControl(depth.test_enable, depth.write_enable, depth.func);
    GX2SetColorControl(blend.logic_op_enable ? blend.logic_op : GX2_LOGIC_OP_COPY,
                       blend.blend_enable ? 1u : 0u, FALSE,
                       (blend.color_update || blend.alpha_update) ? TRUE : FALSE);
    gx_efb_apply_color_mask(blend.color_update, blend.alpha_update);
    GX2SetBlendControl(GX2_RENDER_TARGET_0, blend.src_color, blend.dst_color,
                       blend.color_combine, TRUE, blend.src_alpha, blend.dst_alpha,
                       blend.alpha_combine);
    GX2SetCullOnlyControl(cull.front_face, cull.cull_front, cull.cull_back);
    gx_efb_apply_viewport(&viewport);
    gx_efb_apply_scissor(&scissor);
    gx_efb_apply_line_width(p->bp[GX_BP_LINE_POINT_SIZE]);
}

static GXTransformIn transform_input(const GXDrawPipeline *p, uint8_t vat) {
    return (GXTransformIn){
        .fifo = &p->fifo, .arrays = &p->arr, .read = p->cb.read_guest, .user = p->cb.user,
        .xf = &p->xf, .vat = vat, .pos_mtx = (uint8_t)p->geom_mtx_index,
        .tex_mtx = p->tex_mtx_index};
}

static void dry_draw(GXDrawPipeline *p, uint8_t vat, uint16_t num_vertices,
                     const uint8_t *vertex_data, uint32_t vertex_size) {
    if (num_vertices > GX_DRAW_DRY_MAX) return;
    GXTransformFormat format = {.stride = 11, .color = {3, 7}};
    for (uint32_t t = 0; t < 8; ++t) {
        format.tex[t] = format.stride;
        format.tex_comps[t] = 2;
        format.stride += 2;
    }
    const GXTransformIn in = transform_input(p, vat);
    if (!gx_transform_begin(&in, &format) ||
        !gx_transform_add(vertex_data, (size_t)num_vertices * vertex_size, num_vertices, g_dry))
        return;
    gx_transform_flush();
    p->prims++;
    p->verts += num_vertices;
}

#define BATCH_MAX_VERTICES 0x10000u
#define BATCH_MAX_INDICES  (3u * BATCH_MAX_VERTICES)
#define BATCH_BYTES        (512u * 1024u)

static uint16_t g_indices[BATCH_MAX_INDICES];

static void refresh_flat_depth(GXDrawPipeline *p) {
    TevPixelState *pixel = &p->tev.pixel;
    const TevStage *last = &p->tev.stage[p->tev.num_stages - 1u];
    const bool sets_depth = ztexture_sets_depth(p);
    uint8_t c[4];
    const bool flat = sets_depth && pixel->ztex_op == 2 && pixel->fog_type == 0 && last->tex_enable &&
                      gx_texture_cache_flat_texel(&p->texture, last->texmap, c);
    float value = 0.0f;
    if (flat) {
        const uint32_t z = pixel->ztex_format == 0   ? c[3]
                           : pixel->ztex_format == 1 ? (uint32_t)c[3] << 8 | c[0]
                                                     : (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | c[2];
        value = (float)((z + pixel->ztex_bias) & 0xFFFFFFu) / 16777216.0f;
    }
    if (pixel->ztex_export != (sets_depth && !flat)) {
        pixel->ztex_export = sets_depth && !flat;
        p->tev_dirty = true;
    }
    if (flat != p->flat_depth || value != p->flat_depth_value) p->issue_dirty = true;
    p->flat_depth = flat;
    p->flat_depth_value = value;
}

static bool refresh_state(GXDrawPipeline *p) {
    GXDrawBatch *b = &p->batch;
    refresh_coordinates(p);
    refresh_flat_depth(p);
    b->shader = current_shader(p);
    if (!b->shader) return false;
    for (uint32_t i = 0; i < b->shader->bound.ps_sampler_count; ++i)
        b->textures[i] = gx_texture_cache_get_texture(
            &p->texture, (uint8_t)b->shader->bound.ps_samplers[i].location);
    if (p->texture.context_lost) {
        p->texture.context_lost = false;
        p->efb_bound = false;
    }
    p->state_dirty = false;
    b->plan_dirty = true;
    return true;
}

// Have the GPU transform the coming vertices if it can.
static bool plan_gpu(GXDrawPipeline *p, const GXTransformIn *in) {
    GXDrawBatch *b = &p->batch;
    const GXDrawShaderSig *sig = &b->shader->sig;
    GXVsKey key;
    memset(&key, 0, sizeof key);
    key.emit_color1 = sig->has_color1;
    key.emit_fog = tev_shader_gen_reads_depth(&p->tev);
    key.num_texcoords = (uint8_t)sig->num_texcoords;
    for (uint32_t k = 0; k < sig->num_texcoords; ++k) {
        key.slot[k] = sig->tex_slot[k];
        key.keep_q |= (uint8_t)(sig->projected & 1u << sig->tex_slot[k]);
    }
    GXGatherNeeds needs;
    GXGatherFormat format;
    if (!gx_vs_gen_key(&key, &p->xf, &needs) || !gx_transform_begin_gather(in, &needs, &format))
        return false;
    gx_vs_gen_set_attributes(&key, &format);
    if (b->on_gpu && b->program && memcmp(&key, &b->key, sizeof key) == 0 &&
        memcmp(&format, &b->gather, sizeof format) == 0)
        return true;
    flush_batch(p);
    b->program = gx_vs_program(&key, &format);
    if (!b->program) return false;
    memcpy(&b->key, &key, sizeof key);
    memcpy(&b->gather, &format, sizeof format);
    b->stride = format.stride;
    b->on_gpu = true;
    float rows[3][4] = {{format.scale[0], format.scale[1]}};
    memcpy(rows[1], &format.scale[2], 8 * sizeof(float));
    gx_vs_set_rows(GX_VS_SCALE, (const float (*)[4])rows, 3);
    return true;
}

// Work out how the coming vertices are to be handled.
static bool plan_vertices(GXDrawPipeline *p, uint8_t vat) {
    GXDrawBatch *b = &p->batch;
    if (p->state_dirty && !refresh_state(p)) return false;
    if (!b->plan_dirty && b->vat == vat) return true;
    gx_transform_flush();
    b->vat = vat;
    b->plan_dirty = true;
    const GXTransformIn in = transform_input(p, vat);
    if (!plan_gpu(p, &in)) {
        flush_gpu_batch(p);
        GXTransformFormat format;
        vertex_format(&b->shader->sig, &format);
        if (!gx_transform_begin(&in, &format)) return false;
        b->stride = format.stride * (uint32_t)sizeof(float);
        b->on_gpu = false;
    }
    b->plan_dirty = false;
    return true;
}

static bool open_batch(GXDrawBatch *b, GX2PrimitiveMode mode, uint32_t num_vertices) {
    const uint32_t wanted = num_vertices * b->stride + num_vertices * 3u * (uint32_t)sizeof(uint16_t) + 64u;
    b->capacity = wanted > BATCH_BYTES ? wanted : BATCH_BYTES;
    b->vertices = gx_stream_reserve(b->capacity);
    if (!b->vertices) return false;
    b->mode = (uint8_t)mode;
    b->num_vertices = b->num_indices = 0;
    b->open = true;
    return true;
}

static bool batch_accepts(const GXDrawBatch *b, GX2PrimitiveMode mode, uint32_t num_vertices) {
    const uint32_t vertices = b->num_vertices + num_vertices;
    const uint32_t indices = b->num_indices + 3u * num_vertices;
    return b->open && b->mode == mode && vertices <= BATCH_MAX_VERTICES &&
           indices <= BATCH_MAX_INDICES &&
           vertices * b->stride + indices * sizeof(uint16_t) + 64u <= b->capacity;
}

static void draw_primitive(GXDrawPipeline *p, GXPrimitive prim, uint8_t vat,
                           uint16_t num_vertices, const uint8_t *vertex_data,
                           uint32_t vertex_size) {
    if (num_vertices == 0) return;
    if (p->dry_run) {
        dry_draw(p, vat, num_vertices, vertex_data, vertex_size);
        return;
    }
    if (!p->live) return;

    GXDrawBatch *b = &p->batch;
    const GX2PrimitiveMode mode = gx_prim_mode(prim);
    if (!plan_vertices(p, vat)) return;
    if (!batch_accepts(b, mode, num_vertices)) {
        flush_batch(p);
        if (!open_batch(b, mode, num_vertices)) return;
    }
    if (gx_transform_add(vertex_data, (size_t)num_vertices * vertex_size, num_vertices,
                         b->vertices + (size_t)b->num_vertices * b->stride)) {
        b->num_indices = gx_prim_append_indices(g_indices, b->num_indices, prim, b->num_vertices,
                                        num_vertices);
        b->num_vertices += num_vertices;
        p->prims++;
        p->verts += num_vertices;
        p->stats.prims++;
    }
}

// Everything but the vertex program, its uniforms, and the vertices.
static void issue_state(GXDrawPipeline *p) {
    const GXDrawBatch *b = &p->batch;
    const Gx2BoundShader *bound = &b->shader->bound;
    apply_render_state(p);
    GX2SetPixelShader(&bound->ps);
    for (uint32_t i = 0; i < 8; ++i) {
        float *row = p->ps_cfile[GX_TEV_PS_SCALE_CFILE + i];
        memcpy(row, p->tev.coord_size[i], 2 * sizeof *row);
        row[2] = 1.0f / p->tev.map_size[i][0];
        row[3] = 1.0f / p->tev.map_size[i][1];
    }
    GX2SetPixelUniformReg(0, GX_TEV_PS_CFILE_COUNT * 4, (void *)&p->ps_cfile[0][0]);
    p->stale_colors = 0;
    for (uint32_t i = 0; i < bound->ps_sampler_count; ++i) {
        const uint32_t unit = bound->ps_samplers[i].location;
        if (b->textures[i]) GX2SetPixelTexture(b->textures[i], unit);
        const GX2Sampler *sampler = gx_texture_cache_get_sampler(&p->texture, (uint8_t)unit);
        if (sampler) GX2SetPixelSampler(sampler, unit);
    }
    p->issued_vs = NULL;
    p->issue_dirty = false;
}

static void issue_draw(GXDrawPipeline *p, GX2PrimitiveMode mode, const void *vertices,
                       uint32_t vertex_bytes, const void *indices, uint32_t num_indices) {
    const GXDrawBatch *b = &p->batch;
    if (!bind_efb(p)) return;
    if (p->issue_dirty) issue_state(p);
    for (uint32_t row = 0; p->stale_colors; ++row, p->stale_colors >>= 1)
        if (p->stale_colors & 1u) GX2SetPixelUniformReg(row * 4u, 4, p->ps_cfile[row]);
    const GX2VertexShader *vs = b->on_gpu ? &b->program->vs : &b->shader->bound.vs;
    if (vs != p->issued_vs) {
        GX2SetFetchShader(b->on_gpu ? &b->program->fs : &b->shader->bound.fs);
        GX2SetVertexShader(vs);
        p->issued_vs = vs;
    }
    gx_vs_upload_rows();
    GX2SetAttribBuffer(0, vertex_bytes, b->stride, vertices);
    GX2DrawIndexedEx(mode, num_indices, GX2_INDEX_TYPE_U16, indices, 0, 1);
}

static void flush_batch(GXDrawPipeline *p) {
    GXDrawBatch *b = &p->batch;
    if (!b->open) return;
    b->open = false;
    gx_transform_flush();
    if (b->num_indices == 0) return;
    const uint32_t vertex_bytes = b->num_vertices * b->stride;
    const uint32_t index_at = (vertex_bytes + 63u) & ~63u;
    const uint32_t total = index_at + b->num_indices * (uint32_t)sizeof(uint16_t);
    memcpy(b->vertices + index_at, g_indices, total - index_at);
    gx_stream_commit(total);
    gx_stream_flush(b->vertices, total);

    issue_draw(p, (GX2PrimitiveMode)b->mode, b->vertices, vertex_bytes, b->vertices + index_at,
               b->num_indices);
}

static void patch_texture(void *user, const GXTextureCopy *copy, const GX2Texture *texture,
                          uint32_t x, uint32_t y) {
    GXDrawPipeline *p = user;
    if (!p->live) return;
    gx_efb_patch(&p->efb, copy, texture, x, y);
    p->efb_bound = false;
}

static void flush_gpu_batch(GXDrawPipeline *p) {
    if (p->batch.on_gpu) flush_batch(p);
}

static void issue_clear(GXDrawPipeline *p, const GXClearState *clear) {
    p->stats.clears++;
    if (!p->live || !bind_efb(p)) return;
    gx_efb_clear(&p->efb, clear);
    p->issue_dirty = true;
    gx_vs_touch_rows();
}

// Stay at most one frame ahead of the GPU.
static void pace_frames(GXDrawPipeline *p) {
    const OSTime previous = p->frame_stamp;
    GX2Flush();
    p->frame_stamp = GX2GetLastSubmittedTimeStamp();
    if (previous) GX2WaitTimeStamp(previous);
}

// Keep the copy exclusively on the GPU.
// TODO: encode the copy to guest memory when the guest reads it.
static void issue_copy(GXDrawPipeline *p, const GXCopyState *copy) {
    if (!p->live) return;
    GXTextureCopyDesc desc = {
        .dst_ea = copy->dst_ea, .width = copy->width, .height = copy->height,
        .format = (GXCopyFormat)copy->format, .intensity = copy->intensity,
        .to_xfb = copy->to_xfb, .scale = gx_efb_scale(),
    };
    if (copy->to_xfb) {
        const uint32_t scale = copy->y_scale ? copy->y_scale : 256u;
        const uint32_t lines = copy->scale_invert ? (copy->height - 1u) * 256u / scale + 1u
                                                  : (copy->height - 1u) * scale / 256u + 1u;
        desc.dst_size = lines * copy->dst_stride;
        gx_texture_cache_new_frame(&p->texture);
        ++p->frame;
    } else {
        if (copy->half_scale) {
            desc.width = (desc.width + 1u) >> 1;
            desc.height = (desc.height + 1u) >> 1;
        }
        const int size = gx_texture_encoded_size((int)desc.width, (int)desc.height,
                                                 gx_texture_copy_layout(desc.format));
        desc.dst_size = size > 0 ? (uint32_t)size : 0;
        desc.dst_stride = copy->dst_stride;
    }
    GXTextureCopy *out = gx_texture_cache_begin_copy(&p->texture, &desc);
    if (!out) return;
    if (!gx_efb_copy(&p->efb, copy, gx_state_efb_has_alpha(&p->render), out)) out->valid = false;
    p->efb_bound = false;
    if (copy->to_xfb) pace_frames(p);
}

bool gx_draw_copy_efb(GXDrawPipeline *p, bool depth, GXTextureCopy *out) {
    if (!p || !p->live) return false;
    flush_batch(p);
    const GXCopyState all = {
        .width = GX_EFB_WIDTH, .height = GX_EFB_HEIGHT, .from_depth = depth,
    };
    p->efb_bound = false;
    return gx_efb_copy(&p->efb, &all, true, out);
}

void gx_draw_release_context(GXDrawPipeline *p) {
    if (!p) return;
    flush_batch(p);
    p->efb_bound = false;
}

const GXTextureCopy *gx_draw_xfb(GXDrawPipeline *p, uint32_t ea) {
    return p && p->live ? gx_texture_cache_find_xfb(&p->texture, ea) : NULL;
}

static void on_primitive(void *user, GXPrimitive prim, uint8_t vat,
                         uint32_t vertex_size, uint16_t num_vertices,
                         const uint8_t *vertex_data) {
    draw_primitive(user, prim, vat, num_vertices, vertex_data, vertex_size);
}

void gx_draw_suspend(GXDrawPipeline *p) {
    if (!p->live) return;
    gx_texture_cache_suspend(&p->texture);
    gx_efb_release_targets(&p->efb);
}

void gx_draw_resume(GXDrawPipeline *p) {
    if (p->live && !gx_efb_create_targets(&p->efb)) WHBLogPrint("gx: EFB lost in the background");
}

// A display list of nothing but primitives is drawn from a mesh once it proves to stay the same.
static bool on_draw_list(void *user, uint32_t addr, uint32_t size) {
    GXDrawPipeline *p = user;
    if (p->dry_run || !p->live || !p->cb.read_guest) return false;
    const uint8_t *list = p->cb.read_guest(p->cb.user, addr, size);
    if (!list) return false;
    uint32_t at = 0;
    while (at < size && list[at] == GX_OPCODE_NOP) ++at;
    if (at == size || list[at] < GX_OPCODE_PRIM_START || list[at] > GX_OPCODE_PRIM_END) return false;
    const uint8_t vat = list[at] & 7u;
    if (!plan_vertices(p, vat) || !p->batch.on_gpu) return false;

    const GXTransformIn in = transform_input(p, vat);
    const GXMesh *mesh = gx_mesh_find(&in, &p->batch.gather, addr, list, size, p->frame);
    if (!mesh) return false;
    flush_batch(p);
    issue_draw(p, mesh->mode, mesh->vertices, mesh->num_vertices * mesh->stride, mesh->indices,
               mesh->num_indices);
    p->prims += mesh->num_prims;
    p->verts += mesh->num_vertices;
    p->stats.prims += mesh->num_prims;
    return true;
}

// API

bool gx_draw_init(GXDrawPipeline *p, const GXDrawCallbacks *cb) {
    if (!p || !cb) return false;
    memset(p, 0, sizeof(*p));
    p->cb = *cb;
    if (!gx_texture_cache_init(&p->texture, cb->read_guest, cb->user)) return false;
    p->texture.patch = patch_texture;
    p->texture.patch_user = p;
    p->dry_run = true;
    gx_draw_reset_state(p);
    p->ok = true;
    return true;
}

static void gx_draw_shutdown_impl(GXDrawPipeline *p, bool wait_for_gpu) {
    if (!p) return;
    p->batch.open = false;
    if (p->live) gx_stream_shutdown(wait_for_gpu);
    for (uint32_t i = 0; i < GX_DRAW_SHADER_CACHE_CAP; ++i)
        if (p->shader_cache[i].bound.valid) gx2_bind_free(&p->shader_cache[i].bound);
    if (p->live) {
        gx_vs_free_programs();
        gx_mesh_free_all();
    }
    gx_efb_shutdown(&p->efb);
    gx_texture_cache_destroy(&p->texture);
    p->live = false;
    p->ok = false;
}

void gx_draw_shutdown(GXDrawPipeline *p) {
    gx_draw_shutdown_impl(p, true);
}

void gx_draw_shutdown_after_gpu_idle(GXDrawPipeline *p) {
    gx_draw_shutdown_impl(p, false);
}

void gx_draw_reset_state(GXDrawPipeline *p) {
    if (!p) return;
    memset(p->bp, 0, sizeof(p->bp));
    memset(p->bp_written, 0, sizeof(p->bp_written));
    p->bp_mask = 0xFFFFFFu;
    p->batch.open = false;
    gx_fifo_state_reset(&p->fifo);
    gx_xf_reset(&p->xf);
    gx_tev_reset(&p->tev);
    gx_state_reset(&p->render);
    refresh_tev_pixel_state(p);
    p->tev_dirty = true;
    gx_texture_cache_reset_state(&p->texture);
    memset(&p->arr, 0, sizeof(p->arr));
    p->geom_mtx_index = 0;
    memset(p->tex_mtx_index, 0, sizeof(p->tex_mtx_index));
    p->state_dirty = p->issue_dirty = true;
    p->batch.plan_dirty = true;
    p->batch.program = NULL;
    memset(p->xf_written, 0xFF, sizeof p->xf_written);
    set_transform_rows(&p->xf, 0, XF_REGISTERS_END);
    set_matrix_indices(p);
}

void gx_draw_begin_frame(GXDrawPipeline *p) {
    if (!p) return;
    if (p->live) {
        flush_batch(p);
        gx_stream_collect(false);
    }
    p->prims = 0;
    p->verts = 0;
}

bool gx_draw_enable_live(GXDrawPipeline *p) {
    if (!p) return false;
    if (p->live) return true;
    if (!gx_stream_init()) return false;
    if (!gx_efb_init(&p->efb)) {
        gx_stream_shutdown(false);
        return false;
    }
    p->dry_run = false;
    p->live = true;
    return true;
}

size_t gx_draw_submit(GXDrawPipeline *p, const uint8_t *fifo, size_t len) {
    if (!p || !fifo) return 0;
    const GXFifoSink sink = {
        .on_cp = on_cp,
        .on_xf = on_xf,
        .on_indexed = on_indexed,
        .on_bp = on_bp,
        .on_primitive = on_primitive,
        .resolve_dl = resolve_dl,
        .draw_list = on_draw_list,
    };
    const size_t used = gx_fifo_run(&p->fifo, fifo, len, &sink, p);
    gx_transform_flush();
    return used;
}

uint32_t gx_draw_execute(GXDrawPipeline *p, const uint8_t *fifo, size_t len) {
    if (!p || !fifo) return 0;
    gx_draw_begin_frame(p);
    gx_draw_submit(p, fifo, len);
    return p->prims;
}

GXDrawShaderCacheStats gx_draw_shader_cache_stats(const GXDrawPipeline *p) {
    GXDrawShaderCacheStats stats = {0};
    if (!p) return stats;
    stats.hits = p->shader_cache_hits;
    stats.misses = p->shader_cache_misses;
    stats.evictions = p->shader_cache_evictions;
    for (uint32_t i = 0; i < GX_DRAW_SHADER_CACHE_CAP; ++i)
        if (p->shader_cache[i].sig.valid) stats.entries++;
    return stats;
}

// self test

static void put_be32(uint8_t *b, size_t *n, uint32_t v) {
    b[(*n)++] = v >> 24; b[(*n)++] = v >> 16; b[(*n)++] = v >> 8; b[(*n)++] = (uint8_t)v;
}
static void put_f(uint8_t *b, size_t *n, float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    put_be32(b, n, u);
}

static const uint8_t *draw_test_read(void *user, uint32_t ea, uint32_t len) {
    const uint8_t *data = user;
    if (ea < 0x80018000u || ea - 0x80018000u + len > 96u) return NULL;
    return data + ea - 0x80018000u;
}

int gx_draw_selftest(void) {
    static GXDrawPipeline p;
    uint8_t guest[96] = {0};
    GXDrawCallbacks cb = {.read_guest = draw_test_read, .user = guest};
    if (!gx_draw_init(&p, &cb)) return 0;
    p.dry_run = true;

    size_t gn = 48;
    const float indexed_mtx[12] = {
        1, 0, 0, 4,
        0, 1, 0, 5,
        0, 0, 1, 6,
    };
    for (uint32_t i = 0; i < 12; ++i) put_f(guest, &gn, indexed_mtx[i]);
    p.arr.base[12] = 0x80018000u;
    p.arr.stride[12] = 48;
    uint8_t indexed[5] = {GX_OPCODE_LOAD_INDX_A, 0, 1, 0xB0,
                          (uint8_t)(XF_POSMATRICES + 4)};
    if (gx_draw_submit(&p, indexed, sizeof(indexed)) != sizeof(indexed) ||
        p.xf.pos_matrices[4] != 1.0f || p.xf.pos_matrices[7] != 4.0f ||
        p.xf.pos_matrices[11] != 5.0f || p.xf.pos_matrices[15] != 6.0f) {
        gx_draw_shutdown(&p);
        return 0;
    }
    gx_draw_reset_state(&p);

    p.dry_run = false;
    on_bp(&p, GX_BP_BLENDMODE, (1u << 3) | (1u << 4));
    on_bp(&p, GX_BP_ZMODE, 1u << 4);
    on_bp(&p, GX_BP_TRIGGER_EFB_COPY, 1u << 11);
    on_bp(&p, GX_BP_MASK, 0x00FFE3u);
    on_bp(&p, GX_BP_BLENDMODE, 1u);
    const bool merged = p.render.blendmode == (1u | (1u << 3) | (1u << 4));
    on_bp(&p, GX_BP_BLENDMODE, 0u);
    if (p.stats.clears != 1 || !merged || p.render.blendmode != 0) {
        gx_draw_shutdown(&p);
        return 0;
    }
    p.dry_run = true;
    gx_draw_reset_state(&p);

    const uint32_t vcd_lo = (1u << 9) | (1u << 13);  // pos Direct, col0 Direct
    const uint32_t vcd_hi = 0x00000001;              // tex0 Direct
    const uint32_t vat_g0 = 0x01216009;              // pos xyz f32; col0 8888; tex0 f32 st
    const uint16_t nverts = 4;

    uint8_t fifo[512];
    size_t n = 0;

    // CP
    fifo[n++] = GX_OPCODE_LOAD_CP_REG; fifo[n++] = GX_CP_VCD_LO; put_be32(fifo, &n, vcd_lo);
    fifo[n++] = GX_OPCODE_LOAD_CP_REG; fifo[n++] = GX_CP_VCD_HI; put_be32(fifo, &n, vcd_hi);
    fifo[n++] = GX_OPCODE_LOAD_CP_REG; fifo[n++] = GX_CP_VAT_A;  put_be32(fifo, &n, vat_g0);

    // XF
    fifo[n++] = GX_OPCODE_LOAD_XF_REG;
    put_be32(fifo, &n, ((7u - 1u) << 16) | XF_SETPROJECTION);
    float proj[6] = {1.0f, 0.0f, 1.0f, 0.0f, -1.0f, 0.0f};
    for (int i = 0; i < 6; ++i) put_f(fifo, &n, proj[i]);
    put_be32(fifo, &n, GX_XF_ORTHOGRAPHIC);

    // BP
    fifo[n++] = GX_OPCODE_LOAD_BP_REG; fifo[n++] = GX_BP_GENMODE;
    fifo[n++] = 0x00; fifo[n++] = 0x00; fifo[n++] = 0x00;

    static const float quad_pos[4][3] = {
        {-0.8f, -0.8f, 0.0f}, {0.8f, -0.8f, 0.0f},
        {-0.8f, 0.8f, 0.0f},  {0.8f, 0.8f, 0.0f}};
    static const float quad_uv[4][2] = {
        {0.0f, 1.0f}, {1.0f, 1.0f}, {0.0f, 0.0f}, {1.0f, 0.0f}};
    fifo[n++] = 0x98;                       // GX_PRIM_TRIANGLE_STRIP, VAT 0
    fifo[n++] = 0x00; fifo[n++] = (uint8_t)nverts;
    for (int v = 0; v < nverts; ++v) {
        put_f(fifo, &n, quad_pos[v][0]);
        put_f(fifo, &n, quad_pos[v][1]);
        put_f(fifo, &n, quad_pos[v][2]);
        fifo[n++] = 0xFF; fifo[n++] = 0x80; fifo[n++] = 0x40; fifo[n++] = 0xFF;  // RGBA
        put_f(fifo, &n, quad_uv[v][0]);
        put_f(fifo, &n, quad_uv[v][1]);
    }

    uint32_t prims = gx_draw_execute(&p, fifo, n);
    int ok = 1;
    if (prims != 1 || p.verts != nverts) ok = 0;
    if (p.tev.num_stages != 1) ok = 0;
    if (p.xf.projection_type != GX_XF_ORTHOGRAPHIC) ok = 0;

    // The folded position of vertex 3 must survive decode.
    if (g_dry[3 * 27 + 0] != 0.8f || g_dry[3 * 27 + 1] != 0.8f) ok = 0;

    GXDrawShaderSig sig0;
    GXDrawShaderSig sig1;
    build_sig(&p, &sig0);
    p.tev.color[0][0] = 0.5f;
    build_sig(&p, &sig1);
    if (!sig_equal(&sig0, &sig1)) ok = 0;
    p.tev.stage[0].texmap = 1;
    build_sig(&p, &sig1);
    if (sig_equal(&sig0, &sig1)) ok = 0;

    p.state_dirty = p.issue_dirty = p.tev_dirty = false;
    p.stale_colors = 0;
    on_bp(&p, GX_BP_TEV_COLOR + 2u, 0xFFu);
    on_bp(&p, GX_BP_TEV_COLOR + 3u, 0x8000FFu);
    if (p.state_dirty || p.issue_dirty || p.tev_dirty || p.stale_colors != 0x22u ||
        p.ps_cfile[1][0] != 1.0f || p.ps_cfile[5][2] != 1.0f)
        ok = 0;
    on_bp(&p, GX_BP_TEV_COLOR + 2u, 0x7FFu);
    if (!p.state_dirty || !p.issue_dirty || !p.tev_dirty) ok = 0;

    if (cache_slot_for(&p, &sig0) != 0) ok = 0;
    if (cache_slot_for(&p, &sig0) != 0) ok = 0;
    if (cache_slot_for(&p, &sig1) != 1) ok = 0;
    GXDrawShaderCacheStats cache_stats = gx_draw_shader_cache_stats(&p);
    if (cache_stats.entries != 2 || cache_stats.hits != 1 || cache_stats.misses != 2)
        ok = 0;

    gx_draw_shutdown(&p);
    return ok;
}
