// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/banner_sound.h"

#include <string.h>

#define FRAME_SAMPLES 14u
#define FRAME_BYTES   8u

static uint32_t be16(const uint8_t *p) {
    return (uint32_t)p[0] << 8 | p[1];
}

static uint32_t be32(const uint8_t *p) {
    return be16(p) << 16 | be16(p + 2);
}

static bool within(BannerSpan f, uint64_t at, uint32_t len) {
    return at <= f.size && len <= f.size - at;
}

bool banner_sound_open(BannerSound *s, BannerSpan f) {
    memset(s, 0, sizeof *s);
    // TODO: some channels have their sound as WAV or AIFF.
    if (!within(f, 0, 0x20) || memcmp(f.data, "BNS ", 4) != 0) return false;
    const uint64_t info = (uint64_t)be32(f.data + 0x10) + 8u, data = (uint64_t)be32(f.data + 0x18) + 8u;
    if (!within(f, info, 0x18) || !within(f, data, 0)) return false;
    const uint8_t *h = f.data + info;
    s->loops = h[1] != 0;
    s->channels = h[2];
    s->rate = be16(h + 4);
    s->loop_start = be32(h + 8);
    s->end = be32(h + 12);
    const uint64_t list = info + be32(h + 16);
    if (h[0] != 0 || s->channels < 1u || s->channels > 2u || s->rate < 8000u || s->rate > 48000u ||
        s->end == 0 || s->loop_start >= s->end || !within(f, list, 4u * s->channels))
        return false;
    const uint32_t bytes = (s->end / FRAME_SAMPLES + 1u) * FRAME_BYTES;
    for (uint32_t c = 0; c < s->channels; ++c) {
        const uint64_t channel = info + be32(f.data + list + 4u * c);
        if (!within(f, channel, 8)) return false;
        const uint64_t samples = data + be32(f.data + channel), coefs = info + be32(f.data + channel + 4);
        if (!within(f, coefs, 32) || !within(f, samples, bytes - FRAME_BYTES)) return false;
        if (!within(f, samples, bytes)) s->end -= s->end % FRAME_SAMPLES;
        s->voice[c].data = f.data + samples;
        for (uint32_t i = 0; i < 16; ++i) s->voice[c].coefs[i] = (int16_t)be16(f.data + coefs + 2u * i);
    }
    return s->end > s->loop_start;
}

int16_t banner_voice_next(BannerVoice *v, uint32_t at) {
    const uint8_t *block = v->data + at / FRAME_SAMPLES * FRAME_BYTES;
    const uint32_t in_block = at % FRAME_SAMPLES, byte = block[1u + in_block / 2u];
    const int32_t nibble = (int32_t)((in_block & 1u ? byte : byte >> 4) & 15u);
    const int32_t c1 = v->coefs[(block[0] >> 4 & 7u) * 2u], c2 = v->coefs[(block[0] >> 4 & 7u) * 2u + 1u];
    int32_t sample = ((nibble ^ 8) - 8) * (1 << (block[0] & 15u)) + ((1024 + c1 * v->y1 + c2 * v->y2) >> 11);
    sample = sample > 32767 ? 32767 : sample < -32768 ? -32768 : sample;
    v->y2 = v->y1;
    v->y1 = sample;
    return (int16_t)sample;
}

void banner_sound_read(BannerSound *s, int16_t *out, uint32_t frames) {
    for (uint32_t i = 0; i < frames; ++i, out += 2) {
        if (s->at >= s->end) {
            if (!s->loops) {
                memset(out, 0, (frames - i) * 2u * sizeof *out);
                return;
            }
            s->at = s->loop_start;
        }
        const int16_t left = banner_voice_next(&s->voice[0], s->at);
        out[1] = left;
        out[0] = s->channels == 2u ? banner_voice_next(&s->voice[1], s->at) : left;
        ++s->at;
    }
}
