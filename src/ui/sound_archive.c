// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/sound_archive.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "ui/banner_sound.h"

#define VOICES      48u
#define TRACKS      16u
#define PLAYERS     5u
#define CALLS       4u
#define BLOCK       32u    // samples in a millisecond
#define FADE_MS     400.0f
#define COMMANDS    1024u
#define SILENT      (-904.0f)
#define UNTIL_ENDED (-1)
#define NOT_SET     (-1)

enum { KIND_SEQUENCE = 1, KIND_WAVE = 3 };
enum { INST_DIRECT = 1, INST_RANGES = 2, INST_INDEX = 3 };
enum { WAVE_PCM8, WAVE_PCM16, WAVE_ADPCM };
enum { ATTACK, DECAY, SUSTAIN, RELEASE };

typedef struct {
    bool     on, ended_wait, note_wait;
    uint32_t at;
    int32_t  wait;
    uint32_t calls[CALLS], call_count;
    uint32_t loops[CALLS], loop_count;
    uint8_t  loop_left[CALLS];
    uint32_t program;
    uint8_t  volume, volume2, pan;
    int8_t   transpose, bend;
    uint8_t  bend_range;
    int16_t  attack, decay, sustain, release;
} Track;

typedef struct {
    bool     on;
    BannerSpan code, bank, waves;
    float    gain, ticks;
    uint32_t tempo, timebase;
    uint8_t  volume;
    Track    tracks[TRACKS];
} Player;

typedef struct {
    bool     on;
    uint8_t  player, track, channels, encoding, stage;
    bool     loops, ignore_off;
    BannerVoice source[2];
    int16_t  loop_y[2][2];
    uint32_t at, end, loop_start;
    float    history[2][4];
    float    part, step;
    float    gain, pan;
    float    out[2];
    int32_t  left;
    float    level, attack, decay, sustain, release;
    uint32_t born;
} Voice;

struct SoundArchive {
    BannerSpan file, names, info;
    Player   players[PLAYERS];
    Voice    voices[VOICES];
    uint32_t born, next_effect, random;
    bool     hold;
    float    music;
    float    block[BLOCK * 2u];
    uint32_t block_left;
};

static uint32_t be16(const uint8_t *p) {
    return (uint32_t)p[0] << 8 | p[1];
}

static uint32_t be32(const uint8_t *p) {
    return be16(p) << 16 | be16(p + 2);
}

static float be_float(const uint8_t *p) {
    union { uint32_t u; float f; } value = {.u = be32(p)};
    return value.f;
}

static const uint8_t *bytes(BannerSpan s, uint64_t at, uint32_t len) {
    return at <= s.size && len <= s.size - at ? s.data + at : NULL;
}

static bool part_of(BannerSpan s, uint64_t at, uint32_t len, BannerSpan *out) {
    const uint8_t *p = bytes(s, at, len);
    *out = (BannerSpan){p, p ? len : 0};
    return p != NULL;
}

static BannerSpan follow(BannerSpan base, const uint8_t *offset) {
    BannerSpan out = {NULL, 0};
    if (offset && be32(offset) < base.size) out = (BannerSpan){base.data + be32(offset), base.size - be32(offset)};
    return out;
}

static BannerSpan entry(BannerSpan base, BannerSpan table, uint32_t index) {
    const uint8_t *count = bytes(table, 0, 4);
    if (!count || index >= be32(count)) return (BannerSpan){NULL, 0};
    return follow(base, bytes(table, 8u + 8u * (uint64_t)index, 4));
}

static BannerSpan info_entry(const SoundArchive *a, uint32_t table, uint32_t index) {
    return entry(a->info, follow(a->info, bytes(a->info, 8u * table + 4u, 4)), index);
}

static bool section(BannerSpan file, uint32_t at, BannerSpan *out) {
    const uint8_t *place = bytes(file, at, 8);
    const uint32_t size = place ? be32(place + 4) : 0;
    return size > 8u && part_of(file, (uint64_t)be32(place) + 8u, size - 8u, out);
}

enum { TABLE_SOUNDS, TABLE_BANKS, TABLE_PLAYERS, TABLE_FILES, TABLE_GROUPS };

