// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio/dsp_hle.h"

#include "audio/ax_mixer.h"
#include "audio/dsp_worker.h"
#include "audio/wii_audio.h"
#include "audio/zelda_mixer.h"
#include "mem/wii_memory.h"

#include <whb/log.h>

#include <string.h>

// Shared task mails
#define DSP_INIT         0xDCD10000u
#define DSP_RESUME       0xDCD10001u
#define DSP_YIELD        0xDCD10002u
#define DSP_SYNC         0xDCD10004u
#define DSP_FRAME_END    0xDCD10005u
#define TASK_MAIL_MASK   0xFFFF0000u
#define TASK_MAIL_TO_DSP 0xCDD10000u
#define MAIL_RESUME      0xCDD10000u
#define MAIL_NEW_UCODE   0xCDD10001u
#define MAIL_RESET       0xCDD10002u
#define MAIL_CONTINUE    0xCDD10003u

#define AX_LIST_MAIL     0xBABE0000u

#define ROM_READY_MAIL   0x8071FEEDu
#define INIT_READY_MAIL  0x80544348u

#define MAIL_QUEUE_CAP   64u

// Mails the DSP posted to CPU.
typedef struct {
    uint32_t mail;
    bool     irq;
} QueuedMail;

static QueuedMail s_mail[MAIL_QUEUE_CAP];
static uint32_t   s_mail_head;
static uint32_t   s_mail_count;
static uint32_t   s_last_mail;
static bool       s_halted;

typedef enum {
    UCODE_KIND_ROM,
    UCODE_KIND_INIT,
    UCODE_KIND_ZELDA,
    UCODE_KIND_AX,
    UCODE_KIND_UNSUPPORTED,
} UcodeKind;

typedef struct {
    uint32_t next_parameter;
    uint32_t ram_address;
    uint16_t length;
    uint16_t imem_address;
    uint16_t dmem_length;
} RomState;

typedef enum {
    ZELDA_WAITING,
    ZELDA_RENDERING,
    ZELDA_WRITING_CMD,
    ZELDA_HALTED,
} ZeldaMailState;

#define ZELDA_CMD_BUFFER_WORDS 64u

typedef struct {
    ZeldaMailState state;
    uint32_t expected_cmd_mails;
    uint32_t sync_max_voice_id;
    uint16_t sync_voice_skip_flags[256];
    uint32_t cmd_buffer[ZELDA_CMD_BUFFER_WORDS];
    uint32_t read_offset;
    uint32_t write_offset;
    uint32_t pending_commands;
    bool     cmd_can_execute;
    uint32_t requested_frames;
    uint16_t voices_per_frame;
    uint32_t curr_frame;
    uint32_t curr_voice;
    bool     mixing;
} ZeldaState;

typedef enum {
    AX_WAITING_LIST,
    AX_WAITING_ADDRESS,
    AX_WAITING_TASK,
} AxMailState;

typedef struct {
    AxMailState state;
    uint16_t list_words;
    bool     mixing;
} AxState;

typedef struct {
    UcodeKind kind;
    uint32_t  crc;
    // Ucode-replacements are announced with MAIL_NEW_UCODE.
    bool      upload_in_progress;
    uint32_t  upload_step;
    uint32_t  upload_iram_mram_addr;
    uint16_t  upload_iram_size;
    bool      needs_resume_mail;
    union {
        RomState   rom;
        ZeldaState zelda;
        AxState    ax;
    } u;
} Ucode;

static Ucode s_ucode;
static Ucode s_last_ucode;
static bool  s_have_last_ucode;

static ZeldaMixer s_mixer;
static struct {
    uint32_t first;
    uint32_t end;
    bool     last;
    uint16_t skip_flags[256];
} s_mix_job;

static AxMixer s_ax;
static struct {
    uint32_t list_ea;
    uint32_t words;
    uint32_t frames;
} s_ax_job;

