// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_GPU_GX_MESH_H
#define RISTRETTO_GPU_GX_MESH_H

#include <stdint.h>

#include <gx2/enum.h>

#include "gpu/gx_transform.h"

// Display lists that hold only primitives.

typedef struct {
    void            *vertices;
    uint16_t        *indices;
    uint32_t         num_vertices;
    uint32_t         num_indices;
    uint32_t         num_prims;
    uint32_t         stride;
    GX2PrimitiveMode mode;
} GXMesh;

const GXMesh *gx_mesh_find(const GXTransformIn *in, const GXGatherFormat *format, uint32_t ea,
                           const uint8_t *list, uint32_t size, uint32_t frame);

void gx_mesh_free_all(void);

#endif  // RISTRETTO_GPU_GX_MESH_H