static bool find_file(const SoundArchive *a, uint32_t id, BannerSpan *file, BannerSpan *waves) {
    BannerSpan group;
    for (uint32_t g = 0; (group = info_entry(a, TABLE_GROUPS, g)).data; ++g) {
        const uint8_t *place = bytes(group, 16, 24);
        if (!place) continue;
        const BannerSpan items = follow(a->info, place + 20);
        BannerSpan item;
        for (uint32_t i = 0; (item = entry(a->info, items, i)).data; ++i) {
            const uint8_t *p = bytes(item, 0, 20);
            if (p && be32(p) == id)
                return part_of(a->file, (uint64_t)be32(place) + be32(p + 4), be32(p + 8), file) &&
                       part_of(a->file, (uint64_t)be32(place + 8) + be32(p + 12), be32(p + 16), waves);
        }
    }
    return false;
}

static bool is_named(const SoundArchive *a, uint32_t index, const char *name) {
    const uint8_t *list = bytes(a->names, 0, 4);
    if (!list) return false;
    const uint8_t *count = bytes(a->names, be32(list), 4);
    if (!count || index >= be32(count)) return false;
    const uint8_t *at = bytes(a->names, (uint64_t)be32(list) + 4u + 4u * (uint64_t)index, 4);
    const uint32_t len = (uint32_t)strlen(name) + 1u;
    const uint8_t *text = at ? bytes(a->names, be32(at), len) : NULL;
    return text && memcmp(text, name, len) == 0;
}

SoundArchive *sound_archive_open(BannerSpan file) {
    if (file.size < 0x28u || memcmp(file.data, "RSAR", 4) != 0) return NULL;
    SoundArchive *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    a->file = file;
    a->random = 1;
    a->music = 1.0f;
    if (section(file, 0x10, &a->names) && section(file, 0x18, &a->info)) return a;
    free(a);
    return NULL;
}

void sound_archive_close(SoundArchive *a) {
    free(a);
}

static void stop(SoundArchive *a, uint32_t player) {
    a->players[player].on = false;
    for (uint32_t i = 0; i < VOICES; ++i)
        if (a->voices[i].player == player) a->voices[i].on = false;
}

static void start_track(Track *t, uint32_t at) {
    *t = (Track){.on = true, .note_wait = true, .at = at, .volume = 127, .volume2 = 127, .pan = 64,
                 .bend_range = 2, .attack = NOT_SET, .decay = NOT_SET, .sustain = NOT_SET, .release = NOT_SET};
}

static const uint8_t *find_instrument(BannerSpan bank, uint32_t program, uint32_t key, uint32_t velocity) {
    BannerSpan data;
    if (!section(bank, 0x10, &data)) return NULL;
    const uint8_t *count = bytes(data, 0, 4);
    if (!count || program >= be32(count)) return NULL;
    const uint8_t *ref = bytes(data, 4u + 8u * (uint64_t)program, 8);
    for (uint32_t depth = 0; ref && depth < 3u; ++depth) {
        const BannerSpan at = follow(data, ref + 4);
        const uint32_t by = depth == 0 ? key : velocity;
        const uint8_t *head = bytes(at, 0, 4);
        if (!head) return NULL;
        if (ref[1] == INST_DIRECT) return bytes(at, 0, 20);
        if (ref[1] == INST_RANGES) {
            const uint32_t ranges = head[0];
            const uint8_t *ends = bytes(at, 1, ranges);
            uint32_t i = 0;
            while (ends && i < ranges && by > ends[i]) ++i;
            ref = ends && i < ranges ? bytes(at, ((1u + ranges + 3u) & ~3u) + 8u * i, 8) : NULL;
        } else if (ref[1] == INST_INDEX) {
            ref = by >= head[0] && by <= head[1] ? bytes(at, 4u + 8u * (by - head[0]), 8) : NULL;
        } else {
            return NULL;
        }
    }
    return NULL;
}

static uint32_t adpcm_sample(uint32_t nibble) {
    return nibble / 16u * 14u + (nibble % 16u > 2u ? nibble % 16u - 2u : 0u);
}