static void push_mail(uint32_t mail, bool interrupt) {
    if (interrupt) {
        if (s_mail_count == 0)
            wii_audio_raise_dsp_interrupt();
        else
            s_mail[s_mail_head].irq = true;
    }
    if (s_mail_count == MAIL_QUEUE_CAP) {
        WHBLogPrintf("dsp: mail queue full: dropping %08X", mail);
        return;
    }
    s_mail[(s_mail_head + s_mail_count) % MAIL_QUEUE_CAP] = (QueuedMail){mail, false};
    ++s_mail_count;
}

static void clear_pending_mail(void) {
    s_mail_head = 0;
    s_mail_count = 0;
}

uint16_t dsp_hle_read_mail_hi(void) {
    if (!s_halted && s_mail_count)
        s_last_mail = s_mail[s_mail_head].mail;
    return (uint16_t)(s_last_mail >> 16);
}

uint16_t dsp_hle_read_mail_lo(void) {
    if (!s_halted && s_mail_count) {
        const QueuedMail front = s_mail[s_mail_head];
        s_last_mail = front.mail;
        s_mail_head = (s_mail_head + 1u) % MAIL_QUEUE_CAP;
        --s_mail_count;
        if (front.irq)
            wii_audio_raise_dsp_interrupt();
    }
    const uint16_t low = (uint16_t)s_last_mail;
    s_last_mail &= 0x7FFFFFFFu;
    return low;
}

void dsp_hle_set_halted(bool halted) { s_halted = halted; }

uint32_t dsp_hle_ector_crc(const uint8_t *data, uint32_t len) {
    uint32_t crc = 0;
    for (uint32_t i = 0; i < len; ++i) {
        crc ^= data[i];
        crc = (crc << 3) | (crc >> 29);
    }
    return crc;
}

static UcodeKind ucode_kind(uint32_t crc) {
    switch (crc) {
    case DSP_HLE_UCODE_ROM:  return UCODE_KIND_ROM;
    case DSP_HLE_UCODE_INIT: return UCODE_KIND_INIT;
    // Wii revisions of the Zelda ucode without ARAM.
    // (Twilight Princess, Super Mario Galaxy 1/2, and Pikmin 1/2.
    case 0x6C3F6F94u:
    case 0xD643001Fu:
    case 0xB7EB9A9Cu:
    case 0xEAEB38CCu:
        return UCODE_KIND_ZELDA;
    default:
        return ax_mixer_knows(crc) ? UCODE_KIND_AX : UCODE_KIND_UNSUPPORTED;
    }
}

static const char *ucode_name(UcodeKind kind) {
    switch (kind) {
    case UCODE_KIND_ROM:   return "rom";
    case UCODE_KIND_INIT:  return "init";
    case UCODE_KIND_ZELDA: return "zelda";
    case UCODE_KIND_AX:    return "ax";
    default:               return "unsupported";
    }
}

static void initialize_ucode(Ucode *uc) {
    switch (uc->kind) {
    case UCODE_KIND_ROM:
        push_mail(ROM_READY_MAIL, false);
        break;
    case UCODE_KIND_INIT:
        push_mail(INIT_READY_MAIL, false);
        break;
    case UCODE_KIND_ZELDA:
        uc->u.zelda.cmd_can_execute = true;
        zelda_mixer_reset(&s_mixer);
        push_mail(DSP_INIT, true);
        push_mail(0xF3551111u, false);
        break;
    case UCODE_KIND_AX:
        ax_mixer_reset(&s_ax, uc->crc);
        push_mail(DSP_INIT, true);
        break;
    case UCODE_KIND_UNSUPPORTED:
        // TODO: GameCube AX and homebrew ucodes
        break;
    }
}

static void make_ucode(Ucode *uc, uint32_t crc) {
    memset(uc, 0, sizeof *uc);
    uc->crc = crc;
    uc->kind = ucode_kind(crc);
}

void dsp_hle_load_ucode(uint32_t crc) {
    dsp_worker_wait();
    clear_pending_mail();
    make_ucode(&s_ucode, crc);
    WHBLogPrintf("dsp: ucode %08X (%s)", crc, ucode_name(s_ucode.kind));
    initialize_ucode(&s_ucode);
}

