// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio/zelda_mixer.h"

#include "mem/wii_memory.h"

#include <whb/log.h>

#include <stddef.h>
#include <string.h>

#define N ZELDA_FRAME_SAMPLES

#define VPB_WORDS        0xC0u
#define VPB_STORED_WORDS 0x80u  // the rest is read-only to the DSP
#define AFC_BLOCK        16u
#define RAW_SAMPLES      (0x500u + 0x20u)

typedef uint16_t Pair[2];

typedef enum {
    SRC_SQUARE              = 0,
    SRC_SAW                 = 1,
    SRC_SQUARE_25           = 3,
    SRC_PATTERN_1           = 4,
    SRC_AFC_LQ              = 5,
    SRC_PATTERN_0           = 7,
    SRC_PCM8                = 8,
    SRC_AFC_HQ              = 9,
    SRC_PATTERN_0_MODULATED = 10,
    SRC_PATTERN_2           = 11,
    SRC_PATTERN_3           = 12,
    SRC_PCM16               = 16,
    SRC_PCM16_MRAM          = 33,
} SampleSource;

typedef struct {
    uint16_t enabled;
    uint16_t done;
    uint16_t ratio;  // 4.12 input samples per output sample
    uint16_t unk_03;
    uint16_t reset;
    uint16_t end_reached;
    uint16_t use_constant;
    uint16_t samples_to_keep;
    struct {
        uint16_t id;
        int16_t  target;
        int16_t  current;
        uint16_t unk;
    } channel[6];
    uint16_t unk_20[8];
    uint16_t position;  // left/right high and front/back low
    int16_t  reverb;
    int16_t  volume;
    int16_t  volume_target;
    uint16_t positional;
    uint16_t unk_2d[3];
    uint16_t frac;
    uint16_t unk_31;
    uint16_t afc_left;
    int16_t  constant;
    Pair     current;
    uint16_t before_loop;
    uint16_t unk_37;
    Pair     aram;
    Pair     remaining;
    int16_t  resample_tail[4];
    int16_t  fir_history[20];
    int16_t  biquad_x1, biquad_x2, biquad_y1, biquad_y2;
    int16_t  afc[AFC_BLOCK];
    int16_t  low_pass_y1, low_pass_x1;
    uint16_t unk_6a[0x80 - 0x6A];

    uint16_t source;
    uint16_t looping;
    int16_t  loop_y1, loop_y2;
    uint16_t filters;
    uint16_t end_requested;
    uint16_t unk_86[2];
    Pair     loop;
    Pair     end;
    Pair     base;
    uint16_t unk_8e[2];
    uint16_t fir[20];
    int16_t  biquad_b1, biquad_b2, biquad_a1, biquad_a2;
    uint16_t low_pass;
    uint16_t unk_a9[VPB_WORDS - 0xA9];
} Vpb;

_Static_assert(sizeof(Vpb) == VPB_WORDS * 2u, "voice parameter block size");
_Static_assert(offsetof(Vpb, positional) == 0x2C * 2, "voice parameter block layout");
_Static_assert(offsetof(Vpb, afc) == 0x58 * 2, "voice parameter block layout");
_Static_assert(offsetof(Vpb, source) == 0x80 * 2, "voice parameter block layout");
_Static_assert(offsetof(Vpb, low_pass) == 0xA8 * 2, "voice parameter block layout");

typedef struct {
    uint16_t enabled;
    uint16_t blocks;
    Pair     base;
    struct {
        uint16_t id;
        uint16_t volume;
    } dest[2];
    int16_t filter[8];
} ReverbPb;

static uint32_t get32(const Pair p) { return (uint32_t)p[0] << 16 | p[1]; }

static void set32(Pair p, uint32_t value) {
    p[0] = (uint16_t)(value >> 16);
    p[1] = (uint16_t)value;
}

static int16_t clamp16(int32_t v) {
    if (v != (int16_t)v) return v < 0 ? INT16_MIN : INT16_MAX;
    return (int16_t)v;
}

static int16_t load16(const uint8_t *p) { return (int16_t)(p[0] << 8 | p[1]); }

