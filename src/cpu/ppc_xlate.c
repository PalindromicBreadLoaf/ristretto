// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "cpu/ppc_xlate.h"

#include "audio/dsp_hle.h"
#include "audio/wii_audio.h"
#include "cpu/guest_clock.h"
#include "cpu/ppc_decode.h"
#include "ios/ios_ipc.h"
#include "mem/wii_dirty.h"
#include "mem/wii_memory.h"
#include "mem/wii_mmio.h"

#include <coreinit/cache.h>
#include <coreinit/codegen.h>
#include <coreinit/exception.h>
#include <coreinit/memorymap.h>
#include <coreinit/semaphore.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <whb/log.h>

#include <malloc.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// Generated code keeps every guest register in the host register of the same
// number except for the ones below.
#define R_CYCLES  2u
#define R_CTX     13u
#define SCRATCH0  14u
#define SCRATCHES 4u
#define CR_HOST   4u
#define CR_HOST_MASK 0x0000F000u

#define PPC_EXTERNAL_VECTOR      0x80000500u
#define PPC_PROGRAM_VECTOR       0x80000700u
#define PPC_FP_VECTOR            0x80000800u
#define PPC_DECREMENTER_VECTOR   0x80000900u
#define PPC_SYSCALL_VECTOR       0x80000C00u
#define VECTORS_END              0x00003000u

#define SPR_XER  1u
#define SPR_LR   8u
#define SPR_CTR  9u
#define SPR_UGQR0 896u  // Espresso's user-mode view of GQR0-7

typedef enum {
    EXIT_DISPATCH = 1,  // continue at pc
    EXIT_LINK,          // continue at pc and patch the branch that got here
    EXIT_INTERP,        // interpret the instruction at pc and resume in place
    EXIT_IDLE,          // pc heads a loop only an event can end
    EXIT_FP,            // the instruction at pc needs the disabled FPU
    EXIT_FAULT,         // a memory access hit an unmapped host address
    EXIT_RFI,           // continue at pc and remember where its code starts
} ExitReason;

#define RFI_TARGETS 64u
#define MAP_WIDE    1u

typedef struct {
    PpcContext c;
    uint32_t cr_host;       // guest value of the CR field lent to the translator
    uint32_t cycles;        // remaining cycle budget
    uint32_t target;
    uint32_t resume;
    uint32_t lr_host;
    uint32_t ctr_host, ctr_guest;
    uint32_t small_base[2];  // host addresses equivalent to r2 and r13
    uint32_t reason;
    uint32_t wgp_ptr;
    uint32_t mail_ptr;
    uint32_t dirty_page;    // address of g_wii_dirty.page
    uint32_t code_lines;
    uint32_t irq_hint;      // an interrupt is waiting for the guest to set MSR[EE]
    uint32_t timebase_end;
    uint32_t timebase_upper;
    uint64_t wgp_slot;
    uint32_t host_lr;
    uint32_t host_r1;
    uint32_t host_r2;
    uint32_t host_cr;
    uint32_t host_gpr[19];  // r13-r31
    uint32_t host_gqr[8];
    double   host_fpr[18];  // f14-f31
    double   host_fpscr;
    double   guest_fpscr;
    struct { uint32_t pc, pad; } rfi[RFI_TARGETS];   // where C enters recent rfi targets
} JitState;

_Static_assert(sizeof(JitState) < 0x8000, "context reachable by D-form offsets");

static JitState s_jit __attribute__((aligned(32)));

#define OFF(field)   ((int32_t)offsetof(JitState, field))
#define OFF_GPR(r)   (OFF(c.gpr) + (int32_t)(r) * 4)

static uint32_t enc_d(uint32_t op, uint32_t d, uint32_t a, int32_t imm) {
    return (op << 26) | (d << 21) | (a << 16) | ((uint32_t)imm & 0xFFFFu);
}
static uint32_t enc_x(uint32_t op, uint32_t d, uint32_t a, uint32_t b, uint32_t xo) {
    return (op << 26) | (d << 21) | (a << 16) | (b << 11) | (xo << 1);
}
static uint32_t enc_spr(uint32_t xo, uint32_t reg, uint32_t spr) {
    return enc_x(31, reg, spr & 31u, spr >> 5, xo);
}
static uint32_t op_addi(uint32_t d, uint32_t a, int32_t i)  { return enc_d(14, d, a, i); }
static uint32_t op_lis(uint32_t d, uint32_t hi)             { return enc_d(15, d, 0, (int32_t)hi); }
static uint32_t op_ori(uint32_t a, uint32_t s, uint32_t i)  { return enc_d(24, s, a, (int32_t)i); }
static uint32_t op_oris(uint32_t a, uint32_t s, uint32_t i) { return enc_d(25, s, a, (int32_t)i); }
static uint32_t op_lwz(uint32_t d, uint32_t a, int32_t o)   { return enc_d(32, d, a, o); }
static uint32_t op_stw(uint32_t s, uint32_t a, int32_t o)   { return enc_d(36, s, a, o); }
static uint32_t op_sth(uint32_t s, uint32_t a, int32_t o)   { return enc_d(44, s, a, o); }
static uint32_t op_lfd(uint32_t d, uint32_t a, int32_t o)   { return enc_d(50, d, a, o); }
static uint32_t op_stfd(uint32_t s, uint32_t a, int32_t o)  { return enc_d(54, s, a, o); }
static uint32_t op_add(uint32_t d, uint32_t a, uint32_t b)  { return enc_x(31, d, a, b, 266); }
static uint32_t op_mr(uint32_t a, uint32_t s)               { return enc_x(31, s, a, s, 444); }
static uint32_t op_mfspr(uint32_t d, uint32_t spr)          { return enc_spr(339, d, spr); }
static uint32_t op_mtspr(uint32_t spr, uint32_t s)          { return enc_spr(467, s, spr); }
static uint32_t op_rlwinm(uint32_t a, uint32_t s, uint32_t sh, uint32_t mb, uint32_t me) {
    return (21u << 26) | (s << 21) | (a << 16) | (sh << 11) | (mb << 6) | (me << 1);
}
static uint32_t op_cmpwi(uint32_t a, int32_t imm)           { return enc_d(11, CR_HOST << 2, a, imm); }
static uint32_t op_b(int32_t disp)                          { return 0x48000000u | ((uint32_t)disp & 0x03FFFFFCu); }
// Conditional skip over the next `words` instructions.
static uint32_t op_skip_if(uint32_t bit, bool set, uint32_t words) {
    return (16u << 26) | ((set ? 12u : 4u) << 21) | ((CR_HOST * 4u + bit) << 16) | ((words + 1u) * 4u);
}
#define CR_LT 0u
#define CR_GT 1u
#define CR_EQ 2u
#define OP_BLR   0x4E800020u
#define OP_ISYNC 0x4C00012Cu
#define OP_MFCR(d)  (0x7C000026u | ((d) << 21))
#define OP_MTCR(s)  (0x7C0FF120u | ((s) << 21))
#define OP_MFFS(d)  (0xFC00048Eu | ((d) << 21))
#define OP_MTFSF(b) (0xFDFE058Eu | ((b) << 11))
#define OP_PS_MERGE00(d, a, b) enc_x(4, d, a, b, 528)
#define OP_PS_MERGE11(d, a, b) enc_x(4, d, a, b, 624)

#define CODE_MAX 8192u
static uint32_t s_code[CODE_MAX];
static uint32_t s_len;

static void emit(uint32_t word) {
    if (s_len < CODE_MAX)
        s_code[s_len] = word;
    ++s_len;
}
static void emit_imm32(uint32_t reg, uint32_t value) {
    emit(op_lis(reg, value >> 16));
    if (value & 0xFFFFu)
        emit(op_ori(reg, reg, value & 0xFFFFu));
}

// Codegen area
static uint8_t *s_area;
static uint32_t s_area_size;
static uint32_t s_bump, s_blocks_start;
static uint32_t s_cold_bump, s_cold_start;
static uint32_t s_stub_enter, s_stub_rfi, s_stub_dispatch, s_stub_link, s_stub_interp, s_stub_idle,
                s_stub_fp, s_stub_fault;

typedef struct {
    uint32_t pc;
    uint32_t host;       // offset in the codegen area
    uint32_t pad;        // offset of the way in from C
    uint32_t host_end;
    uint32_t map;        // first instruction in the host-to-guest map
    uint32_t count;
} Block;

#define BLOCK_CAP 0x20000u
#define MAP_CAP   0x200000u
typedef struct { uint32_t pc; uint32_t host; } MapEntry;
static Block    *s_blocks;
static uint32_t  s_block_count;
static MapEntry *s_map;
static uint32_t  s_map_count;

#define JUMP_WINDOW 0xA8000000u
#define JUMP_MASK   0x1FFFFFFCu
static const struct { uint32_t phys, size; } kJumpBanks[2] = {
    {WII_MEM1_PHYS, WII_MEM1_SIZE}, {WII_MEM2_PHYS, WII_MEM2_SIZE},
};
static uint32_t *s_jump_backing[2];
static bool      s_ready;
static uint8_t  *s_code_lines;       // one bit per 32-byte MEM1/MEM2 line holding translated code
static uint8_t  *s_hardware_sites;   // one bit per guest word known to touch hardware
static uint8_t  *s_wide_sites;       // one bit per guest word needing a full address translation
#define PHYS_LINES ((WII_MEM2_PHYS + WII_MEM2_SIZE) >> 5)
#define CODE_LINE_BYTES ((WII_FASTMEM_MASK + 1u) >> 8)
static uint32_t s_generation;

static PpcXlateSession s_session;
static PpcXlateResult  s_status;
static uint32_t s_stop_pc;
static uint64_t s_max_cycles;

#define PAD_CAP 4096u
static struct { uint32_t host, pad; } s_pads[PAD_CAP];   // recently used Block.pad values

static uint32_t *jump_slot(uint32_t pc) {
    const uint32_t phys = pc & JUMP_MASK;
    for (uint32_t i = 0; i < 2u; ++i)
        if (phys - kJumpBanks[i].phys < kJumpBanks[i].size)
            return (uint32_t *)(uintptr_t)(JUMP_WINDOW + phys);
    return NULL;
}

static uint32_t area_addr(uint32_t offset) { return (uint32_t)(uintptr_t)s_area + offset; }

static bool commit_pair(uint32_t a, const uint32_t *a_code, uint32_t a_words, uint32_t b,
                        const uint32_t *b_code, uint32_t b_words) {
    if (!OSSwitchSecCodeGenMode(CODEGEN_RW_))
        return false;
    memcpy(s_area + a, a_code, a_words * 4u);
    DCFlushRange(s_area + a, a_words * 4u);
    if (b_words) {
        memcpy(s_area + b, b_code, b_words * 4u);
        DCFlushRange(s_area + b, b_words * 4u);
    }
    if (!OSSwitchSecCodeGenMode(CODEGEN_R_X))
        return false;
    ICInvalidateRange(s_area + a, a_words * 4u);
    if (b_words)
        ICInvalidateRange(s_area + b, b_words * 4u);
    __asm__ volatile("isync");
    return true;
}

static bool commit(uint32_t offset, const uint32_t *code, uint32_t words) {
    return commit_pair(offset, code, words, 0, NULL, 0);
}

static void emit_branch_to(uint32_t from_base, uint32_t target, bool link) {
    emit(op_b((int32_t)(target - (from_base + s_len * 4u))) | (link ? 1u : 0u));
}

static bool lives_in_host(uint32_t r) {
    return r != R_CYCLES && r != R_CTX && (r < SCRATCH0 || r >= SCRATCH0 + SCRATCHES);
}

static void emit_stubs(void) {
    const uint32_t S0 = SCRATCH0, S1 = SCRATCH0 + 1u;
    s_len = 0;

    s_stub_enter = area_addr(0);
    emit(op_mfspr(0, SPR_LR));
    emit(op_stw(0, 3, OFF(host_lr)));
    emit(op_stw(1, 3, OFF(host_r1)));
    emit(op_stw(2, 3, OFF(host_r2)));
    emit(OP_MFCR(0));
    emit(op_stw(0, 3, OFF(host_cr)));
    for (uint32_t r = 13; r < 32; ++r)
        emit(op_stw(r, 3, OFF(host_gpr) + (int32_t)(r - 13u) * 4));
    emit(op_mr(R_CTX, 3));
    for (uint32_t f = 14; f < 32; ++f)
        emit(op_stfd(f, R_CTX, OFF(host_fpr) + (int32_t)(f - 14u) * 8));
    emit(OP_MFFS(0));
    emit(op_stfd(0, R_CTX, OFF(host_fpscr)));
    emit(op_lfd(0, R_CTX, OFF(guest_fpscr)));
    emit(OP_MTFSF(0));
    for (uint32_t i = 0; i < 8; ++i) {
        emit(op_mfspr(0, SPR_UGQR0 + i));
        emit(op_stw(0, R_CTX, OFF(host_gqr) + (int32_t)i * 4));
        emit(op_lwz(0, R_CTX, OFF(c.gqr) + (int32_t)i * 4));
        emit(op_mtspr(SPR_UGQR0 + i, 0));
    }
    emit(OP_ISYNC);
    for (uint32_t f = 0; f < 32; ++f) {
        emit(op_lfd(f, R_CTX, OFF(c.ps1) + (int32_t)f * 8));
        emit(OP_PS_MERGE00(f, f, f));
        emit(op_lfd(f, R_CTX, OFF(c.fpr) + (int32_t)f * 8));
    }
    emit(op_lwz(S0, R_CTX, OFF(c.cr)));
    emit(op_stw(S0, R_CTX, OFF(cr_host)));
    emit(OP_MTCR(S0));
    emit(op_lwz(S0, R_CTX, OFF(c.xer)));
    emit(op_mtspr(SPR_XER, S0));
    emit(op_lwz(S0, R_CTX, OFF(c.ctr)));
    emit(op_mtspr(SPR_CTR, S0));
    emit(op_lwz(S0, R_CTX, OFF(target)));
    emit(op_mtspr(SPR_LR, S0));
    emit(op_lwz(R_CYCLES, R_CTX, OFF(cycles)));
    for (uint32_t r = 0; r < 32; ++r)
        if (lives_in_host(r))
            emit(op_lwz(r, R_CTX, OFF_GPR(r)));
    emit(OP_BLR);

    const uint32_t common = s_len * 4u;
    emit(op_stw(S0, R_CTX, OFF(reason)));
    emit(op_stw(R_CYCLES, R_CTX, OFF(cycles)));
    for (uint32_t r = 0; r < 32; ++r)
        if (lives_in_host(r))
            emit(op_stw(r, R_CTX, OFF_GPR(r)));
    emit(OP_MFCR(S0));
    emit(op_lwz(S1, R_CTX, OFF(cr_host)));
    emit((20u << 26) | (S1 << 21) | (S0 << 16) | (16u << 6) | (19u << 1));
    emit(op_stw(S0, R_CTX, OFF(c.cr)));
    emit(op_mfspr(S0, SPR_XER));
    emit(op_stw(S0, R_CTX, OFF(c.xer)));
    emit(op_mfspr(S0, SPR_CTR));
    emit(op_stw(S0, R_CTX, OFF(c.ctr)));
    for (uint32_t f = 0; f < 32; ++f)
        emit(op_stfd(f, R_CTX, OFF(c.fpr) + (int32_t)f * 8));
    for (uint32_t f = 0; f < 32; ++f) {
        emit(OP_PS_MERGE11(0, f, f));
        emit(op_stfd(0, R_CTX, OFF(c.ps1) + (int32_t)f * 8));
    }
    emit(OP_MFFS(0));
    emit(op_stfd(0, R_CTX, OFF(guest_fpscr)));
    emit(op_lfd(0, R_CTX, OFF(host_fpscr)));
    emit(OP_MTFSF(0));
    for (uint32_t i = 0; i < 8; ++i) {
        emit(op_lwz(0, R_CTX, OFF(host_gqr) + (int32_t)i * 4));
        emit(op_mtspr(SPR_UGQR0 + i, 0));
    }
    emit(OP_ISYNC);
    for (uint32_t f = 14; f < 32; ++f)
        emit(op_lfd(f, R_CTX, OFF(host_fpr) + (int32_t)(f - 14u) * 8));
    emit(op_lwz(0, R_CTX, OFF(host_cr)));
    emit(OP_MTCR(0));
    emit(op_lwz(0, R_CTX, OFF(host_lr)));
    emit(op_mtspr(SPR_LR, 0));
    emit(op_lwz(1, R_CTX, OFF(host_r1)));
    emit(op_lwz(2, R_CTX, OFF(host_r2)));
    for (uint32_t r = 14; r < 32; ++r)
        emit(op_lwz(r, R_CTX, OFF(host_gpr) + (int32_t)(r - 13u) * 4));
    emit(op_lwz(R_CTX, R_CTX, OFF(host_gpr)));
    emit(OP_BLR);

    static const struct { uint32_t *stub; uint32_t reason; bool link, pc; } exits[] = {
        {&s_stub_dispatch, EXIT_DISPATCH, false, true}, {&s_stub_link, EXIT_LINK, true, true},
        {&s_stub_interp, EXIT_INTERP, true, true},      {&s_stub_idle, EXIT_IDLE, false, true},
        {&s_stub_fp, EXIT_FP, false, true},             {&s_stub_fault, EXIT_FAULT, false, false},
        {&s_stub_rfi, EXIT_RFI, false, true},
    };
    for (uint32_t i = 0; i < sizeof exits / sizeof exits[0]; ++i) {
        *exits[i].stub = area_addr(s_len * 4u);
        if (exits[i].pc) {
            emit(op_rlwinm(S0, S0, 0, 0, 29));
            emit(op_stw(S0, R_CTX, OFF(c.pc)));
        }
        if (exits[i].link) {
            emit(op_mfspr(S1, SPR_LR));
            emit(op_stw(S1, R_CTX, OFF(resume)));
        }
        emit(op_addi(S0, 0, (int32_t)exits[i].reason));
        emit_branch_to(0, common, false);
    }
}