// ucodes keep state post handoff so it can resume later without reinitialisation.
static void swap_ucode(uint32_t crc) {
    dsp_worker_wait();
    clear_pending_mail();
    if (s_have_last_ucode && s_last_ucode.crc == crc) {
        s_ucode = s_last_ucode;
        s_have_last_ucode = false;
        WHBLogPrintf("dsp: resume ucode %08X (%s)", crc, ucode_name(s_ucode.kind));
        return;
    }
    if (!s_have_last_ucode) {
        s_last_ucode = s_ucode;
        s_have_last_ucode = true;
    }
    make_ucode(&s_ucode, crc);
    WHBLogPrintf("dsp: switch ucode %08X (%s)", crc, ucode_name(s_ucode.kind));
    initialize_ucode(&s_ucode);
}

static uint32_t crc_of_guest_range(uint32_t ea, uint32_t len) {
    const uint8_t *p = (const uint8_t *)wii_mem_range(ea, len);
    if (!p) {
        WHBLogPrintf("dsp: ucode image %08X+%X is outside guest RAM", ea, len);
        return 0xFFFFFFFFu;
    }
    return dsp_hle_ector_crc(p, len);
}

static void prepare_boot_ucode(Ucode *uc, uint32_t mail) {
    switch (uc->upload_step) {
    case 3: uc->upload_iram_mram_addr = mail; break;
    case 4: uc->upload_iram_size = (uint16_t)mail; break;
    default: break;
    }
    if (++uc->upload_step < 10u)
        return;
    uc->upload_step = 0;
    uc->upload_in_progress = false;
    uc->needs_resume_mail = true;
    swap_ucode(crc_of_guest_range(uc->upload_iram_mram_addr, uc->upload_iram_size));
}

static void rom_mail(RomState *rom, uint32_t mail) {
    if (rom->next_parameter == 0) {
        if ((mail & 0xFFFF0000u) != 0x80F30000u)
            push_mail(0xFEEE0000u | (mail & 0xFFFFu), false);
        else
            rom->next_parameter = mail;
        return;
    }

    switch (rom->next_parameter) {
    case 0x80F3A001u: rom->ram_address = mail; break;
    case 0x80F3A002u: rom->length = (uint16_t)mail; break;
    case 0x80F3B002u: rom->dmem_length = (uint16_t)mail; break;
    case 0x80F3C002u: rom->imem_address = (uint16_t)mail; break;
    case 0x80F3D001u: {
        const uint32_t crc = crc_of_guest_range(rom->ram_address, rom->length);
        WHBLogPrintf("dsp: rom boot src=%08X len=%04X imem=%04X dmem=%04X pc=%04X",
                     rom->ram_address, rom->length, rom->imem_address, rom->dmem_length,
                     mail & 0xFFFFu);
        dsp_hle_load_ucode(crc);
        return;
    }
    default: break;
    }
    rom->next_parameter = 0;
}

static void zelda_write32(ZeldaState *z, uint32_t value) {
    z->cmd_buffer[z->write_offset] = value;
    z->write_offset = (z->write_offset + 1u) % ZELDA_CMD_BUFFER_WORDS;
}

static uint32_t zelda_read32(ZeldaState *z) {
    if (z->read_offset == z->write_offset)
        return 0;
    const uint32_t value = z->cmd_buffer[z->read_offset];
    z->read_offset = (z->read_offset + 1u) % ZELDA_CMD_BUFFER_WORDS;
    return value;
}

static bool zelda_rendering(const ZeldaState *z) {
    return z->curr_frame != z->requested_frames;
}

static void zelda_ack(uint16_t sync, bool done_rendering) {
    push_mail(done_rendering ? DSP_FRAME_END : DSP_SYNC, true);
    if (!done_rendering)
        push_mail(0xF3550000u | sync, false);
}