static bool open_wave(Voice *v, BannerSpan wave, BannerSpan data) {
    const uint8_t *w = bytes(wave, 0, 24);
    if (!w) return false;
    v->encoding = w[0];
    v->loops = w[1] != 0;
    v->channels = w[2];
    const uint32_t rate = (uint32_t)w[3] << 16 | be16(w + 4), from = be32(w + 8), to = be32(w + 12);
    if (v->encoding > WAVE_ADPCM || v->channels < 1u || v->channels > 2u || rate < 1000u || rate > 96000u ||
        to >= 0x10000000u || from > to)
        return false;
    const bool adpcm = v->encoding == WAVE_ADPCM;
    v->loop_start = adpcm ? adpcm_sample(from) : from;
    v->end = (adpcm ? adpcm_sample(to) : to) + 1u;
    if (v->loop_start >= v->end) return false;
    v->step = (float)rate / (float)SOUND_ARCHIVE_RATE;
    const uint32_t last = v->end - 1u;
    const uint32_t size = adpcm ? last / 14u * 8u + 2u + last % 14u / 2u : v->end << v->encoding;
    for (uint32_t c = 0; c < v->channels; ++c) {
        const uint8_t *list_at = bytes(wave, (uint64_t)be32(w + 16) + 4u * c, 4);
        const uint8_t *channel = bytes(follow(wave, list_at), 0, 8);
        if (!channel) return false;
        v->source[c].data = bytes(data, (uint64_t)be32(w + 20) + be32(channel), size);
        if (!v->source[c].data) return false;
        if (!adpcm) continue;
        const uint8_t *context = bytes(follow(wave, channel + 4), 0, 46);
        if (!context) return false;
        for (uint32_t i = 0; i < 16; ++i) v->source[c].coefs[i] = (int16_t)be16(context + 2u * i);
        v->source[c].y1 = (int16_t)be16(context + 36);
        v->source[c].y2 = (int16_t)be16(context + 38);
        v->loop_y[c][0] = (int16_t)be16(context + 42);
        v->loop_y[c][1] = (int16_t)be16(context + 44);
    }
    return true;
}

static float attack_factor(uint32_t attack) {
    static const uint8_t fast[] = {0, 1, 5, 14, 26, 38, 51, 63, 73, 84, 92, 100, 109, 116, 123, 127, 132, 137, 143};
    const uint32_t part = attack >= 109u ? fast[127u - attack] : 255u - attack;
    return powf((float)part / 256.0f, 0.2f);
}

static float fall_rate(uint32_t value) {
    if (value >= 127u) return 65535.0f;
    if (value == 126u) return 24.0f;
    return value < 50u ? (float)(value * 2u + 1u) / 640.0f : 12.0f / (float)(126u - value);
}

static float sustain_level(uint32_t value) {
    return value ? fmaxf(400.0f * log10f((float)value / 127.0f), -723.0f) : -723.0f;
}

static uint32_t choose(int32_t set, uint32_t own) {
    return (set == NOT_SET ? own : (uint32_t)set) & 127u;
}

static Voice *free_voice(SoundArchive *a) {
    Voice *best = &a->voices[0];
    for (uint32_t i = 0; i < VOICES; ++i) {
        Voice *v = &a->voices[i];
        if (!v->on) return v;
        const bool released = v->stage == RELEASE, best_released = best->stage == RELEASE;
        if (released != best_released ? released : v->born < best->born) best = v;
    }
    return best;
}

static bool start_voice(SoundArchive *a, Voice v, const Track *t, const uint8_t *i, BannerSpan wave, BannerSpan data,
                        uint32_t key, uint32_t velocity) {
    if (!open_wave(&v, wave, data)) return false;
    const float tune = be_float(i + 16), loud = (float)velocity / 127.0f;
    if (!(tune > 0.01f && tune < 100.0f)) return false;
    v.on = true;
    v.born = a->born++;
    v.ignore_off = i[10] == 1;
    v.step *= tune * exp2f((float)((int32_t)key - i[12]) / 12.0f);
    v.gain = loud * loud * (float)i[13] / 127.0f;
    v.pan = (float)((int32_t)i[14] - 64) / 63.0f;
    v.attack = attack_factor(choose(t->attack, i[4]));
    v.decay = fall_rate(choose(t->decay, i[5]));
    v.sustain = sustain_level(choose(t->sustain, i[6]));
    v.release = fall_rate(choose(t->release, i[7]));
    v.level = SILENT;
    *free_voice(a) = v;
    return true;
}