void ppc_xlate_invalidate_cache(void) {
    if (!s_ready)
        return;
    for (uint32_t i = 0; i < s_block_count; ++i) {
        uint32_t *slot = jump_slot(s_blocks[i].pc);
        if (slot)
            *slot = s_stub_dispatch;
    }
    memset(s_code_lines, 0, CODE_LINE_BYTES);
    memset(s_hardware_sites, 0, PHYS_LINES);
    memset(s_wide_sites, 0, PHYS_LINES);
    s_block_count = 0;
    s_map_count = 0;
    s_bump = s_blocks_start;
    s_cold_bump = s_cold_start;
    memset(s_pads, 0, sizeof s_pads);
    for (uint32_t i = 0; i < RFI_TARGETS; ++i)
        s_jit.rfi[i].pc = 1u;
    ++s_generation;
}

static bool map_jump_bank(uint32_t index) {
    const uint32_t host = JUMP_WINDOW + kJumpBanks[index].phys, size = kJumpBanks[index].size;
    uint32_t *backing = memalign(OS_PAGE_SIZE, size);
    if (!backing)
        return false;
    for (uint32_t i = 0; i < size / 4u; ++i)
        backing[i] = s_stub_dispatch;
    DCFlushRange(backing, size);
    const bool reserved = OSAllocVirtAddr(host, size, OS_PAGE_SIZE) == host;
    if (!reserved || !OSMapMemory(host, OSEffectiveToPhysical((uint32_t)(uintptr_t)backing), size,
                                  OS_MAP_MEMORY_READ_WRITE)) {
        WHBLogPrintf("cpu_xlate: cannot map the jump table at 0x%08X", host);
        if (reserved)
            OSFreeVirtAddr(host, size);
        free(backing);
        return false;
    }
    s_jump_backing[index] = backing;
    return true;
}

static bool translator_init(void) {
    if (s_ready)
        return true;
    if (!wii_mem_mapped())
        return false;
    void *area;
    OSGetCodegenVirtAddrRange(&area, &s_area_size);
    s_area = area;
    if (!s_area || s_area_size < 0x100000u)
        return false;

    s_blocks = malloc(BLOCK_CAP * sizeof *s_blocks);
    s_map = malloc(MAP_CAP * sizeof *s_map);
    s_code_lines = calloc(1, CODE_LINE_BYTES);
    s_hardware_sites = calloc(1, PHYS_LINES);
    s_wide_sites = calloc(1, PHYS_LINES);
    if (!s_blocks || !s_map || !s_code_lines || !s_hardware_sites || !s_wide_sites)
        return false;

    emit_stubs();
    if (!commit(0, s_code, s_len))
        return false;
    s_blocks_start = (s_len * 4u + 31u) & ~31u;
    s_bump = s_blocks_start;
    s_cold_bump = s_cold_start = (s_area_size / 8u * 5u) & ~31u;
    s_ready = map_jump_bank(0) && map_jump_bank(1);
    return s_ready;
}

static bool line_bit(uint32_t ea) {
    const uint32_t line = (ea & WII_FASTMEM_MASK) >> 5;
    return line < PHYS_LINES && (s_code_lines[line >> 3] & (1u << (line & 7u)));
}

static bool site_bit(const uint8_t *sites, uint32_t pc) {
    const uint32_t word = (pc & WII_FASTMEM_MASK) >> 2;
    return (word >> 3) < PHYS_LINES && (sites[word >> 3] & (1u << (word & 7u)));
}

static void mark_site(uint8_t *sites, uint32_t pc) {
    const uint32_t word = (pc & WII_FASTMEM_MASK) >> 2;
    if ((word >> 3) < PHYS_LINES)
        sites[word >> 3] |= (uint8_t)(1u << (word & 7u));
}

static bool hardware_site(uint32_t pc) { return site_bit(s_hardware_sites, pc); }

static bool wide_site(uint32_t pc) {
    return (pc >> 29) != 4u || (pc & WII_FASTMEM_MASK) < VECTORS_END || site_bit(s_wide_sites, pc);
}

#define BLOCK_INSTS 192u
#define SIDE_EXITS  64u
#define COLD_EXITS  512u
#define FILL_LOOP_INSTS 12u
#define COUNTS_IN_CTR   32u
#define NOT_A_FILL      33u

typedef enum { COLD_DISPATCH, COLD_IDLE, COLD_FP, COLD_LINK, COLD_CALL } ColdKind;

// One translation is a run of blocks
static struct {
    uint32_t base;          // host address of s_code[0]
    uint32_t start_pc;      // of the current block
    uint32_t entry;         // word index
    uint32_t first;         // index of its first guest instruction
    uint32_t first_side;
    uint32_t count;         // guest instructions emitted so far
    int8_t   base_of[SCRATCHES];  // guest register whose host address a scratch holds
    uint32_t used[SCRATCHES];
    uint32_t clock;
    uint32_t pinned;
    uint32_t written;       // guest registers modified since block entry
    uint32_t known;         // guest registers holding the constant in value[]
    uint32_t value[32];
    bool     ctr_written;
    bool     fp_checked;
    bool     idle_loop;
    uint32_t handler_return;      // where the system call handler being followed returns
    struct { uint32_t at, target, unspent, pc; bool to_lr, idle; } side[SIDE_EXITS];
    uint32_t sides;
    struct { uint32_t at, target; ColdKind kind; } cold[COLD_EXITS];
    uint32_t colds;
} B;

static void forget_bases(void) {
    for (uint32_t i = 0; i < SCRATCHES; ++i)
        B.base_of[i] = -1;
}

static uint32_t scratch(void) {
    uint32_t best = SCRATCHES;
    for (uint32_t i = 0; i < SCRATCHES; ++i) {
        if (B.pinned & (1u << i))
            continue;
        if (B.base_of[i] < 0) { best = i; break; }
        if (best == SCRATCHES || B.used[i] < B.used[best])
            best = i;
    }
    B.base_of[best] = -1;
    B.pinned |= 1u << best;
    return SCRATCH0 + best;
}

static uint32_t read_gpr(uint32_t r) {
    if (lives_in_host(r))
        return r;
    const uint32_t s = scratch();
    emit(op_lwz(s, R_CTX, OFF_GPR(r)));
    return s;
}

static void gpr_written(uint32_t r) {
    for (uint32_t i = 0; i < SCRATCHES; ++i)
        if (B.base_of[i] == (int8_t)r)
            B.base_of[i] = -1;
    B.written |= 1u << r;
    B.known &= ~(1u << r);
}

static uint32_t write_target(uint32_t r) { return lives_in_host(r) ? r : scratch(); }
static void write_gpr(uint32_t r, uint32_t host);

static void emit_wide_address(uint32_t dst, uint32_t src) {
    const uint32_t fold = 29u << 11 | 5u << 6 | 5u << 1;
    if (dst != src) {
        emit(op_rlwinm(dst, src, 0, 3, 31));
        emit(20u << 26 | src << 21 | dst << 16 | fold);     // rlwimi
    } else {
        emit(20u << 26 | dst << 21 | dst << 16 | fold);
        emit(op_rlwinm(dst, dst, 0, 3, 31));
    }
    emit(enc_d(27, dst, dst, WII_HOST_XOR >> 16));          // xoris
}

static void emit_host_address(uint32_t dst, uint32_t src) {
    emit(enc_d(27, src, dst, WII_CACHED_XOR >> 16));   // xoris
}

static void write_gpr(uint32_t r, uint32_t host) {
    if (!lives_in_host(r))
        emit(op_stw(host, R_CTX, OFF_GPR(r)));
    if (r == R_CYCLES || r == R_CTX) {
        emit_wide_address(host, host);
        emit(op_stw(host, R_CTX, OFF(small_base) + (r == R_CTX ? 4 : 0)));
    }
    gpr_written(r);
}

// Host register holding the host address equivalent to guest register r.
static uint32_t base_gpr(uint32_t r) {
    for (uint32_t i = 0; i < SCRATCHES; ++i) {
        if (B.base_of[i] == (int8_t)r) {
            B.used[i] = ++B.clock;
            B.pinned |= 1u << i;
            return SCRATCH0 + i;
        }
    }
    uint32_t s;
    if (r == R_CYCLES || r == R_CTX) {
        s = scratch();
        emit(op_lwz(s, R_CTX, OFF(small_base) + (r == R_CTX ? 4 : 0)));
    } else if (lives_in_host(r)) {
        s = scratch();
        emit_host_address(s, r);
    } else {
        s = read_gpr(r);
        emit_host_address(s, s);
    }
    B.base_of[s - SCRATCH0] = (int8_t)r;
    B.used[s - SCRATCH0] = ++B.clock;
    return s;
}

static void emit_exit(uint32_t pc, uint32_t stub, bool link) {
    emit_imm32(SCRATCH0, pc);
    emit_branch_to(B.base, stub, link);
}

// Fill the next word with a branch to an exit that is emitted later.
static void emit_cold(ColdKind kind, uint32_t target) {
    B.cold[B.colds].at = s_len;
    B.cold[B.colds].kind = kind;
    B.cold[B.colds].target = target;
    ++B.colds;
    emit(0);
}

static void emit_reload_lr(void) {
    emit(op_lwz(SCRATCH0, R_CTX, OFF(lr_host)));
    emit(op_mtspr(SPR_LR, SCRATCH0));
}

// Interpret one instruction out of line.
static void emit_interp(uint32_t pc) {
    emit_exit(pc, s_stub_interp, true);
    emit_reload_lr();
    forget_bases();
    B.known = 0;
    B.written = 0xFFFFFFFFu;
}

static uint32_t find_host(uint32_t pc) {
    const uint32_t *slot = jump_slot(pc);
    return slot && *slot != s_stub_dispatch ? *slot : 0;
}

static void emit_budget_check(uint32_t skip) {
    emit(op_cmpwi(R_CYCLES, 0));
    emit(op_skip_if(CR_LT, false, skip));
}

static void emit_goto(uint32_t from_pc, uint32_t target, bool idle) {
    if (idle || target == s_stop_pc) {
        emit_cold(idle ? COLD_IDLE : COLD_DISPATCH, target);
        return;
    }
    const uint32_t host = find_host(target);
    if (target <= from_pc) {
        emit(op_cmpwi(R_CYCLES, 0));
        const int32_t disp = (int32_t)(host - (B.base + s_len * 4u));
        if (host && disp >= -0x8000 && disp < 0x8000) {
            emit(16u << 26 | 4u << 21 | (CR_HOST * 4u + CR_LT) << 16 | ((uint32_t)disp & 0xFFFCu));
            emit_cold(COLD_DISPATCH, target);
            return;
        }
        emit(op_skip_if(CR_LT, false, 1));
        emit_cold(COLD_DISPATCH, target);
    }
    if (host)
        emit_branch_to(B.base, host, false);
    else
        emit_cold(COLD_LINK, target);
}

static void emit_set_lr(uint32_t scratch_reg, uint32_t return_pc) {
    emit_imm32(scratch_reg, return_pc);
    emit(op_stw(scratch_reg, R_CTX, OFF(c.lr)));
}

static void emit_call(uint32_t pc, uint32_t target) {
    emit_set_lr(SCRATCH0, pc + 4u);
    const uint32_t host = target == s_stop_pc ? 0 : find_host(target);
    if (host)
        emit_branch_to(B.base, host, true);
    else
        emit_cold(target == s_stop_pc ? COLD_DISPATCH : COLD_CALL, target);
}

static void emit_return(void) {
    emit(op_lwz(SCRATCH0, R_CTX, OFF(c.lr)));
    emit(op_cmpwi(R_CYCLES, 0));
    emit(19u << 26 | 4u << 21 | (CR_HOST * 4u + CR_LT) << 16 | 16u << 1);   // bgelr
    emit_branch_to(B.base, s_stub_dispatch, false);
}