static bool load_words(void *dst, uint32_t ea, uint32_t count) {
    const uint8_t *src = wii_mem_range(ea, count * 2u);
    int16_t *out = dst;
    if (!src) {
        memset(dst, 0, count * 2u);
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) out[i] = load16(src + i * 2u);
    return true;
}

static void store_words(uint32_t ea, const void *src, uint32_t count) {
    uint8_t *dst = wii_mem_range(ea, count * 2u);
    const uint16_t *in = src;
    if (!dst) return;
    for (uint32_t i = 0; i < count; ++i) {
        dst[i * 2u] = (uint8_t)(in[i] >> 8);
        dst[i * 2u + 1u] = (uint8_t)in[i];
    }
}

static void scale(ZeldaBuffer buf, uint16_t volume, uint32_t shift) {
    for (uint32_t i = 0; i < N; ++i) buf[i] = clamp16((int32_t)((uint32_t)buf[i] * volume) >> shift);
}

static void mix(int16_t *dst, const int16_t *src, uint32_t count, uint16_t volume) {
    for (uint32_t i = 0; i < count; ++i)
        dst[i] = clamp16(dst[i] + clamp16((src[i] * (int32_t)volume) >> 15));
}

static int32_t mix_ramp(ZeldaBuffer dst, const ZeldaBuffer src, int32_t volume, int32_t step) {
    if (!volume && !step) return 0;
    for (uint32_t i = 0; i < N; ++i) {
        dst[i] = clamp16(dst[i] + (((volume >> 16) * src[i]) >> 16));
        volume += step;
    }
    return volume;
}

static int16_t *buffer_for_id(ZeldaMixer *m, uint16_t id) {
    switch (id) {
    case 0x0D00: return m->front_left;
    case 0x0D60: return m->front_right;
    case 0x0F40: return m->back_left;
    case 0x0CA0: return m->back_right;
    case 0x0E80: return m->front_left_reverb;
    case 0x0EE0: return m->front_right_reverb;
    case 0x0C00: return m->back_left_reverb;
    case 0x0C50: return m->back_right_reverb;
    case 0x0DC0: return m->aux_reverb[0];
    case 0x0E20: return m->aux_reverb[1];
    case 0x09A0: return m->aux[0];
    case 0x0FA0: return m->aux[1];
    case 0x0B00: return m->aux[2];
    default:     return NULL;
    }
}

void zelda_mixer_reset(ZeldaMixer *m) { memset(m, 0, sizeof *m); }

void zelda_mixer_setup(ZeldaMixer *m, uint32_t vpb_base, uint32_t tables, uint32_t afc_coeffs,
                       uint32_t reverb_pb_base) {
    m->vpb_base = vpb_base;
    m->reverb_pb_base = reverb_pb_base;
    load_words(m->resampling, tables, 0x100);
    load_words(m->patterns, tables + 0x200u, 0x100);
    load_words(m->sine, tables + 0x400u, 0x80);
    load_words(m->afc, afc_coeffs, 0x20);
}

static void reverb(ZeldaMixer *m, bool store) {
    if (!m->reverb_pb_base) return;
    int16_t *const buffers[4] = {m->aux_reverb[0], m->aux_reverb[1], m->front_left_reverb,
                                 m->front_right_reverb};
    for (uint32_t r = 0; r < 4; ++r) {
        ReverbPb pb;
        load_words(&pb, m->reverb_pb_base + r * sizeof pb, sizeof pb / 2u);
        if (!pb.enabled) continue;
        const uint32_t ea = get32(pb.base) + m->reverb_block[r] * N * 2u;
        if (store) {
            store_words(ea, buffers[r], N);
            m->reverb_block[r] = pb.blocks ? (uint16_t)((m->reverb_block[r] + 1u) % pb.blocks) : 0;
            continue;
        }

        int16_t line[8 + N];
        memcpy(line, m->reverb_tail[r], sizeof m->reverb_tail[r]);
        load_words(line + 8, ea, N);
        memcpy(m->reverb_tail[r], line + N, sizeof m->reverb_tail[r]);
        for (uint32_t pass = 0; pass < 2; ++pass) {
            if (pb.enabled & (1u << pass)) {
                for (uint32_t i = 0; i < N; ++i) {
                    int32_t sum = 0;
                    for (uint32_t j = 0; j < 8; ++j)
                        sum = (int32_t)((uint32_t)sum + (uint32_t)(line[i + j] * pb.filter[j]));
                    line[i] = clamp16(sum >> 15);
                }
            }
            if (pass) break;
            for (uint32_t d = 0; d < 2; ++d) {
                int16_t *dst = pb.dest[d].id ? buffer_for_id(m, pb.dest[d].id) : NULL;
                if (dst) mix(dst, line, N, pb.dest[d].volume);
            }
        }
        memcpy(buffers[r], line, sizeof(ZeldaBuffer));
    }
}

