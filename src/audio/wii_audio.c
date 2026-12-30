// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio/wii_audio.h"

#include "audio/audio_out.h"
#include "audio/dsp_hle.h"
#include "audio/dsp_worker.h"
#include "cpu/guest_clock.h"
#include "mem/wii_memory.h"

#include <whb/log.h>

#include <string.h>

#define WII_AUDIO_DMA_BLOCK_BYTES  32u
#define WII_AUDIO_DMA_BLOCK_FRAMES 8u

#define AI_CTRL_PSTAT      (1u << 0)
#define AI_CTRL_AISFR      (1u << 1)  // sample counter rate: 0 = 32 kHz, 1 = 48 kHz
#define AI_CTRL_AIINTMSK   (1u << 2)
#define AI_CTRL_AIINT      (1u << 3)
#define AI_CTRL_AIINTVLD   (1u << 4)
#define AI_CTRL_SCRESET    (1u << 5)
#define AI_CTRL_AIDFR      (1u << 6)  // DSP audio DMA rate: 0 = 48 kHz, 1 = 32 kHz

#define DSP_CTRL_AID       (1u << 3)
#define DSP_CTRL_AID_MASK  (1u << 4)
#define DSP_CTRL_ARAM      (1u << 5)
#define DSP_CTRL_ARAM_MASK (1u << 6)
#define DSP_CTRL_DSP       (1u << 7)
#define DSP_CTRL_MASK      (1u << 8)
#define DSP_CTRL_RESET     (1u << 0)
#define DSP_CTRL_HALT      (1u << 2)
#define DSP_CTRL_INIT_CODE (1u << 10)
#define DSP_CTRL_INIT      (1u << 11)
#define DSP_INIT_CODE_CYCLES 130u

typedef struct {
    uint32_t ai_control;
    uint32_t ai_volume;
    uint32_t ai_counter;
    uint32_t ai_interrupt_timing;
    uint16_t dsp_control;
    uint16_t dsp_init_code_cycles;
    uint32_t dma_config_source;
    uint32_t dma_source;
    uint16_t dma_blocks;
    uint16_t dma_remaining;
    uint16_t dma_control;
    uint64_t dma_bytes;
    uint64_t dma_block_count;
    int16_t last_left;
    int16_t last_right;
    uint32_t dma_frames;
    uint64_t last_cycles;
    uint64_t tick_remainder;
    uint64_t ais_remainder;
} WiiAudioState;

static WiiAudioState s_audio;
WiiDspMailbox g_wii_dsp_mailbox;

static uint32_t mask_value(uint32_t value, uint32_t size) {
    if (size == 1) return value & 0xFFu;
    if (size == 2) return value & 0xFFFFu;
    return value;
}

bool wii_audio_is_mmio(uint32_t ea) {
    return (ea >= WII_DSP_BASE && ea < WII_DSP_BASE + 0x1000u) ||
           (ea >= WII_AI_BASE && ea < WII_AI_BASE + 0x10u) ||
           (ea >= WII_AI_WII_BASE && ea < WII_AI_WII_BASE + 0x10u);
}

static uint32_t canonical_audio_ea(uint32_t ea) {
    if (ea >= WII_AI_WII_BASE && ea < WII_AI_WII_BASE + 0x10u)
        return ea - (WII_AI_WII_BASE - WII_AI_BASE);
    return ea;
}

void wii_audio_reset(void) {
    memset(&s_audio, 0, sizeof(s_audio));
    g_wii_dsp_mailbox = (WiiDspMailbox){0};
    s_audio.dsp_control = DSP_CTRL_HALT | DSP_CTRL_INIT;
    dsp_hle_reset();
    s_audio.last_cycles = guest_clock_cycles();
}

static bool s_out_ready;

static void open_output(void *arg) {
    (void)arg;
    s_out_ready = audio_out_init();
}

static void close_output(void *arg) {
    (void)arg;
    audio_out_shutdown();
}

bool wii_audio_init(void) {
    wii_audio_reset();
    if (!dsp_worker_start())
        WHBLogPrint("audio: mixing on the guest's core");
    // AX does its own mixing on the core that starts it, which had better not be the guest's.
    dsp_worker_run(open_output, NULL);
    dsp_worker_wait();
    return s_out_ready;
}