static void emit_read_ctr(uint32_t dst, uint32_t temp) {
    emit(op_mfspr(dst, SPR_CTR));
    if (B.ctr_written)
        return;
    emit(op_lwz(temp, R_CTX, OFF(ctr_host)));
    emit(enc_x(31, CR_HOST << 2, dst, temp, 0));
    emit(op_skip_if(CR_EQ, false, 1));
    emit(op_lwz(dst, R_CTX, OFF(ctr_guest)));
}

// dst = host entry point for the guest address in src.
static void emit_jump_lookup(uint32_t dst, uint32_t src) {
    emit(op_rlwinm(dst, src, 0, 3, 29));
    emit(op_oris(dst, dst, JUMP_WINDOW >> 16));
    emit(op_lwz(dst, dst, 0));
}

// bcctr and bclrl.
static void emit_indirect(uint32_t pc, bool to_lr, bool link) {
    const uint32_t S0 = SCRATCH0, S1 = SCRATCH0 + 1u, S2 = SCRATCH0 + 2u;
    if (to_lr) {
        emit_read_ctr(S0, S1);
        emit(op_stw(S0, R_CTX, OFF(ctr_guest)));
        emit(op_lwz(S0, R_CTX, OFF(c.lr)));
        emit(op_mfspr(S1, SPR_LR));
    } else {
        emit_read_ctr(S0, S1);
        emit_jump_lookup(S1, S0);
    }
    if (link) {
        emit_imm32(S2, pc + 4u);
        emit(op_stw(S2, R_CTX, OFF(c.lr)));
    }
    if (!link) {
        emit_budget_check(1);
        emit_branch_to(B.base, s_stub_dispatch, false);
    }
    if (!to_lr)
        emit(op_stw(S0, R_CTX, OFF(ctr_guest)));
    emit(op_stw(S1, R_CTX, OFF(ctr_host)));
    emit(op_mtspr(SPR_CTR, S1));
    emit(0x4E800420u | (link ? 1u : 0u));
}

// Let C deliver a waiting interrupt if the MSR value in `msr` enables it.
static void emit_interrupt_check(uint32_t msr, uint32_t temp, uint32_t next_pc) {
    emit(op_lwz(temp, R_CTX, OFF(irq_hint)));
    emit(op_rlwinm(msr, msr, 17, 31, 31));
    emit(enc_x(31, msr, msr, temp, 28));  // and
    emit(op_cmpwi(msr, 0));
    emit(op_skip_if(CR_EQ, true, 1));
    emit_cold(COLD_DISPATCH, next_pc);
}

static void emit_syscall(uint32_t pc) {
    const uint32_t S0 = SCRATCH0, S1 = SCRATCH0 + 1u;
    emit_imm32(S0, pc + 4u);
    emit(op_stw(S0, R_CTX, OFF(c.srr0)));
    emit(op_lwz(S0, R_CTX, OFF(c.msr)));
    emit(op_stw(S0, R_CTX, OFF(c.srr1)));
    emit_imm32(S1, PPC_MSR_EXCEPTION_CLEAR);
    emit(enc_x(31, S0, S0, S1, 60));                 // andc
    emit(op_stw(S0, R_CTX, OFF(c.msr)));
}

// Return from a handler that was translated in line..
static void emit_inline_rfi(uint32_t target) {
    const uint32_t S0 = SCRATCH0, S1 = SCRATCH0 + 1u;
    emit(op_lwz(S0, R_CTX, OFF(c.srr1)));
    emit(op_stw(S0, R_CTX, OFF(c.msr)));
    emit_interrupt_check(S0, S1, target);
}

static void emit_rfi(void) {
    const uint32_t S0 = SCRATCH0, S1 = SCRATCH0 + 1u, S2 = SCRATCH0 + 2u, S3 = SCRATCH0 + 3u;
    emit(op_lwz(S0, R_CTX, OFF(c.srr1)));
    emit(op_stw(S0, R_CTX, OFF(c.msr)));
    emit(op_lwz(S1, R_CTX, OFF(irq_hint)));
    emit(op_rlwinm(S0, S0, 17, 31, 31));             // MSR[EE]
    emit(enc_x(31, S0, S0, S1, 28));                 // and
    emit(op_lwz(S3, R_CTX, OFF(c.srr0)));
    emit(op_rlwinm(S3, S3, 0, 0, 29));
    emit(op_rlwinm(S1, S3, 1, 23, 28));              // word address modulo RFI_TARGETS
    emit(op_add(S1, S1, R_CTX));
    emit(op_lwz(S2, S1, OFF(rfi)));
    emit(enc_x(31, S2, S2, S3, 316));                // xor
    emit(enc_x(31, S2, S2, S0, 444));                // or
    emit(op_rlwinm(S0, R_CYCLES, 0, 0, 0));
    emit(enc_x(31, S2, S2, S0, 444));
    emit(op_mr(S0, S3));
    emit(op_cmpwi(S2, 0));
    emit(op_skip_if(CR_EQ, true, 1));
    emit_branch_to(B.base, s_stub_rfi, false);
    emit(op_mfspr(S0, SPR_LR));
    emit(op_stw(S0, R_CTX, OFF(lr_host)));
    emit(op_lwz(S1, S1, OFF(rfi) + 4));
    emit(op_mtspr(SPR_LR, S1));
    emit(OP_BLR);
}

static void require_fp(uint32_t pc) {
    if (B.fp_checked)
        return;
    B.fp_checked = true;
    const uint32_t s = scratch();
    emit(op_lwz(s, R_CTX, OFF(c.msr)));
    emit(op_rlwinm(s, s, 0, 18, 18));
    emit(op_cmpwi(s, 0));
    emit(op_skip_if(CR_EQ, false, 1));
    emit_cold(COLD_FP, pc);
    B.pinned = 0;
}

typedef struct {
    uint32_t op;       // D-form primary opcode
    uint32_t x_op;     // X-form opcode with a zero base register
    uint8_t  size;
    bool     store, fp, update, indexed, quantized;
} MemOp;

static bool decode_mem(uint32_t w, MemOp *m) {
    static const uint8_t kSize[24] = {4, 4, 1, 1, 4, 4, 1, 1, 2, 2, 2, 2, 2, 2, 0, 0, 4, 4, 8, 8, 4, 4, 8, 8};
    const uint32_t op = w >> 26;
    memset(m, 0, sizeof *m);
    if (op >= 32 && op <= 55 && op != 46 && op != 47) {
        m->op = op & ~1u;
        m->update = op & 1u;
        m->size = kSize[op - 32];
        m->fp = op >= 48;
        m->store = (op >= 36 && op <= 39) || op == 44 || op == 45 || op >= 52;
        return true;
    }
    if (op == 56 || op == 57 || op == 60 || op == 61) {
        *m = (MemOp){.op = op & ~1u, .size = 8, .fp = true, .quantized = true,
                     .store = op >= 60, .update = op & 1u};
        return true;
    }
    if (op == 4) {
        const uint32_t xo = (w >> 1) & 63u;
        if (xo != 6 && xo != 7 && xo != 38 && xo != 39)
            return false;
        *m = (MemOp){.op = (xo & 1u) ? 60 : 56, .size = 8, .fp = true, .quantized = true,
                     .store = xo & 1u, .update = xo >= 32, .indexed = true};
        return true;
    }
    if (op != 31)
        return false;
    const uint32_t xo = (w >> 1) & 0x3FFu;
    m->indexed = true;
    switch (xo) {
    case 534: m->x_op = enc_x(31, 0, 0, 0, xo); m->size = 4; return true;
    case 790: m->x_op = enc_x(31, 0, 0, 0, xo); m->size = 2; return true;
    case 662: m->x_op = enc_x(31, 0, 0, 0, xo); m->size = 4; m->store = true; return true;
    case 918: m->x_op = enc_x(31, 0, 0, 0, xo); m->size = 2; m->store = true; return true;
    case 983: m->x_op = enc_x(31, 0, 0, 0, xo); m->size = 4; m->store = true; m->fp = true; return true;
    default: break;
    }
    if ((xo & 31u) != 23u)
        return false;
    const uint32_t form = xo >> 5;
    if (form > 23u || form == 14u || form == 15u)
        return false;
    m->op = 32u + (form & ~1u);
    m->update = form & 1u;
    m->size = kSize[form];
    m->fp = form >= 16;
    m->store = (form >= 4 && form <= 7) || form == 12 || form == 13 || form >= 20;
    return true;
}

#define F_D(w) (((w) >> 21) & 31u)
#define F_A(w) (((w) >> 16) & 31u)
#define F_B(w) (((w) >> 11) & 31u)

static uint32_t enc_mem(uint32_t w, const MemOp *m, uint32_t data, uint32_t base, int32_t disp) {
    if (m->x_op)
        return m->x_op | (data << 21) | (base << 11);
    uint32_t low = (uint32_t)disp & 0xFFFFu;
    if (m->quantized) {
        const uint32_t wi = m->indexed ? (((w >> 10) & 1u) << 15) | (((w >> 7) & 7u) << 12)
                                       : w & 0xF000u;
        low = wi | ((uint32_t)disp & 0xFFFu);
    }
    return (m->op << 26) | (data << 21) | (base << 16) | low;
}

static int32_t mem_disp(uint32_t w, const MemOp *m) {
    if (m->indexed)
        return 0;
    return m->quantized ? ((int32_t)(w << 20)) >> 20 : (int32_t)(int16_t)w;
}

static bool predict_ea(uint32_t w, const MemOp *m, bool constants_only, uint32_t *ea) {
    const uint32_t a = F_A(w), b = F_B(w);
    uint32_t sum = m->indexed ? 0 : (uint32_t)mem_disp(w, m);
    for (uint32_t i = 0; i < (m->indexed ? 2u : 1u); ++i) {
        const uint32_t r = i ? b : a;
        if (i == 0 && a == 0 && !m->update)
            continue;
        if (B.known & (1u << r))
            sum += B.value[r];
        else if (!constants_only && !(B.written & (1u << r)))
            sum += s_jit.c.gpr[r];
        else
            return false;
    }
    *ea = sum;
    return true;
}

static void emit_update(uint32_t w, const MemOp *m) {
    const uint32_t a = F_A(w);
    const uint32_t src = read_gpr(a), dst = write_target(a);
    if (m->indexed) {
        const uint32_t rb = read_gpr(F_B(w));
        emit(op_add(dst, src, rb));
        write_gpr(a, dst);
        return;
    }
    const int32_t disp = mem_disp(w, m);
    emit(op_addi(dst, src, disp));
    int32_t keep = -1;
    for (uint32_t i = 0; i < SCRATCHES; ++i)
        if (B.base_of[i] == (int8_t)a)
            keep = (int32_t)i;
    write_gpr(a, dst);
    if (keep >= 0) {
        emit(op_addi(SCRATCH0 + (uint32_t)keep, SCRATCH0 + (uint32_t)keep, disp));
        B.base_of[keep] = (int8_t)a;
    }
}

static void emit_wgp_append(uint32_t w, const MemOp *m, uint32_t data) {
    const uint32_t p = scratch();
    emit(op_lwz(p, R_CTX, OFF(wgp_ptr)));
    uint32_t size = m->size;
    if (m->quantized && (m->indexed ? (w >> 10) & 1u : (w >> 15) & 1u))
        size = 4;   // W set: a single lane
    if (m->fp) {
        const uint32_t t = scratch();
        emit(op_addi(t, R_CTX, OFF(wgp_slot)));
        emit(enc_mem(w, m, data, t, 0));
        for (uint32_t i = 0; i < size; i += 4u) {
            emit(op_lwz(t, R_CTX, OFF(wgp_slot) + (int32_t)i));
            emit(op_stw(t, p, (int32_t)i));
        }
    } else {
        emit(enc_mem(w, m, data, p, 0));
    }
    emit(op_addi(p, p, (int32_t)size));
    emit(op_stw(p, R_CTX, OFF(wgp_ptr)));
}

static uint32_t emit_host_base(uint32_t address, int32_t *disp) {
    const uint32_t t = scratch();
    *disp = (int16_t)address;
    emit(op_lis(t, (address - (uint32_t)*disp) >> 16));
    return t;
}

static bool emit_plain_register(uint32_t w, const MemOp *m) {
    uint32_t ea;
    int32_t disp;
    if (m->fp || m->update || m->x_op || !predict_ea(w, m, true, &ea))
        return false;
    const bool hi = ea == WII_DSP_MAIL_TO_DSP_HI && m->size == 2;
    const bool lo = ea == WII_DSP_MAIL_TO_DSP_LO && m->size == 2;
    const uint32_t mailbox = (uint32_t)(uintptr_t)&g_wii_dsp_mailbox;
    if (!m->store) {
        const bool mask = ea == WII_MMIO_PI_INTMR && m->size == 4;
        if (!hi && !lo && !mask)
            return false;
        const uint32_t address = mask ? (uint32_t)(uintptr_t)&g_wii_pi_mask : mailbox + (lo ? 2u : 0u);
        const uint32_t t = emit_host_base(address, &disp);
        const uint32_t dst = write_target(F_D(w));
        emit(enc_mem(w, m, dst, t, disp));
        write_gpr(F_D(w), dst);
        return true;
    }
    if (!hi && !lo)
        return false;
    const uint32_t src = read_gpr(F_D(w)), t = emit_host_base(mailbox, &disp);
    if (hi) {
        emit(op_sth(src, t, disp));
        return true;
    }
    const uint32_t high = scratch(), p = scratch();
    emit(enc_d(40, high, t, disp));                  // lhz
    emit(op_lwz(p, R_CTX, OFF(mail_ptr)));
    emit(op_sth(src, t, disp + 2));
    emit(op_sth(high, p, 0));
    emit(op_sth(src, p, 2));
    emit(op_rlwinm(high, high, 0, 17, 31));
    emit(op_sth(high, t, disp));
    emit(op_addi(p, p, 4));
    emit(op_stw(p, R_CTX, OFF(mail_ptr)));
    return true;
}

static void emit_hardware_mem(uint32_t pc, uint32_t w, const MemOp *m) {
    if (emit_plain_register(w, m))
        return;
    const uint32_t gqr = m->indexed ? (w >> 7) & 7u : (w >> 12) & 7u;
    uint32_t ea;
    const bool constant = predict_ea(w, m, true, &ea);
    if (!m->store || (m->quantized && gqr != 0) || (constant && !wii_ea_is_wgp(ea))) {
        uint32_t known = B.known;
        if (!m->store && !m->fp)
            known &= ~(1u << F_D(w));
        if (m->update)
            known &= ~(1u << F_A(w));
        emit_interp(pc);
        B.known = known;
        return;
    }
    if (constant) {
        emit_wgp_append(w, m, m->fp ? F_D(w) : read_gpr(F_D(w)));
        if (m->update) {
            B.pinned = 0;
            emit_update(w, m);
        }
        return;
    }

    forget_bases();
    const uint32_t t = scratch();
    if (m->indexed) {
        const uint32_t rb = read_gpr(F_B(w));
        if (F_A(w) == 0 && !m->update)
            emit(op_mr(t, rb));
        else
            emit(op_add(t, read_gpr(F_A(w)), rb));
    } else {
        emit(op_addi(t, read_gpr(F_A(w)), mem_disp(w, m)));
    }
    emit(enc_d(27, t, t, WII_MMIO_WGP_EA >> 16));                              // xoris
    emit(enc_d(10, CR_HOST << 2, t, (int32_t)(WII_MMIO_WGP_EA & 0xFFFFu)));    // cmplwi
    const uint32_t to_slow = s_len;
    emit(0);
    B.pinned = 0;
    emit_wgp_append(w, m, m->fp ? F_D(w) : read_gpr(F_D(w)));
    if (m->update) {
        B.pinned = 0;
        forget_bases();
        emit_update(w, m);
    }
    const uint32_t to_done = s_len;
    emit(0);
    s_code[to_slow] = op_skip_if(CR_EQ, false, s_len - to_slow - 1u);
    const uint32_t known = B.known;
    emit_interp(pc);
    B.known = known;
    s_code[to_done] = op_b((int32_t)(s_len - to_done) * 4);
}