static void advance_patterns(ZeldaMixer *m) {
    int16_t *p = m->patterns[2];
    int32_t y2 = p[0x3E], y1 = p[0x3F];
    for (uint32_t i = 0; i < 0x40; i += 2) {
        uint32_t v = (uint32_t)(y2 * y1) - ((uint32_t)p[i] << 16);
        y2 = y1;
        y1 = p[i];
        p[i] = (int16_t)(v >> 16);
        v = 2u * ((uint32_t)(y2 * y1) + ((uint32_t)p[i + 1] << 16));
        y2 = y1;
        y1 = p[i + 1];
        p[i + 1] = (int16_t)(v >> 16);
    }

    p = m->patterns[3];
    y2 = p[0x3E];
    y1 = p[0x3F];
    const int32_t carry = (int32_t)((uint32_t)(y1 * y2) + ((uint32_t)y2 << 16) + (uint32_t)y1) >> 16;
    const int32_t step = ((p[0] + carry) & 0x1FF) | 0x2000;
    for (int32_t i = 0; i < 0x40; ++i) p[i] = (int16_t)(y1 + (i + 1) * step);
}

void zelda_mixer_begin_frame(ZeldaMixer *m) {
    memset(m->front_left, 0, sizeof m->front_left);
    memset(m->front_right, 0, sizeof m->front_right);
    scale(m->back_left, 0x6784, 15);
    scale(m->back_right, 0x6784, 15);
    reverb(m, false);
    mix(m->front_left_reverb, m->back_left_reverb, N, 0x7FFF);
    mix(m->front_right_reverb, m->back_left_reverb, N, 0xB820);
    mix(m->front_left_reverb, m->back_right_reverb + N / 2u, N / 2u, 0xB820);
    mix(m->front_right_reverb, m->back_right_reverb + N / 2u, N / 2u, 0x7FFF);
    memset(m->back_left_reverb, 0, sizeof m->back_left_reverb);
    memset(m->back_right_reverb, 0, sizeof m->back_right_reverb);
    advance_patterns(m);
}

void zelda_mixer_end_frame(ZeldaMixer *m) {
    scale(m->front_left, m->volume, 12);
    scale(m->front_right, m->volume, 12);
    store_words(m->out_left, m->front_left, N);
    store_words(m->out_right, m->front_right, N);
    m->out_left += N * 2u;
    m->out_right += N * 2u;
    reverb(m, true);
}

static void restart_pcm(Vpb *v, uint32_t width) {
    const uint32_t at = get32(v->current);
    set32(v->remaining, get32(v->end) - at);
    set32(v->aram, get32(v->base) + at * width);
}

static void load_pcm(const ZeldaMixer *m, Vpb *v, int16_t *dst, uint32_t count, uint32_t width) {
    if (!v->done) {
        if (v->reset) restart_pcm(v, width);
        v->end_reached = 0;
        while (count) {
            if (v->end_reached) {
                v->end_reached = 0;
                if (v->looping) {
                    memcpy(v->current, v->loop, sizeof v->current);
                    restart_pcm(v, width);
                }
                if (!v->looping || !get32(v->remaining)) {
                    v->done = 1;
                    break;
                }
            }
            const uint32_t remaining = get32(v->remaining);
            const uint32_t part = remaining < count ? remaining : count;
            const uint32_t at = get32(v->aram);
            const uint8_t *src = wii_mem_range(m->aram_base + at, part * width);
            for (uint32_t i = 0; i < part; ++i)
                dst[i] = !src ? 0 : width == 1 ? (int16_t)(src[i] << 8) : load16(src + i * 2u);
            dst += part;
            count -= part;
            set32(v->aram, at + part * width);
            set32(v->remaining, remaining - part);
            if (part == remaining) v->end_reached = 1;
        }
    }
    memset(dst, 0, count * sizeof *dst);
}