void wii_audio_shutdown(void) {
    dsp_worker_wait();
    dsp_worker_run(close_output, NULL);
    dsp_worker_stop();
}

static bool dma_enabled(void) {
    return (s_audio.dma_control & 0x8000u) != 0;
}

static void raise_dma_interrupt(void) {
    s_audio.dsp_control |= DSP_CTRL_AID;
}

static void transfer_dma_block(void) {
    const int16_t *src = wii_mem_range(s_audio.dma_source, WII_AUDIO_DMA_BLOCK_BYTES);
    if (src) {
        const uint8_t *last = (const uint8_t *)(src + (WII_AUDIO_DMA_BLOCK_FRAMES - 1u) * 2u);
        s_audio.last_right = (int16_t)(last[0] << 8 | last[1]);
        s_audio.last_left = (int16_t)(last[2] << 8 | last[3]);
    }
    audio_out_write(src, WII_AUDIO_DMA_BLOCK_FRAMES);
    s_audio.dma_source += WII_AUDIO_DMA_BLOCK_BYTES;
    s_audio.dma_bytes += WII_AUDIO_DMA_BLOCK_BYTES;
    s_audio.dma_block_count++;
}

static void advance_dma(uint32_t frames) {
    s_audio.dma_frames += frames;
    while (s_audio.dma_frames >= WII_AUDIO_DMA_BLOCK_FRAMES) {
        s_audio.dma_frames -= WII_AUDIO_DMA_BLOCK_FRAMES;
        if (!dma_enabled()) {
            audio_out_write(NULL, WII_AUDIO_DMA_BLOCK_FRAMES);
            continue;
        }
        transfer_dma_block();
        if (s_audio.dma_remaining > 0) --s_audio.dma_remaining;
        if (s_audio.dma_remaining == 0) {
            s_audio.dma_source = s_audio.dma_config_source;
            s_audio.dma_remaining = s_audio.dma_blocks;
            raise_dma_interrupt();
        }
    }
}

static void advance_ai_counter(uint32_t frames) {
    if (!(s_audio.ai_control & AI_CTRL_PSTAT)) return;
    uint32_t before = s_audio.ai_counter;
    s_audio.ai_counter += frames;
    if ((s_audio.ai_interrupt_timing - before) <= frames)
        s_audio.ai_control |= AI_CTRL_AIINT;
}

void wii_audio_advance(uint32_t frames) {
    if (frames == 0) return;
    advance_dma(frames);
    advance_ai_counter(frames);
}

static uint32_t dma_rate(void) {
    return (s_audio.ai_control & AI_CTRL_AIDFR) ? 32000u : 48000u;
}

static uint32_t ais_rate(void) {
    return (s_audio.ai_control & AI_CTRL_AISFR) ? 48000u : 32000u;
}

void wii_audio_advance_guest_cycles(uint32_t cycles) {
    if (!(s_audio.dsp_control & DSP_CTRL_INIT_CODE)) return;
    if (cycles >= s_audio.dsp_init_code_cycles) {
        s_audio.dsp_init_code_cycles = 0;
        s_audio.dsp_control &= ~DSP_CTRL_INIT_CODE;
    } else {
        s_audio.dsp_init_code_cycles -= (uint16_t)cycles;
    }
}

void wii_audio_tick(void) {
    uint64_t now = guest_clock_cycles();
    uint64_t elapsed = now - s_audio.last_cycles;
    s_audio.last_cycles = now;
    uint64_t scaled = elapsed * dma_rate() + s_audio.tick_remainder;
    uint32_t frames = (uint32_t)(scaled / GUEST_CLOCK_CPU_HZ);
    s_audio.tick_remainder = scaled % GUEST_CLOCK_CPU_HZ;
    if (frames) advance_dma(frames);

    if (!(s_audio.ai_control & AI_CTRL_PSTAT)) return;
    uint64_t ais_scaled = elapsed * ais_rate() + s_audio.ais_remainder;
    s_audio.ais_remainder = ais_scaled % GUEST_CLOCK_CPU_HZ;
    advance_ai_counter((uint32_t)(ais_scaled / GUEST_CLOCK_CPU_HZ));
}

