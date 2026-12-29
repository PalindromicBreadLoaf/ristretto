// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio/ax_mixer.h"

#include "mem/wii_memory.h"

#include <whb/log.h>

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define N         AX_FRAME_SAMPLES
#define SAMPLES_MS 32u
#define REMOTE_MS  6u
#define MAX_LIST_WORDS 512u

typedef uint16_t Pair[2];

typedef struct {
    uint16_t volume;
    uint16_t delta;
} Volume;

typedef struct {
    uint16_t on;
    int16_t  y1;
    uint16_t a0;
    int16_t  b0;
} LowPass;

typedef struct {
    uint16_t on;
    int16_t  x1, x2, y1, y2;
    int16_t  b0, b1, b2, a1, a2;
} Biquad;

typedef struct {
    Pair     next;
    Pair     self;
    uint16_t resampler;
    uint16_t coefficients;
    Pair     mixer_control;
    uint16_t running;
    uint16_t is_stream;
    Volume   mixer[12];
    uint16_t time_delay[7];
    int16_t  last_mixed[12];
    struct {
        uint16_t count[3];
        Pair     data;
    } updates;
    uint16_t envelope;
    uint16_t envelope_delta;
    struct {
        uint16_t looping;
        uint16_t format;
        Pair     loop, end, current;
    } address;
    struct {
        int16_t  coefs[16];
        int16_t  gain;
        uint16_t pred_scale;
        int16_t  y1, y2;
    } adpcm;
    struct {
        Pair     ratio;     // 16.16 input samples per output sample
        uint16_t frac;
        int16_t  last[4];
    } src;
    struct {
        uint16_t pred_scale;
        int16_t  y1, y2;
    } loop;
    LowPass  low_pass;
    Biquad   biquad;        // older ucodes have a four-word high-pass filter instead here
    uint16_t remote;
    uint16_t remote_control;
    Volume   remote_mixer[8];
    int16_t  remote_last_mixed[8];
    struct {
        uint16_t frac;
        int16_t  last[4];
    } remote_src;
    Biquad   remote_filter; // or a LowPass unless `on` is 2
    uint16_t pad[2];
} Voice;

#define WORDS(type)       ((uint32_t)(sizeof(type) / 2u))
#define WORD_OF(field)    ((uint32_t)(offsetof(Voice, field) / 2u))
#define UPDATES_AT        WORD_OF(updates)
#define UPDATES_END       WORD_OF(envelope)
#define OLD_FILTER_END    (WORD_OF(biquad) + 4u)
#define FILTER_END        WORD_OF(remote)

_Static_assert(WORD_OF(updates) == 53, "voice layout");
_Static_assert(WORD_OF(biquad) == 102, "voice layout");
_Static_assert(WORD_OF(remote) == 112, "voice layout");
_Static_assert(WORDS(Voice) == 155, "voice layout");

enum { RESAMPLE_POLYPHASE, RESAMPLE_LINEAR, RESAMPLE_NONE };

static uint32_t get32(const Pair p) { return (uint32_t)p[0] << 16 | p[1]; }

static int16_t clamp16(int64_t v) {
    return (int16_t)(v < INT16_MIN ? INT16_MIN : v > INT16_MAX ? INT16_MAX : v);
}

static uint16_t load16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