static void decode_afc(const ZeldaMixer *m, Vpb *v, int16_t *dst, uint32_t blocks) {
    const uint32_t bytes = blocks * v->source;
    const uint32_t at = get32(v->aram);
    const uint8_t *src = wii_mem_range(m->aram_base + at, bytes);
    set32(v->aram, at + bytes);
    if (!src) {
        memset(dst, 0, blocks * AFC_BLOCK * sizeof *dst);
        return;
    }

    int32_t y1 = v->afc[15], y2 = v->afc[14];
    while (blocks--) {
        const int32_t scale = (int16_t)(1u << (*src >> 4));
        const int32_t c1 = m->afc[(*src & 0xF) * 2], c2 = m->afc[(*src & 0xF) * 2 + 1];
        ++src;
        const bool hq = v->source == SRC_AFC_HQ;
        uint32_t bits = 0;
        for (uint32_t i = 0; i < AFC_BLOCK; ++i) {
            int32_t code;
            if (hq) {
                if (!(i & 1)) bits = (uint32_t)*src++ << 24;
                code = ((int32_t)bits >> 28) * 0x800;
                bits <<= 4;
            } else {
                if (!(i & 3)) bits = (uint32_t)*src++ << 24;
                code = ((int32_t)bits >> 30) * 0x2000;
                bits <<= 2;
            }
            const uint32_t sum = (uint32_t)(scale * code) + (uint32_t)(y1 * c1) + (uint32_t)(y2 * c2);
            const int16_t sample = clamp16((int32_t)sum >> 11);
            *dst++ = sample;
            y2 = y1;
            y1 = sample;
        }
    }
    v->afc[14] = (int16_t)y2;
    v->afc[15] = (int16_t)y1;
}

static void load_afc(const ZeldaMixer *m, Vpb *v, int16_t *dst, uint32_t count) {
    if (v->reset) {
        v->afc[14] = v->afc[15] = 0;
        v->afc_left = 0;
        memcpy(v->remaining, v->end, sizeof v->remaining);
        memcpy(v->aram, v->base, sizeof v->aram);
    }
    if (v->done) {
        memset(dst, 0, count * sizeof *dst);
        return;
    }
    if (v->afc_left > AFC_BLOCK) v->afc_left = AFC_BLOCK;

    for (;;) {
        const uint32_t cached = v->afc_left < count ? v->afc_left : count;
        memcpy(dst, v->afc + AFC_BLOCK - v->afc_left, cached * sizeof *dst);
        dst += cached;
        v->afc_left -= (uint16_t)cached;
        count -= cached;
        if (!count) return;

        const uint32_t remaining = get32(v->remaining);
        if (count <= remaining) {
            const uint32_t blocks = (count + AFC_BLOCK - 1u) / AFC_BLOCK;
            const uint32_t decoded = blocks * AFC_BLOCK;
            const uint32_t used = decoded < remaining ? decoded : remaining;
            v->afc_left = (uint16_t)(used - count);
            set32(v->remaining, remaining - used);
            decode_afc(m, v, dst, blocks);
            if (v->afc_left) {
                memcpy(v->afc, dst + decoded - AFC_BLOCK, sizeof v->afc);
                const uint32_t end = get32(v->end);
                if (used == remaining && end)
                    memmove(v->afc + AFC_BLOCK - v->afc_left,
                            v->afc + ((end - 1u) & 0xFu) + 1u - v->afc_left,
                            v->afc_left * sizeof *v->afc);
            }
            return;
        }

        if (remaining) {
            decode_afc(m, v, dst, (remaining + AFC_BLOCK - 1u) / AFC_BLOCK);
            dst += remaining;
            count -= remaining;
        }
        if (!v->looping) {
            v->done = 1;
            memset(dst, 0, count * sizeof *dst);
            return;
        }
        const uint32_t loop = get32(v->loop);
        set32(v->aram, get32(v->base) + (loop / AFC_BLOCK) * v->source);
        v->afc[14] = v->loop_y2;
        v->afc[15] = v->loop_y1;
        decode_afc(m, v, v->afc, 1);
        v->afc_left = (uint16_t)(AFC_BLOCK - (loop & 0xFu));
        set32(v->remaining, get32(v->end) - v->afc_left - loop);
    }
}

