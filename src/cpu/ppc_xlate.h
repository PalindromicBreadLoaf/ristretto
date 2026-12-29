// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_CPU_PPC_XLATE_H
#define RISTRETTO_CPU_PPC_XLATE_H

#include <stdbool.h>
#include <stdint.h>

#include "cpu/ppc_interp.h"

// Mostly identity binary translator. The point is to translate as little as possible
// so that as much can be run natively. To achieve this, registers reside in the same
// place they would on Wii and blocks can branch directly to each other. Only hardware
// accesses, privileged ops, and timed events are given to C code to deal with.

typedef enum {
    PPC_XLATE_OK,
    PPC_XLATE_UNAVAILABLE,  // codegen area or guest memory mapping not present
    PPC_XLATE_ERROR,        // codegen drive failed
} PpcXlateResult;

// Why a session ended.
typedef enum {
    PPC_XSTOP_STOP_PC,
    PPC_XSTOP_BUDGET,
    PPC_XSTOP_FAULT,       // an instruction neither translator nor interpreter handles
    PPC_XSTOP_TIME_LIMIT,  // guest time reached the host's time limit
} PpcXlateStop;

typedef struct {
    PpcXlateStop stop;
    uint32_t last_pc;        // guest PC of the faulting instruction (FAULT)
    uint32_t last_word;      // guest instruction word at last_pc (FAULT)
    uint64_t cycles;         // guest cycles executed by translated code
    uint32_t interpreted;    // single instructions handed to the interpreter
    uint32_t dispatches;     // returns from generated code to C
    uint32_t memory_faults;  // accesses first found to be hardware by faulting
} PpcXlateSession;

PpcXlateResult ppc_xlate_run(PpcContext *ctx, uint32_t stop_pc, uint64_t max_cycles,
                             PpcXlateSession *out);

void ppc_xlate_invalidate_cache(void);

void ppc_xlate_shutdown(void);

bool ppc_xlate_selftest(void);

#endif  // RISTRETTO_CPU_PPC_XLATE_H
