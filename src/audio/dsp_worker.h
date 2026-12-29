// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_AUDIO_DSP_WORKER_H
#define RISTRETTO_AUDIO_DSP_WORKER_H

#include <stdbool.h>

bool dsp_worker_start(void);
void dsp_worker_stop(void);

void dsp_worker_run(void (*job)(void *arg), void *arg);
bool dsp_worker_busy(void);
void dsp_worker_wait(void);

#endif  // RISTRETTO_AUDIO_DSP_WORKER_H