static bool targets_hardware(uint32_t pc, uint32_t w, const MemOp *m) {
    uint32_t ea;
    const bool predicted = predict_ea(w, m, false, &ea);
    if (hardware_site(pc) || (predicted && wii_ea_is_mmio(ea | WII_MEM1_EA_UNCACHED)))
        return true;
    if (predicted && ea >> 29 != 4u && wii_mem_range(ea, 1))
        mark_site(s_wide_sites, pc);
    return false;
}

static uint32_t mem_base(uint32_t pc, uint32_t a) {
    if (!wide_site(pc) || a == R_CYCLES || a == R_CTX)
        return base_gpr(a);
    const uint32_t ra = read_gpr(a), base = scratch();
    emit_wide_address(base, ra);
    return base;
}

static void emit_mem(uint32_t pc, uint32_t w, const MemOp *m) {
    if (m->fp)
        require_fp(pc);
    if (targets_hardware(pc, w, m)) {
        emit_hardware_mem(pc, w, m);
        return;
    }
    const bool wide = wide_site(pc);

    int32_t disp = mem_disp(w, m);
    uint32_t base;
    if (m->indexed) {
        const uint32_t rb = read_gpr(F_B(w));
        base = scratch();
        uint32_t from = rb;
        if (F_A(w) != 0 || m->update) {
            emit(op_add(base, read_gpr(F_A(w)), rb));
            from = base;
        }
        if (wide)
            emit_wide_address(base, from);
        else
            emit_host_address(base, from);
    } else if (F_A(w) == 0) {
        const uint32_t host = wii_host_address((uint32_t)disp);
        base = scratch();
        disp = (int32_t)(int16_t)host;
        emit(op_lis(base, (host - (uint32_t)disp) >> 16));
        if (m->quantized) {
            emit(op_addi(base, base, disp));
            disp = 0;
        }
    } else {
        base = mem_base(pc, F_A(w));
    }

    if (m->fp) {
        emit(enc_mem(w, m, F_D(w), base, disp));
    } else if (m->store) {
        emit(enc_mem(w, m, read_gpr(F_D(w)), base, disp));
    } else {
        const uint32_t rd = F_D(w);
        if (m->update && m->indexed && rd == F_B(w)) {
            const uint32_t loaded = scratch();
            emit(enc_mem(w, m, loaded, base, disp));
            B.pinned = 1u << (loaded - SCRATCH0);
            emit_update(w, m);
            if (lives_in_host(rd))
                emit(op_mr(rd, loaded));
            write_gpr(rd, loaded);
            return;
        }
        const uint32_t dst = lives_in_host(rd) ? rd : scratch();
        emit(enc_mem(w, m, dst, base, disp));
        write_gpr(rd, dst);
    }
    if (m->update) {
        B.pinned = 0;
        emit_update(w, m);
    }
}

static uint32_t fill_loop_counter(uint32_t pc) {
    const uint32_t first = wii_read_u32(pc), base = F_A(first);
    const int32_t start = (int16_t)first;
    uint32_t filled = 0, counter = NOT_A_FILL;
    int32_t moved = 0;
    if (base == 0 || start >= 0x7FC0)
        return NOT_A_FILL;
    for (uint32_t i = 0; i < FILL_LOOP_INSTS; ++i) {
        const uint32_t w = wii_read_u32(pc + i * 4u), op = w >> 26;
        const int32_t imm = (int16_t)w;
        if (op == 36 || op == 37 || op == 54 || op == 55) {     // stw(u), stfd(u)
            const uint32_t size = op >= 54 ? 8u : 4u, at = (uint32_t)(imm - start);
            if (moved || F_A(w) != base || at % size || at >= 32u)
                return NOT_A_FILL;
            filled |= ((1u << size / 4u) - 1u) << at / 4u;
            if (op & 1u)
                moved = imm;
        } else if (op == 14 && F_D(w) == base && F_A(w) == base) {              // addi
            moved += imm;
        } else if (op == 13 && counter == NOT_A_FILL && imm == -1 && F_D(w) == F_A(w) &&
                   F_D(w) != base) {                                            // addic.
            counter = F_D(w);
        } else {
            const uint32_t bo = F_D(w);
            if (op != 16 || (w & 3u) || imm != -(int32_t)(i * 4u) || filled != 0xFFu || moved != 32)
                return NOT_A_FILL;
            if (counter == NOT_A_FILL)
                return (bo & 0x16u) == 16u ? COUNTS_IN_CTR : NOT_A_FILL;        // bdnz
            return (bo & 0x1Cu) == 4u && F_A(w) == CR_EQ ? counter : NOT_A_FILL;     // bne
        }
    }
    return NOT_A_FILL;
}

static void emit_claim_line(uint32_t pc, uint32_t w, const MemOp *m, uint32_t counter) {
    if (m->fp)
        require_fp(pc);
    if (targets_hardware(pc, w, m))
        return;
    const uint32_t base = mem_base(pc, F_A(w)), line = scratch();
    emit(op_addi(line, base, mem_disp(w, m) + 31));
    emit(op_rlwinm(line, line, 0, 0, 26));
    B.pinned = 1u << (line - SCRATCH0);
    uint32_t left;
    if (counter == COUNTS_IN_CTR) {
        left = scratch();
        emit_read_ctr(left, scratch());
    } else {
        left = read_gpr(counter);
    }
    emit(enc_d(10, CR_HOST << 2, left, 1));     // cmplwi
    emit(op_skip_if(CR_GT, false, 1));
    emit(enc_x(31, 0, 0, line, 1014));
    B.pinned = 0;
}

// lmw / stmw as individual accesses.
static void emit_multiple(uint32_t pc, uint32_t w) {
    const bool store = (w >> 26) == 47;
    const uint32_t a = F_A(w);
    uint32_t base;
    if (a == 0) {
        base = scratch();
        emit(op_lis(base, WII_HOST_XOR >> 16));
    } else if (wide_site(pc) && lives_in_host(a)) {
        base = scratch();
        emit_wide_address(base, a);
    } else {
        base = base_gpr(a);
    }
    const uint32_t keep = B.pinned;
    for (uint32_t r = F_D(w); r < 32; ++r) {
        const int32_t disp = (int32_t)(int16_t)w + (int32_t)(r - F_D(w)) * 4;
        B.pinned = keep;
        if (store) {
            emit(op_stw(read_gpr(r), base, disp));
        } else {
            const uint32_t dst = write_target(r);
            emit(op_lwz(dst, base, disp));
            write_gpr(r, dst);
        }
    }
}

// dcbst, dcbf, and dcbi do nothing to coherent memory.
static void emit_flush(uint32_t w) {
    const uint32_t rb = read_gpr(F_B(w));
    const uint32_t page = lives_in_host(F_B(w)) ? scratch() : rb;
    if (F_A(w) != 0)
        emit(op_add(page, read_gpr(F_A(w)), rb));
    emit(op_rlwinm(page, F_A(w) != 0 ? page : rb, 32u - WII_DIRTY_PAGE_SHIFT + 2u,
                   WII_DIRTY_PAGE_SHIFT + 1u, 29));
    const uint32_t map = scratch(), now = scratch();
    emit(op_lwz(map, R_CTX, OFF(dirty_page)));
    emit(op_lwz(now, map, (int32_t)offsetof(WiiDirtyMap, clock) - (int32_t)offsetof(WiiDirtyMap, page)));
    emit(enc_x(31, now, map, page, 151));   // stwx
}

static void emit_dcbz(uint32_t pc, uint32_t w) {
    const uint32_t rb = read_gpr(F_B(w));
    const uint32_t s = scratch();
    uint32_t from = rb;
    if (F_A(w) != 0) {
        emit(op_add(s, read_gpr(F_A(w)), rb));
        from = s;
    }
    if (wide_site(pc) || w >> 26 == 4u)   // dcbz_l is only ever aimed at the locked cache
        emit_wide_address(s, from);
    else
        emit_host_address(s, from);

    const uint32_t t = scratch();
    emit(op_rlwinm(t, s, 0, 0, 16));
    emit(enc_d(27, t, t, WII_HOST_XOR >> 16));
    emit(op_cmpwi(t, 0));
    emit(op_skip_if(CR_EQ, true, 1));
    emit(enc_x(31, 0, 0, s, 1014));
}

// Integer instruction whose register fields may need substituting.
typedef enum { ALU_NONE, ALU_D_A, ALU_D_AB, ALU_A_S, ALU_A_SB, ALU_A_SA, ALU_CMP_A, ALU_CMP_AB } AluForm;

static AluForm alu_form(uint32_t w) {
    const uint32_t op = w >> 26;
    switch (op) {
    case 7: case 8: case 12: case 13: case 14: case 15: return ALU_D_A;
    case 10: case 11: return ALU_CMP_A;
    case 20: return ALU_A_SA;
    case 21: case 24: case 25: case 26: case 27: case 28: case 29: return ALU_A_S;
    case 23: return ALU_A_SB;
    case 31: break;
    default: return ALU_NONE;
    }
    switch ((w >> 1) & 0x3FFu) {
    case 0: case 32: return ALU_CMP_AB;
    case 28: case 60: case 124: case 284: case 316: case 412: case 444: case 476:
    case 24: case 536: case 792: return ALU_A_SB;
    case 824: case 26: case 922: case 954: return ALU_A_S;
    default: break;
    }
    switch ((w >> 1) & 0x1FFu) {   // arithmetic forms carry OE in the bit above
    case 266: case 40: case 8: case 10: case 136: case 138: case 235: case 75: case 11:
    case 491: case 459: return ALU_D_AB;
    case 104: case 200: case 202: case 232: case 234: return ALU_D_A;
    default: return ALU_NONE;
    }
}

static void emit_alu(uint32_t w, AluForm form) {
    const uint32_t op = w >> 26, d = F_D(w), a = F_A(w), b = F_B(w);
    uint32_t nd = d, na = a, nb = b, dest = 32;
    const bool literal_zero = (op == 14 || op == 15) && a == 0;
    switch (form) {
    case ALU_D_AB: nb = read_gpr(b);  // fallthrough
    case ALU_D_A:
        if (!literal_zero) na = b == a && form == ALU_D_AB ? nb : read_gpr(a);
        dest = d; nd = lives_in_host(d) ? d : scratch();
        break;
    case ALU_A_SB: nb = read_gpr(b);  // fallthrough
    case ALU_A_S:
        nd = form == ALU_A_SB && d == b ? nb : read_gpr(d);
        dest = a; na = lives_in_host(a) ? a : scratch();
        break;
    case ALU_A_SA: nd = read_gpr(d); na = read_gpr(a); dest = a; break;
    case ALU_CMP_AB: nb = read_gpr(b);  // fallthrough
    case ALU_CMP_A: na = read_gpr(a); break;
    default: break;
    }
    w &= ~(0x1Fu << 21 | 0x1Fu << 16);
    w |= nd << 21 | na << 16;
    if (form == ALU_D_AB || form == ALU_A_SB || form == ALU_CMP_AB)
        w = (w & ~(0x1Fu << 11)) | nb << 11;
    emit(w);
    if (dest == 32)
        return;

    bool known = false;
    uint32_t value = 0;
    if ((op == 14 || op == 15) && (literal_zero || (B.known & (1u << a)))) {
        value = (literal_zero ? 0 : B.value[a]) +
                (op == 14 ? (uint32_t)(int32_t)(int16_t)w : w << 16);
        known = true;
    } else if ((op == 24 || op == 25) && (B.known & (1u << d))) {
        value = B.value[d] | (op == 24 ? w & 0xFFFFu : w << 16);
        known = true;
    }
    write_gpr(dest, dest == d && form <= ALU_D_AB ? nd : na);
    if (known) {
        B.known |= 1u << dest;
        B.value[dest] = value;
    }
}

static int32_t spr_offset(uint32_t spr, bool write) {
    switch (spr) {
    case SPR_LR: return OFF(c.lr);
    case 26: return OFF(c.srr0);
    case 27: return OFF(c.srr1);
    case 1008: return OFF(c.hid0);
    case 922: return OFF(c.dmau);
    case 920: return write ? -1 : OFF(c.hid2);
    default: break;
    }
    if (spr >= 272 && spr < 276) return OFF(c.sprg) + (int32_t)(spr - 272u) * 4;
    if (spr >= 912 && spr < 920) return OFF(c.gqr) + (int32_t)(spr - 912u) * 4;
    return -1;
}