static uint32_t load32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void store32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void load_words(void *dst, uint32_t ea, uint32_t count) {
    const uint8_t *src = wii_mem_range(ea, count * 2u);
    uint16_t *out = dst;
    for (uint32_t i = 0; i < count; ++i) out[i] = src ? load16(src + i * 2u) : 0;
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

static void store_samples(uint32_t ea, const int32_t *samples) {
    uint8_t *dst = wii_mem_range(ea, N * 4u);
    if (dst)
        for (uint32_t i = 0; i < N; ++i) store32(dst + i * 4u, (uint32_t)samples[i]);
}

typedef struct { uint32_t first, end; } Run;

static uint32_t voice_runs(uint32_t crc, Run runs[3]) {
    switch (crc) {
    case 0x7699AF32u:
    case 0xFA450138u:
        runs[0] = (Run){0, OLD_FILTER_END};
        runs[1] = (Run){FILTER_END, WORDS(Voice)};
        return 2;
    case 0x347112BAu:
    case 0x4CC52064u:
        runs[0] = (Run){0, UPDATES_AT};
        runs[1] = (Run){UPDATES_END, WORDS(Voice)};
        return 2;
    default:
        runs[0] = (Run){0, UPDATES_AT};
        runs[1] = (Run){UPDATES_END, OLD_FILTER_END};
        runs[2] = (Run){FILTER_END, WORDS(Voice)};
        return 3;
    }
}

// Sample decoding

typedef struct {
    Voice         *voice;
    uint32_t       start, end, at;
    uint32_t       block;
    const uint8_t *bytes;
    bool           stopped;
} Reader;

static uint32_t read_byte(Reader *r, uint32_t address) {
    if (address >> 5 != r->block) {
        r->block = address >> 5;
        r->bytes = wii_mem_range(r->block << 5, 32);
    }
    return r->bytes ? r->bytes[address & 31u] : 0;
}

static void reached_end(Reader *r) {
    Voice *v = r->voice;
    r->at = r->start;
    if (!v->address.looping) {
        v->running = 0;
        r->stopped = true;
        return;
    }
    v->adpcm.pred_scale = v->loop.pred_scale & 0x7Fu;
    if (v->is_stream == 1) return;
    v->adpcm.y1 = v->loop.y1;
    v->adpcm.y2 = v->loop.y2;
}

static int16_t next_sample(Reader *r) {
    if (r->stopped) return 0;
    Voice *v = r->voice;
    const uint32_t size = v->address.format & 3u, decode = v->address.format >> 2 & 3u;
    const int32_t c1 = v->adpcm.coefs[(v->adpcm.pred_scale >> 4 & 7u) * 2u];
    const int32_t c2 = v->adpcm.coefs[(v->adpcm.pred_scale >> 4 & 7u) * 2u + 1u];
    int32_t raw = 0;
    if (size == 0) {
        raw = (int32_t)read_byte(r, r->at >> 1);
        raw = r->at & 1u ? raw & 15 : raw >> 4;
    } else if (size == 1) {
        raw = (int32_t)read_byte(r, r->at);
    } else if (size == 2) {
        raw = (int16_t)(read_byte(r, r->at * 2u) << 8 | read_byte(r, r->at * 2u + 1u));
    }

    int16_t sample;
    uint32_t step = 2;
    if (decode == 0) {
        raw &= 15;
        if (raw >= 8) raw -= 16;
        sample = clamp16(raw * (1 << (v->adpcm.pred_scale & 15u)) +
                         ((0x400 + c1 * v->adpcm.y1 + c2 * v->adpcm.y2) >> 11));
        ++r->at;
        if ((r->end & 15u) == 0 && r->at == r->end) {
            r->at = r->start + 1u;
        } else if ((r->end & 15u) == 1u && r->at == r->end - 1u) {
            r->at = r->start;
        } else if ((r->at & 15u) == 0) {
            v->adpcm.pred_scale = read_byte(r, r->at >> 1) & 0x7Fu;
            r->at += 2;
            step += 2;
        }
    } else {
        static const uint8_t kShift[4] = {11, 0, 16, 0};
        const uint32_t shift = kShift[v->address.format >> 4 & 3u];
        if (decode != 2) raw = 0;
        sample = (int16_t)(((v->adpcm.gain * raw) >> shift) + ((c1 * v->adpcm.y1) >> shift) +
                           ((c2 * v->adpcm.y2) >> shift));
        if (decode != 1) ++r->at;
    }
    v->adpcm.y2 = v->adpcm.y1;
    v->adpcm.y1 = sample;
    if (r->at == r->end + step - 1u) reached_end(r);
    return sample;
}

// TODO: polyphase mode
#define RESAMPLE(count, ratio, position, last, out, NEXT)                                   \
    do {                                                                                    \
        for (uint32_t i_ = 0; i_ < (count); ++i_) {                                         \
            (position) += (ratio);                                                          \
            while ((position) >= 0x10000u) {                                                \
                (last)[0] = (last)[1];                                                      \
                (last)[1] = (last)[2];                                                      \
                (last)[2] = (last)[3];                                                      \
                (last)[3] = (NEXT);                                                         \
                (position) -= 0x10000u;                                                     \
            }                                                                               \
            const int32_t frac_ = (int32_t)(position);                                      \
            (out)[i_] = (int16_t)(((last)[0] * (int64_t)(0x10000 - frac_) +                 \
                                   (last)[1] * (int64_t)frac_) >> 16);                      \
        }                                                                                   \
    } while (0)

static void read_samples(Voice *v, int16_t *out, uint32_t count) {
    Reader r = {
        .voice = v, .start = get32(v->address.loop) & 0x3FFFFFFFu,
        .end = get32(v->address.end) & 0x3FFFFFFFu, .at = get32(v->address.current) & 0xBFFFFFFFu,
        .block = UINT32_MAX,
    };
    v->adpcm.pred_scale &= 0x7Fu;
    if (v->resampler == RESAMPLE_NONE) {
        for (uint32_t i = 0; i < count; ++i) out[i] = next_sample(&r);
        memcpy(v->src.last, out + count - 4u, sizeof v->src.last);
    } else {
        const uint32_t ratio = get32(v->src.ratio);
        uint32_t position = v->src.frac;
        RESAMPLE(count, ratio, position, v->src.last, out, next_sample(&r));
        v->src.frac = (uint16_t)position;
    }
    v->address.current[0] = (uint16_t)(r.at >> 16);
    v->address.current[1] = (uint16_t)r.at;
}

static void mix(int32_t *out, const int16_t *in, uint32_t count, Volume *volume, int16_t *last,
                bool ramp) {
    const uint16_t delta = ramp ? volume->delta : 0;
    uint16_t level = volume->volume;
    int32_t sample = 0;
    for (uint32_t i = 0; i < count; ++i) {
        sample = clamp16((in[i] * (int64_t)level) >> 15);
        out[i] += sample;
        level += delta;
    }
    volume->volume = level;
    *last = (int16_t)sample;
}

static void low_pass(int16_t *samples, uint32_t count, LowPass *f) {
    for (uint32_t i = 0; i < count; ++i)
        f->y1 = samples[i] = clamp16(((int64_t)f->a0 * samples[i] + (int64_t)f->b0 * f->y1) >> 15);
}

static void biquad(int16_t *samples, uint32_t count, Biquad *f) {
    for (uint32_t i = 0; i < count; ++i) {
        const int16_t x = samples[i];
        int64_t sum = (int64_t)f->b0 * x + (int64_t)f->b1 * f->x1 + (int64_t)f->b2 * f->x2 +
                      (int64_t)f->a1 * f->y1 + (int64_t)f->a2 * f->y2;
        sum *= 4;
        sum += sum & 0x10000 ? 0x8000 : 0x7FFF;
        f->x2 = f->x1;
        f->y2 = f->y1;
        f->x1 = x;
        f->y1 = samples[i] = clamp16(sum >> 16);
    }
}

static void mix_remote(AxMixer *m, Voice *v, int16_t *samples, uint32_t ms, uint32_t count) {
    if (m->filters && v->remote_filter.on == 2) {
        biquad(samples, count, &v->remote_filter);
    } else if (m->filters && v->remote_filter.on != 0) {
        LowPass f;
        memcpy(&f, &v->remote_filter, sizeof f);
        low_pass(samples, count, &f);
        memcpy(&v->remote_filter, &f, sizeof f);
    }
    int16_t out[AX_REMOTE_SAMPLES];
    const uint32_t out_count = count * REMOTE_MS / SAMPLES_MS;
    uint32_t position = v->remote_src.frac, used = 0;
    RESAMPLE(out_count, 0x55555u, position, v->remote_src.last, out,
             used < count ? samples[used++] : 0);
    v->remote_src.frac = (uint16_t)position;
    for (uint32_t i = 0; i < 8; ++i) {
        const uint32_t control = v->remote_control >> (2u * i) & 3u;
        if (control)
            mix(m->remote[i] + ms * REMOTE_MS, out, out_count, &v->remote_mixer[i],
                &v->remote_last_mixed[(i & 1u) * 4u + i / 2u], control & 2u);
    }
}

static void run_voice(AxMixer *m, Voice *v, uint32_t ms, uint32_t count) {
    static const uint8_t kControl[4] = {0, 16, 21, 26};
    if (v->running != 1) return;

    int16_t samples[N];
    read_samples(v, samples, count);
    for (uint32_t i = 0; i < count; ++i) {
        samples[i] = clamp16((samples[i] * (int64_t)v->envelope) >> 15);
        v->envelope += v->envelope_delta;
    }
    if (v->low_pass.on) low_pass(samples, count, &v->low_pass);
    if (m->filters && v->biquad.on) biquad(samples, count, &v->biquad);

    const uint32_t control = get32(v->mixer_control);
    for (uint32_t b = 0; b < 4; ++b) {
        const uint32_t c = control >> kControl[b];
        const bool on[3] = {c & 5u, c & 6u, c & 0x18u}, ramp[3] = {c & 4u, c & 4u, c & 0x10u};
        for (uint32_t ch = 0; ch < 3; ++ch)
            if (on[ch])
                mix(m->bus[b * 3u + ch] + ms * SAMPLES_MS, samples, count,
                    &v->mixer[ch < 2 ? b * 2u + ch : 8u + b], &v->last_mixed[ch * 4u + b], ramp[ch]);
    }
    // TODO: initial time delays
    if (v->remote) mix_remote(m, v, samples, ms, count);
}

static void run_voice_with_updates(AxMixer *m, Voice *v) {
    uint16_t updates[32][2], count[3];
    load_words(updates, get32(v->updates.data), WORDS(updates));
    memcpy(count, v->updates.count, sizeof count);
    uint32_t next = 0;
    for (uint32_t ms = 0; ms < 3; ++ms) {
        for (uint32_t i = 0; i < count[ms] && next < 32; ++i, ++next)
            if (updates[next][0] < WORDS(Voice)) ((uint16_t *)v)[updates[next][0]] = updates[next][1];
        run_voice(m, v, ms, SAMPLES_MS);
    }
}

static void run_voices(AxMixer *m, uint32_t ea) {
    Run runs[3];
    const uint32_t num_runs = voice_runs(m->crc, runs);
    for (uint32_t guard = 0; ea && guard < 1024; ++guard) {
        Voice v;
        memset(&v, 0, sizeof v);
        uint32_t at = ea;
        for (uint32_t i = 0; i < num_runs; ++i) {
            const uint32_t count = runs[i].end - runs[i].first;
            load_words((uint16_t *)&v + runs[i].first, at, count);
            at += count * 2u;
        }
        const uint32_t next = get32(v.next);
        const bool updated = v.updates.count[0] | v.updates.count[1] | v.updates.count[2];
        if (updated || v.running == 1) {
            if (updated) run_voice_with_updates(m, &v);
            else run_voice(m, &v, 0, N);
            at = ea;
            for (uint32_t i = 0; i < num_runs; ++i) {
                const uint32_t count = runs[i].end - runs[i].first;
                store_words(at, (const uint16_t *)&v + runs[i].first, count);
                at += count * 2u;
            }
        }
        ea = next;
    }
}

static void begin_frame(AxMixer *m, uint32_t ea) {
    uint16_t init[20][3];
    load_words(init, ea, WORDS(init));
    for (uint32_t b = 0; b < 20; ++b) {
        int32_t *out = b < 12 ? m->bus[b] : m->remote[b - 12u];
        const uint32_t count = b < 12 ? N : AX_REMOTE_SAMPLES;
        const int32_t value = (int32_t)get32(init[b]), delta = (int16_t)init[b][2];
        for (uint32_t i = 0; i < count; ++i) out[i] = value ? value + (int32_t)i * delta : 0;
    }
}

static void add_guest(int32_t *out, uint32_t ea, int32_t sign) {
    const uint8_t *in = wii_mem_range(ea, N * 4u);
    if (in)
        for (uint32_t i = 0; i < N; ++i) out[i] += sign * (int32_t)load32(in + i * 4u);
}

static void make_ramp(uint16_t ramp[N], uint16_t *from, uint16_t to) {
    const float step = (float)(to - *from) / (float)N;
    float level = *from;
    for (uint32_t i = 0; i < N; ++i) {
        level += step;
        ramp[i] = (uint16_t)level;
    }
    *from = to;
}

static void add_guest_scaled(int32_t *out, uint32_t ea, const uint16_t ramp[N]) {
    const uint8_t *in = wii_mem_range(ea, N * 4u);
    if (in)
        for (uint32_t i = 0; i < N; ++i)
            out[i] += (int32_t)(((int64_t)(int32_t)load32(in + i * 4u) * ramp[i]) >> 15);
}

// Hand an aux bus over to the CPU for effects and mix in the previous frame.
static void mix_aux(AxMixer *m, uint32_t aux, uint32_t write_ea, uint32_t read_ea, uint16_t volume) {
    uint16_t ramp[N];
    make_ramp(ramp, &m->aux_volume[aux], volume);
    for (uint32_t ch = 0; ch < 3; ++ch) {
        if (write_ea) store_samples(write_ea + ch * N * 4u, m->bus[3u + aux * 3u + ch]);
    }
    for (uint32_t ch = 0; ch < 3; ++ch) add_guest_scaled(m->bus[ch], read_ea + ch * N * 4u, ramp);
}

static void mix_aux_quad(AxMixer *m, uint32_t aux, const uint32_t ea[6], uint16_t volume) {
    uint16_t ramp[N];
    for (uint32_t ch = 0; ch < 3; ++ch)
        store_samples(ea[0] + ch * N * 4u, m->bus[3u + aux * 3u + ch]);
    store_samples(ea[1], m->bus[aux ? 11 : 10]);
    make_ramp(ramp, &m->aux_volume[aux], volume);
    for (uint32_t ch = 0; ch < 4; ++ch) add_guest_scaled(m->bus[ch < 3 ? ch : 9], ea[2 + ch], ramp);
}

static void compress(AxMixer *m, uint16_t threshold, uint16_t release_frames, uint32_t table_ea) {
    enum { ATTACK_RAMPS = 11 };
    bool loud = false;
    for (uint32_t i = 0; i < N && !loud; ++i)
        loud = abs(m->bus[0][i]) > threshold || abs(m->bus[1][i]) > threshold;
    uint32_t entry;
    if (loud) {
        entry = m->compressor_pos;
        m->compressor_pos = release_frames;
    } else if (m->compressor_pos) {
        entry = ATTACK_RAMPS + --m->compressor_pos;
    } else {
        return;
    }
    const uint8_t *ramp = wii_mem_range(table_ea + entry * N * 2u, N * 2u);
    if (!ramp) return;
    for (uint32_t i = 0; i < N; ++i)
        for (uint32_t ch = 0; ch < 2; ++ch)
            m->bus[ch][i] = (int32_t)(((int64_t)m->bus[ch][i] * load16(ramp + i * 2u)) >> 15);
}

static void output(AxMixer *m, uint32_t surround_ea, uint32_t stereo_ea, uint16_t volume,
                   bool with_aux_c) {
    uint16_t ramp[N];
    make_ramp(ramp, &m->main_volume, volume);
    store_samples(surround_ea, m->bus[2]);
    if (with_aux_c) store_samples(surround_ea + N * 4u, m->bus[9]);
    int16_t stereo[N][2];
    for (uint32_t i = 0; i < N; ++i)
        for (uint32_t ch = 0; ch < 2; ++ch)
            stereo[i][1u - ch] = clamp16(((int64_t)m->bus[ch][i] * ramp[i]) >> 15);
    store_words(stereo_ea, stereo, WORDS(stereo));
}

static void output_remotes(AxMixer *m, const uint32_t ea[4]) {
    for (uint32_t r = 0; r < 4; ++r) {
        int16_t out[AX_REMOTE_SAMPLES];
        for (uint32_t i = 0; i < AX_REMOTE_SAMPLES; ++i) out[i] = clamp16(m->remote[r * 2u][i]);
        store_words(ea[r], out, WORDS(out));
    }
}

typedef enum {
    CMD_SETUP,
    CMD_ADD_LR,
    CMD_SUB_LR,
    CMD_ADD_L_SUB_R,
    CMD_VOICES,
    CMD_AUX_A,
    CMD_AUX_B,
    CMD_AUX_C,
    CMD_AUX_A_QUAD,
    CMD_AUX_B_QUAD,
    CMD_COMPRESSOR,
    CMD_OUTPUT,
    CMD_OUTPUT_QUAD,
    CMD_OUTPUT_REMOTES,
    CMD_END,
    CMD_VOICES_ADDRESS,     // very old ucodes only
} Command;

// Fun old ucode stuff
static Command decode_command(const AxMixer *m, uint16_t value) {
    if (!m->old_commands) return value < CMD_END ? (Command)value : CMD_END;
    if (value == 4) return CMD_VOICES_ADDRESS;
    if (value > 4) --value;
    return value < CMD_END ? (Command)value : CMD_END;
}

typedef struct {
    uint16_t words[MAX_LIST_WORDS];
    uint32_t count;
    uint32_t at;
} List;

static uint16_t take16(List *l) { return l->at < l->count ? l->words[l->at++] : 0; }

static uint32_t take32(List *l) {
    const uint32_t high = take16(l);
    return high << 16 | take16(l);
}

uint32_t ax_mixer_run(AxMixer *m, uint32_t list_ea, uint32_t words) {
    List l = {.count = words < MAX_LIST_WORDS ? words : MAX_LIST_WORDS};
    load_words(l.words, list_ea, l.count);
    uint32_t voices_ea = 0, frames = 0;
    while (l.at < l.count) {
        const uint16_t value = take16(&l);
        const Command command = decode_command(m, value);
        switch (command) {
        case CMD_SETUP:
            begin_frame(m, take32(&l));
            break;
        case CMD_ADD_LR:
        case CMD_SUB_LR: {
            const uint32_t ea = take32(&l);
            const int32_t sign = command == CMD_SUB_LR ? -1 : 1;
            add_guest(m->bus[0], ea, sign);
            add_guest(m->bus[1], ea, sign);
            break;
        }
        case CMD_ADD_L_SUB_R: {
            const uint32_t ea = take32(&l);
            add_guest(m->bus[0], ea, 1);
            add_guest(m->bus[1], ea + N * 4u, -1);
            break;
        }
        case CMD_VOICES_ADDRESS:
            voices_ea = take32(&l);
            break;
        case CMD_VOICES:
            run_voices(m, m->old_commands ? voices_ea : take32(&l));
            break;
        case CMD_AUX_A:
        case CMD_AUX_B:
        case CMD_AUX_C: {
            const uint16_t volume = take16(&l);
            const uint32_t write_ea = take32(&l), read_ea = take32(&l);
            mix_aux(m, command - CMD_AUX_A, write_ea, read_ea, volume);
            break;
        }
        case CMD_AUX_A_QUAD:
        case CMD_AUX_B_QUAD: {
            const uint16_t volume = take16(&l);
            uint32_t ea[6];
            for (uint32_t i = 0; i < 6; ++i) ea[i] = take32(&l);
            mix_aux_quad(m, command - CMD_AUX_A_QUAD, ea, volume);
            break;
        }
        case CMD_COMPRESSOR: {
            const uint16_t threshold = take16(&l), release = take16(&l);
            compress(m, threshold, release, take32(&l));
            break;
        }
        case CMD_OUTPUT:
        case CMD_OUTPUT_QUAD: {
            const bool full = m->old_commands || m->crc == 0xD9C4BF34u;
            const uint16_t volume = full ? 0x8000u : take16(&l);
            const uint32_t surround_ea = take32(&l), stereo_ea = take32(&l);
            output(m, surround_ea, stereo_ea, volume, command == CMD_OUTPUT_QUAD);
            ++frames;
            break;
        }
        case CMD_OUTPUT_REMOTES: {
            uint32_t ea[4];
            for (uint32_t i = 0; i < 4; ++i) ea[i] = take32(&l);
            output_remotes(m, ea);
            break;
        }
        case CMD_END:
            if (value != (m->old_commands ? 15u : 14u)) ++m->unknown_commands;
            return frames;
        }
    }
    return frames;
}

bool ax_mixer_knows(uint32_t crc) {
    static const uint32_t kKnown[] = {0x2EA36CE6u, 0x5EF56DA3u, 0x347112BAu, 0xFA450138u,
                                      0xADBC06BDu, 0x4CC52064u, 0xD9C4BF34u, 0x7699AF32u};
    for (uint32_t i = 0; i < sizeof kKnown / sizeof *kKnown; ++i)
        if (kKnown[i] == crc) return true;
    return false;
}

void ax_mixer_reset(AxMixer *m, uint32_t crc) {
    memset(m, 0, sizeof *m);
    m->crc = crc;
    m->old_commands = crc == 0xFA450138u || crc == 0x7699AF32u;
    m->filters = crc == 0x347112BAu || crc == 0x4CC52064u;
    m->main_volume = 0x8000u;
    for (uint32_t i = 0; i < 3; ++i) m->aux_volume[i] = 0x8000u;
}

// Self test

#define T_LIST   0x00002000u
#define T_VOICE  0x00002400u
#define T_INIT   0x00002600u
#define T_DATA   0x00002800u
#define T_OUT    0x00002C00u
#define T_SURR   0x00003000u

static uint32_t test_list(const AxMixer *m) {
    uint16_t list[16];
    uint32_t n = 0;
#define PUT32(v) (list[n++] = (uint16_t)((v) >> 16), list[n++] = (uint16_t)(v))
    list[n++] = 0;
    PUT32(T_INIT);
    list[n++] = 4;
    PUT32(T_VOICE);
    if (m->old_commands) list[n++] = 5;
    list[n++] = m->old_commands ? 12 : 11;
    if (!m->old_commands) list[n++] = 0x8000u;
    PUT32(T_SURR);
    PUT32(T_OUT);
    list[n++] = m->old_commands ? 15 : 14;
#undef PUT32
    store_words(T_LIST, list, n);
    return n;
}

static void test_store_voice(uint32_t crc, const Voice *v) {
    Run runs[3];
    const uint32_t count = voice_runs(crc, runs);
    uint32_t at = T_VOICE;
    for (uint32_t i = 0; i < count; ++i) {
        store_words(at, (const uint16_t *)v + runs[i].first, runs[i].end - runs[i].first);
        at += (runs[i].end - runs[i].first) * 2u;
    }
}

static bool test_expect(const char *what, uint32_t index, int32_t left, int32_t right) {
    const int16_t r = (int16_t)wii_read_u16(T_OUT + index * 4u);
    const int16_t l = (int16_t)wii_read_u16(T_OUT + index * 4u + 2u);
    if (l == left && r == right) return true;
    WHBLogPrintf("ax: %s sample %u is %d/%d, want %d/%d", what, index, l, r, (int)left, (int)right);
    return false;
}

bool ax_mixer_selftest(void) {
    static AxMixer m;
    static const uint16_t zeros[60];
    bool ok = true;

    // 40 halfwords counting up in tens.
    // left is at full volume, right is at half.
    for (uint32_t i = 0; i < 40; ++i) wii_write_u16(T_DATA + i * 2u, (uint16_t)(i * 10u));
    store_words(T_INIT, zeros, 60);
    Voice v;
    memset(&v, 0, sizeof v);
    v.resampler = RESAMPLE_NONE;
    v.running = 1;
    v.mixer_control[1] = 3;
    v.mixer[0].volume = 0x8000u;
    v.mixer[1].volume = 0x4000u;
    v.envelope = 0x8000u;
    v.address.format = 0x0A;
    v.address.current[1] = v.address.loop[1] = T_DATA / 2u;
    v.address.end[1] = T_DATA / 2u + 39u;
    v.adpcm.gain = 0x800;
    static const uint32_t kUcodes[] = {0xADBC06BDu, 0x4CC52064u, 0xFA450138u};
    for (uint32_t u = 0; u < 3; ++u) {
        ax_mixer_reset(&m, kUcodes[u]);
        test_store_voice(m.crc, &v);
        const uint32_t words = test_list(&m);
        ok &= ax_mixer_run(&m, T_LIST, words) == 1 && m.unknown_commands == 0;
        ok &= test_expect("one-shot", 7, 70, 35) && test_expect("one-shot", 39, 390, 195) &&
              test_expect("one-shot", 40, 0, 0);
        ok &= wii_read_u16(T_VOICE + WORD_OF(running) * 2u) == 0;
    }

    // Looping at half speed.
    v.address.looping = 1;
    v.resampler = RESAMPLE_LINEAR;
    v.src.ratio[1] = 0x8000u;
    test_store_voice(m.crc, &v);
    ax_mixer_run(&m, T_LIST, test_list(&m));
    ok &= test_expect("half speed", 9, 10, 5) && test_expect("half speed", 10, 15, 7);
    ok &= wii_read_u16(T_VOICE + WORD_OF(address.current[1]) * 2u) == T_DATA / 2u + 8u;

    // ADPCM
    memset(&v.adpcm, 0, sizeof v.adpcm);
    wii_write_u8(T_DATA, 0x04);
    for (uint32_t i = 1; i < 64; ++i) wii_write_u8(T_DATA + i, i % 8u ? 0x1F : 0x04);
    v.resampler = RESAMPLE_NONE;
    v.address.format = 0;
    v.address.current[1] = v.address.loop[1] = T_DATA * 2u + 2u;
    v.address.end[1] = T_DATA * 2u + 127u;
    v.adpcm.pred_scale = v.loop.pred_scale = 4;
    test_store_voice(m.crc, &v);
    ax_mixer_run(&m, T_LIST, test_list(&m));
    ok &= test_expect("ADPCM", 0, 16, 8) && test_expect("ADPCM", 15, -16, -8);
    ok &= wii_read_u16(T_VOICE + WORD_OF(running) * 2u) == 1;
    return ok;
}