static void mix_job(void *arg) {
    (void)arg;
    if (s_mix_job.first == 0)
        zelda_mixer_begin_frame(&s_mixer);
    for (uint32_t v = s_mix_job.first; v < s_mix_job.end; ++v) {
        if (s_mix_job.skip_flags[v >> 4] & (0x8000u >> (v & 0xFu)))
            zelda_mixer_add_voice(&s_mixer, v);
    }
    if (s_mix_job.last)
        zelda_mixer_end_frame(&s_mixer);
}

static void zelda_render(ZeldaState *z) {
    const uint32_t max_voices = (uint32_t)(sizeof z->sync_voice_skip_flags /
                                           sizeof z->sync_voice_skip_flags[0]) << 4;
    const uint32_t voices = z->voices_per_frame < max_voices ? z->voices_per_frame : max_voices;

    while (zelda_rendering(z)) {
        if (z->mixing) {
            if (dsp_worker_busy())
                return;
            z->mixing = false;
            if (s_mix_job.last) {
                zelda_ack((uint16_t)(0xFF00u | z->curr_frame), false);
                z->curr_voice = 0;
                z->sync_max_voice_id = 0;
                if (++z->curr_frame == z->requested_frames) {
                    zelda_ack(0, true);
                    z->cmd_can_execute = false;
                    return;
                }
            }
        }

        // The CPU releases voices to the ucode in groups of sixteen.
        const uint32_t end = voices < z->sync_max_voice_id ? voices : z->sync_max_voice_id;
        if (z->curr_voice >= end && voices)
            return;
        s_mix_job.first = z->curr_voice;
        s_mix_job.end = end;
        s_mix_job.last = end == voices;
        memcpy(s_mix_job.skip_flags, z->sync_voice_skip_flags, sizeof s_mix_job.skip_flags);
        z->curr_voice = end;
        z->mixing = true;
        dsp_worker_run(mix_job, NULL);
    }
}

static void zelda_run_commands(ZeldaState *z) {
    if (zelda_rendering(z) || !z->cmd_can_execute)
        return;

    while (z->pending_commands) {
        const uint32_t cmd_mail = zelda_read32(z);
        if (!(cmd_mail & 0x80000000u))
            continue;
        const uint32_t command = (cmd_mail >> 24) & 0x7Fu;
        const uint16_t sync = (uint16_t)(cmd_mail >> 16);
        --z->pending_commands;

        switch (command) {
        case 0x00: case 0x03: case 0x0A: case 0x0B: case 0x0C: case 0x0F:
            zelda_ack(sync, false);
            break;
        case 0x01: {
            z->voices_per_frame = (uint16_t)cmd_mail;
            const uint32_t vpb_base = zelda_read32(z);
            const uint32_t tables = zelda_read32(z);
            const uint32_t afc_coeffs = zelda_read32(z);
            zelda_mixer_setup(&s_mixer, vpb_base, tables, afc_coeffs, zelda_read32(z));
            zelda_ack(sync, false);
            break;
        }
        case 0x02:
            z->requested_frames = (cmd_mail >> 16) & 0xFFu;
            s_mixer.volume = (uint16_t)cmd_mail;
            s_mixer.out_left = zelda_read32(z);
            s_mixer.out_right = zelda_read32(z);
            zelda_read32(z);
            zelda_read32(z);
            z->curr_frame = 0;
            z->curr_voice = 0;
            zelda_render(z);
            return;
        case 0x0D:
            zelda_read32(z);
            zelda_ack(sync, false);
            break;
        case 0x0E:
            s_mixer.aram_base = zelda_read32(z);
            zelda_ack(sync, false);
            break;
        default:
            WHBLogPrintf("dsp: zelda command %02X halts the ucode", command);
            z->state = ZELDA_HALTED;
            return;
        }
    }
}