static void load_mram(Vpb *v, int16_t *dst, uint32_t count) {
    const uint32_t at = v->current[0];
    const uint32_t ea = get32(v->base) + at * 2u;
    const uint32_t remaining = get32(v->remaining);
    if (count > remaining) {
        load_words(dst, ea, remaining);
        const int16_t last = remaining ? dst[remaining - 1u] : 0;
        for (uint32_t i = remaining; i < count; ++i) dst[i] = last;
        v->current[0] = (uint16_t)(at + remaining);
        set32(v->remaining, 0);
        v->done = 1;
        return;
    }
    set32(v->remaining, remaining - count);
    // Only the high halves of the positions are used by this source.
    v->before_loop = (uint16_t)(v->end[0] - at);
    if (count <= v->before_loop) {
        load_words(dst, ea, count);
        v->current[0] = (uint16_t)(at + count);
        return;
    }
    load_words(dst, ea, v->before_loop);
    memcpy(v->base, v->loop, sizeof v->base);
    v->current[0] = (uint16_t)(count - v->before_loop);
    load_words(dst + v->before_loop, get32(v->loop), v->current[0]);
}

static void resample(const ZeldaMixer *m, Vpb *v, const int16_t *src, ZeldaBuffer dst) {
    const uint32_t ratio = v->ratio;
    uint32_t pos = v->frac;
    if (ratio >= 0x4000u) {
        for (uint32_t i = 0; i < N; ++i) {
            pos += ratio;
            dst[i] = src[pos >> 12];
        }
    } else {
        for (uint32_t i = 0; i < N; ++i) {
            const int16_t *c = &m->resampling[((pos & 0xFFFu) >> 6) * 4u];
            const int16_t *in = &src[pos >> 12];
            const int64_t sum = (int64_t)(c[0] * in[0]) + c[1] * in[1] + (int64_t)(c[2] * in[2]) +
                                c[3] * in[3];
            dst[i] = clamp16((int32_t)(sum >> 15));
            pos += ratio;
        }
    }
    memcpy(v->resample_tail, src + (pos >> 12), sizeof v->resample_tail);
    v->constant = dst[N - 1u];
    v->frac = pos & 0xFFFu;
}

static void pattern(const ZeldaMixer *m, Vpb *v, const int16_t *table, bool modulated,
                    ZeldaBuffer dst) {
    uint32_t pos = (uint32_t)v->frac << 6;
    const uint32_t step = (uint32_t)v->ratio << 5;
    for (uint32_t i = 0; i < N; ++i) {
        dst[i] = table[(pos >> 16) & 0x3Fu];
        pos = (pos + step) & 0x3FFFFFu;
        if (modulated)
            pos = ((pos << 10) + (uint32_t)m->back_right[i] * v->ratio) >> 10;
    }
    v->frac = (uint16_t)(pos >> 6);
}

static void load_voice(ZeldaMixer *m, Vpb *v, ZeldaBuffer dst) {
    if (v->use_constant) {
        for (uint32_t i = 0; i < N; ++i) dst[i] = v->constant;
        return;
    }

    int16_t raw[4 + RAW_SAMPLES];
    memcpy(raw, v->resample_tail, sizeof v->resample_tail);
    const uint32_t needed = (v->frac + N * v->ratio) >> 12;
    switch (v->source) {
    case SRC_SQUARE:
    case SRC_SQUARE_25: {
        const uint32_t shift = v->source == SRC_SQUARE ? 1 : 2;
        const uint32_t mask = (1u << shift) - 1u;
        uint32_t pos = (uint32_t)v->frac << shift;
        for (uint32_t i = 0; i < N; ++i) {
            dst[i] = ((pos >> 16) & mask) ? -0x4000 : 0x4000;
            pos += (uint32_t)v->ratio << (shift - 1u);
        }
        v->frac = (uint16_t)(pos >> shift);
        return;
    }
    case SRC_SAW: {
        uint32_t pos = v->frac;
        for (uint32_t i = 0; i < N; ++i) {
            dst[i] = (int16_t)pos;
            pos += v->ratio >> 1;
        }
        v->frac = (uint16_t)pos;
        return;
    }
    case SRC_PATTERN_0:           pattern(m, v, m->patterns[0], false, dst); return;
    case SRC_PATTERN_0_MODULATED: pattern(m, v, m->patterns[0], true, dst); return;
    case SRC_PATTERN_1:           pattern(m, v, m->patterns[1], false, dst); return;
    case SRC_PATTERN_2:           pattern(m, v, m->patterns[2], false, dst); return;
    case SRC_PATTERN_3:           pattern(m, v, m->patterns[3], false, dst); return;
    case SRC_PCM8:       load_pcm(m, v, raw + 4, needed, 1); break;
    case SRC_PCM16:      load_pcm(m, v, raw + 4, needed, 2); break;
    case SRC_AFC_LQ:
    case SRC_AFC_HQ:     load_afc(m, v, raw + 4, needed); break;
    case SRC_PCM16_MRAM: load_mram(v, raw + 4, needed); break;
    default:
        memset(dst, 0, sizeof(ZeldaBuffer));
        return;
    }
    resample(m, v, raw, dst);
}