void wii_audio_send_mails(const uint32_t *mails, uint32_t count) {
    wii_audio_tick();
    for (uint32_t i = 0; i < count; ++i) dsp_hle_cpu_mail(mails[i]);
}

static void write16(uint32_t ea, uint16_t value) {
    switch (ea) {
    case WII_DSP_MAIL_TO_DSP_HI:
        g_wii_dsp_mailbox.to_hi = value;
        return;
    case WII_DSP_MAIL_TO_DSP_LO:
        g_wii_dsp_mailbox.to_lo = value;
        dsp_hle_cpu_mail((uint32_t)g_wii_dsp_mailbox.to_hi << 16 | value);
        g_wii_dsp_mailbox.to_hi &= 0x7FFFu;
        return;
    case WII_DSP_CONTROL:
        if (value & DSP_CTRL_RESET) s_audio.dma_control = 0;
        if (value & DSP_CTRL_AID) s_audio.dsp_control &= ~DSP_CTRL_AID;
        if (value & DSP_CTRL_ARAM) s_audio.dsp_control &= ~DSP_CTRL_ARAM;
        if (value & DSP_CTRL_DSP) s_audio.dsp_control &= ~DSP_CTRL_DSP;
        const bool start_init = (s_audio.dsp_control & DSP_CTRL_INIT) &&
                                !(value & DSP_CTRL_INIT);
        if ((s_audio.dsp_control ^ value) & DSP_CTRL_HALT)
            dsp_hle_set_halted((value & DSP_CTRL_HALT) != 0);
        if (value & DSP_CTRL_RESET)
            dsp_hle_load_ucode(DSP_HLE_UCODE_ROM);
        s_audio.dsp_control = (s_audio.dsp_control &
                               (DSP_CTRL_AID | DSP_CTRL_ARAM | DSP_CTRL_DSP)) |
                              (value & (DSP_CTRL_HALT | DSP_CTRL_AID_MASK | DSP_CTRL_ARAM_MASK |
                                        DSP_CTRL_MASK | DSP_CTRL_INIT));
        if (start_init) {
            s_audio.dsp_control |= DSP_CTRL_INIT_CODE;
            s_audio.dsp_init_code_cycles = DSP_INIT_CODE_CYCLES;
            dsp_hle_load_ucode(DSP_HLE_UCODE_INIT);
        }
        return;
    case WII_DSP_ARAM_DMA_CNT_LO:
        s_audio.dsp_control |= DSP_CTRL_ARAM;
        return;
    case WII_DSP_AUDIO_DMA_START_HI:
        s_audio.dma_config_source = (s_audio.dma_config_source & 0x0000FFFFu) |
                                    ((uint32_t)(value & 0x1FFFu) << 16);
        return;
    case WII_DSP_AUDIO_DMA_START_LO:
        s_audio.dma_config_source = (s_audio.dma_config_source & 0x1FFF0000u) |
                                    (value & 0xFFE0u);
        return;
    case WII_DSP_AUDIO_DMA_BLOCKS:
        return;
    case WII_DSP_AUDIO_DMA_CONTROL: {
        bool was_enabled = dma_enabled();
        s_audio.dma_control = value;
        s_audio.dma_blocks = value & 0x7FFFu;
        if (!was_enabled && dma_enabled()) {
            s_audio.dma_source = s_audio.dma_config_source;
            s_audio.dma_remaining = s_audio.dma_blocks;
            raise_dma_interrupt();
        }
        return;
    }
    default:
        return;
    }
}