static void note(SoundArchive *a, uint32_t player, uint32_t track, uint32_t key, uint32_t velocity, int32_t length) {
    const Player *p = &a->players[player];
    const Track *t = &p->tracks[track];
    const int32_t wanted = (int32_t)key + t->transpose;
    key = (uint32_t)(wanted < 0 ? 0 : wanted > 127 ? 127 : wanted);
    const uint8_t *i = find_instrument(p->bank, t->program, key, velocity);
    if (!i) return;
    BannerSpan list;
    if (!section(p->bank, 0x18, &list)) return;
    const Voice v = {.player = (uint8_t)player, .track = (uint8_t)track, .left = length > 0 ? length : UNTIL_ENDED};
    start_voice(a, v, t, i, entry(list, list, be32(i)), p->waves, key, velocity);
}

static bool play_wave(SoundArchive *a, uint32_t player, Player p, uint32_t index) {
    BannerSpan data, list;
    if (!section(p.bank, 0x10, &data) || !section(p.bank, 0x18, &list)) return false;
    const BannerSpan sound = entry(data, data, index);
    const BannerSpan note_info = entry(data, follow(data, bytes(sound, 20, 4)), 0);
    const uint8_t *i = bytes(note_info, 0, 20), *count = bytes(list, 0, 4);
    if (!i || !count || be32(i) >= be32(count)) return false;
    const uint8_t *at = bytes(list, 4u + 4u * (uint64_t)be32(i), 4);
    BannerSpan wave;
    if (!at || be32(at) < 8u || be32(at) - 8u > list.size ||
        !part_of(list, be32(at) - 8u, list.size - (be32(at) - 8u), &wave))
        return false;
    start_track(&p.tracks[0], 0);
    p.tracks[0].on = false;
    stop(a, player);
    a->players[player] = p;
    return start_voice(a, (Voice){.player = (uint8_t)player, .left = UNTIL_ENDED}, &p.tracks[0], i, wave, p.waves, i[12], 127);
}

static bool play(SoundArchive *a, uint32_t player, const char *name) {
    BannerSpan sound;
    for (uint32_t i = 0; (sound = info_entry(a, TABLE_SOUNDS, i)).data; ++i) {
        const uint8_t *s = bytes(sound, 0, 32);
        if (!s || !is_named(a, be32(s), name)) continue;
        const BannerSpan detail = follow(a->info, s + 28);
        const uint8_t *d = bytes(detail, 0, 8);
        if ((s[22] != KIND_SEQUENCE && s[22] != KIND_WAVE) || !d) return false;
        if (s[22] == KIND_WAVE) {
            Player p = {.gain = (float)s[20] / 127.0f, .volume = 127};
            return find_file(a, be32(s + 4), &p.bank, &p.waves) && play_wave(a, player, p, be32(d));
        }
        const uint8_t *bank = bytes(info_entry(a, TABLE_BANKS, be32(d + 4)), 0, 8);
        BannerSpan file, unused, body;
        Player p = {.on = true, .gain = (float)s[20] / 127.0f, .tempo = 120, .timebase = 48, .volume = 127};
        if (!bank || !find_file(a, be32(s + 4), &file, &unused) || !section(file, 0x10, &body) ||
            !bytes(body, 0, 4) || !find_file(a, be32(bank + 4), &p.bank, &p.waves))
            return false;
        const uint32_t skip = be32(body.data);
        if (skip < 8u || !part_of(body, skip - 8u, body.size - (skip - 8u), &p.code)) return false;
        start_track(&p.tracks[0], be32(d));
        stop(a, player);
        a->players[player] = p;
        return true;
    }
    return false;
}

bool sound_archive_music(SoundArchive *a, const char *name) {
    return a && play(a, 0, name);
}

bool sound_archive_effect(SoundArchive *a, const char *name) {
    if (!a) return false;
    a->next_effect = a->next_effect % (PLAYERS - 1u) + 1u;
    return play(a, a->next_effect, name);
}