static void low_pass(Vpb *v, ZeldaBuffer buf) {
    int32_t y = v->reset ? 0 : v->low_pass_y1;
    int32_t x = v->reset ? 0 : v->low_pass_x1;
    for (uint32_t i = 0; i < N; ++i) {
        const int32_t in = buf[i];
        const int64_t out = (((int64_t)(in - x) * v->low_pass) >> 7) + y;
        y = out > INT16_MAX ? INT16_MAX : out < INT16_MIN ? INT16_MIN : (int32_t)out;
        x = in;
        buf[i] = (int16_t)y;
    }
    v->low_pass_y1 = (int16_t)y;
    v->low_pass_x1 = (int16_t)x;
}

static void biquad(Vpb *v, ZeldaBuffer buf) {
    int32_t x1 = v->biquad_x1, x2 = v->biquad_x2, y1 = v->biquad_y1, y2 = v->biquad_y2;
    for (uint32_t i = 0; i < N; ++i) {
        const int64_t sum = (int64_t)(v->biquad_b1 * x1) + v->biquad_b2 * x2 +
                            (int64_t)(v->biquad_a1 * y1) + v->biquad_a2 * y2;
        x2 = x1;
        x1 = buf[i];
        y2 = y1;
        y1 = clamp16((int32_t)(sum >> 15));
        buf[i] = (int16_t)y1;
    }
    v->biquad_x1 = (int16_t)x1;
    v->biquad_x2 = (int16_t)x2;
    v->biquad_y1 = (int16_t)y1;
    v->biquad_y2 = (int16_t)y2;
}

static void mix_positional(ZeldaMixer *m, Vpb *v, const ZeldaBuffer in) {
    if (v->end_requested) {
        v->volume_target = v->volume / 2;
        if (!v->volume_target) v->done = 1;
    }
    const uint32_t x = (v->position >> 8) & 0x7Fu, y = v->position & 0x7Fu;
    const int32_t side[2] = {m->sine[x ^ 0x7Fu], m->sine[x]};
    const int32_t depth[2] = {m->sine[y ^ 0x7Fu], m->sine[y]};
    ZeldaBuffer *const dry[4] = {&m->front_left, &m->back_left, &m->front_right, &m->back_right};
    ZeldaBuffer *const wet[4] = {&m->front_left_reverb, &m->back_left_reverb,
                                 &m->front_right_reverb, &m->back_right_reverb};
    const int16_t change = (int16_t)(v->volume_target - v->volume);
    for (uint32_t q = 0; q < 4; ++q) {
        const int16_t gain = (int16_t)((side[q >> 1] * depth[q & 1]) >> 15);
        const int16_t delta = (int16_t)(((uint16_t)gain * change) >> 15);
        const int16_t volume = (int16_t)((gain * v->volume) >> 15);
        const int16_t wet_volume = (int16_t)((volume * v->reverb) >> 15);
        const int16_t wet_delta = (int16_t)((delta * v->reverb) >> 15);
        mix_ramp(*dry[q], in, volume * 0x10000, delta * 0x10000 / (int32_t)N);
        mix_ramp(*wet[q], in, wet_volume * 0x10000, wet_delta * 0x10000 / (int32_t)N);
    }
    v->volume = v->volume_target;
}

