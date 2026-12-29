// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_GPU_GPU_LOAD_H
#define RISTRETTO_GPU_GPU_LOAD_H

#include <stdbool.h>

// Estimates how busy the GPU is in the cheapest way I could think of.

bool gpu_load_start(void);
void gpu_load_stop(void);

void gpu_load_pause(bool paused);

unsigned gpu_load_take(void);

#endif  // RISTRETTO_GPU_GPU_LOAD_H