bool sound_archive_busy(const SoundArchive *a) {
    if (!a) return false;
    for (uint32_t i = 1; i < PLAYERS; ++i)
        if (a->players[i].on) return true;
    for (uint32_t i = 0; i < VOICES; ++i)
        if (a->voices[i].on && a->voices[i].player != 0) return true;
    return false;
}

void sound_archive_hold_music(SoundArchive *a, bool hold) {
    if (a) a->hold = hold;
}

static void release(Voice *v, const Track *t) {
    if (v->stage == RELEASE) return;
    if (t->release != NOT_SET) v->release = fall_rate((uint32_t)t->release & 127u);
    v->stage = RELEASE;
}

static bool has_notes(const SoundArchive *a, uint32_t player, uint32_t track) {
    for (uint32_t i = 0; i < VOICES; ++i)
        if (a->voices[i].on && a->voices[i].player == player && a->voices[i].track == track) return true;
    return false;
}

static void end_track(SoundArchive *a, uint32_t player, uint32_t track) {
    Track *t = &a->players[player].tracks[track];
    t->on = false;
    for (uint32_t i = 0; i < VOICES; ++i)
        if (a->voices[i].on && a->voices[i].player == player && a->voices[i].track == track)
            release(&a->voices[i], t);
}

typedef enum { ARG_NONE, ARG_U8, ARG_S16, ARG_LENGTH } ArgKind;

static uint32_t take(const Player *p, Track *t, uint32_t count) {
    const uint8_t *b = bytes(p->code, t->at, count);
    t->at += count;
    uint32_t value = 0;
    while (b && count--) value = value << 8 | *b++;
    return value;
}

static int32_t argument(SoundArchive *a, const Player *p, Track *t, ArgKind kind, uint32_t prefix) {
    if (prefix == 0xA0u) {
        const int32_t low = (int16_t)take(p, t, 2), high = (int16_t)take(p, t, 2);
        a->random = a->random * 1664525u + 1013904223u;
        return high > low ? low + (int32_t)((a->random >> 16) % (uint32_t)(high - low + 1)) : low;
    }
    if (prefix == 0xA1u) {
        // TODO: sequences can keep variables but I didn't implement that.
        take(p, t, 1);
        return 0;
    }
    if (kind == ARG_U8) return (int32_t)take(p, t, 1);
    if (kind == ARG_S16) return (int16_t)take(p, t, 2);
    uint32_t value = 0, byte = 0x80;
    for (uint32_t i = 0; i < 4 && (byte & 0x80u); ++i) {
        byte = take(p, t, 1);
        value = value << 7 | (byte & 0x7Fu);
    }
    return (int32_t)value;
}

static void set_parameter(Player *p, Track *t, uint32_t command, int32_t value) {
    const uint8_t v = (uint8_t)value;
    switch (command) {
    case 0xB0: if (v) p->timebase = v; break;
    case 0xC0: t->pan = v & 127u; break;
    case 0xC1: t->volume = v & 127u; break;
    case 0xC2: p->volume = v & 127u; break;
    case 0xC3: t->transpose = (int8_t)v; break;
    case 0xC4: t->bend = (int8_t)v; break;
    case 0xC5: t->bend_range = v; break;
    case 0xC7: t->note_wait = v != 0; break;
    case 0xD0: t->attack = v; break;
    case 0xD1: t->decay = v; break;
    case 0xD2: t->sustain = v; break;
    case 0xD3: t->release = v; break;
    case 0xD5: t->volume2 = v & 127u; break;
    // TODO: vibrato, slides, filters, and echo.
    default: break;
    }
}