static void zelda_mail(Ucode *uc, uint32_t mail) {
    ZeldaState *z = &uc->u.zelda;
    switch (z->state) {
    case ZELDA_WAITING:
        if (mail & 0x80000000u) {
            mail = TASK_MAIL_TO_DSP | (mail & ~TASK_MAIL_MASK);
            switch (mail) {
            case MAIL_NEW_UCODE:
                z->cmd_can_execute = true;
                zelda_run_commands(z);
                uc->upload_in_progress = true;
                break;
            case MAIL_RESET:
                z->state = ZELDA_HALTED;
                dsp_hle_load_ucode(DSP_HLE_UCODE_ROM);
                break;
            case MAIL_CONTINUE:
                z->cmd_can_execute = true;
                zelda_run_commands(z);
                break;
            default:
                z->state = ZELDA_HALTED;
                break;
            }
        } else if (!(mail & 0xFFFFu)) {
            z->state = zelda_rendering(z) ? ZELDA_RENDERING : ZELDA_HALTED;
        } else {
            z->state = ZELDA_WRITING_CMD;
            z->expected_cmd_mails = mail & 0xFFFFu;
        }
        break;
    case ZELDA_RENDERING:
        z->sync_max_voice_id = (((mail >> 16) & 0xFu) + 1u) << 4;
        z->sync_voice_skip_flags[(mail >> 16) & 0xFFu] = (uint16_t)mail;
        zelda_render(z);
        z->state = ZELDA_WAITING;
        break;
    case ZELDA_WRITING_CMD:
        zelda_write32(z, mail);
        if (--z->expected_cmd_mails == 0) {
            ++z->pending_commands;
            z->state = ZELDA_WAITING;
            zelda_run_commands(z);
        }
        break;
    case ZELDA_HALTED:
        break;
    }
}

static void ax_job(void *arg) {
    (void)arg;
    s_ax_job.frames = ax_mixer_run(&s_ax, s_ax_job.list_ea, s_ax_job.words);
}

// The CPU reuses its command list and voices once it is told that they are done.
static void ax_update(AxState *ax) {
    if (!ax->mixing || dsp_worker_busy())
        return;
    ax->mixing = false;
    for (uint32_t i = 0; i < s_ax_job.frames; ++i)
        push_mail(DSP_SYNC, true);
    push_mail(DSP_YIELD, true);
}

static void ax_mail(Ucode *uc, uint32_t mail) {
    AxState *ax = &uc->u.ax;
    switch (ax->state) {
    case AX_WAITING_LIST:
        if ((mail & TASK_MAIL_MASK) != AX_LIST_MAIL) {
            WHBLogPrintf("dsp: ax expected a command list, got %08X", mail);
            break;
        }
        ax->list_words = (uint16_t)mail;
        ax->state = AX_WAITING_ADDRESS;
        break;
    case AX_WAITING_ADDRESS:
        dsp_worker_wait();
        s_ax_job.list_ea = mail;
        s_ax_job.words = ax->list_words;
        ax->mixing = true;
        ax->state = AX_WAITING_TASK;
        dsp_worker_run(ax_job, NULL);
        break;
    case AX_WAITING_TASK:
        switch (TASK_MAIL_TO_DSP | (mail & ~TASK_MAIL_MASK)) {
        case MAIL_RESUME:
            push_mail(DSP_RESUME, true);
            ax->state = AX_WAITING_LIST;
            break;
        case MAIL_NEW_UCODE:
            uc->upload_in_progress = true;
            ax->state = AX_WAITING_LIST;
            break;
        case MAIL_RESET:
            dsp_hle_load_ucode(DSP_HLE_UCODE_ROM);
            break;
        case MAIL_CONTINUE:
            ax->state = AX_WAITING_LIST;
            break;
        default:
            break;
        }
        break;
    }
}

void dsp_hle_cpu_mail(uint32_t mail) {
    if (s_ucode.upload_in_progress) {
        prepare_boot_ucode(&s_ucode, mail);
        return;
    }
    switch (s_ucode.kind) {
    case UCODE_KIND_ROM:   rom_mail(&s_ucode.u.rom, mail); break;
    case UCODE_KIND_ZELDA: zelda_mail(&s_ucode, mail); break;
    case UCODE_KIND_AX:    ax_mail(&s_ucode, mail); break;
    default: break;
    }
}