// Primary-31 system instructions.
static bool emit_system31(uint32_t pc, uint32_t w) {
    const uint32_t d = F_D(w), xo = (w >> 1) & 0x3FFu;
    const uint32_t spr = F_A(w) | F_B(w) << 5;
    switch (xo) {
    case 54: case 86: case 470:
        emit_flush(w);
        return true;
    case 246: case 278: case 758: case 598: case 854:
        return true;   // cache hints and ordering. Completely moot for coherent guest memory.
    case 1014:
        emit_dcbz(pc, w);
        return true;
    case 19: {         // mfcr
        const uint32_t dst = write_target(d), t = scratch();
        emit(OP_MFCR(dst));
        emit(op_lwz(t, R_CTX, OFF(cr_host)));
        emit((20u << 26) | (t << 21) | (dst << 16) | (16u << 6) | (19u << 1));
        write_gpr(d, dst);
        return true;
    }
    case 144: {        // mtcrf
        const uint32_t src = read_gpr(d);
        if (w & (0x08u << 12))
            emit(op_stw(src, R_CTX, OFF(cr_host)));
        emit((w & ~((0x1Fu << 21) | (0x08u << 12))) | src << 21);
        return true;
    }
    case 83: {         // mfmsr
        const uint32_t dst = write_target(d);
        emit(op_lwz(dst, R_CTX, OFF(c.msr)));
        write_gpr(d, dst);
        return true;
    }
    case 146: {        // mtmsr
        const uint32_t src = read_gpr(d), s = scratch(), t = scratch();
        emit(op_stw(src, R_CTX, OFF(c.msr)));
        emit(op_mr(s, src));
        emit_interrupt_check(s, t, pc + 4u);
        B.fp_checked = false;
        return true;
    }
    case 982: {        // icbi
        const uint32_t rb = read_gpr(F_B(w)), s = scratch(), lines = scratch();
        if (F_A(w) != 0)
            emit(op_add(s, read_gpr(F_A(w)), rb));
        emit(op_rlwinm(s, F_A(w) != 0 ? s : rb, 24, 11, 31));
        emit(op_lwz(lines, R_CTX, OFF(code_lines)));
        emit(enc_x(31, s, lines, s, 87));       // lbzx
        emit(op_cmpwi(s, 0));
        const uint32_t skip = s_len;
        emit(0);
        emit_interp(pc);
        s_code[skip] = op_skip_if(CR_EQ, true, s_len - skip - 1u);
        return true;
    }
    case 371: {        // mftb
        const uint32_t dst = write_target(d);
        if (spr == 269u) {
            emit(op_lwz(dst, R_CTX, OFF(timebase_upper)));
        } else if (spr == 268u) {
            const uint32_t t = scratch(), end = scratch();
            emit_imm32(t, 0x15555556u);              // 2^32 / GUEST_CLOCK_TB_DIVISOR
            emit(enc_x(31, t, t, R_CYCLES, 75));     // mulhw
            emit(op_lwz(end, R_CTX, OFF(timebase_end)));
            emit(enc_x(31, dst, t, end, 40));        // subf
        } else {
            return false;
        }
        write_gpr(d, dst);
        return true;
    }
    case 339: {        // mfspr
        const int32_t off = spr_offset(spr, false);
        if (off < 0 && spr != SPR_XER && spr != SPR_CTR)
            return false;
        const uint32_t dst = write_target(d);
        if (spr == SPR_CTR)
            emit_read_ctr(dst, scratch());
        else
            emit(off >= 0 ? op_lwz(dst, R_CTX, off) : op_mfspr(dst, spr));
        write_gpr(d, dst);
        return true;
    }
    case 467: {        // mtspr
        const int32_t off = spr_offset(spr, true);
        if ((off < 0 && spr != SPR_XER && spr != SPR_CTR) || (spr == SPR_LR && hardware_site(pc)))
            return false;
        const uint32_t src = read_gpr(d);
        emit(off >= 0 ? op_stw(src, R_CTX, off) : op_mtspr(spr, src));
        if (spr >= 912 && spr < 920)
            emit(op_mtspr(SPR_UGQR0 + (spr - 912u), src));
        if (spr == SPR_CTR)
            B.ctr_written = true;
        if (spr == SPR_LR) {
            const uint32_t t = scratch();
            emit_jump_lookup(t, src);
            emit(op_mtspr(SPR_LR, t));
        }
        return true;
    }
    default:
        return false;
    }
}

static bool touches_host_cr(uint32_t w) {
    return F_D(w) >> 2 == CR_HOST || F_A(w) >> 2 == CR_HOST || F_B(w) >> 2 == CR_HOST;
}

// Only a compare aimed at CR needs help, others can just  run as is.
static bool emit_fp(uint32_t pc, uint32_t w) {
    const uint32_t op = w >> 26, xo = (w >> 1) & 0x3FFu;
    const bool compare = (op == 63 && (xo == 0 || xo == 32 || xo == 64)) ||
                         (op == 4 && (xo == 0 || xo == 32 || xo == 64 || xo == 96));
    require_fp(pc);
    if (compare && F_D(w) >> 2 == CR_HOST)
        return false;
    emit(w);
    return true;
}

static bool idle_operands(uint32_t w, uint32_t *reads, uint32_t *writes) {
    const uint32_t op = w >> 26, xo = (w >> 1) & 0x3FFu;
    *reads = *writes = 0;
    if (op == 32 || op == 34 || op == 40 || op == 42) {
        *reads = F_A(w) ? 1u << F_A(w) : 0;
        *writes = 1u << F_D(w);
    } else if (op == 10 || op == 11) {
        *reads = 1u << F_A(w);
    } else if (op == 21 || op == 28) {
        *reads = 1u << F_D(w);
        *writes = 1u << F_A(w);
    } else if (op == 31 && (xo == 0 || xo == 32)) {
        *reads = 1u << F_A(w) | 1u << F_B(w);
    } else {
        return false;
    }
    return true;
}

static bool is_idle_loop(uint32_t pc) {
    uint32_t reads[8], writes[8], written = 0, n = 0;
    for (;; ++n) {
        const uint32_t w = wii_read_u32(pc + n * 4u);
        if (w == 0x48000000u && n == 0)
            return true;                            // b .
        if (w >> 26 == 16) {
            if ((w & 3u) || !(F_D(w) & 4u) || (uint32_t)(int32_t)(int16_t)w != 0u - n * 4u || n == 0)
                return false;
            break;
        }
        if (n == 8 || !idle_operands(w, &reads[n], &writes[n]))
            return false;
        written |= writes[n];
    }
    uint32_t defined = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (reads[i] & written & ~defined)
            return false;
        defined |= writes[i];
    }
    return true;
}

static void add_side_exit(uint32_t w, uint32_t pc, uint32_t target, bool to_lr) {
    B.side[B.sides].at = s_len;
    B.side[B.sides].to_lr = to_lr;
    B.side[B.sides].target = target;
    B.side[B.sides].idle = !to_lr && target == B.start_pc && B.idle_loop;
    B.side[B.sides].pc = pc;
    B.side[B.sides].unspent = B.count - B.first;
    ++B.sides;
    emit((16u << 26) | (w & 0x03FF0000u));   // same BO/BI
}

typedef enum { FLOW_ON, FLOW_CALL, FLOW_END } Flow;

static Flow emit_branch(uint32_t pc, uint32_t w, uint32_t *next) {
    const uint32_t op = w >> 26, xo = (w >> 1) & 0x3FFu, bo = F_D(w), bi = F_A(w);
    const bool link = w & 1u;
    if (op == 18) {
        const uint32_t disp = (uint32_t)((int32_t)(w << 6) >> 6) & ~3u;
        const uint32_t target = (w & 2u) ? disp : pc + disp;
        if (link) {
            emit_call(pc, target);
            return FLOW_CALL;
        }
        if (target > pc && target - pc < 0x1000u && target != s_stop_pc) {
            *next = target;
            return FLOW_ON;
        }
        emit_goto(pc, target, target == B.start_pc && B.idle_loop);
        return FLOW_END;
    }

    const bool always = (bo & 0x14u) == 0x14u, to_lr = op == 19 && xo == 16;
    if ((!(bo & 0x10u) && bi >> 2 == CR_HOST) || (op == 16 && link) || hardware_site(pc) ||
        (!always && op == 19 && (link || !to_lr))) {
        emit_interp(pc);
        emit_cold(COLD_DISPATCH, pc + 4u);
        return FLOW_END;
    }
    const uint32_t target = op == 16 ? ((w & 2u) ? 0u : pc) + (uint32_t)(int32_t)(int16_t)(w & 0xFFFCu) : 0;
    if (always) {
        if (op == 16)
            emit_goto(pc, target, target == B.start_pc && B.idle_loop);
        else if (to_lr && !link)
            emit_return();
        else
            emit_indirect(pc, to_lr, link);
        return link ? FLOW_CALL : FLOW_END;
    }
    add_side_exit(w, pc, target, to_lr);
    *next = pc + 4u;
    return FLOW_ON;
}

static void open_block(uint32_t pc) {
    B.start_pc = pc;
    B.entry = s_len;
    B.first = B.count;
    B.first_side = B.sides;
    B.written = B.count ? 0xFFFFFFFFu : 0;
    B.known = 0;
    B.ctr_written = B.fp_checked = false;
    B.idle_loop = is_idle_loop(pc);
    B.handler_return = 0;
    forget_bases();
    uint32_t *slot = jump_slot(pc);
    if (slot)
        *slot = B.base + s_len * 4u;
    emit(0);
}

static void close_block(void) {
    const uint32_t count = B.count - B.first;
    s_code[B.entry] = op_addi(R_CYCLES, R_CYCLES, -(int32_t)count);
    for (uint32_t i = B.first_side; i < B.sides; ++i)
        B.side[i].unspent = count - B.side[i].unspent;
    s_blocks[s_block_count++] = (Block){
        .pc = B.start_pc, .host = s_bump + B.entry * 4u, .host_end = s_bump + s_len * 4u,
        .pad = B.first ? 0 : s_bump, .map = s_map_count + B.first, .count = count,
    };
}

static void emit_side_exits(void) {
    for (uint32_t i = 0; i < B.sides; ++i) {
        s_code[B.side[i].at] |= ((s_len - B.side[i].at) * 4u) & 0xFFFCu;
        if (B.side[i].unspent)
            emit(op_addi(R_CYCLES, R_CYCLES, (int32_t)B.side[i].unspent));
        if (B.side[i].to_lr)
            emit_return();
        else
            emit_goto(B.side[i].pc, B.side[i].target, B.side[i].idle);
    }
}

static void emit_cold_part(uint32_t hot, uint32_t first_block) {
    const uint32_t hot_base = B.base;
    B.base = area_addr(s_cold_bump) - hot * 4u;
    for (uint32_t i = 0; i < B.colds; ++i) {
        const uint32_t slot = hot_base + B.cold[i].at * 4u, target = B.cold[i].target;
        s_code[B.cold[i].at] = op_b((int32_t)(B.base + s_len * 4u - slot));
        switch (B.cold[i].kind) {
        case COLD_DISPATCH: emit_exit(target, s_stub_dispatch, false); break;
        case COLD_IDLE:     emit_exit(target, s_stub_idle, false); break;
        case COLD_FP:       emit_exit(target, s_stub_fp, false); break;
        case COLD_LINK:
        case COLD_CALL:
            emit_exit(target, s_stub_link, true);
            emit(slot | (B.cold[i].kind == COLD_CALL ? 1u : 0u));
            break;
        }
    }
    for (uint32_t i = first_block + 1u; i < s_block_count; ++i) {
        s_blocks[i].pad = s_cold_bump + (s_len - hot) * 4u;
        emit_reload_lr();
        emit_branch_to(B.base, area_addr(s_blocks[i].host), false);
    }
}

static uint32_t translate(uint32_t start_pc) {
    if (s_bump + CODE_MAX * 4u > s_cold_start || s_cold_bump + CODE_MAX * 4u > s_area_size ||
        s_block_count + BLOCK_INSTS > BLOCK_CAP || s_map_count + BLOCK_INSTS > MAP_CAP)
        ppc_xlate_invalidate_cache();

    memset(&B, 0, sizeof B);
    B.base = area_addr(s_bump);
    s_len = 0;
    emit_reload_lr();             // only C enters here
    const uint32_t first_block = s_block_count;
    open_block(start_pc);

    MapEntry *map = &s_map[s_map_count];
    uint32_t pc = start_pc;
    Flow flow = FLOW_ON;
    while (flow != FLOW_END) {
        if (flow == FLOW_CALL) {
            if (pc != s_stop_pc && B.count < BLOCK_INSTS && !find_host(pc)) {
                close_block();
                open_block(pc);
            } else {
                emit_goto(pc - 4u, pc, false);
                break;
            }
            flow = FLOW_ON;
        }
        if (B.count == BLOCK_INSTS || B.sides == SIDE_EXITS || s_len > CODE_MAX / 2u ||
            (pc == s_stop_pc && B.count)) {
            emit_goto(pc - 4u, pc, false);
            break;
        }
        const uint32_t w = wii_read_u32(pc), op = w >> 26;
        const uint32_t xo = (w >> 1) & 0x3FFu;
        map[B.count++] = (MapEntry){pc, s_len * 4u};
        B.pinned = 0;
        uint32_t next = pc + 4u;
        MemOp mem;
        AluForm alu;

        // Only a handler that runs straight through and leaves its return state alone comes back
        // to where the system call was.
        const bool system_write = op == 31 && (xo == 146 || (xo == 467 && (F_A(w) == 26u || F_A(w) == 27u)));
        if (op == 16 || op == 17 || op == 18 || system_write)
            B.handler_return = 0;

        if (op == 16 || op == 18 || (op == 19 && (xo == 16 || xo == 528))) {
            flow = emit_branch(pc, w, &next);
        } else if (op == 17) {
            emit_syscall(pc);
            B.fp_checked = false;
            B.handler_return = next;
            next = PPC_SYSCALL_VECTOR;
        } else if (op == 19 && xo == 50 && B.handler_return) {
            emit_inline_rfi(B.handler_return);
            B.fp_checked = false;
            next = B.handler_return;
            B.handler_return = 0;
        } else if (op == 19 && xo == 50) {
            emit_rfi();
            flow = FLOW_END;
        } else if (decode_mem(w, &mem)) {
            const uint32_t counter = mem.store && !mem.indexed ? fill_loop_counter(pc) : NOT_A_FILL;
            if (counter != NOT_A_FILL)
                emit_claim_line(pc, w, &mem, counter);
            emit_mem(pc, w, &mem);
            if (wide_site(pc))
                map[B.count - 1u].pc |= MAP_WIDE;
        } else if (op == 46 || op == 47) {
            emit_multiple(pc, w);
        } else if ((alu = alu_form(w)) != ALU_NONE &&
                   !(alu >= ALU_CMP_A && F_D(w) >> 2 == CR_HOST)) {
            emit_alu(w, alu);
        } else if (op == 4 && xo == 1014) {
            emit_dcbz(pc, w);
        } else if (op == 59 || op == 63 || op == 4) {
            if (!emit_fp(pc, w))
                emit_interp(pc);
        } else if (op == 19 && xo == 150) {
            // isync
        } else if (op == 19 && !touches_host_cr(w) &&
                   (xo == 0 || xo == 33 || xo == 129 || xo == 193 || xo == 225 || xo == 257 ||
                    xo == 289 || xo == 417 || xo == 449)) {
            emit(w);
        } else if (op != 31 || !emit_system31(pc, w)) {
            emit_interp(pc);
            PpcInst in;
            if (!ppc_decode(w, &in)) {
                emit_cold(COLD_DISPATCH, pc + 4u);
                flow = FLOW_END;
            }
        }
        pc = next;
    }

    close_block();
    emit_side_exits();
    const uint32_t hot = s_len;
    s_blocks[s_block_count - 1u].host_end = s_bump + hot * 4u;
    emit_cold_part(hot, first_block);
    if (s_len > CODE_MAX || !commit_pair(s_bump, s_code, hot, s_cold_bump, s_code + hot, s_len - hot)) {
        WHBLogPrintf("cpu_xlate: block 0x%08X failed (%u words)", start_pc, s_len);
        s_status = PPC_XLATE_ERROR;
        return 0;
    }

    for (uint32_t i = 0; i < B.count; ++i) {
        const uint32_t line = (map[i].pc & WII_FASTMEM_MASK) >> 5;
        if (line < PHYS_LINES)
            s_code_lines[line >> 3] |= (uint8_t)(1u << (line & 7u));
        map[i].host += s_bump;
    }
    s_map_count += B.count;
    s_bump = (s_bump + hot * 4u + 31u) & ~31u;
    s_cold_bump += (s_len - hot) * 4u;
    return area_addr(s_blocks[first_block].host);
}