static void write32(uint32_t ea, uint32_t value) {
    switch (ea) {
    case WII_AI_CONTROL:
        if (((value & AI_CTRL_PSTAT) && !(s_audio.ai_control & AI_CTRL_PSTAT)) ||
            (value & AI_CTRL_SCRESET))
            s_audio.ais_remainder = 0;
        if (value & AI_CTRL_AIINT) s_audio.ai_control &= ~AI_CTRL_AIINT;
        s_audio.ai_control = (s_audio.ai_control & AI_CTRL_AIINT) |
                             (value & (AI_CTRL_PSTAT | AI_CTRL_AISFR | AI_CTRL_AIINTMSK |
                                       AI_CTRL_AIINTVLD | AI_CTRL_AIDFR));
        audio_out_set_rate(dma_rate());
        if (value & AI_CTRL_SCRESET) s_audio.ai_counter = 0;
        return;
    case WII_AI_VOLUME:
        s_audio.ai_volume = value;
        return;
    case WII_AI_SAMPLE_COUNTER:
        s_audio.ai_counter = value;
        return;
    case WII_AI_INTERRUPT_TIMING:
        s_audio.ai_interrupt_timing = value;
        return;
    default:
        return;
    }
}

void wii_audio_write(uint32_t ea, uint32_t value, uint32_t size) {
    wii_audio_tick();
    ea = canonical_audio_ea(ea);
    value = mask_value(value, size);
    if (size == 4 && ea >= WII_DSP_BASE && ea < WII_DSP_BASE + 0x1000u) {
        write16(ea, (uint16_t)(value >> 16));
        write16(ea + 2u, (uint16_t)value);
    } else if (size == 2) {
        write16(ea, (uint16_t)value);
    } else if (size == 4) {
        write32(ea, value);
    }
}

static uint16_t read16(uint32_t ea) {
    uint32_t value = 0;
    switch (ea) {
    case WII_DSP_MAIL_TO_DSP_HI: value = g_wii_dsp_mailbox.to_hi; break;
    case WII_DSP_MAIL_TO_DSP_LO: value = g_wii_dsp_mailbox.to_lo; break;
    case WII_DSP_MAIL_FROM_DSP_HI: value = dsp_hle_read_mail_hi(); break;
    case WII_DSP_MAIL_FROM_DSP_LO: value = dsp_hle_read_mail_lo(); break;
    case WII_DSP_CONTROL: value = s_audio.dsp_control; break;
    case WII_DSP_AUDIO_DMA_START_HI: value = s_audio.dma_config_source >> 16; break;
    case WII_DSP_AUDIO_DMA_START_LO: value = s_audio.dma_config_source & 0xFFFFu; break;
    case WII_DSP_AUDIO_DMA_BLOCKS: value = s_audio.dma_blocks; break;
    case WII_DSP_AUDIO_DMA_CONTROL: value = s_audio.dma_control; break;
    case WII_DSP_AUDIO_DMA_REMAINING:
        value = s_audio.dma_remaining ? s_audio.dma_remaining - 1u : 0;
        break;
    default: break;
    }
    return (uint16_t)value;
}

uint32_t wii_audio_read(uint32_t ea, uint32_t size) {
    wii_audio_tick();
    ea = canonical_audio_ea(ea);
    if (size == 4 && ea >= WII_DSP_BASE && ea < WII_DSP_BASE + 0x1000u)
        return (uint32_t)read16(ea) << 16 | read16(ea + 2u);
    if (size == 2)
        return read16(ea);

    uint32_t value = 0;
    switch (ea) {
    case WII_AI_CONTROL: value = s_audio.ai_control; break;
    case WII_AI_VOLUME: value = s_audio.ai_volume; break;
    case WII_AI_SAMPLE_COUNTER: value = s_audio.ai_counter; break;
    case WII_AI_INTERRUPT_TIMING: value = s_audio.ai_interrupt_timing; break;
    default: break;
    }
    return mask_value(value, size);
}

bool wii_audio_ai_irq_pending(void) {
    return (s_audio.ai_control & (AI_CTRL_AIINT | AI_CTRL_AIINTMSK)) ==
           (AI_CTRL_AIINT | AI_CTRL_AIINTMSK);
}

void wii_audio_raise_dsp_interrupt(void) {
    s_audio.dsp_control |= DSP_CTRL_DSP;
}

bool wii_audio_dsp_irq_pending(void) {
    const uint16_t active = DSP_CTRL_AID | DSP_CTRL_ARAM | DSP_CTRL_DSP;
    return ((s_audio.dsp_control >> 1u) & s_audio.dsp_control & active) != 0;
}