void dsp_hle_update(void) {
    if (s_ucode.kind == UCODE_KIND_ZELDA)
        zelda_render(&s_ucode.u.zelda);
    else if (s_ucode.kind == UCODE_KIND_AX)
        ax_update(&s_ucode.u.ax);
    else
        return;
    if (s_ucode.needs_resume_mail) {
        s_ucode.needs_resume_mail = false;
        push_mail(DSP_RESUME, true);
    }
}

uint32_t dsp_hle_current_ucode(void) { return s_ucode.crc; }

void dsp_hle_reset(void) {
    dsp_worker_wait();
    clear_pending_mail();
    s_last_mail = 0;
    s_halted = true;
    s_have_last_ucode = false;
    make_ucode(&s_ucode, DSP_HLE_UCODE_ROM);
    initialize_ucode(&s_ucode);
}

static bool expect_mail(uint32_t want) {
    const uint32_t hi = dsp_hle_read_mail_hi();
    const uint32_t lo = dsp_hle_read_mail_lo();
    const uint32_t got = (hi << 16) | lo;
    if (got != want)
        WHBLogPrintf("dsp: selftest mail %08X, want %08X", got, want);
    return got == want;
}

bool dsp_hle_selftest(void) {
    static const uint8_t image[] = {0x12, 0x34, 0x56, 0x78};
    bool ok = zelda_mixer_selftest() && ax_mixer_selftest();
    ok &= dsp_hle_ector_crc(image, sizeof image) == 0x00015E40u;

    dsp_hle_reset();
    ok &= dsp_hle_read_mail_hi() == 0;
    dsp_hle_set_halted(false);
    ok &= expect_mail(ROM_READY_MAIL);
    ok &= (dsp_hle_read_mail_hi() & 0x8000u) == 0;

    // Boot a fake ucode through the ROM protocol
    wii_mem_write(0x00002000u, image, sizeof image);
    dsp_hle_cpu_mail(0x80F3A001u); dsp_hle_cpu_mail(0x00002000u);
    dsp_hle_cpu_mail(0x80F3A002u); dsp_hle_cpu_mail(sizeof image);
    dsp_hle_cpu_mail(0x80F3D001u); dsp_hle_cpu_mail(0x00000010u);
    ok &= dsp_hle_current_ucode() == 0x00015E40u;

    // Zelda
    dsp_hle_load_ucode(0xD643001Fu);
    ok &= expect_mail(DSP_INIT) && expect_mail(0xF3551111u);
    dsp_hle_cpu_mail(0x00000005u);
    dsp_hle_cpu_mail(0x81230010u);
    for (uint32_t i = 0; i < 4u; ++i)
        dsp_hle_cpu_mail(0);
    ok &= expect_mail(DSP_SYNC) && expect_mail(0xF3558123u);

    dsp_hle_cpu_mail(0x00000005u);
    dsp_hle_cpu_mail(0x82010000u);
    wii_write_u32(0x00002000u, 0xFFFFFFFFu);
    dsp_hle_cpu_mail(0x00002000u);
    dsp_hle_cpu_mail(0x00002100u);
    dsp_hle_cpu_mail(0);
    dsp_hle_cpu_mail(0);
    dsp_hle_cpu_mail(0x00000000u);
    dsp_hle_cpu_mail(0x0000FFFFu);
    ok &= expect_mail(DSP_SYNC) && expect_mail(0xF355FF00u) && expect_mail(DSP_FRAME_END);
    ok &= wii_read_u32(0x00002000u) == 0;

    // AX
    dsp_hle_load_ucode(0xADBC06BDu);
    ok &= expect_mail(DSP_INIT);
    wii_write_u16(0x00002000u, 0x000Eu);
    dsp_hle_cpu_mail(AX_LIST_MAIL | 1u);
    dsp_hle_cpu_mail(0x00002000u);
    dsp_worker_wait();
    dsp_hle_update();
    ok &= expect_mail(DSP_YIELD);
    dsp_hle_cpu_mail(MAIL_CONTINUE);
    ok &= s_ucode.u.ax.state == AX_WAITING_LIST;

    if (!ok)
        WHBLogPrint("dsp: selftest failed");
    dsp_hle_reset();
    return ok;
}