static uint32_t host_for(uint32_t pc) {
    const uint32_t host = find_host(pc);
    return host ? host : translate(pc);
}

// Last block starting at or before an offset in the hot part of the area.
static Block *block_at(uint32_t offset) {
    uint32_t lo = 0, hi = s_block_count;
    while (lo + 1u < hi) {
        const uint32_t mid = (lo + hi) / 2u;
        if (s_blocks[mid].host <= offset) lo = mid; else hi = mid;
    }
    return s_block_count ? &s_blocks[lo] : NULL;
}

static uint32_t pad_for(uint32_t host) {
    const uint32_t i = (host >> 2) % PAD_CAP;
    if (s_pads[i].host != host) {
        const Block *b = block_at(host - area_addr(0));
        s_pads[i].host = host;
        s_pads[i].pad = area_addr(b->pad);
    }
    return s_pads[i].pad;
}

static volatile uint32_t s_fault_host;

static BOOL on_memory_fault(OSContext *context) {
    if (context->srr0 - area_addr(0) >= s_area_size)
        return FALSE;
    s_fault_host = context->srr0;
    context->srr0 = s_stub_fault;
    return TRUE;
}

static bool accessed_ea(uint32_t w, uint32_t *ea) {
    const PpcContext *c = &s_jit.c;
    const uint32_t op = w >> 26, base = F_A(w) ? c->gpr[F_A(w)] : 0;
    MemOp m;
    if (decode_mem(w, &m))
        *ea = base + (m.indexed ? c->gpr[F_B(w)] : (uint32_t)mem_disp(w, &m));
    else if (op == 46 || op == 47)
        *ea = base + (uint32_t)(int32_t)(int16_t)w;
    else if ((op == 31 || op == 4) && ((w >> 1) & 0x3FFu) == 1014u)
        *ea = base + c->gpr[F_B(w)];
    else
        return false;
    return true;
}

static bool resolve_fault(uint32_t *pc) {
    const uint32_t fault = s_fault_host - area_addr(0);
    Block *b = block_at(fault);
    if (!b || fault >= b->host_end)
        return false;
    uint32_t i = b->count - 1u, ea;
    while (i && s_map[b->map + i].host > fault)
        --i;
    *pc = s_map[b->map + i].pc & ~MAP_WIDE;
    const bool was_wide = s_map[b->map + i].pc & MAP_WIDE;
    const bool memory = accessed_ea(wii_read_u32(*pc), &ea) && !wii_ea_is_mmio(ea | WII_MEM1_EA_UNCACHED) &&
                        wii_mem_range(ea, 1);
    mark_site(memory && !was_wide ? s_wide_sites : s_hardware_sites, *pc);
    ++s_session.memory_faults;

    const uint32_t retired = b->pc & ~1u;
    uint32_t *slot = jump_slot(retired);
    if (slot && *slot == area_addr(b->host))
        *slot = s_stub_dispatch;
    b->pc = retired | 1u;   // never matches a lookup again
    B.base = area_addr(b->host);
    s_len = 0;
    if (b->host_end - b->host >= 4u * 4u) {
        emit_exit(retired, s_stub_link, true);
        emit(B.base);
    } else {
        emit_exit(retired, s_stub_dispatch, false);
    }
    return commit(b->host, s_code, s_len);
}

static void enter_exception(PpcContext *c, uint32_t vector, uint32_t resume_pc) {
    c->srr0 = resume_pc;
    c->srr1 = c->msr;
    c->msr &= ~PPC_MSR_EXCEPTION_CLEAR;
    c->pc = vector;
}

static void deliver_interrupts(PpcContext *c, bool external) {
    const bool decrementer = ppc_decrementer_pending(c);
    if (!(c->msr & PPC_MSR_EE))
        return;
    if (external && wii_read_u32(PPC_EXTERNAL_VECTOR) != 0) {
        enter_exception(c, PPC_EXTERNAL_VECTOR, c->pc);
    } else if (decrementer && wii_read_u32(PPC_DECREMENTER_VECTOR) != 0) {
        ppc_decrementer_acknowledge_exception(c);
        enter_exception(c, PPC_DECREMENTER_VECTOR, c->pc);
    }
}

// The cycle budget bounds how many stores can run between flushes.
#define SLICE_CYCLES  200000u
#define HOST_SLICE_MS 20u
#define WGP_BUFFER    (SLICE_CYCLES * 8u + 0x4000u)
#define MAIL_BUFFER   (SLICE_CYCLES * 4u + 0x2000u)
static uint8_t  *s_wgp;
static uint32_t *s_mails;

static void flush_mails(void) {
    const uint32_t start = (uint32_t)(uintptr_t)s_mails, count = (s_jit.mail_ptr - start) / 4u;
    s_jit.mail_ptr = start;
    if (count)
        wii_audio_send_mails(s_mails, count);
}

static void flush_wgp(void) {
    const uint32_t start = (uint32_t)(uintptr_t)s_wgp;
    const uint32_t length = s_jit.wgp_ptr - start;
    s_jit.wgp_ptr = start;
    if (length)
        wii_mmio_wgp_write(s_wgp, length);
}

// Interpret the instruction at c->pc.
static bool interpret_one(PpcContext *c) {
    const uint32_t pc = c->pc, word = wii_read_u32(pc);
    ++s_session.interpreted;
    if (ppc_interp_step(c, word) == PPC_INTERP_ILLEGAL) {
        if (wii_read_u32(PPC_PROGRAM_VECTOR) != 0) {
            WHBLogPrintf("guest: program exception pc=0x%08X word=0x%08X", pc, word);
            enter_exception(c, PPC_PROGRAM_VECTOR, pc);
            return true;
        }
        s_session.stop = PPC_XSTOP_FAULT;
        s_session.last_pc = pc;
        s_session.last_word = word;
        return false;
    }
    if (word >> 26 == 31) {
        const uint32_t xo = (word >> 1) & 0x3FFu;
        if (xo == 982) {          // icbi
            const uint32_t ea = (F_A(word) ? c->gpr[F_A(word)] : 0u) + c->gpr[F_B(word)];
            if (line_bit(ea))
                ppc_xlate_invalidate_cache();
        }
    }
    return true;
}

static void skip_idle(PpcContext *c) {
    const bool ee = (c->msr & PPC_MSR_EE) != 0;
    if (ee && (wii_mmio_irq_pending() || ppc_decrementer_pending(c)))
        return;
    uint64_t max_cycles = UINT64_MAX, deadline;
    if (ee && ppc_decrementer_deadline(c, &deadline))
        max_cycles = guest_clock_cycles_until_timebase(deadline);
    if (max_cycles) guest_clock_skip_idle(max_cycles);
}

static void session_run(void) {
    PpcContext *c = &s_jit.c;
    void (*enter)(JitState *) = (void (*)(JitState *))(uintptr_t)s_stub_enter;
    uint32_t resume = 0;        // host address to continue at.
    uint32_t resume_pc = 0;
    uint32_t polls = 0;
    const OSTime started = OSGetTime();

    for (;;) {
        if (c->pc == s_stop_pc) { s_session.stop = PPC_XSTOP_STOP_PC; return; }
        if (guest_clock_at_limit()) { s_session.stop = PPC_XSTOP_TIME_LIMIT; return; }
        if (s_session.cycles >= s_max_cycles) { s_session.stop = PPC_XSTOP_BUDGET; return; }

        if (++polls % 64u == 0 && OSGetTime() - started > (OSTime)OSMillisecondsToTicks(HOST_SLICE_MS)) {
            s_session.stop = PPC_XSTOP_BUDGET;
            return;
        }

        ios_ipc_update();
        const bool external = wii_mmio_irq_pending();
        deliver_interrupts(c, external);

        uint32_t host = resume;
        if (!resume || c->pc != resume_pc) {
            host = host_for(c->pc);
            if (!host)
                return;
            host = pad_for(host);
        }
        resume = 0;

        uint64_t budget = guest_clock_cycles_until_event(), deadline;
        if (ppc_decrementer_deadline(c, &deadline)) {
            const uint64_t until = guest_clock_cycles_until_timebase(deadline);
            if (until < budget) budget = until;
        }
        if (budget > SLICE_CYCLES) budget = SLICE_CYCLES;
        // Generated code derives the timebase from its remaining cycles without carrying into
        // the upper word so no slice may cross that carry.
        const uint64_t timebase = ppc_timebase(c);
        const uint64_t to_carry = (0x100000000ull - (uint32_t)timebase) * GUEST_CLOCK_TB_DIVISOR;
        if (budget > to_carry) budget = to_carry;
        if (budget > s_max_cycles - s_session.cycles) budget = s_max_cycles - s_session.cycles;

        s_jit.cycles = (uint32_t)budget;
        s_jit.timebase_end = (uint32_t)timebase + (uint32_t)(budget / GUEST_CLOCK_TB_DIVISOR);
        s_jit.timebase_upper = (uint32_t)(timebase >> 32);
        s_jit.target = host;
        const uint32_t *return_slot = jump_slot(c->lr);
        s_jit.lr_host = return_slot ? *return_slot : s_stub_dispatch;
        s_jit.small_base[0] = wii_host_address(c->gpr[R_CYCLES]);
        s_jit.small_base[1] = wii_host_address(c->gpr[R_CTX]);
        s_jit.irq_hint = external || c->decrementer_exception_pending;
        enter(&s_jit);
        ++s_session.dispatches;
        if (s_jit.ctr_host && c->ctr == s_jit.ctr_host)
            c->ctr = s_jit.ctr_guest;

        const int32_t used = (int32_t)((uint32_t)budget - s_jit.cycles);
        const uint32_t spent = used > 0 ? (uint32_t)used : 0u;
        s_session.cycles += spent;
        guest_clock_advance(spent);
        flush_wgp();
        flush_mails();

        const uint32_t generation = s_generation;
        switch (s_jit.reason) {
        case EXIT_LINK: {
            const uint32_t request = *(const uint32_t *)(uintptr_t)s_jit.resume;
            const uint32_t slot = request & ~3u;
            host = host_for(c->pc);
            if (!host)
                return;
            if (generation == s_generation) {
                const uint32_t branch = op_b((int32_t)(host - slot)) | (request & 1u);
                commit(slot - area_addr(0), &branch, 1);
            }
            break;
        }
        case EXIT_INTERP: {
            const uint32_t pc = c->pc;
            if (!interpret_one(c))
                return;
            if (generation == s_generation && c->pc == pc + 4u) {
                resume = s_jit.resume;
                resume_pc = c->pc;
            }
            break;
        }
        case EXIT_RFI:
            if (c->pc != s_stop_pc) {
                host = host_for(c->pc);
                if (!host)
                    return;
                const uint32_t i = (c->pc >> 2) % RFI_TARGETS;
                s_jit.rfi[i].pad = pad_for(host);
                s_jit.rfi[i].pc = c->pc;
            }
            break;
        case EXIT_IDLE:
            skip_idle(c);
            break;
        case EXIT_FP:
            enter_exception(c, PPC_FP_VECTOR, c->pc);
            break;
        case EXIT_FAULT: {
            uint32_t pc;
            if (!resolve_fault(&pc)) {
                WHBLogPrintf("cpu_xlate: unattributed host fault at 0x%08X", s_fault_host);
                s_status = PPC_XLATE_ERROR;
                return;
            }
            c->pc = pc;
            if (!interpret_one(c))
                return;
            break;
        }
        default:
            break;
        }
    }
}

static struct {
    OSThread    thread;
    OSSemaphore start, done;
    uint8_t    *stack;
    bool        stop;
} s_runner;
#define RUNNER_STACK (128u * 1024u)

static int runner_thread(int argc, void *argv) {
    (void)argc; (void)argv;
    OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_THREAD, OS_EXCEPTION_TYPE_DSI, on_memory_fault);
    OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_THREAD, OS_EXCEPTION_TYPE_ALIGNMENT, on_memory_fault);
    const bool ready = translator_init();
    for (;;) {
        OSWaitSemaphore(&s_runner.start);
        if (s_runner.stop)
            return 0;
        if (ready)
            session_run();
        else
            s_status = PPC_XLATE_UNAVAILABLE;
        OSSignalSemaphore(&s_runner.done);
    }
}

static bool start_runner(void) {
    if (s_runner.stack)
        return true;
    s_runner.stack = memalign(16, RUNNER_STACK);
    if (!s_runner.stack)
        return false;
    OSInitSemaphore(&s_runner.start, 0);
    OSInitSemaphore(&s_runner.done, 0);
    s_runner.stop = false;
    if (!OSCreateThread(&s_runner.thread, runner_thread, 0, NULL, s_runner.stack + RUNNER_STACK,
                        RUNNER_STACK, 16, (OSThreadAttributes)(1u << OSGetCodegenCore()))) {
        free(s_runner.stack);
        s_runner.stack = NULL;
        return false;
    }
    OSSetThreadName(&s_runner.thread, "guest");
    OSResumeThread(&s_runner.thread);
    return true;
}

PpcXlateResult ppc_xlate_run(PpcContext *ctx, uint32_t stop_pc, uint64_t max_cycles,
                             PpcXlateSession *out) {
    if (!s_wgp) {
        s_mails = malloc(MAIL_BUFFER);
        s_wgp = s_mails ? memalign(32, WGP_BUFFER) : NULL;
        if (!s_wgp) {
            free(s_mails);
            return PPC_XLATE_ERROR;
        }
    }
    if (!start_runner())
        return PPC_XLATE_ERROR;
    if (stop_pc != s_stop_pc)
        ppc_xlate_invalidate_cache();
    memset(&s_session, 0, sizeof s_session);
    s_jit.c = *ctx;
    s_jit.wgp_ptr = (uint32_t)(uintptr_t)s_wgp;
    s_jit.mail_ptr = (uint32_t)(uintptr_t)s_mails;
    s_jit.dirty_page = (uint32_t)(uintptr_t)g_wii_dirty.page;
    s_jit.code_lines = (uint32_t)(uintptr_t)s_code_lines;
    s_stop_pc = stop_pc;
    s_max_cycles = max_cycles;
    s_status = PPC_XLATE_OK;
    OSSignalSemaphore(&s_runner.start);
    OSWaitSemaphore(&s_runner.done);

    *ctx = s_jit.c;
    if (out)
        *out = s_session;
    return s_status;
}

void ppc_xlate_shutdown(void) {
    if (s_runner.stack) {
        s_runner.stop = true;
        OSSignalSemaphore(&s_runner.start);
        OSJoinThread(&s_runner.thread, NULL);
        free(s_runner.stack);
        s_runner.stack = NULL;
    }
    s_ready = false;
    for (uint32_t i = 0; i < 2u; ++i) {
        if (!s_jump_backing[i])
            continue;
        const uint32_t host = JUMP_WINDOW + kJumpBanks[i].phys;
        OSUnmapMemory(host, kJumpBanks[i].size);
        OSFreeVirtAddr(host, kJumpBanks[i].size);
        free(s_jump_backing[i]);
        s_jump_backing[i] = NULL;
    }
}