static bool run_command(SoundArchive *a, uint32_t player, uint32_t track) {
    Player *p = &a->players[player];
    Track *t = &p->tracks[track];
    if (t->at >= p->code.size) {
        end_track(a, player, track);
        return false;
    }
    uint32_t command = take(p, t, 1), prefix = 0, timed = 0;
    while (command >= 0xA0u && command <= 0xA5u) {
        if (command <= 0xA1u) prefix = command;
        else if (command != 0xA2u) timed = command;
        command = take(p, t, 1);
        if (t->at >= p->code.size) break;
    }
    if (command < 0x80u) {
        const uint32_t velocity = take(p, t, 1) & 127u;
        const int32_t length = argument(a, p, t, ARG_LENGTH, prefix);
        note(a, player, track, command, velocity, length);
        if (t->note_wait) {
            t->wait = length;
            t->ended_wait = length <= 0;
        }
    } else if (command == 0x80u) {
        t->wait = argument(a, p, t, ARG_LENGTH, prefix);
    } else if (command == 0x81u) {
        t->program = (uint32_t)argument(a, p, t, ARG_LENGTH, prefix);
    } else if (command == 0x88u) {
        const uint32_t other = take(p, t, 1), at = take(p, t, 3);
        if (other < TRACKS && other != track) start_track(&p->tracks[other], at);
    } else if (command == 0x89u) {
        t->at = take(p, t, 3);
    } else if (command == 0x8Au) {
        const uint32_t to = take(p, t, 3);
        if (t->call_count < CALLS) {
            t->calls[t->call_count++] = t->at;
            t->at = to;
        }
    } else if (command == 0xD4u) {
        const int32_t count = argument(a, p, t, ARG_U8, prefix);
        if (t->loop_count < CALLS) {
            t->loop_left[t->loop_count] = (uint8_t)count;
            t->loops[t->loop_count++] = t->at;
        }
    } else if (command >= 0xB0u && command <= 0xDFu) {
        set_parameter(p, t, command, argument(a, p, t, ARG_U8, prefix));
        if (timed) take(p, t, 2);
    } else if (command >= 0xE0u && command <= 0xEFu) {
        const int32_t value = argument(a, p, t, ARG_S16, prefix);
        if (command == 0xE1u && value > 0) p->tempo = (uint32_t)value;
    } else if (command == 0xF0u) {
        take(p, t, take(p, t, 1) >= 0xE0u ? 2u : 3u);
    } else if (command == 0xFBu) {
        t->attack = t->decay = t->sustain = t->release = NOT_SET;
    } else if (command == 0xFCu) {
        if (t->loop_count) {
            uint8_t *left = &t->loop_left[t->loop_count - 1u];
            if (*left == 0 || --*left) t->at = t->loops[t->loop_count - 1u];
            else --t->loop_count;
        }
    } else if (command == 0xFDu) {
        if (t->call_count) t->at = t->calls[--t->call_count];
    } else if (command == 0xFEu) {
        take(p, t, 2);
    } else {
        end_track(a, player, track);
        return false;
    }
    return t->wait <= 0 && !t->ended_wait;
}

static void tick(SoundArchive *a, uint32_t player) {
    Player *p = &a->players[player];
    for (uint32_t i = 0; i < VOICES; ++i) {
        Voice *v = &a->voices[i];
        if (v->on && v->player == player && v->left > 0 && --v->left == 0 && !v->ignore_off)
            release(v, &p->tracks[v->track]);
    }
    bool any = false;
    for (uint32_t i = 0; i < TRACKS; ++i) {
        Track *t = &p->tracks[i];
        if (!t->on) continue;
        any = true;
        if (t->ended_wait) {
            if (has_notes(a, player, i)) continue;
            t->ended_wait = false;
        }
        if (t->wait > 0 && --t->wait > 0) continue;
        uint32_t commands = 0;
        while (run_command(a, player, i))
            if (++commands == COMMANDS) end_track(a, player, i);
    }
    p->on = any;
}

static float next_sample(Voice *v, uint32_t channel) {
    const uint8_t *d = v->source[channel].data;
    switch (v->encoding) {
    case WAVE_PCM8:  return (float)(int8_t)d[v->at] / 128.0f;
    case WAVE_PCM16: return (float)(int16_t)be16(d + 2u * v->at) / 32768.0f;
    default:         return (float)banner_voice_next(&v->source[channel], v->at) / 32768.0f;
    }
}

static bool advance(Voice *v) {
    if (v->at >= v->end) {
        if (!v->loops) return false;
        v->at = v->loop_start;
        for (uint32_t c = 0; c < v->channels; ++c) {
            v->source[c].y1 = v->loop_y[c][0];
            v->source[c].y2 = v->loop_y[c][1];
        }
    }
    for (uint32_t c = 0; c < v->channels; ++c) {
        float *h = v->history[c];
        h[0] = h[1];
        h[1] = h[2];
        h[2] = h[3];
        h[3] = next_sample(v, c);
    }
    ++v->at;
    return true;
}

