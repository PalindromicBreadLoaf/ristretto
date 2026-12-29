// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_GPU_GX_STREAM_H
#define RISTRETTO_GPU_GX_STREAM_H

#include <stdbool.h>
#include <stdint.h>

// Memory the GPU reads while the CPU moves on

#ifdef __cplusplus
extern "C" {
#endif

bool gx_stream_init(void);
void gx_stream_shutdown(bool wait_for_gpu);

void *gx_stream_alloc(uint32_t size);

#define GX_STREAM_MAX_RESERVE (4u * 1024u * 1024u)
void *gx_stream_reserve(uint32_t size);
void  gx_stream_commit(uint32_t used);

void  gx_stream_flush(const void *data, uint32_t size);

void gx_stream_retire(void *memory);
void gx_stream_collect(bool wait);

#ifdef __cplusplus
}
#endif

#endif  // RISTRETTO_GPU_GX_STREAM_H