// Self test: run each guest program through the interpreter and the translator from the same
// state, then verify both are identical
static const uint32_t kTestAlu[] = {
    0x3C601234, 0x60635678, 0x39A0FFFB, 0x39C0004D, 0x39E00003, 0x7C701B78, 0x3A308000,
    0x38400009, 0x7DCE6A14, 0x7DEF71D6, 0x7E0F8050, 0x7C908814, 0x7CAE7914, 0x20CD000A,
    0x7CE20194, 0x506E442E, 0x55CF28F8, 0x7DD07BB8, 0x7E111E70, 0x7E280034, 0x7D2D00D0,
    0x7D4313D6, 0x7D637B96, 0x2E0E0005, 0x7D0E7840, 0x7C0D1000, 0x7D800026, 0x7C618120,
    0x7E400026, 0x4C201382, 0x4CC63182, 0x7E600026, 0x7C8103A6, 0x7E8102A6, 0x7DE903A6,
    0x7EA902A6, 0x71D600FF, 0x66378000, 0x7E180774, 0x7C791030, 0x7DDA8279, 0x1F6EFFF9,
    0x7F838016,
};
static const uint32_t kTestMem[] = {
    0x3C609000, 0x60632000, 0x3C80D000, 0x60842000, 0x3CA01000, 0x60A52000, 0x3CC089AB,
    0x60C6CDEF, 0x90C30000, 0x80E40000, 0xA1050002, 0xA9230000, 0x89440001, 0x94630010,
    0x9463FFF0, 0x85630010, 0x39800008, 0x7CC3612E, 0x7DA3642C, 0x7DA3672C, 0x7DC3622E,
    0x7DE362AE, 0x91C3000C, 0x7DE361AE, 0x7E03606E, 0x7C711B78, 0x92110004, 0x82430004,
    0x3A310004, 0x82710000, 0x96310004, 0x82910000, 0xBDA30040, 0x39A00000, 0x39C00000,
    0x3A000000, 0x3BE00000, 0xB9A30040, 0x82A03100, 0x98C30020, 0x8EC30020, 0xB0C30002,
    0xA6E30002, 0x3B000040, 0x7F181A14, 0x7C00C7EC, 0x83380004, 0x3B400008, 0x7C7B1B78,
    0x7F5BD06E, 0x39C00008, 0x7C7C1B78, 0x7DDC706E, 0x3BA0000C, 0x7C6F1B78, 0x7FAFEAEE,
};
static const uint32_t kTestFlow[] = {
    0x38800000, 0x38A00005, 0x7CA903A6, 0x38C00000, 0x38C60001, 0x7C843214, 0x4200FFF8,
    0x48000029, 0x2E040064, 0x41910008, 0x38E00001, 0x2C04001E, 0x41820008, 0x39000008,
    0x392A005C, 0x7D2903A6, 0x4E800420, 0x7D6802A6, 0x7C842214, 0x2C04001E, 0x4D820020,
    0x3980000C, 0x4E800020, 0x39C00003, 0x7DCF7378, 0x35CEFFFF, 0x7DEF7214, 0x4082FFF8,
    0x48000008, 0x3A000063, 0x7E2000A6, 0x62310000, 0x7E200124, 0x7DF143A6, 0x7E5142A6,
};
static const uint32_t kTestFp[] = {
    0x3C609000, 0x60632100, 0x3C804040, 0x90830000, 0x3CA04000, 0x90A30004, 0x3CC00004,
    0x60C60004, 0x7CD2E3A6, 0xE0230000, 0x1041082A, 0x10620872, 0xF0630008, 0xF043A010,
    0xC0830000, 0xC8A30008, 0xECC40132, 0xFCE0301E, 0xD8E30018, 0x38E0001C, 0x60000000,
    0x81030008, 0x8123000C, 0x8143001C, 0x89630010, 0x7CE33FAE, 0x8183001C, 0xFE043040,
    0x7DC00026,
};
static const uint32_t kTestHw[] = {
    0x3C609000, 0x60632200, 0x38E00002, 0x7CE903A6, 0x38A000A5, 0x80830000, 0x98A40000,
    0x90640000, 0x38630004, 0x4200FFF0, 0x3CC0CC01, 0x90A68000, 0x3D00CD00, 0x39286C00,
    0x90A90008, 0x81490008, 0x3D60E000, 0x90AB0040, 0x818B0040, 0x39A00010, 0x99A68000,
    0x90A68000, 0x39C68000, 0xF0AE0000, 0xD0CE0000, 0xD8E68000, 0x39E00000, 0x7D0F77AE,
    0x7D2E7D2E, 0x114F700E,
};
static const uint32_t kTestStack[] = {
    0x3C209000, 0x60212400, 0x3A400055, 0x39C00044, 0x7C3F0B78, 0x9421FFC0, 0x9241003C,
    0x91C10038, 0xBF410020, 0x38610010, 0x90230000, 0x80810010, 0x7C320B78, 0x92520014,
    0x84B20004, 0x7CC19050, 0x7CE19214, 0x7C019040, 0x7D000026, 0x3920FFE0, 0x7C21496E,
    0x91210008, 0x80210000, 0x8141FFE8, 0x7C2B0B78, 0x542C0034, 0xBB410020, 0x81C10038,
    0x8241003C, 0x38210040, 0x7DFF0850, 0x3E00E000, 0x3A200077, 0x92300040, 0x82700040,
    0x9421FFF0, 0x82810000, 0x80210000,
};

static const uint32_t kTestCalls[] = {
    0x7FE802A6, 0x3D609000, 0x616B2100, 0x3A800003, 0x38800000, 0x38AA007C, 0x48000065,
    0x48000085, 0x7CA903A6, 0x4E800421, 0x7CC902A6, 0x4E800421, 0x7CA803A6, 0x38E00007,
    0x7CE903A6, 0x4E800021, 0x7D0902A6, 0x7D2802A6, 0x48000081, 0x48000085, 0x3694FFFF,
    0x4082FFC4, 0x39200004, 0x7D2903A6, 0x4800001D, 0x85AB0004, 0x4200FFF8, 0x7FE803A6,
    0x7D8802A6, 0x7DC902A6, 0x48000060, 0x38840001, 0x4E800020, 0x2C040005, 0x4D800020,
    0x38840064, 0x2C040032, 0x4D810020, 0x388403E8, 0x4E800020, 0x7C0802A6, 0x900B0040,
    0x91AB0044, 0x4BFFFFD1, 0x4BFFFFD5, 0x800B0040, 0x81AB0044, 0x7C0803A6, 0x38840002,
    0x4E800020, 0x38840003, 0x4BFFFFB0, 0x7CA903A6, 0x4E800420,
};

static const uint32_t kTestFill[] = {
    0x3C609000, 0x60632000, 0x38E05A5A, 0x38830044, 0x38000003, 0x90E40004, 0x3400FFFF,
    0x90E40008, 0x90E4000C, 0x90E40010, 0x90E40014, 0x90E40018, 0x90E4001C, 0x94E40020,
    0x4082FFDC, 0x38830110, 0x38000002, 0x7C0903A6, 0x90E40000, 0x90040004, 0x90E40008,
    0x9084000C, 0x90E40010, 0x90E40014, 0x90E40018, 0x90E4001C, 0x38840020, 0x4200FFDC,
    0x3CA0D000, 0x60A52180, 0x38000002, 0x90E50000, 0x90E50004, 0x90E50008, 0x90E5000C,
    0x90E50010, 0x90E50014, 0x90E50018, 0x90E5001C, 0x38A50020, 0x3400FFFF, 0x4082FFD8,
    0x38C30240, 0x38000002, 0x7C0903A6, 0xD8260000, 0xD8460008, 0xD8660010, 0xDC860018,
    0x38C60008, 0x4200FFEC, 0x38C302A0, 0x38000002, 0x7C0903A6, 0x90E60000, 0x90E60004,
    0x90E60008, 0x90E6000C, 0x90E60010, 0x90E60014, 0x90E60018, 0x38C60020, 0x4200FFE0,
    0x38C302F8, 0x38000002, 0x7C0903A6, 0x90E60000, 0x90E60004, 0x90E60008, 0x90E6000C,
    0x90E60010, 0x90E60014, 0x90E60018, 0x90E6001C, 0x38C60028, 0x4200FFDC, 0x38C30388,
    0x38000001, 0x90E60000, 0x90E60004, 0x90E60008, 0x90E6000C, 0x90E60010, 0x90E60014,
    0x90E60018, 0x90E6001C, 0x38C60020, 0x3400FFFF, 0x4082FFD8, 0x7C001FAC, 0x7C0607AC,
    0x7C9AE3A6, 0x7D1AE2A6,
};

#define TEST_CODE 0x80006000u
#define TEST_DATA 0x90002000u
#define TEST_DATA_SIZE 0x400u

static void seed_test(PpcContext *c, uint32_t end) {
    memset(c, 0, sizeof *c);
    for (uint32_t i = 0; i < TEST_DATA_SIZE; i += 4u)
        wii_write_u32(TEST_DATA + i, i * 0x01030507u);
    wii_write_u32(TEST_DATA + 0x200u, TEST_DATA + 0x300u);
    wii_write_u32(TEST_DATA + 0x204u, WII_MMIO_WGP_EA);
    wii_mmio_reset();
    for (uint32_t i = 0; i < 32u; ++i) {
        c->gpr[i] = 0x01010101u * i;
        c->fpr[i].d = c->ps1[i] = (double)i;
    }
    c->gpr[10] = TEST_CODE;
    c->msr = PPC_MSR_FP;
    c->pc = TEST_CODE;
    c->lr = end;
}

static bool compare_test(const char *name, const uint32_t *code, uint32_t bytes) {
    static uint8_t want_memory[TEST_DATA_SIZE], got_memory[TEST_DATA_SIZE];
    static uint8_t want_wgp[64];
    const uint32_t end = TEST_CODE + bytes;
    PpcContext want, got;
    uint32_t executed, want_length, got_length;

    wii_mem_write(TEST_CODE, code, bytes);
    seed_test(&want, end);
    if (ppc_interp_run(&want, end, 1000, &executed) != PPC_INTERP_STOP) {
        WHBLogPrintf("cpu_xlate: %s oracle stopped at 0x%08X", name, want.pc);
        return false;
    }
    wii_mem_read(want_memory, TEST_DATA, TEST_DATA_SIZE);
    const uint8_t *wgp = wii_mmio_wgp_data(&want_length);
    if (want_length > sizeof want_wgp)
        return false;
    memcpy(want_wgp, wgp, want_length);

    bool ok = true;
    for (uint32_t pass = 0; pass < 2u; ++pass) {
        PpcXlateSession session;
        seed_test(&got, end);
        ppc_xlate_invalidate_cache();
        const PpcXlateResult r = ppc_xlate_run(&got, end, 100000, &session);
        if (r != PPC_XLATE_OK || session.stop != PPC_XSTOP_STOP_PC) {
            WHBLogPrintf("cpu_xlate: %s run r=%d stop=%d pc=0x%08X", name, r, session.stop, got.pc);
            return false;
        }
        wii_mem_read(got_memory, TEST_DATA, TEST_DATA_SIZE);
        for (uint32_t i = 0; i < 32u; ++i) {
            if (got.gpr[i] != want.gpr[i]) {
                WHBLogPrintf("cpu_xlate: %s r%u got=%08X want=%08X", name, i, got.gpr[i], want.gpr[i]);
                ok = false;
            }
            if (got.fpr[i].u != want.fpr[i].u || got.ps1[i] != want.ps1[i]) {
                WHBLogPrintf("cpu_xlate: %s f%u got=%016llX want=%016llX", name, i,
                             (unsigned long long)got.fpr[i].u, (unsigned long long)want.fpr[i].u);
                ok = false;
            }
        }
        if (got.cr != want.cr || got.xer != want.xer || got.lr != want.lr || got.ctr != want.ctr) {
            WHBLogPrintf("cpu_xlate: %s cr %08X/%08X xer %08X/%08X lr %08X/%08X ctr %08X/%08X", name,
                         got.cr, want.cr, got.xer, want.xer, got.lr, want.lr, got.ctr, want.ctr);
            ok = false;
        }
        for (uint32_t i = 0; i < TEST_DATA_SIZE; ++i) {
            if (got_memory[i] != want_memory[i]) {
                WHBLogPrintf("cpu_xlate: %s memory +0x%X got=%02X want=%02X", name, i,
                             got_memory[i], want_memory[i]);
                ok = false;
                break;
            }
        }
        wgp = wii_mmio_wgp_data(&got_length);
        if (got_length != want_length || memcmp(wgp, want_wgp, want_length) != 0) {
            WHBLogPrintf("cpu_xlate: %s write-gather %u/%u bytes", name, got_length, want_length);
            ok = false;
        }
    }
    return ok;
}

static bool exception_test(void) {
    static const uint32_t code[] = {0xFC20102Au, 0x60000000u};          // fadd f1,f0,f2
    static const uint32_t handler[] = {0x38600007u, 0x7C7A02A6u, 0x7C9B02A6u, 0x60842000u,
                                       0x7C9B03A6u, 0x4C000064u};
    PpcContext c;
    PpcXlateSession session;
    const uint32_t end = TEST_CODE + sizeof code;
    wii_mem_write(TEST_CODE, code, sizeof code);
    wii_mem_write(PPC_FP_VECTOR, handler, sizeof handler);  // read srr0/1, set FP, rfi
    seed_test(&c, end);
    c.msr = PPC_MSR_EE;
    ppc_xlate_invalidate_cache();
    const PpcXlateResult r = ppc_xlate_run(&c, end, 100000, &session);
    bool ok = r == PPC_XLATE_OK && session.stop == PPC_XSTOP_STOP_PC && c.gpr[3] == TEST_CODE &&
              c.gpr[4] == (PPC_MSR_EE | PPC_MSR_FP) && c.fpr[1].d == 2.0 &&
              c.msr == (PPC_MSR_EE | PPC_MSR_FP);
    if (!ok)
        WHBLogPrintf("cpu_xlate: fp-unavailable r=%d stop=%d pc=%08X r3=%08X r4=%08X msr=%08X", r,
                     session.stop, c.pc, c.gpr[3], c.gpr[4], c.msr);

    static const uint32_t patch[] = {0x90A40000u, 0x7C0027ACu, 0x38600001u, 0x4E800020u};
    const uint32_t routine = TEST_CODE + 8u;                 // li r3,1 ; blr
    wii_mem_write(TEST_CODE, patch, sizeof patch);
    ppc_xlate_invalidate_cache();
    seed_test(&c, end + 0x100u);
    c.pc = routine;
    ok &= ppc_xlate_run(&c, end + 0x100u, 1000, &session) == PPC_XLATE_OK && c.gpr[3] == 1u;
    c.pc = TEST_CODE;
    c.gpr[4] = routine;
    c.gpr[5] = 0x38600002u;                                  // li r3,2
    const PpcXlateResult patched = ppc_xlate_run(&c, end + 0x100u, 1000, &session);
    if (patched != PPC_XLATE_OK || wii_read_u32(routine) != 0x38600002u) {
        WHBLogPrintf("cpu_xlate: icbi run r=%d", patched);
        ok = false;
    }
    c.pc = routine;
    ppc_xlate_run(&c, end + 0x100u, 1000, &session);
    if (c.gpr[3] != 2u) {
        WHBLogPrintf("cpu_xlate: icbi left stale code, r3=%u", c.gpr[3]);
        ok = false;
    }
    for (uint32_t i = 0; i < sizeof handler; i += 4u)
        wii_write_u32(PPC_FP_VECTOR + i, 0);
    return ok;
}