float sound_between(const float h[4], float t) {
    const float a = h[1] - h[2], b = h[3] - h[0];
    return h[1] + 0.5f * t * (h[2] - h[0] + t * (2.0f * h[0] - 5.0f * h[1] + 4.0f * h[2] - h[3] + t * (3.0f * a + b)));
}

static void shape(Voice *v) {
    switch (v->stage) {
    case ATTACK:
        v->level *= v->attack;
        if (v->level > -1.0f / 32.0f) {
            v->level = 0.0f;
            v->stage = DECAY;
        }
        break;
    case DECAY:
        v->level -= v->decay;
        if (v->level > v->sustain) break;
        v->level = v->sustain;
        v->stage = SUSTAIN;
        break;
    case RELEASE:
        v->level -= v->release;
        if (v->level <= SILENT) v->on = false;
        break;
    default: break;
    }
}

static void mix_voice(SoundArchive *a, Voice *v) {
    const Player *p = &a->players[v->player];
    const Track *t = &p->tracks[v->track];
    const bool first = v->level == SILENT && v->at == 0;
    shape(v);
    const float track = (float)(t->volume * t->volume2) / (127.0f * 127.0f), all = (float)p->volume / 127.0f;
    float gain = v->gain * track * track * all * all * p->gain * powf(10.0f, v->level / 200.0f);
    if (v->player == 0) gain *= a->music;
    if (!v->on) gain = 0.0f;
    const float pan = fminf(fmaxf(v->pan + (float)((int32_t)t->pan - 64) / 63.0f, -1.0f), 1.0f);
    const float to[2] = {gain * sqrtf(v->channels == 2u ? fminf(1.0f - pan, 1.0f) : 0.5f - 0.5f * pan),
                         gain * sqrtf(v->channels == 2u ? fminf(1.0f + pan, 1.0f) : 0.5f + 0.5f * pan)};
    if (first) {
        v->out[0] = to[0];
        v->out[1] = to[1];
    }
    const float turn[2] = {(to[0] - v->out[0]) / BLOCK, (to[1] - v->out[1]) / BLOCK};
    const float step = t->bend ? v->step * exp2f((float)t->bend * (float)t->bend_range / (128.0f * 12.0f)) : v->step;
    float left = v->out[0], right = v->out[1];
    for (uint32_t i = 0; i < BLOCK; ++i) {
        v->part += step;
        while (v->part >= 1.0f) {
            v->part -= 1.0f;
            if (!advance(v)) {
                v->on = false;
                return;
            }
        }
        const float l = sound_between(v->history[0], v->part);
        a->block[2u * i] += l * left;
        a->block[2u * i + 1u] += (v->channels == 2u ? sound_between(v->history[1], v->part) : l) * right;
        left += turn[0];
        right += turn[1];
    }
    v->out[0] = to[0];
    v->out[1] = to[1];
}

static void next_block(SoundArchive *a) {
    memset(a->block, 0, sizeof a->block);
    a->block_left = BLOCK;
    a->music = fminf(fmaxf(a->music + (a->hold ? -1.0f : 1.0f) / FADE_MS, 0.0f), 1.0f);
    const bool held = a->music == 0.0f;
    for (uint32_t i = held ? 1u : 0u; i < PLAYERS; ++i) {
        Player *p = &a->players[i];
        if (!p->on) continue;
        p->ticks += (float)(p->tempo * p->timebase) / 60000.0f;
        for (; p->on && p->ticks >= 1.0f; p->ticks -= 1.0f) tick(a, i);
    }
    for (uint32_t i = 0; i < VOICES; ++i)
        if (a->voices[i].on && !(held && a->voices[i].player == 0)) mix_voice(a, &a->voices[i]);
}

void sound_archive_read(SoundArchive *a, float *mix, uint32_t frames) {
    while (frames) {
        if (a->block_left == 0) next_block(a);
        const uint32_t part = frames < a->block_left ? frames : a->block_left;
        const float *from = a->block + (BLOCK - a->block_left) * 2u;
        for (uint32_t i = 0; i < part * 2u; ++i) *mix++ += from[i];
        a->block_left -= part;
        frames -= part;
    }
}