WiiAudioStats wii_audio_stats(void) {
    return (WiiAudioStats){
        .dma_blocks = s_audio.dma_block_count,
        .dma_bytes = s_audio.dma_bytes,
        .sample_counter = s_audio.ai_counter,
        .last_left = s_audio.last_left,
        .last_right = s_audio.last_right,
    };
}

bool wii_audio_selftest(void) {
    const uint8_t source[WII_AUDIO_DMA_BLOCK_BYTES] = {
        0x12, 0x34, 0xFF, 0xFE, 0x12, 0x34, 0xFF, 0xFE,
        0x12, 0x34, 0xFF, 0xFE, 0x12, 0x34, 0xFF, 0xFE,
        0x12, 0x34, 0xFF, 0xFE, 0x12, 0x34, 0xFF, 0xFE,
        0x12, 0x34, 0xFF, 0xFE, 0x12, 0x34, 0xFF, 0xFE,
    };
    wii_audio_reset();
    wii_mem_write(0x00001000u, source, sizeof(source));
    wii_audio_write(WII_DSP_AUDIO_DMA_START_HI, 0, 2);
    wii_audio_write(WII_DSP_AUDIO_DMA_START_LO, 0x1000, 2);
    wii_audio_write(WII_DSP_AUDIO_DMA_CONTROL, 0x8001, 2);
    wii_audio_write(WII_AI_INTERRUPT_TIMING, 8, 4);
    wii_audio_write(WII_AI_CONTROL, AI_CTRL_PSTAT | AI_CTRL_AIINTMSK, 4);
    s_audio.dma_source = s_audio.dma_config_source;
    s_audio.dma_remaining = s_audio.dma_blocks;
    s_audio.dma_bytes = 0;
    s_audio.dma_block_count = 0;
    s_audio.ai_counter = 0;
    s_audio.ai_control &= ~AI_CTRL_AIINT;
    s_audio.dsp_control &= ~DSP_CTRL_AID;
    s_audio.last_cycles = guest_clock_cycles();
    s_audio.tick_remainder = 0;
    wii_audio_advance(WII_AUDIO_DMA_BLOCK_FRAMES);

    WiiAudioStats stats = wii_audio_stats();
    const uint32_t ai_control = wii_audio_read(WII_AI_CONTROL, 4);
    const uint16_t dsp_control = (uint16_t)wii_audio_read(WII_DSP_CONTROL, 2);
    const uint16_t dma_remaining = (uint16_t)wii_audio_read(WII_DSP_AUDIO_DMA_REMAINING, 2);
    const bool initial_dma = stats.dma_blocks == 1 &&
                             stats.dma_bytes == WII_AUDIO_DMA_BLOCK_BYTES &&
                             stats.last_right == 0x1234 && stats.last_left == -2 &&
                             stats.sample_counter == 8;
    bool ok = initial_dma && (ai_control & AI_CTRL_AIINT) != 0 &&
              (dsp_control & DSP_CTRL_AID) != 0 && wii_audio_ai_irq_pending() &&
              !wii_audio_dsp_irq_pending() && dma_remaining == 0;
    wii_audio_write(WII_DSP_CONTROL, DSP_CTRL_AID_MASK, 2);
    const bool dsp_masked = wii_audio_dsp_irq_pending();
    ok &= dsp_masked;
    wii_audio_write(WII_DSP_CONTROL, DSP_CTRL_AID | DSP_CTRL_AID_MASK, 2);
    const bool dsp_cleared = !wii_audio_dsp_irq_pending();
    ok &= dsp_cleared;
    const uint16_t mail_before_aram = dsp_hle_read_mail_hi();
    wii_audio_write(WII_DSP_ARAM_DMA_CNT_LO, 0x20, 2);
    const bool aram = (wii_audio_read(WII_DSP_CONTROL, 2) & DSP_CTRL_ARAM) != 0 &&
                      wii_audio_read(WII_DSP_MAIL_FROM_DSP_HI, 2) == mail_before_aram;
    ok &= aram;
    wii_audio_write(WII_DSP_MAIL_TO_DSP_HI, 0x8123u, 2);
    wii_audio_write(WII_DSP_MAIL_TO_DSP_LO, 0x4567u, 2);
    const bool mail = wii_audio_read(WII_DSP_MAIL_TO_DSP_HI, 2) == 0x0123u &&
                      wii_audio_read(WII_DSP_MAIL_TO_DSP_LO, 2) == 0x4567u;
    ok &= mail;
    wii_audio_reset();
    wii_audio_write(WII_DSP_CONTROL, 0, 2);
    const bool dsp_init = (wii_audio_read(WII_DSP_CONTROL, 2) & DSP_CTRL_INIT_CODE) != 0 &&
                          wii_audio_read(WII_DSP_MAIL_FROM_DSP_HI, 2) == 0x8054u &&
                          wii_audio_read(WII_DSP_MAIL_FROM_DSP_LO, 2) == 0x4348u &&
                          wii_audio_read(WII_DSP_MAIL_FROM_DSP_HI, 2) == 0x0054u;
    ok &= dsp_init;
    wii_audio_advance_guest_cycles(DSP_INIT_CODE_CYCLES);
    const bool dsp_ready = (wii_audio_read(WII_DSP_CONTROL, 2) & DSP_CTRL_INIT_CODE) == 0;
    ok &= dsp_ready;
    wii_audio_write(WII_AI_CONTROL, 0, 4);
    wii_audio_write(WII_AI_WII_BASE + 8u, 0x12345678u, 4);
    const bool ai_alias = wii_audio_is_mmio(WII_AI_WII_BASE) &&
                          wii_audio_read(WII_AI_SAMPLE_COUNTER, 4) == 0x12345678u;
    ok &= ai_alias;
    wii_audio_reset();
    wii_audio_write(WII_AI_CONTROL, AI_CTRL_PSTAT | AI_CTRL_SCRESET, 4);
    guest_clock_advance(GUEST_CLOCK_CPU_HZ / 1000u);
    const uint32_t ais_32k = wii_audio_read(WII_AI_SAMPLE_COUNTER, 4);
    wii_audio_write(WII_AI_CONTROL, AI_CTRL_PSTAT | AI_CTRL_AISFR | AI_CTRL_SCRESET, 4);
    guest_clock_advance(GUEST_CLOCK_CPU_HZ / 1000u);
    const uint32_t ais_48k = wii_audio_read(WII_AI_SAMPLE_COUNTER, 4);
    const bool ais_rate_ok = ais_32k == 32u && ais_48k == 48u;
    ok &= ais_rate_ok;

    wii_audio_reset();
    wii_audio_write(WII_DSP_AUDIO_DMA_CONTROL, 0x8004, 2);
    wii_audio_write(WII_AI_CONTROL, AI_CTRL_AIDFR, 4);
    for (uint32_t i = 0; i < 100u; ++i) {
        guest_clock_advance(GUEST_CLOCK_CPU_HZ / 100000u);
        wii_audio_read(WII_DSP_CONTROL, 2);
    }
    const uint32_t blocks_32k = (uint32_t)wii_audio_stats().dma_blocks;
    wii_audio_write(WII_AI_CONTROL, 0, 4);
    guest_clock_advance(GUEST_CLOCK_CPU_HZ / 1000u);
    wii_audio_read(WII_DSP_CONTROL, 2);
    const uint32_t blocks_48k = (uint32_t)wii_audio_stats().dma_blocks - blocks_32k;
    ok &= blocks_32k >= 3u && blocks_32k <= 4u && blocks_48k >= 6u && blocks_48k <= 7u;
    if (!ok)
        WHBLogPrintf("audio: selftest dma=%d ai=%08X dsp=%04X rem=%u masked=%d cleared=%d aram=%d mail=%d init=%d ready=%d alias=%d ais32=%u ais48=%u dma32=%u dma48=%u",
                     initial_dma, ai_control, dsp_control, dma_remaining, dsp_masked,
                     dsp_cleared, aram, mail, dsp_init, dsp_ready, ai_alias, ais_32k, ais_48k,
                     blocks_32k, blocks_48k);
    wii_audio_reset();
    return ok;
}