// Run `code` with `handler` installed at `vector` until it falls through to its end.
static bool run_with_vector(const char *name, uint32_t vector, const uint32_t handler[4],
                            const uint32_t *code, uint32_t bytes, PpcContext *c) {
    uint32_t saved[4];
    PpcXlateSession session;
    wii_mem_read(saved, vector, sizeof saved);
    wii_mem_write(vector, handler, sizeof saved);
    wii_mem_write(TEST_CODE, code, bytes);
    ppc_xlate_invalidate_cache();
    const PpcXlateResult r = ppc_xlate_run(c, TEST_CODE + bytes, 1000000, &session);
    wii_mem_write(vector, saved, sizeof saved);
    const bool ok = r == PPC_XLATE_OK && session.stop == PPC_XSTOP_STOP_PC && c->gpr[3] != 0;
    if (!ok)
        WHBLogPrintf("cpu_xlate: %s r=%d stop=%d pc=%08X r3=%08X msr=%08X", name, r, session.stop,
                     c->pc, c->gpr[3], c->msr);
    return ok;
}

static bool delivery_test(void) {
    enum { RFI = 0x4C000064u, COUNT = 0x38630001u, TEST_R3 = 0x2C030000u, WAIT = 0x4182FFFCu };
    PpcContext c;
    bool ok = true;

    static const uint32_t dec_code[] = {0x7C9603A6u, TEST_R3, WAIT};
    static const uint32_t dec_handler[4] = {COUNT, RFI};
    seed_test(&c, TEST_CODE + sizeof dec_code);
    c.msr |= PPC_MSR_EE;
    c.gpr[3] = 0;
    c.gpr[4] = 100;
    ok &= run_with_vector("decrementer", PPC_DECREMENTER_VECTOR, dec_handler, dec_code,
                          sizeof dec_code, &c);

    static const uint32_t ipc_code[] = {0x90E80000u, 0x91280004u, TEST_R3, WAIT};
    static const uint32_t ipc_handler[4] = {0x90A60000u, COUNT, RFI};
    const uint32_t block = TEST_DATA, path = TEST_DATA + 0x40u;
    wii_mmio_reset();
    seed_test(&c, TEST_CODE + sizeof ipc_code);
    wii_mem_write(path, "/dev/nope", 10);
    wii_write_u32(block, IOS_CMD_OPEN);
    wii_write_u32(block + 0x0Cu, path);
    wii_write_u32(block + 0x10u, 0);
    wii_mmio_write(WII_MMIO_PI_INTMR, WII_MMIO_PI_IPC, 4);
    c.msr |= PPC_MSR_EE;
    c.gpr[3] = c.gpr[5] = 0;
    c.gpr[6] = WII_MMIO_PI_INTMR;
    c.gpr[7] = block & 0x3FFFFFFFu;
    c.gpr[8] = WII_MMIO_IPC_PPCMSG;
    c.gpr[9] = WII_MMIO_IPC_CTRL_X1 | WII_MMIO_IPC_CTRL_IY1;
    ok &= run_with_vector("ipc reply interrupt", PPC_EXTERNAL_VECTOR, ipc_handler, ipc_code,
                          sizeof ipc_code, &c);
    if (wii_read_u32(block + 4u) != (uint32_t)IOS_IPC_ENOENT || c.gpr[3] != 1u) {
        WHBLogPrintf("cpu_xlate: ipc result=%08X interrupts=%u", wii_read_u32(block + 4u), c.gpr[3]);
        ok = false;
    }
    wii_mmio_reset();

    static const struct { uint32_t word, ea; } kFlushes[] = {
        {0x7C00186Cu, TEST_DATA},             // dcbst 0,r3
        {0x7C0518ACu, TEST_DATA + 0x3000u},   // dcbf r5,r3
        {0x7C027BACu, TEST_DATA + 0x5000u},   // dcbi r2,r15
        {0x7C0D10ACu, TEST_DATA + 0x8000u},   // dcbf r13,r2
    };
    for (uint32_t i = 0; i < sizeof kFlushes / sizeof kFlushes[0]; ++i) {
        PpcXlateSession flush_session;
        const uint32_t code[] = {kFlushes[i].word};
        const uint32_t ea = kFlushes[i].ea;
        wii_mem_write(TEST_CODE, code, sizeof code);
        seed_test(&c, TEST_CODE + sizeof code);
        c.gpr[3] = i == 1u ? ea - 0x40u : ea;
        c.gpr[5] = 0x40u;
        c.gpr[2] = i == 2u ? ea - 0x80u : 0x100u;
        c.gpr[15] = 0x80u;
        c.gpr[13] = ea - 0x100u;
        wii_dirty_tick();
        const uint32_t since = wii_dirty_now();
        const bool clean = !wii_dirty_since(ea, 1u, since);
        ppc_xlate_invalidate_cache();
        const PpcXlateResult r = ppc_xlate_run(&c, TEST_CODE + sizeof code, 1000, &flush_session);
        if (!clean || r != PPC_XLATE_OK || !wii_dirty_since(ea, 1u, since) ||
            wii_dirty_since(ea + 0x1000u, 1u, since)) {
            WHBLogPrintf("cpu_xlate: flush %u of 0x%08X was not recorded r=%d", i, ea, r);
            ok = false;
        }
    }

    static const uint32_t call_code[] = {0x38600000u, 0x38A00003u, 0x7CA903A6u, 0x44000002u,
                                         0x4200FFFCu, 0x7CC802A6u};
    static const uint32_t call_handler[4] = {COUNT, RFI};
    seed_test(&c, TEST_CODE + sizeof call_code);
    c.msr |= PPC_MSR_EE;
    ok &= run_with_vector("system call", PPC_SYSCALL_VECTOR, call_handler, call_code,
                          sizeof call_code, &c);
    if (c.gpr[3] != 3u || c.gpr[6] != TEST_CODE + sizeof call_code || !(c.msr & PPC_MSR_EE)) {
        WHBLogPrintf("cpu_xlate: system calls=%u lr=%08X msr=%08X", c.gpr[3], c.gpr[6], c.msr);
        ok = false;
    }

    static const uint32_t retired_code[] = {0x3CC0CC01u, 0x38E00028u, 0x48000019u, 0x98A68000u,
                                            0x38E7FFFFu, 0x2C070000u, 0x4082FFF0u, 0x48000008u,
                                            0x4E800020u};
    const uint32_t fresh = TEST_CODE + 0x800u;    // earlier tests marked sites at TEST_CODE
    const uint32_t retired_end = fresh + sizeof retired_code;
    wii_mem_write(fresh, retired_code, sizeof retired_code);
    ppc_xlate_invalidate_cache();
    wii_mmio_reset();
    seed_test(&c, retired_end);
    c.pc = fresh;
    PpcXlateSession retired_session;
    const PpcXlateResult retired_result = ppc_xlate_run(&c, retired_end, 1000, &retired_session);
    uint32_t stored = 0;
    wii_mmio_wgp_data(&stored);
    if (retired_result != PPC_XLATE_OK || stored != 40u || c.gpr[7] != 0 ||
        retired_session.dispatches > 20u) {
        WHBLogPrintf("cpu_xlate: retired store r=%d bytes=%u left=%u dispatches=%u", retired_result,
                     stored, c.gpr[7], (unsigned)retired_session.dispatches);
        ok = false;
    }

    static const uint32_t copies_code[] = {0x90A60000u, 0x39080001u, 0x90A60004u, 0x39080001u};
    const uint32_t copies = TEST_CODE + 0xA00u, copies_end = copies + sizeof copies_code;
    wii_mem_write(copies, copies_code, sizeof copies_code);
    ppc_xlate_invalidate_cache();
    for (uint32_t i = 0; i < 6u; ++i) {
        PpcXlateSession session;
        seed_test(&c, copies_end);
        c.pc = copies + (i & 1u) * 8u;
        c.gpr[6] = (i < 2u ? 0x80000000u : 0xC0000000u) | ((TEST_CODE + 0xB00u) & WII_FASTMEM_MASK);
        const PpcXlateResult r = ppc_xlate_run(&c, copies_end, 1000, &session);
        if (r != PPC_XLATE_OK || (i >= 4u && (session.interpreted || session.memory_faults))) {
            WHBLogPrintf("cpu_xlate: store copies run %u r=%d interpreted=%u faults=%u", i, r,
                         (unsigned)session.interpreted, (unsigned)session.memory_faults);
            ok = false;
        }
    }

    static const uint32_t pair_code[] = {0x48000021u, 0x90A60000u, 0x39080001u, 0x90A60004u,
                                         0x38E7FFFFu, 0x2C070000u, 0x4082FFE8u, 0x48000008u,
                                         0x4E800020u};
    const uint32_t pair = TEST_CODE + 0xA80u, pair_end = pair + sizeof pair_code;
    wii_mem_write(pair, pair_code, sizeof pair_code);
    ppc_xlate_invalidate_cache();
    seed_test(&c, pair_end);
    c.pc = pair;
    c.gpr[6] = 0xC0000000u | ((TEST_CODE + 0xB00u) & WII_FASTMEM_MASK);
    c.gpr[7] = 40u;
    PpcXlateSession pair_session;
    const PpcXlateResult pair_result = ppc_xlate_run(&c, pair_end, 1000, &pair_session);
    if (pair_result != PPC_XLATE_OK || c.gpr[7] != 0 || pair_session.interpreted > 4u ||
        pair_session.dispatches > 20u) {
        WHBLogPrintf("cpu_xlate: store pair r=%d left=%u interpreted=%u dispatches=%u", pair_result,
                     c.gpr[7], (unsigned)pair_session.interpreted, (unsigned)pair_session.dispatches);
        ok = false;
    }

    static const uint32_t rfi_code[] = {0x38E00028u, 0x7CE903A6u, 0x7CA000A6u, 0x7CBB03A6u,
                                        0x48000005u, 0x7CC802A6u, 0x38C60014u, 0x7CDA03A6u,
                                        RFI,         0x38E00000u, 0x4200FFE8u};
    const uint32_t rfi_start = TEST_CODE + 0x900u, rfi_end = rfi_start + sizeof rfi_code;
    wii_mem_write(rfi_start, rfi_code, sizeof rfi_code);
    ppc_xlate_invalidate_cache();
    seed_test(&c, rfi_end);
    c.pc = rfi_start;
    PpcXlateSession rfi_session;
    const PpcXlateResult rfi_result = ppc_xlate_run(&c, rfi_end, 1000, &rfi_session);
    if (rfi_result != PPC_XLATE_OK || c.pc != rfi_end || c.gpr[7] != 40u || c.ctr != 0 ||
        c.lr != rfi_start + 0x14u || rfi_session.dispatches > 20u) {
        WHBLogPrintf("cpu_xlate: rfi r=%d pc=%08X r7=%u ctr=%u lr=%08X dispatches=%u", rfi_result,
                     c.pc, c.gpr[7], c.ctr, c.lr, (unsigned)rfi_session.dispatches);
        ok = false;
    }

    static const uint32_t mail_code[] = {0x38E0000Au, 0x7CE903A6u, 0x3D609000u, 0x616B1FFCu,
                                         0x3C80CC00u, 0x846B0004u, 0x5460843Eu, 0xB0045000u, 0xA1045000u,
                                         0xB0645002u, 0xA1245000u, 0xA1445002u, 0x81843004u, 0x4200FFDCu};
    static const uint32_t mails[10] = {0x80F3A001u, TEST_DATA & 0x3FFFFFFFu, 0x80F3C002u, 0, 0x80F3A002u, 0x40u,
                                       0x80F3B002u, 0, 0x80F3D001u, 0x89ABCDEFu & 0x8000FFFFu};
    const uint32_t mail_start = TEST_CODE + 0xC00u, mail_end = mail_start + sizeof mail_code;
    wii_mem_write(mail_start, mail_code, sizeof mail_code);
    ppc_xlate_invalidate_cache();
    seed_test(&c, mail_end);
    wii_mem_write(TEST_DATA, mails, sizeof mails);
    wii_mmio_write(WII_MMIO_PI_INTMR, WII_MMIO_PI_IPC, 4);
    c.pc = mail_start;
    PpcXlateSession mail_session;
    const uint32_t rom = dsp_hle_current_ucode();
    const PpcXlateResult mail_result = ppc_xlate_run(&c, mail_end, 1000, &mail_session);
    if (mail_result != PPC_XLATE_OK || dsp_hle_current_ucode() == rom || c.gpr[8] != 0x8000u ||
        c.gpr[9] != 0 || c.gpr[10] != 0xCDEFu || c.gpr[12] != WII_MMIO_PI_IPC || mail_session.interpreted) {
        WHBLogPrintf("cpu_xlate: mails r=%d ucode=%08X r8=%X r9=%X r10=%X r12=%X interpreted=%u", mail_result,
                     dsp_hle_current_ucode(), c.gpr[8], c.gpr[9], c.gpr[10], c.gpr[12],
                     (unsigned)mail_session.interpreted);
        ok = false;
    }
    wii_mmio_reset();

    static const uint32_t bad_code[] = {0x00000000u, 0x60000000u};
    static const uint32_t bad_handler[4] = {0x7C7A02A6u, 0x38830004u, 0x7C9A03A6u, RFI};
    seed_test(&c, TEST_CODE + sizeof bad_code);
    ok &= run_with_vector("program exception", PPC_PROGRAM_VECTOR, bad_handler, bad_code,
                          sizeof bad_code, &c);
    ok &= c.gpr[3] == TEST_CODE;
    return ok;
}

bool ppc_xlate_selftest(void) {
    bool ok = compare_test("alu", kTestAlu, sizeof kTestAlu);
    ok &= compare_test("mem", kTestMem, sizeof kTestMem);
    ok &= compare_test("fill", kTestFill, sizeof kTestFill);
    ok &= compare_test("flow", kTestFlow, sizeof kTestFlow);
    ok &= compare_test("fp", kTestFp, sizeof kTestFp);
    ok &= compare_test("hw", kTestHw, sizeof kTestHw);
    ok &= compare_test("stack", kTestStack, sizeof kTestStack);
    ok &= exception_test();
    ok &= delivery_test();
    ok &= compare_test("calls", kTestCalls, sizeof kTestCalls);
    ppc_xlate_invalidate_cache();
    wii_mmio_reset();
    return ok;
}
