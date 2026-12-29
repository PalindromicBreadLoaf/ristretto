// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio/audio_out.h"

#include <coreinit/cache.h>
#include <sndcore2/core.h>
#include <sndcore2/device.h>
#include <sndcore2/voice.h>

#include <string.h>

#define RING_FRAMES   8192u
#define TARGET_FRAMES 1536u  // rides out the guest clock
#define MIN_FRAMES    192u   // AX fetches ahead of the offset it reports
#define MAX_FRAMES    6144u
#define ADJUST_FRAMES 512u
#define STEER         0.01f
#define SMOOTHING     0.05f
#define LOW_FRAMES    1024u
#define RESCUE        0.15f

#define UNITY          0x8000u
#define TV_CHANNELS    6u
#define DRC_CHANNELS   4u
#define VOICE_PRIORITY 31u

static int16_t s_ring[2][RING_FRAMES] __attribute__((aligned(64)));

static struct {
    AXVoice *voice[2];
    bool     ax_owned;
    uint32_t write;
    uint32_t until_adjust;
    uint32_t rate;
    uint32_t queued;
    float    average;
    float    ratio;
    float    applied;
    bool     playing;
    uint32_t restarts;
} s_out = {.rate = 32000u};

static void set_ratio(float steer) {
    float ratio = (float)s_out.rate / (float)AXGetInputSamplesPerSec() * (1.0f + steer);
    __atomic_store(&s_out.ratio, &ratio, __ATOMIC_RELAXED);
}

// Runs between AX frames so that both voices change within the same frame.
static void on_ax_frame(void) {
    float ratio;
    __atomic_load(&s_out.ratio, &ratio, __ATOMIC_RELAXED);
    if (ratio != s_out.applied) {
        for (uint32_t c = 0; c < 2; ++c) AXSetVoiceSrcRatio(s_out.voice[c], ratio);
        s_out.applied = ratio;
    }
    if (s_out.playing) return;
    for (uint32_t c = 0; c < 2; ++c) AXSetVoiceState(s_out.voice[c], AX_VOICE_STATE_PLAYING);
    s_out.playing = true;
}

static void start_voice(uint32_t channel) {
    AXVoice *voice = s_out.voice[channel];
    AXVoiceOffsets offsets = {
        .dataType = AX_VOICE_FORMAT_LPCM16,
        .loopingEnabled = AX_VOICE_LOOP_ENABLED,
        .loopOffset = 0,
        .endOffset = RING_FRAMES - 1u,
        .currentOffset = 0,
        .data = s_ring[channel],
    };
    AXVoiceDeviceMixData tv[TV_CHANNELS] = {0};
    AXVoiceDeviceMixData drc[DRC_CHANNELS] = {0};
    tv[channel].bus[0].volume = UNITY;
    drc[channel].bus[0].volume = UNITY;
    AXVoiceVeData volume = {.volume = UNITY, .delta = 0};

    AXVoiceBegin(voice);
    AXSetVoiceType(voice, 0);
    AXSetVoiceVe(voice, &volume);
    AXSetVoiceDeviceMix(voice, AX_DEVICE_TYPE_TV, 0, tv);
    AXSetVoiceDeviceMix(voice, AX_DEVICE_TYPE_DRC, 0, drc);
    AXSetVoiceSrcType(voice, AX_VOICE_SRC_TYPE_LINEAR);
    AXSetVoiceOffsets(voice, &offsets);
    AXVoiceEnd(voice);
}

bool audio_out_init(void) {
    if (!AXIsInit()) {
        AXInitParams params = {
            .renderer = AX_INIT_RENDERER_32KHZ,
            .pipeline = AX_INIT_PIPELINE_SINGLE,
        };
        AXInitWithParams(&params);
        s_out.ax_owned = true;
    }
    for (uint32_t c = 0; c < 2; ++c) {
        s_out.voice[c] = AXAcquireVoice(VOICE_PRIORITY, NULL, NULL);
        if (!s_out.voice[c]) {
            audio_out_shutdown();
            return false;
        }
    }
    memset(s_ring, 0, sizeof s_ring);
    DCFlushRange(s_ring, sizeof s_ring);
    s_out.playing = false;
    s_out.applied = 0.0f;
    s_out.write = TARGET_FRAMES;
    s_out.average = (float)TARGET_FRAMES;
    s_out.until_adjust = ADJUST_FRAMES;

    for (uint32_t c = 0; c < 2; ++c) start_voice(c);
    set_ratio(0.0f);
    return AXRegisterAppFrameCallback(on_ax_frame) == AX_RESULT_SUCCESS;
}

void audio_out_shutdown(void) {
    if (!AXIsInit()) return;
    AXDeregisterAppFrameCallback(on_ax_frame);
    for (uint32_t c = 0; c < 2; ++c) {
        if (!s_out.voice[c]) continue;
        AXSetVoiceState(s_out.voice[c], AX_VOICE_STATE_STOPPED);
        AXFreeVoice(s_out.voice[c]);
        s_out.voice[c] = NULL;
    }
    if (s_out.ax_owned) {
        AXQuit();
        s_out.ax_owned = false;
    }
}

void audio_out_set_rate(uint32_t hz) {
    if (s_out.rate == hz) return;
    s_out.rate = hz;
    if (s_out.voice[1]) set_ratio(0.0f);
}

static void restart(uint32_t play) {
    audio_out_silence();
    s_out.write = (play + TARGET_FRAMES) % RING_FRAMES;
    s_out.queued = TARGET_FRAMES;
    s_out.average = (float)TARGET_FRAMES;
    ++s_out.restarts;
}

static void follow_playback(void) {
    AXVoiceOffsets offsets;
    AXGetVoiceOffsets(s_out.voice[0], &offsets);
    s_out.queued = (s_out.write - offsets.currentOffset) % RING_FRAMES;
    if (s_out.queued < MIN_FRAMES || s_out.queued > MAX_FRAMES) restart(offsets.currentOffset);
    s_out.average += ((float)s_out.queued - s_out.average) * SMOOTHING;
    float steer = (s_out.average / (float)TARGET_FRAMES - 1.0f) * STEER;
    if (steer > STEER) steer = STEER;
    if (s_out.queued < LOW_FRAMES)
        steer -= RESCUE * (1.0f - (float)s_out.queued / (float)LOW_FRAMES);
    set_ratio(steer);
}

void audio_out_write(const int16_t *src, uint32_t frames) {
    if (!s_out.voice[1]) return;
    while (frames) {
        const uint32_t space = RING_FRAMES - s_out.write;
        const uint32_t part = frames < space ? frames : space;
        int16_t *left = &s_ring[0][s_out.write], *right = &s_ring[1][s_out.write];
        for (uint32_t i = 0; i < part; ++i) {
            right[i] = src ? *src++ : 0;
            left[i] = src ? *src++ : 0;
        }
        DCStoreRangeNoSync(left, part * sizeof *left);
        DCStoreRangeNoSync(right, part * sizeof *right);
        s_out.write = (s_out.write + part) % RING_FRAMES;
        frames -= part;
        if (s_out.until_adjust > part) {
            s_out.until_adjust -= part;
        } else {
            s_out.until_adjust = ADJUST_FRAMES;
            follow_playback();
        }
    }
}

void audio_out_silence(void) {
    memset(s_ring, 0, sizeof s_ring);
    DCFlushRange(s_ring, sizeof s_ring);
}

AudioOutStats audio_out_stats(void) {
    return (AudioOutStats){.queued = s_out.queued, .restarts = s_out.restarts};
}
