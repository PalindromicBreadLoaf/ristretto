// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_GPU_GX_VS_BIND_H
#define RISTRETTO_GPU_GX_VS_BIND_H

#include <stdbool.h>
#include <stdint.h>

#include "gpu/gx2_bind.h"
#include "gpu/gx_transform.h"
#include "gpu/gx_vs_gen.h"

// Built vertex programs

const Gx2VertexProgram *gx_vs_program(const GXVsKey *key, const GXGatherFormat *format);
void gx_vs_free_programs(void);

void gx_vs_set_rows(uint32_t first, const float (*rows)[4], uint32_t count);
void gx_vs_touch_rows(void);
void gx_vs_upload_rows(void);

#endif  // RISTRETTO_GPU_GX_VS_BIND_H
