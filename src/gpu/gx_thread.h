// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_GPU_GX_THREAD_H
#define RISTRETTO_GPU_GX_THREAD_H

#include <stdbool.h>
#include <stdint.h>

#include "gpu/gx_submit.h"

// The proper GX2 stuff (including GX2 ownership).

bool gx_thread_start(void);

void gx_thread_stop(bool release);

// Run `fn` on the graphics thread.
void gx_thread_call(void (*fn)(void *user), void *user);

// Take part in foreground changes from now on.
void gx_thread_follow_procui(void);

// Stop using GX2, waiting until that is so, or carry on.
bool gx_thread_hold(bool hold);

bool gx_thread_begin_drawing(const GXDrawCallbacks *callbacks, uint32_t scale);
void gx_thread_end_drawing(void);

bool gx_thread_begin_guest(const GXDrawCallbacks *callbacks, uint32_t scale);

void gx_thread_push(void *user, const uint8_t *bytes, uint32_t len);

bool gx_thread_busy(void);

void gx_thread_set_display(uint32_t xfb_ea, uint32_t lines, bool idle_pattern);

// 4:3 mode
void gx_thread_set_narrow(bool narrow);

// Diagnostics information
const GXSubmitter *gx_thread_submitter(void);

#endif  // RISTRETTO_GPU_GX_THREAD_H