static void mix_channels(ZeldaMixer *m, Vpb *v, const ZeldaBuffer in) {
    if (v->end_requested) {
        bool silent = true;
        for (uint32_t i = 0; i < 6; ++i) {
            v->channel[i].target = v->channel[i].current / 2;
            silent &= v->channel[i].target == 0;
        }
        if (silent) v->done = 1;
    }
    for (uint32_t i = 0; i < 6; ++i) {
        if (!v->channel[i].id) continue;
        const int16_t delta = (int16_t)(v->channel[i].target - v->channel[i].current);
        const int32_t step = delta * 0x10000 / (int32_t)N;
        int16_t *dst = buffer_for_id(m, v->channel[i].id);
        if (!dst || (!v->channel[i].current && !step)) continue;
        v->channel[i].current =
            (int16_t)(mix_ramp(dst, in, v->channel[i].current * 0x10000, step) >> 16);
    }
}

void zelda_mixer_add_voice(ZeldaMixer *m, uint32_t voice) {
    const uint32_t ea = m->vpb_base + voice * sizeof(Vpb);
    const uint8_t *head = wii_mem_range(ea, sizeof(Vpb));
    if (!head || !load16(head) || load16(head + 2)) return;
    Vpb v;
    load_words(&v, ea, VPB_WORDS);

    ZeldaBuffer in;
    load_voice(m, &v, in);
    if (v.low_pass) low_pass(&v, in);
    // TODO: the variable-length FIR filter
    if ((v.filters & 0x20u) &&
        (v.biquad_a2 || v.biquad_a1 || v.biquad_b2 || v.biquad_b1 != 0x7FFF))
        biquad(&v, in);

    if (v.positional)
        mix_positional(m, &v, in);
    else
        mix_channels(m, &v, in);
    if (!v.use_constant) v.reset = 0;
    store_words(ea, &v, VPB_STORED_WORDS);
}

// One reset PCM16 voice at unity rate on the front-left channel.
bool zelda_mixer_selftest(void) {
    enum { VPB_EA = 0x3000, ARAM_EA = 0x3400, OUT_EA = 0x3800, TABLE_EA = 0x4000 };
    static ZeldaMixer m;
    Vpb v;
    memset(&v, 0, sizeof v);
    v.enabled = v.reset = 1;
    v.ratio = 0x1000;
    v.source = SRC_PCM16;
    v.channel[0].id = 0x0D00;
    v.channel[0].target = v.channel[0].current = 0x4000;
    v.end[1] = 40;
    store_words(VPB_EA, &v, VPB_WORDS);
    static int16_t samples[40];
    for (uint32_t i = 0; i < 40; ++i) samples[i] = 0x1000;
    store_words(ARAM_EA, samples, 40);
    static int16_t tables[0x240];
    memset(tables, 0, sizeof tables);
    for (uint32_t i = 0; i < 0x40; ++i) tables[i * 4u] = 0x7FFF;
    store_words(TABLE_EA, tables, 0x240);

    zelda_mixer_reset(&m);
    zelda_mixer_setup(&m, VPB_EA, TABLE_EA, TABLE_EA + 0x400u, 0);
    m.aram_base = ARAM_EA;
    m.volume = 0x2000;
    m.out_left = OUT_EA;
    m.out_right = OUT_EA + N * 2u;
    zelda_mixer_begin_frame(&m);
    zelda_mixer_add_voice(&m, 0);
    zelda_mixer_end_frame(&m);

    int16_t out[N * 2u];
    load_words(out, OUT_EA, N * 2u);
    load_words(&v, VPB_EA, VPB_WORDS);
    // The four samples kept from the previous frame come first, then the voice, then silence.
    const bool ok = out[3] == 0 && out[4] == 0x7FE && out[43] == 0x7FE && out[44] == 0 &&
                    out[N + 10u] == 0 && v.done == 1 && v.reset == 0;
    if (!ok)
        WHBLogPrintf("zelda: selftest out=%04X %04X %04X %04X done=%u reset=%u", (uint16_t)out[3],
                     (uint16_t)out[4], (uint16_t)out[43], (uint16_t)out[44], v.done, v.reset);
    return ok;
}
