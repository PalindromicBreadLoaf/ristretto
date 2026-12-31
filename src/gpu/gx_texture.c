// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/gx_texture.h"

#include <gx2/mem.h>
#include <gx2/surface.h>
#include <gx2/utils.h>

#include <malloc.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>

#include "gpu/gx_mem1.h"
#include "gpu/gx_stream.h"
#include "mem/wii_dirty.h"

// Multi-byte fields inside encoded texture data are read explicitly rather than
// through a u16 cast so the decode is identical on any host endianness.
// Heavily based on Dolphin's VideoCommon/TextureDecoder_Generic.cpp.
static inline uint16_t rd_le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint16_t rd_be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }

// Expand an N-bit channel to 8 bits by bit replication (Dolphin LookUpTables.h).
static inline uint8_t conv3to8(uint8_t v) { return (uint8_t)((v << 5) | (v << 2) | (v >> 1)); }
static inline uint8_t conv4to8(uint8_t v) { return (uint8_t)((v << 4) | v); }
static inline uint8_t conv5to8(uint8_t v) { return (uint8_t)((v << 3) | (v >> 2)); }
static inline uint8_t conv6to8(uint8_t v) { return (uint8_t)((v << 2) | (v >> 4)); }

static inline uint32_t be32(uint32_t v) {
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return v;
#else
    return __builtin_bswap32(v);
#endif
}

static inline uint32_t rd_be32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return be32(v);
}

static inline void wr_be32(uint8_t *p, uint32_t v) {
    v = be32(v);
    memcpy(p, &v, sizeof v);
}

static inline void put(uint8_t *px, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    wr_be32(px, (uint32_t)r << 24 | (uint32_t)g << 16 | (uint32_t)b << 8 | a);
}

static inline void decode_ia8(uint8_t *px, uint16_t val) {
    uint8_t a = val & 0xFF, i = val >> 8;
    put(px, i, i, i, a);
}

static inline void decode_rgb565(uint8_t *px, uint16_t val) {
    put(px, conv5to8((val >> 11) & 0x1F), conv6to8((val >> 5) & 0x3F),
        conv5to8(val & 0x1F), 0xFF);
}

static inline void decode_rgb5a3(uint8_t *px, uint16_t val) {
    if (val & 0x8000) {
        put(px, conv5to8((val >> 10) & 0x1F), conv5to8((val >> 5) & 0x1F),
            conv5to8(val & 0x1F), 0xFF);
    } else {
        put(px, conv4to8((val >> 8) & 0xF), conv4to8((val >> 4) & 0xF),
            conv4to8(val & 0xF), conv3to8((val >> 12) & 0x7));
    }
}

// IA8 entries are little-endian, the RGB entries big-endian (Dolphin DecodePixel_Paletted).
static inline void decode_paletted(uint8_t *px, uint16_t idx, const uint8_t *tlut,
                                   GXTlutFormat tlutfmt) {
    const uint8_t *e = tlut + 2 * idx;
    switch (tlutfmt) {
    case GX_TLUT_IA8:    decode_ia8(px, rd_le16(e)); break;
    case GX_TLUT_RGB565: decode_rgb565(px, rd_be16(e)); break;
    case GX_TLUT_RGB5A3: decode_rgb5a3(px, rd_be16(e)); break;
    }
}

// 3/8 blend
static inline uint32_t dxt_blend(uint32_t v1, uint32_t v2) {
    return (v1 * 3 + v2 * 5) >> 3;
}

static inline uint32_t pack_rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    return be32(r << 24 | g << 16 | b << 8 | a);
}

static void decode_dxt_block(uint8_t *dst, int stride, const uint8_t *b) {
    const uint32_t c1 = rd_be16(b), c2 = rd_be16(b + 2);
    const uint32_t r1 = conv5to8(c1 >> 11), g1 = conv6to8(c1 >> 5 & 0x3F), b1 = conv5to8(c1 & 0x1F);
    const uint32_t r2 = conv5to8(c2 >> 11), g2 = conv6to8(c2 >> 5 & 0x3F), b2 = conv5to8(c2 & 0x1F);
    uint32_t colors[4] = {pack_rgba(r1, g1, b1, 255), pack_rgba(r2, g2, b2, 255)};
    if (c1 > c2) {
        colors[2] = pack_rgba(dxt_blend(r2, r1), dxt_blend(g2, g1), dxt_blend(b2, b1), 255);
        colors[3] = pack_rgba(dxt_blend(r1, r2), dxt_blend(g1, g2), dxt_blend(b1, b2), 255);
    } else {
        const uint32_t ra = (r1 + r2) / 2, ga = (g1 + g2) / 2, ba = (b1 + b2) / 2;
        colors[2] = pack_rgba(ra, ga, ba, 255);
        colors[3] = pack_rgba(ra, ga, ba, 0);
    }
    for (int y = 0; y < 4; ++y, dst += stride) {
        const uint32_t val = b[4 + y];
        memcpy(dst, &colors[val >> 6], 4);
        memcpy(dst + 4, &colors[val >> 4 & 3], 4);
        memcpy(dst + 8, &colors[val >> 2 & 3], 4);
        memcpy(dst + 12, &colors[val & 3], 4);
    }
}

int gx_texture_block_width(GXTextureFormat fmt) {
    switch (fmt) {
    case GX_TF_I4: case GX_TF_C4: case GX_TF_CMPR: return 8;
    case GX_TF_I8: case GX_TF_IA4: case GX_TF_C8:  return 8;
    default:                                       return 4;
    }
}

int gx_texture_block_height(GXTextureFormat fmt) {
    switch (fmt) {
    case GX_TF_I4: case GX_TF_C4: case GX_TF_CMPR: return 8;
    default:                                       return 4;
    }
}

static int texel_nibbles(GXTextureFormat fmt) {
    switch (fmt) {
    case GX_TF_I4: case GX_TF_C4: case GX_TF_CMPR:          return 1;
    case GX_TF_I8: case GX_TF_IA4: case GX_TF_C8:           return 2;
    case GX_TF_IA8: case GX_TF_RGB565: case GX_TF_RGB5A3:
    case GX_TF_C14X2:                                       return 4;
    case GX_TF_RGBA8:                                       return 8;
    default:                                                return 0;
    }
}

int gx_texture_encoded_size(int width, int height, GXTextureFormat fmt) {
    const int bw = gx_texture_block_width(fmt), bh = gx_texture_block_height(fmt);
    const int pw = (width + bw - 1) / bw * bw;
    const int ph = (height + bh - 1) / bh * bh;
    return pw * ph * texel_nibbles(fmt) / 2;
}

int gx_texture_palette_size(GXTextureFormat fmt) {
    switch (fmt) {
    case GX_TF_C4:    return 16 * 2;
    case GX_TF_C8:    return 256 * 2;
    case GX_TF_C14X2: return 16384 * 2;
    default:          return 0;
    }
}

// There's no reason to read a cache line about to be deleted.
static inline void claim_line(uint8_t *line) {
#ifdef __PPC__
    __asm__ volatile("dcbz 0,%0" : : "r"(line) : "memory");
#else
    (void)line;
#endif
}

static inline void claim_pixels(uint8_t *dst, int pitch, int x, int y, int rows, int width) {
    uint8_t *line = dst + ((size_t)y * (size_t)pitch + (size_t)x) * 4;
    if ((x & 7) || x + 8 > width || (((uintptr_t)line | (uintptr_t)pitch * 4) & 31u)) return;
    for (int row = 0; row < rows; ++row, line += pitch * 4) claim_line(line);
}

static inline void decode_rgba8_tile(uint8_t *dst, int stride, const uint8_t *src) {
    for (int row = 0; row < 4; ++row, dst += stride)
        for (int pair = 0; pair < 2; ++pair) {
            const uint32_t ar = rd_be32(src + row * 8 + pair * 4);
            const uint32_t gb = rd_be32(src + 32 + row * 8 + pair * 4);
            wr_be32(dst + pair * 8, (ar << 8 & 0xFF000000u) | (gb >> 8 & 0xFFFF00u) | ar >> 24);
            wr_be32(dst + pair * 8 + 4, ar << 24 | (gb & 0xFFFFu) << 8 | (ar >> 8 & 0xFFu));
        }
}

static int decode_to(uint8_t *dst, int pitch, const uint8_t *src, int width, int height,
                     GXTextureFormat fmt, const uint8_t *tlut, GXTlutFormat tlutfmt) {
    const int ws4 = (width + 3) / 4;
    const int ws8 = (width + 7) / 8;

    switch (fmt) {
    case GX_TF_I4:
        for (int y = 0; y < height; y += 8)
            for (int x = 0; x < width; x += 8) {
                claim_pixels(dst, pitch, x, y, 8, width);
                for (int iy = 0; iy < 8; iy++, src += 4)
                    for (int ix = 0; ix < 4; ix++) {
                        uint8_t i1 = conv4to8(src[ix] >> 4), i2 = conv4to8(src[ix] & 0xF);
                        uint8_t *row = dst + ((y + iy) * pitch + x + ix * 2) * 4;
                        put(row, i1, i1, i1, i1);
                        put(row + 4, i2, i2, i2, i2);
                    }
            }
        return 1;
    case GX_TF_I8:
        for (int y = 0; y < height; y += 4)
            for (int x = 0; x < width; x += 8) {
                claim_pixels(dst, pitch, x, y, 4, width);
                for (int iy = 0; iy < 4; iy++, src += 8)
                    for (int ix = 0; ix < 8; ix++) {
                        uint8_t v = src[ix];
                        put(dst + ((y + iy) * pitch + x + ix) * 4, v, v, v, v);
                    }
            }
        return 1;
    case GX_TF_IA4:
        for (int y = 0; y < height; y += 4)
            for (int x = 0, ys = (y / 4) * ws8; x < width; x += 8, ys++) {
                claim_pixels(dst, pitch, x, y, 4, width);
                for (int iy = 0, xs = 4 * ys; iy < 4; iy++, xs++) {
                    const uint8_t *s = src + 8 * xs;
                    uint8_t *d = dst + ((y + iy) * pitch + x) * 4;
                    for (int ix = 0; ix < 8; ix++) {
                        uint8_t a = conv4to8(s[ix] >> 4), l = conv4to8(s[ix] & 0xF);
                        put(d + ix * 4, l, l, l, a);
                    }
                }
            }
        return 1;
    case GX_TF_IA8:
        for (int y = 0; y < height; y += 4)
            for (int x = 0; x < width; x += 4) {
                claim_pixels(dst, pitch, x, y, 4, width);
                for (int iy = 0; iy < 4; iy++, src += 8)
                    for (int ix = 0; ix < 4; ix++)
                        decode_ia8(dst + ((y + iy) * pitch + x + ix) * 4, rd_le16(src + ix * 2));
            }
        return 1;
    case GX_TF_RGB565:
        for (int y = 0; y < height; y += 4)
            for (int x = 0; x < width; x += 4) {
                claim_pixels(dst, pitch, x, y, 4, width);
                for (int iy = 0; iy < 4; iy++, src += 8)
                    for (int ix = 0; ix < 4; ix++)
                        decode_rgb565(dst + ((y + iy) * pitch + x + ix) * 4, rd_be16(src + ix * 2));
            }
        return 1;
    case GX_TF_RGB5A3:
        for (int y = 0; y < height; y += 4)
            for (int x = 0; x < width; x += 4) {
                claim_pixels(dst, pitch, x, y, 4, width);
                for (int iy = 0; iy < 4; iy++, src += 8)
                    for (int ix = 0; ix < 4; ix++)
                        decode_rgb5a3(dst + ((y + iy) * pitch + x + ix) * 4, rd_be16(src + ix * 2));
            }
        return 1;
    case GX_TF_RGBA8:
        for (int y = 0; y < height; y += 4) {
            uint8_t *row = dst + y * pitch * 4;
            const bool lines = (((uintptr_t)row | (uintptr_t)(pitch * 4)) & 31u) == 0;
            int x = 0;
            for (; lines && x + 8 <= width; x += 8, src += 128) {
                for (int line = 0; line < 4; ++line) {
                    claim_line(row + line * pitch * 4 + x * 4);
                }
                decode_rgba8_tile(row + x * 4, pitch * 4, src);
                decode_rgba8_tile(row + x * 4 + 16, pitch * 4, src + 64);
            }
            for (; x < width; x += 4, src += 64) decode_rgba8_tile(row + x * 4, pitch * 4, src);
        }
        return 1;
    case GX_TF_C4:
        for (int y = 0; y < height; y += 8)
            for (int x = 0, ys = (y / 8) * ws8; x < width; x += 8, ys++) {
                claim_pixels(dst, pitch, x, y, 8, width);
                for (int iy = 0, xs = 8 * ys; iy < 8; iy++, xs++) {
                    const uint8_t *s = src + 4 * xs;
                    uint8_t *d = dst + ((y + iy) * pitch + x) * 4;
                    for (int ix = 0; ix < 4; ix++) {
                        decode_paletted(d + (ix * 2) * 4, s[ix] >> 4, tlut, tlutfmt);
                        decode_paletted(d + (ix * 2 + 1) * 4, s[ix] & 0xF, tlut, tlutfmt);
                    }
                }
            }
        return 1;
    case GX_TF_C8:
        for (int y = 0; y < height; y += 4)
            for (int x = 0, ys = (y / 4) * ws8; x < width; x += 8, ys++) {
                claim_pixels(dst, pitch, x, y, 4, width);
                for (int iy = 0, xs = 4 * ys; iy < 4; iy++, xs++) {
                    const uint8_t *s = src + 8 * xs;
                    uint8_t *d = dst + ((y + iy) * pitch + x) * 4;
                    for (int ix = 0; ix < 8; ix++)
                        decode_paletted(d + ix * 4, s[ix], tlut, tlutfmt);
                }
            }
        return 1;
    case GX_TF_C14X2:
        for (int y = 0; y < height; y += 4)
            for (int x = 0, ys = (y / 4) * ws4; x < width; x += 4, ys++) {
                claim_pixels(dst, pitch, x, y, 4, width);
                for (int iy = 0, xs = 4 * ys; iy < 4; iy++, xs++) {
                    const uint8_t *s = src + 8 * xs;
                    uint8_t *d = dst + ((y + iy) * pitch + x) * 4;
                    for (int ix = 0; ix < 4; ix++)
                        decode_paletted(d + ix * 4, rd_be16(s + ix * 2) & 0x3FFF, tlut, tlutfmt);
                }
            }
        return 1;
    case GX_TF_CMPR:
        for (int y = 0; y < height; y += 8)
            for (int x = 0; x < width; x += 8) {
                uint8_t *tile = dst + (y * pitch + x) * 4;
                claim_pixels(dst, pitch, x, y, 8, width);
                decode_dxt_block(tile, pitch * 4, src);
                decode_dxt_block(tile + 16, pitch * 4, src + 8);
                decode_dxt_block(tile + pitch * 16, pitch * 4, src + 16);
                decode_dxt_block(tile + pitch * 16 + 16, pitch * 4, src + 24);
                src += 32;
            }
        return 1;
    default:
        return 0;
    }
}

int gx_texture_decode(uint8_t *dst, const uint8_t *src, int width, int height,
                      GXTextureFormat fmt, const uint8_t *tlut, GXTlutFormat tlutfmt) {
    return decode_to(dst, width, src, width, height, fmt, tlut, tlutfmt);
}

// EFB-copy encode
GXTextureFormat gx_texture_copy_layout(GXCopyFormat fmt) {
    switch (fmt) {
    case GX_COPY_R4:                        return GX_TF_I4;
    case GX_COPY_R8_1: case GX_COPY_A8:
    case GX_COPY_R8: case GX_COPY_G8:
    case GX_COPY_B8:                        return GX_TF_I8;
    case GX_COPY_RA4:                       return GX_TF_IA4;
    case GX_COPY_RA8: case GX_COPY_RG8:
    case GX_COPY_GB8:                       return GX_TF_IA8;
    case GX_COPY_RGB565:                    return GX_TF_RGB565;
    case GX_COPY_RGB5A3:                    return GX_TF_RGB5A3;
    case GX_COPY_RGBA8:                     return GX_TF_RGBA8;
    default:                                return GX_TF_I8;
    }
}

// BT.601 luma from 8-bit RGB (Dolphin TextureEncoder RGB8_to_I).
static inline uint8_t rgb_to_i(uint8_t r, uint8_t g, uint8_t b) {
    uint32_t val = 4096u + 66u * r + 129u * g + 25u * b;
    val >>= 8;
    return val > 255u ? 255u : (uint8_t)val;
}

// One-byte grey/single-channel value a copy stores for the given format.
static inline uint8_t copy_channel(const uint8_t *px, GXCopyFormat fmt, bool intensity) {
    switch (fmt) {
    case GX_COPY_A8: return px[3];
    case GX_COPY_G8: return px[1];
    case GX_COPY_B8: return px[2];
    default:         return intensity ? rgb_to_i(px[0], px[1], px[2]) : px[0];
    }
}

static inline uint16_t enc_rgb565(const uint8_t *px) {
    return (uint16_t)(((px[0] >> 3) << 11) | ((px[1] >> 2) << 5) | (px[2] >> 3));
}

static inline uint16_t enc_rgb5a3(const uint8_t *px) {
    if (px[3] >= 224) {
        return (uint16_t)(0x8000u | ((px[0] >> 3) << 10) | ((px[1] >> 3) << 5) | (px[2] >> 3));
    }
    return (uint16_t)(((px[3] >> 5) << 12) | ((px[0] >> 4) << 8) | ((px[1] >> 4) << 4) |
                      (px[2] >> 4));
}

static inline void wr_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

// Clamp a sample coordinate to the region and return the source texel.
static inline const uint8_t *sample(const uint8_t *src, uint32_t src_pitch, int width,
                                    int height, int x, int y) {
    if (x >= width) x = width - 1;
    if (y >= height) y = height - 1;
    return src + (size_t)y * src_pitch + (size_t)x * 4u;
}

int gx_texture_encode_copy(uint8_t *dst, const uint8_t *src, int width, int height,
                           uint32_t src_pitch, GXCopyFormat fmt, bool intensity) {
    if (!dst || !src || width <= 0 || height <= 0) return 0;
    const GXTextureFormat layout = gx_texture_copy_layout(fmt);
    uint8_t *d = dst;

    switch (layout) {
    case GX_TF_I4:  // R4: 8x8 tiles, two 4-bit texels per byte
        for (int y = 0; y < height; y += 8)
            for (int x = 0; x < width; x += 8)
                for (int iy = 0; iy < 8; iy++)
                    for (int ix = 0; ix < 4; ix++) {
                        uint8_t hi = copy_channel(sample(src, src_pitch, width, height,
                                                         x + ix * 2, y + iy), fmt, intensity);
                        uint8_t lo = copy_channel(sample(src, src_pitch, width, height,
                                                         x + ix * 2 + 1, y + iy), fmt, intensity);
                        *d++ = (uint8_t)((hi & 0xF0u) | (lo >> 4));
                    }
        break;
    case GX_TF_I8:  // R8/A8/single channel: 8x4 tiles, one byte per texel
        for (int y = 0; y < height; y += 4)
            for (int x = 0; x < width; x += 8)
                for (int iy = 0; iy < 4; iy++)
                    for (int ix = 0; ix < 8; ix++)
                        *d++ = copy_channel(sample(src, src_pitch, width, height,
                                                   x + ix, y + iy), fmt, intensity);
        break;
    case GX_TF_IA4:  // RA4: 8x4 tiles, high nibble alpha, low nibble luma
        for (int y = 0; y < height; y += 4)
            for (int x = 0; x < width; x += 8)
                for (int iy = 0; iy < 4; iy++)
                    for (int ix = 0; ix < 8; ix++) {
                        const uint8_t *px = sample(src, src_pitch, width, height,
                                                   x + ix, y + iy);
                        uint8_t lum = intensity ? rgb_to_i(px[0], px[1], px[2]) : px[0];
                        *d++ = (uint8_t)((px[3] & 0xF0u) | (lum >> 4));
                    }
        break;
    case GX_TF_IA8:  // RA8/RG8/GB8: 4x4 tiles, byte0 = second channel, byte1 = first
        for (int y = 0; y < height; y += 4)
            for (int x = 0; x < width; x += 4)
                for (int iy = 0; iy < 4; iy++)
                    for (int ix = 0; ix < 4; ix++) {
                        const uint8_t *px = sample(src, src_pitch, width, height,
                                                   x + ix, y + iy);
                        uint8_t lo, hi;  // decoded as a=byte0, i=byte1
                        if (fmt == GX_COPY_RG8)      { lo = px[1]; hi = px[0]; }
                        else if (fmt == GX_COPY_GB8) { lo = px[2]; hi = px[1]; }
                        else { lo = px[3]; hi = intensity ? rgb_to_i(px[0], px[1], px[2]) : px[0]; }
                        *d++ = lo;
                        *d++ = hi;
                    }
        break;
    case GX_TF_RGB565:
        for (int y = 0; y < height; y += 4)
            for (int x = 0; x < width; x += 4)
                for (int iy = 0; iy < 4; iy++)
                    for (int ix = 0; ix < 4; ix++, d += 2)
                        wr_be16(d, enc_rgb565(sample(src, src_pitch, width, height,
                                                     x + ix, y + iy)));
        break;
    case GX_TF_RGB5A3:
        for (int y = 0; y < height; y += 4)
            for (int x = 0; x < width; x += 4)
                for (int iy = 0; iy < 4; iy++)
                    for (int ix = 0; ix < 4; ix++, d += 2)
                        wr_be16(d, enc_rgb5a3(sample(src, src_pitch, width, height,
                                                     x + ix, y + iy)));
        break;
    case GX_TF_RGBA8:  // 4x4 tiles: 32 bytes of A/R pairs then 32 bytes of G/B pairs
        for (int y = 0; y < height; y += 4)
            for (int x = 0; x < width; x += 4, d += 64)
                for (int iy = 0; iy < 4; iy++)
                    for (int ix = 0; ix < 4; ix++) {
                        const uint8_t *px = sample(src, src_pitch, width, height,
                                                   x + ix, y + iy);
                        uint8_t *ar = d + 8 * iy + ix * 2;
                        uint8_t *gb = d + 32 + 8 * iy + ix * 2;
                        ar[0] = px[3]; ar[1] = px[0];
                        gb[0] = px[1]; gb[1] = px[2];
                    }
        break;
    default:
        return 0;
    }
    return gx_texture_encoded_size(width, height, layout);
}

typedef struct {
    GXTextureFormat fmt;
    GXTlutFormat    tlutfmt;
    uint32_t        width;
    uint32_t        height;
    uint32_t        levels;
    uint32_t        source_ea;
    uint32_t        source_size;
    uint32_t        tlut_offset;
    uint32_t        tlut_size;
} GXTextureDesc;

static bool is_valid_texture_format(GXTextureFormat fmt) {
    switch (fmt) {
    case GX_TF_I4: case GX_TF_I8: case GX_TF_IA4: case GX_TF_IA8:
    case GX_TF_RGB565: case GX_TF_RGB5A3: case GX_TF_RGBA8:
    case GX_TF_C4: case GX_TF_C8: case GX_TF_C14X2: case GX_TF_CMPR:
        return true;
    default:
        return false;
    }
}

static bool is_valid_tlut_format(GXTlutFormat fmt) {
    return fmt == GX_TLUT_IA8 || fmt == GX_TLUT_RGB565 || fmt == GX_TLUT_RGB5A3;
}

static uint32_t mip_dimension(uint32_t dimension, uint32_t level) {
    dimension >>= level;
    return dimension ? dimension : 1;
}

static uint32_t max_mip_levels(uint32_t width, uint32_t height) {
    uint32_t levels = 1;
    while (width > 1 || height > 1) {
        width = mip_dimension(width, 1);
        height = mip_dimension(height, 1);
        ++levels;
    }
    return levels;
}

static bool texture_desc_from_unit(const GXTextureUnit *unit, GXTextureDesc *out) {
    const uint32_t mode0 = unit->mode0;
    const uint32_t mode1 = unit->mode1;
    const uint32_t image0 = unit->image0;
    const GXTextureFormat fmt = (GXTextureFormat)((image0 >> 20) & 0xFu);
    const uint32_t width = (image0 & 0x3FFu) + 1u;
    const uint32_t height = ((image0 >> 10) & 0x3FFu) + 1u;

    if (!is_valid_texture_format(fmt)) return false;
    if (unit->image1 & (1u << 21)) return false;

    uint32_t levels = 1;
    const uint32_t mip_filter = (mode0 >> 5) & 3u;
    if (mip_filter != 0) {
        uint32_t requested = (((mode1 >> 8) & 0xFFu) + 15u) / 16u;
        uint32_t available = max_mip_levels(width, height) - 1u;
        if (requested > available) requested = available;
        levels += requested;
    }

    uint64_t source_size = 0;
    for (uint32_t level = 0; level < levels; ++level) {
        int bytes = gx_texture_encoded_size((int)mip_dimension(width, level),
                                            (int)mip_dimension(height, level), fmt);
        if (bytes <= 0) return false;
        source_size += (uint32_t)bytes;
    }
    const uint32_t source_ea = (unit->image3 & 0xFFFFFFu) << 5;
    if (source_size > UINT32_MAX || source_size > UINT64_C(0x100000000) - source_ea)
        return false;

    const uint32_t tlut_size = (uint32_t)gx_texture_palette_size(fmt);
    const GXTlutFormat tlutfmt = (GXTlutFormat)((unit->tlut >> 10) & 3u);
    const uint32_t tlut_offset = (unit->tlut & 0x3FFu) << 9;
    if (tlut_size && (!is_valid_tlut_format(tlutfmt) ||
                      tlut_offset > GX_TEXTURE_TMEM_SIZE - tlut_size))
        return false;

    *out = (GXTextureDesc){
        .fmt = fmt,
        .tlutfmt = tlutfmt,
        .width = width,
        .height = height,
        .levels = levels,
        .source_ea = source_ea,
        .source_size = (uint32_t)source_size,
        .tlut_offset = tlut_offset,
        .tlut_size = tlut_size,
    };
    return true;
}

static uint64_t hash_bytes(const uint8_t *data, uint32_t size) {
    uint32_t a = 0x9E3779B9u ^ size, b = 0x85EBCA6Bu;
    uint32_t i = 0;
    for (; i + 16u <= size; i += 16u) {
        uint32_t w[4];
        memcpy(w, data + i, sizeof w);
        a = (((a ^ w[0]) << 5 | (a ^ w[0]) >> 27) + w[1]) * 0x9E3779B1u;
        b = (((b ^ w[2]) << 7 | (b ^ w[2]) >> 25) + w[3]) * 0xC2B2AE3Du;
    }
    for (; i < size; ++i) a = (a ^ data[i]) * 0x01000193u;
    return (uint64_t)(a ^ b >> 15) << 32 | (b ^ a >> 13);
}

static uint32_t canonical_guest_ea(uint32_t ea) {
    return ea & 0x1FFFFFFFu;
}

static bool ranges_overlap(uint32_t ea_a, uint32_t size_a, uint32_t ea_b, uint32_t size_b) {
    const uint64_t begin_a = canonical_guest_ea(ea_a);
    const uint64_t end_a = begin_a + size_a;
    const uint64_t begin_b = canonical_guest_ea(ea_b);
    const uint64_t end_b = begin_b + size_b;
    return begin_a < end_b && begin_b < end_a;
}

static uint32_t bucket_for(uint32_t source_ea, uint32_t image0) {
    const uint32_t h = ((source_ea >> 5) ^ image0 * 0x9E3779B1u) * 0x85EBCA6Bu;
    return (h >> 16) % GX_TEXTURE_CACHE_CAP;
}

static bool entry_matches(const GXTextureCacheEntry *entry, uint32_t image0, uint32_t tlut_format,
                          const GXTextureDesc *desc, uint64_t tlut_hash) {
    return entry->valid && entry->source_ea == desc->source_ea && entry->image0 == image0 &&
           entry->levels == desc->levels && entry->tlut_size == desc->tlut_size &&
           (!desc->tlut_size ||
            (entry->tlut_format == tlut_format && entry->tlut_hash == tlut_hash));
}

static void unlink_entry(GXTextureCache *cache, GXTextureCacheEntry *entry) {
    const uint16_t id = (uint16_t)(entry - cache->entry + 1);
    uint16_t *link = &cache->bucket[bucket_for(entry->source_ea, entry->image0)];
    while (*link && *link != id) link = &cache->entry[*link - 1u].next;
    if (*link) *link = entry->next;
}

static void drop_entry(GXTextureCache *cache, GXTextureCacheEntry *entry) {
    if (!entry->valid) return;
    unlink_entry(cache, entry);
    gx_stream_retire(entry->texture.surface.image);
    cache->bytes -= entry->bytes;
    memset(entry, 0, sizeof(*entry));
    cache->unit_dirty = 0xFF;
}

static bool is_bound(const GXTextureCache *cache, const GXTextureCacheEntry *entry) {
    for (uint32_t i = 0; i < GX_TEXTURE_MAX_UNITS; ++i)
        if (cache->bound[i] == &entry->texture) return true;
    return false;
}

static GXTextureCacheEntry *oldest_entry(GXTextureCache *cache, bool allow_free) {
    GXTextureCacheEntry *oldest = NULL;
    for (uint32_t i = 0; i < GX_TEXTURE_CACHE_CAP; ++i) {
        GXTextureCacheEntry *entry = &cache->entry[i];
        if (!entry->valid) {
            if (allow_free) return entry;
            continue;
        }
        if ((!oldest || entry->last_used < oldest->last_used) && !is_bound(cache, entry))
            oldest = entry;
    }
    return oldest;
}

static void trim_to_budget(GXTextureCache *cache, uint32_t incoming) {
    while (cache->bytes + incoming > GX_TEXTURE_BUDGET) {
        GXTextureCacheEntry *entry = oldest_entry(cache, false);
        if (!entry) return;
        drop_entry(cache, entry);
    }
}

static void describe_texture(GX2Texture *texture) {
    GX2Surface *surface = &texture->surface;
    surface->dim = GX2_SURFACE_DIM_TEXTURE_2D;
    surface->depth = 1;
    surface->aa = GX2_AA_MODE1X;
    texture->viewNumMips = surface->mipLevels;
    texture->viewNumSlices = 1;
    GX2CalcSurfaceSizeAndAlignment(surface);
}

static uint32_t allocate_texture(GXTextureCache *cache, GX2Texture *texture) {
    GX2Surface *surface = &texture->surface;
    describe_texture(texture);
    const uint32_t mips = (surface->imageSize + surface->alignment - 1u) &
                          ~(surface->alignment - 1u);
    const uint32_t bytes = mips + surface->mipmapSize;
    trim_to_budget(cache, bytes);
    surface->image = memalign(surface->alignment, bytes);
    if (!surface->image) {
        gx_stream_collect(true);
        surface->image = memalign(surface->alignment, bytes);
        if (!surface->image) return 0;
    }
    surface->mipmaps = surface->mipmapSize ? (uint8_t *)surface->image + mips : NULL;
    GX2InitTextureRegs(texture);
    return bytes;
}

// Allocate a surface that only the GPU writes.
static uint32_t copy_tiled(GXTextureCache *cache, GX2Texture *to, const GX2Texture *from) {
    *to = *from;
    to->surface.tileMode = GX2_TILE_MODE_DEFAULT;
    to->surface.swizzle = 0;
    const uint32_t bytes = allocate_texture(cache, to);
    if (!bytes) return 0;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU, to->surface.image, bytes);
    for (uint32_t level = 0; level < from->surface.mipLevels; ++level)
        GX2CopySurface(&from->surface, level, 0, &to->surface, level, 0);
    GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE, to->surface.image,
                  bytes);
    cache->context_lost = true;
    return bytes;
}

static void tile_entry(GXTextureCache *cache, GXTextureCacheEntry *entry) {
    if (entry->tiled || cache->frame - entry->born < GX_TEXTURE_TILE_AGE ||
        (cache->tiled_bytes && cache->tiled_bytes + entry->bytes > GX_TEXTURE_TILE_RATE))
        return;
    entry->tiled = true;
    GX2Texture tiled;
    const uint32_t bytes = copy_tiled(cache, &tiled, &entry->texture);
    if (!bytes) return;
    gx_stream_retire(entry->texture.surface.image);
    entry->texture = tiled;
    cache->bytes += bytes - entry->bytes;
    cache->tiled_bytes += bytes;
    entry->bytes = bytes;
}

static uint32_t surface_pitch_for_level(const GX2Surface *surface, uint32_t level,
                                        uint32_t width) {
    if (level == 0) return surface->pitch;

    uint32_t pitch = 1;
    while (pitch < width) pitch <<= 1;
    return pitch < 64 ? 64 : pitch;
}

// mipLevelOffset[0] is relative to the image with the rest to the mip chain.
static uint8_t *surface_level(const GX2Surface *surface, uint32_t level) {
    if (level == 0) return surface->image;
    if (!surface->mipmaps) return NULL;
    return (uint8_t *)surface->mipmaps + (level > 1 ? surface->mipLevelOffset[level - 1] : 0u);
}

static bool keeps_one_channel(const GXTextureDesc *desc) {
    return desc->fmt == GX_TF_I8 && desc->levels == 1;
}

int gx_texture_untile_i8(uint8_t *dst, uint32_t pitch, const uint8_t *src, uint32_t width,
                         uint32_t height) {
    const bool lines = (((uintptr_t)dst | pitch) & 31u) == 0;
    for (uint32_t y = 0; y < height; y += 4) {
        const uint32_t rows = height - y < 4u ? height - y : 4u;
        uint8_t *line = dst + (size_t)y * pitch;
        for (uint32_t x = 0; x < width; x += 8, src += 32) {
            const uint32_t part = width - x < 8u ? width - x : 8u;
            if (lines && rows == 4u && !(x & 31u) && x + 32u <= width)
                for (uint32_t row = 0; row < 4u; ++row) claim_line(line + row * pitch + x);
            if (part == 8u && rows == 4u) {
                memcpy(line + x, src, 8);
                memcpy(line + pitch + x, src + 8, 8);
                memcpy(line + 2u * pitch + x, src + 16, 8);
                memcpy(line + 3u * pitch + x, src + 24, 8);
                continue;
            }
            for (uint32_t row = 0; row < rows; ++row)
                memcpy(line + row * pitch + x, src + row * 8u, part);
        }
    }
    return 1;
}

#define STRIP_SIZE 0x8000u

static bool decode_level(uint8_t *dst, uint32_t pitch, const GXTextureDesc *desc, const uint8_t *source,
                         uint32_t offset, uint32_t width, uint32_t height, const uint8_t *tlut,
                         GXGuestSumPass *pass) {
    const uint32_t bw = (uint32_t)gx_texture_block_width(desc->fmt);
    const uint32_t bh = (uint32_t)gx_texture_block_height(desc->fmt);
    const uint32_t row_size = (uint32_t)gx_texture_encoded_size((int)width, (int)bh, desc->fmt);
    const uint32_t full_width = (width + bw - 1u) / bw * bw;
    const uint32_t rows = row_size < STRIP_SIZE ? STRIP_SIZE / row_size * bh : bh;
    const bool one_channel = keeps_one_channel(desc);
    uint8_t *spill = NULL;
    if (!one_channel && (full_width != width || height % bh)) {
        spill = malloc((size_t)full_width * rows * 4u);
        if (!spill) return false;
    }

    bool ok = true;
    for (uint32_t y = 0; ok && y < height; y += rows) {
        const uint32_t count = height - y < rows ? height - y : rows;
        const uint32_t full_count = (count + bh - 1u) / bh * bh;
        const uint32_t size = full_count / bh * row_size;
        gx_guest_sum_read(pass, source, offset + size);
        const uint8_t *src = source + offset;
        uint8_t *out = dst + (size_t)y * pitch * (one_channel ? 1u : 4u);
        if (one_channel) {
            gx_texture_untile_i8(out, pitch, src, width, count);
        } else if (!spill) {
            ok = decode_to(out, (int)pitch, src, (int)width, (int)count, desc->fmt, tlut, desc->tlutfmt);
        } else {
            ok = decode_to(spill, (int)full_width, src, (int)full_width, (int)full_count, desc->fmt,
                           tlut, desc->tlutfmt);
            for (uint32_t row = 0; ok && row < count; ++row)
                memcpy(out + (size_t)row * pitch * 4u, spill + (size_t)row * full_width * 4u,
                       (size_t)width * 4u);
        }
        offset += size;
    }
    free(spill);
    return ok;
}

static bool upload_texture(GX2Texture *texture, const GXTextureDesc *desc, const uint8_t *source,
                           const uint8_t *tlut, GXGuestSum *sum) {
    GXGuestSumPass pass;
    gx_guest_sum_begin(&pass, desc->source_size);
    uint32_t offset = 0;
    for (uint32_t level = 0; level < desc->levels; ++level) {
        const uint32_t width = mip_dimension(desc->width, level);
        const uint32_t height = mip_dimension(desc->height, level);
        uint8_t *dst = surface_level(&texture->surface, level);
        const uint32_t pitch = surface_pitch_for_level(&texture->surface, level, width);
        if (!dst || !decode_level(dst, pitch, desc, source, offset, width, height, tlut, &pass))
            return false;
        offset += (uint32_t)gx_texture_encoded_size((int)width, (int)height, desc->fmt);
    }
    gx_guest_sum_end(sum, &pass, desc->source_ea, source, desc->source_size);

    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, texture->surface.image,
                  texture->surface.imageSize);
    if (texture->surface.mipmaps)
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, texture->surface.mipmaps,
                      texture->surface.mipmapSize);
    return true;
}

static GX2TexClampMode clamp_mode(uint32_t mode) {
    switch (mode & 3u) {
    case 1: return GX2_TEX_CLAMP_MODE_WRAP;
    case 2: return GX2_TEX_CLAMP_MODE_MIRROR;
    default: return GX2_TEX_CLAMP_MODE_CLAMP;
    }
}

static GX2TexAnisoRatio aniso_mode(uint32_t mode) {
    switch ((mode >> 19) & 3u) {
    case 1: return GX2_TEX_ANISO_RATIO_2_TO_1;
    case 2: return GX2_TEX_ANISO_RATIO_4_TO_1;
    default: return GX2_TEX_ANISO_RATIO_NONE;
    }
}

static GX2TexMipFilterMode mip_filter_mode(uint32_t mode) {
    switch ((mode >> 5) & 3u) {
    case 2: return GX2_TEX_MIP_FILTER_MODE_LINEAR;
    case 0: return GX2_TEX_MIP_FILTER_MODE_NONE;
    default: return GX2_TEX_MIP_FILTER_MODE_POINT;
    }
}

static void build_sampler(GX2Sampler *sampler, uint32_t mode0, uint32_t mode1) {
    const GX2TexXYFilterMode mag = (mode0 & (1u << 4)) ? GX2_TEX_XY_FILTER_MODE_LINEAR
                                                         : GX2_TEX_XY_FILTER_MODE_POINT;
    const GX2TexXYFilterMode min = (mode0 & (1u << 7)) ? GX2_TEX_XY_FILTER_MODE_LINEAR
                                                         : GX2_TEX_XY_FILTER_MODE_POINT;
    const GX2TexMipFilterMode mip = mip_filter_mode(mode0);
    const int32_t raw_bias = (int8_t)((mode0 >> 9) & 0xFFu);
    float lod_min = (float)(mode1 & 0xFFu) / 16.0f;
    float lod_max = (float)((mode1 >> 8) & 0xFFu) / 16.0f;
    float lod_bias = (float)raw_bias / 32.0f;
    if (mip == GX2_TEX_MIP_FILTER_MODE_NONE) {
        lod_min = 0.0f;
        lod_max = 0.0f;
        lod_bias = 0.0f;
    } else if (lod_min > lod_max) {
        lod_min = lod_max;
    }

    GX2InitSampler(sampler, clamp_mode(mode0), min);
    GX2InitSamplerClamping(sampler, clamp_mode(mode0), clamp_mode(mode0 >> 2),
                           GX2_TEX_CLAMP_MODE_CLAMP);
    GX2InitSamplerXYFilter(sampler, mag, min, aniso_mode(mode0));
    GX2InitSamplerZMFilter(sampler, GX2_TEX_Z_FILTER_MODE_NONE, mip);
    GX2InitSamplerLOD(sampler, lod_min, lod_max, lod_bias);
}

void gx_texture_sampler_from_unit(GX2Sampler *sampler, const GXTextureUnit *unit) {
    if (!sampler || !unit) return;
    build_sampler(sampler, unit->mode0, unit->mode1);
}

bool gx_texture_cache_init(GXTextureCache *cache, GXTextureGuestRead read_guest, void *user) {
    if (!cache) return false;
    memset(cache, 0, sizeof(*cache));
    cache->tmem = calloc(1, GX_TEXTURE_TMEM_SIZE);
    cache->entry = calloc(GX_TEXTURE_CACHE_CAP, sizeof(*cache->entry));
    if (!cache->tmem || !cache->entry) {
        free(cache->tmem);
        free(cache->entry);
        memset(cache, 0, sizeof(*cache));
        return false;
    }
    cache->read_guest = read_guest;
    cache->user = user;
    cache->unit_dirty = 0xFF;
    cache->epoch = 1;
    return true;
}

void gx_texture_cache_destroy(GXTextureCache *cache) {
    if (!cache) return;
    for (uint32_t i = 0; cache->entry && i < GX_TEXTURE_CACHE_CAP; ++i)
        if (cache->entry[i].valid) free(cache->entry[i].texture.surface.image);
    for (uint32_t i = 0; i < GX_TEXTURE_COPY_CAP; ++i)
        gx_mem1_free(cache->copy[i].texture.surface.image);
    free(cache->entry);
    free(cache->tmem);
    memset(cache, 0, sizeof(*cache));
}

void gx_texture_cache_new_epoch(GXTextureCache *cache) {
    if (!cache) return;
    ++cache->epoch;
    wii_dirty_tick();
    cache->unit_dirty = 0xFF;
}

void gx_texture_cache_new_frame(GXTextureCache *cache) {
    if (!cache) return;
    ++cache->frame;
    cache->tiled_bytes = 0;
    gx_texture_cache_new_epoch(cache);
}

void gx_texture_cache_reset_state(GXTextureCache *cache) {
    if (!cache) return;
    memset(cache->unit, 0, sizeof(cache->unit));
    memset(cache->sampler_valid, 0, sizeof(cache->sampler_valid));
    cache->tlut_source = 0;
    if (cache->tmem) memset(cache->tmem, 0, GX_TEXTURE_TMEM_SIZE);
    gx_texture_cache_new_epoch(cache);
}

void gx_texture_cache_apply_bp(GXTextureCache *cache, uint8_t reg, uint32_t value) {
    if (!cache) return;
    value &= 0xFFFFFFu;

    if (reg == 0x64) {
        cache->tlut_source = value << 5;
        return;
    }
    if (reg == 0x65) {
        const uint32_t offset = (value & 0x3FFu) << 9;
        const uint32_t size = ((value >> 10) & 0x7FFu) << 5;
        if (size == 0 || offset > GX_TEXTURE_TMEM_SIZE - size) return;
        const uint8_t *source = cache->read_guest ? cache->read_guest(cache->user,
                                                                        cache->tlut_source, size)
                                                 : NULL;
        if (source) memcpy(cache->tmem + offset, source, size);
        else memset(cache->tmem + offset, 0, size);
        cache->unit_dirty = 0xFF;
        return;
    }
    if (reg == 0x66) {
        gx_texture_cache_new_epoch(cache);
        return;
    }
    if (reg < 0x80u || reg > 0xBFu) return;

    const uint8_t address = reg & 0x3Fu;
    const uint8_t unit = (address & 3u) | ((address >> 3) & 4u);
    const uint8_t field = (address >> 2) & 7u;
    if (unit >= GX_TEXTURE_MAX_UNITS) return;
    GXTextureUnit *state = &cache->unit[unit];
    cache->unit_dirty |= (uint8_t)(1u << unit);
    switch (field) {
    case 0: state->mode0 = value; cache->sampler_valid[unit] = false; break;
    case 1: state->mode1 = value; cache->sampler_valid[unit] = false; break;
    case 2: state->image0 = value; break;
    case 3: state->image1 = value; break;
    case 4: state->image2 = value; break;
    case 5: state->image3 = value; break;
    case 6: state->tlut = value; break;
    default: break;
    }
}

static bool take_sum(GXTextureCache *cache, GXGuestSum *sum, uint32_t ea, uint32_t size) {
    const uint8_t *data = cache->read_guest ? cache->read_guest(cache->user, ea, size) : NULL;
    if (!data) return false;
    gx_guest_sum_take(sum, ea, data, size);
    return true;
}

static bool guest_unchanged(GXTextureCache *cache, GXGuestSum *sum, uint32_t ea) {
    const uint8_t *data = cache->read_guest ? cache->read_guest(cache->user, ea, sum->size) : NULL;
    return data && gx_guest_sum_check(sum, ea, data, NULL);
}

static bool copy_current(GXTextureCache *cache, GXTextureCopy *copy) {
    if (copy->epoch == cache->epoch) return true;
    copy->epoch = cache->epoch;
    if (!guest_unchanged(cache, &copy->guest_sum, copy->dst_ea)) copy->valid = false;
    return copy->valid;
}

static GX2Texture *find_copy(GXTextureCache *cache, const GXTextureDesc *desc) {
    for (uint32_t i = 0; i < GX_TEXTURE_COPY_CAP; ++i) {
        GXTextureCopy *copy = &cache->copy[i];
        if (!copy->valid || copy->to_xfb || !copy->packed || copy->dst_ea != desc->source_ea ||
            copy->layout != desc->fmt || copy->width != desc->width ||
            copy->height != desc->height)
            continue;
        if (!copy_current(cache, copy)) return NULL;
        copy->last_used = ++cache->clock;
        copy->last_frame = cache->frame;
        return &copy->texture;
    }
    return NULL;
}

static void apply_copies(GXTextureCache *cache, GXTextureCacheEntry *entry,
                         const GXTextureDesc *desc) {
    if (!cache->patch) return;
    const uint32_t size = (uint32_t)gx_texture_encoded_size((int)desc->width, (int)desc->height, desc->fmt);
    const uint32_t block_w = (uint32_t)gx_texture_block_width(desc->fmt);
    const uint32_t block_h = (uint32_t)gx_texture_block_height(desc->fmt);
    const uint32_t tile = desc->fmt == GX_TF_RGBA8 ? 64u : 32u;
    const uint32_t stride = (desc->width + block_w - 1u) / block_w * tile;
    for (;;) {
        GXTextureCopy *next = NULL;
        for (uint32_t i = 0; i < GX_TEXTURE_COPY_CAP; ++i) {
            GXTextureCopy *copy = &cache->copy[i];
            if (copy->valid && !copy->to_xfb && copy->layout == desc->fmt &&
                copy->serial > entry->patched && copy->dst_ea >= desc->source_ea &&
                copy->dst_ea - desc->source_ea < size &&
                (copy->stride == 0 || copy->stride == stride) &&
                (!next || copy->serial < next->serial))
                next = copy;
        }
        if (!next) return;
        entry->patched = next->serial;
        const uint32_t at = next->dst_ea - desc->source_ea;
        if (at % tile || !copy_current(cache, next)) continue;
        cache->patch(cache->patch_user, next, &entry->texture, at % stride / tile * block_w,
                     at / stride * block_h);
        entry->flat = false;
    }
}

static void copy_format(const GXTextureCopyDesc *desc, GXTextureCopy *out) {
    enum { R, G, B, A, ONE = GX2_SQ_SEL_1 };
    uint32_t count = 4;
    uint8_t kept[2] = {R, A};
    GX2SurfaceFormat format = GX_TEXTURE_GX2_FORMAT;
    bool opaque = desc->to_xfb;
    if (!desc->to_xfb) {
        switch (desc->format) {
        case GX_COPY_R4: case GX_COPY_R8_1: case GX_COPY_R8: count = 1; break;
        case GX_COPY_A8:     count = 1; kept[0] = A; break;
        case GX_COPY_G8:     count = 1; kept[0] = G; break;
        case GX_COPY_B8:     count = 1; kept[0] = B; break;
        case GX_COPY_RA4: case GX_COPY_RA8: count = 2; break;
        case GX_COPY_RG8:    count = 2; kept[1] = G; break;
        case GX_COPY_GB8:    count = 2; kept[0] = G; kept[1] = B; break;
        case GX_COPY_RGB565: format = GX2_SURFACE_FORMAT_UNORM_R5_G6_B5; opaque = true; break;
        default: break;
        }
    }
    const uint8_t all[4] = {R, G, B, A};
    memcpy(out->source, all, sizeof all);
    uint8_t read[4] = {R, G, B, opaque ? ONE : A};
    if (count < 4) {
        // The intensity shader works on the EFB's own channels and leaves its result in red.
        const bool compact = !desc->intensity || (count == 1 && kept[0] == R);
        if (compact) {
            format = count == 1 ? GX2_SURFACE_FORMAT_UNORM_R8 : GX2_SURFACE_FORMAT_UNORM_R8_G8;
            if (!desc->intensity)
                for (uint32_t c = 0; c < 4; ++c) out->source[c] = kept[c & (count - 1u)];
        }
        read[0] = read[1] = read[2] = compact ? 0 : kept[0];
        read[3] = count == 1 ? read[0] : compact ? 1 : kept[1];
    }
    out->texture.surface.format = format;
    out->texture.compMap = GX2_COMP_MAP(read[0], read[1], read[2], read[3]);
}

#define COPY_KEEP 256u      // later kept copies
#define MEM1_KEEP 60u       // frames

static void aim_copy(GXTextureCopy *copy) {
    copy->target.surface = copy->texture.surface;
    copy->target.viewNumSlices = 1;
    GX2InitColorBufferRegs(&copy->target);
    GX2InitTextureRegs(&copy->texture);
}

static void leave_mem1(GXTextureCache *cache, GXTextureCopy *copy) {
    void *const image = copy->texture.surface.image;
    if (!gx_mem1_holds(image)) return;
    GX2Texture moved;
    if (copy->valid && copy_tiled(cache, &moved, &copy->texture)) {
        copy->texture = moved;
        aim_copy(copy);
    } else {
        copy->texture.surface.image = NULL;
        copy->valid = false;
    }
    gx_stream_retire(image);
    cache->unit_dirty = 0xFF;
}

void gx_texture_cache_suspend(GXTextureCache *cache) {
    if (!cache) return;
    for (uint32_t i = 0; i < GX_TEXTURE_COPY_CAP; ++i) leave_mem1(cache, &cache->copy[i]);
    gx_stream_collect(true);
}

static void enter_mem1(GXTextureCache *cache, GXTextureCopy *copy) {
    GX2Surface *surface = &copy->texture.surface;
    if (gx_mem1_holds(surface->image)) return;
    void *const image = gx_mem1_alloc(surface->imageSize, surface->alignment);
    if (image) {
        gx_stream_retire(surface->image);
        surface->image = image;
        return;
    }
    for (uint32_t i = 0; i < GX_TEXTURE_COPY_CAP; ++i) {
        GXTextureCopy *other = &cache->copy[i];
        if (other == copy || cache->frame - other->last_frame <= MEM1_KEEP ||
            !gx_mem1_holds(other->texture.surface.image))
            continue;
        leave_mem1(cache, other);
        return;
    }
}

GXTextureCopy *gx_texture_cache_begin_copy(GXTextureCache *cache, const GXTextureCopyDesc *desc) {
    if (!cache || !desc || !desc->width || !desc->height) return NULL;
    const uint32_t dst_ea = canonical_guest_ea(desc->dst_ea);
    GXTextureCopy layout;
    copy_format(desc, &layout);
    const GX2SurfaceFormat format = layout.texture.surface.format;
    GXTextureCopy *slot = NULL, *spare = NULL;
    bool spare_stale = false;
    for (uint32_t i = 0; i < GX_TEXTURE_COPY_CAP; ++i) {
        GXTextureCopy *copy = &cache->copy[i];
        if (copy->valid && ranges_overlap(copy->dst_ea, copy->size, dst_ea, desc->dst_size))
            copy->valid = false;
        if (copy->dst_ea == dst_ea && copy->texture.surface.image && copy->width == desc->width &&
            copy->height == desc->height && copy->texture.surface.format == format)
            slot = copy;

        const bool stale = !copy->texture.surface.image ||
                           (!copy->valid && cache->copies_made - copy->serial > COPY_KEEP);
        if (!spare || (stale && !spare_stale) ||
            (stale == spare_stale && copy->last_used < spare->last_used)) {
            spare = copy;
            spare_stale = stale;
        }
    }
    if (!slot) slot = spare;

    if (slot->dst_ea != dst_ea || !slot->texture.surface.image ||
        slot->width != desc->width ||
        slot->height != desc->height || slot->texture.surface.format != format) {
        gx_stream_retire(slot->texture.surface.image);
        memset(slot, 0, sizeof(*slot));
        slot->width = desc->width;
        slot->height = desc->height;
        slot->texture.surface.width = desc->width * desc->scale;
        slot->texture.surface.height = desc->height * desc->scale;
        slot->texture.surface.mipLevels = 1;
        slot->texture.surface.format = format;
        slot->texture.surface.use = GX2_SURFACE_USE_TEXTURE_COLOR_BUFFER_TV;
        slot->texture.surface.tileMode = GX2_TILE_MODE_DEFAULT;
        describe_texture(&slot->texture);
    }
    enter_mem1(cache, slot);
    if (!slot->texture.surface.image) {
        const uint32_t bytes = allocate_texture(cache, &slot->texture);
        if (!bytes) {
            memset(slot, 0, sizeof(*slot));
            return NULL;
        }
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU, slot->texture.surface.image, bytes);
    }
    slot->texture.compMap = layout.texture.compMap;
    memcpy(slot->source, layout.source, sizeof slot->source);
    aim_copy(slot);
    slot->dst_ea = dst_ea;
    slot->size = desc->dst_size;
    slot->layout = gx_texture_copy_layout(desc->format);
    slot->stride = 0;
    slot->packed = true;
    if (!desc->to_xfb && desc->height > (uint32_t)gx_texture_block_height(slot->layout)) {
        const uint32_t row = (uint32_t)gx_texture_encoded_size((int)desc->width, 1, slot->layout);
        slot->stride = desc->dst_stride;
        slot->packed = desc->dst_stride == row;
        if (!slot->packed) slot->size = row;
    }
    slot->to_xfb = desc->to_xfb;
    if (!desc->to_xfb && (slot->guest_sum.size != slot->size ||
                          !guest_unchanged(cache, &slot->guest_sum, dst_ea)) &&
        !take_sum(cache, &slot->guest_sum, dst_ea, slot->size))
        return NULL;
    slot->epoch = cache->epoch;
    slot->last_used = ++cache->clock;
    slot->last_frame = cache->frame;
    slot->valid = true;
    cache->unit_dirty = 0xFF;
    slot->serial = ++cache->copies_made;
    return slot;
}

GXTextureCopy *gx_texture_cache_find_xfb(GXTextureCache *cache, uint32_t ea) {
    if (!cache) return NULL;
    ea = canonical_guest_ea(ea);
    GXTextureCopy *found = NULL;
    for (uint32_t i = 0; i < GX_TEXTURE_COPY_CAP; ++i) {
        GXTextureCopy *copy = &cache->copy[i];
        if (copy->valid && copy->to_xfb && ea >= copy->dst_ea && ea < copy->dst_ea + copy->size &&
            (!found || copy->last_used > found->last_used))
            found = copy;
    }
    return found;
}

static bool find_flat_texel(const GX2Surface *surface, uint8_t texel[4]) {
    if (surface->mipLevels > 1) return false;
    const uint32_t size = surface->format == GX2_SURFACE_FORMAT_UNORM_R8 ? 1u : 4u;
    const uint8_t *first = surface->image;
    for (uint32_t y = 0; y < surface->height; ++y) {
        const uint8_t *row = first + (size_t)y * surface->pitch * size;
        for (uint32_t x = 0; x < surface->width; ++x)
            if (memcmp(row + (size_t)x * size, first, size) != 0) return false;
    }
    for (uint32_t c = 0; c < 4; ++c) texel[c] = first[size == 1u ? 0 : c];
    return true;
}

static GX2Texture *resolve_unit(GXTextureCache *cache, const GXTextureUnit *unit) {
    GXTextureDesc desc;
    if (!cache->read_guest || !texture_desc_from_unit(unit, &desc)) return NULL;
    GX2Texture *copied = find_copy(cache, &desc);
    if (copied) return copied;

    const uint8_t *source = cache->read_guest(cache->user, desc.source_ea, desc.source_size);
    if (!source) return NULL;
    const uint8_t *tlut = desc.tlut_size ? cache->tmem + desc.tlut_offset : NULL;
    const uint64_t tlut_hash = tlut ? hash_bytes(tlut, desc.tlut_size) : 0;
    const uint32_t bucket = bucket_for(desc.source_ea, unit->image0);

    GXTextureCacheEntry *entry = NULL;
    for (uint16_t id = cache->bucket[bucket]; id; id = cache->entry[id - 1u].next)
        if (entry_matches(&cache->entry[id - 1u], unit->image0, desc.tlutfmt, &desc, tlut_hash)) {
            entry = &cache->entry[id - 1u];
            break;
        }
    if (entry && entry->epoch != cache->epoch &&
        !guest_unchanged(cache, &entry->source_sum, desc.source_ea)) {
        drop_entry(cache, entry);
        entry = NULL;
    }
    if (!entry) {
        GXGuestSum source_sum;
        GX2Texture texture = {
            .surface = {.width = desc.width, .height = desc.height, .mipLevels = desc.levels,
                        .use = GX2_SURFACE_USE_TEXTURE, .tileMode = GX2_TILE_MODE_LINEAR_ALIGNED},
            .compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A),
        };
        texture.surface.format = GX_TEXTURE_GX2_FORMAT;
        if (keeps_one_channel(&desc)) {
            texture.surface.format = GX2_SURFACE_FORMAT_UNORM_R8;
            texture.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_R, GX2_SQ_SEL_R, GX2_SQ_SEL_R);
        }
        const uint32_t bytes = allocate_texture(cache, &texture);
        if (!bytes) return NULL;
        if (!upload_texture(&texture, &desc, source, tlut, &source_sum)) {
            free(texture.surface.image);
            return NULL;
        }
        entry = oldest_entry(cache, true);
        drop_entry(cache, entry);
        *entry = (GXTextureCacheEntry){
            .texture = texture, .source_ea = desc.source_ea, .source_size = desc.source_size,
            .tlut_size = desc.tlut_size, .levels = desc.levels, .image0 = unit->image0,
            .tlut_format = desc.tlutfmt, .source_sum = source_sum, .tlut_hash = tlut_hash,
            .bytes = bytes, .born = cache->frame, .next = cache->bucket[bucket], .valid = true,
        };
        entry->flat = find_flat_texel(&texture.surface, entry->texel);
        cache->bucket[bucket] = (uint16_t)(entry - cache->entry + 1);
        cache->bytes += bytes;
    }
    entry->epoch = cache->epoch;
    entry->last_used = ++cache->clock;
    tile_entry(cache, entry);
    apply_copies(cache, entry, &desc);
    return &entry->texture;
}

GX2Texture *gx_texture_cache_get_texture(GXTextureCache *cache, uint8_t texmap) {
    if (!cache || texmap >= GX_TEXTURE_MAX_UNITS) return NULL;
    const uint8_t bit = (uint8_t)(1u << texmap);
    if (cache->unit_dirty & bit) {
        GX2Texture *texture = resolve_unit(cache, &cache->unit[texmap]);
        cache->bound[texmap] = texture;
        cache->unit_dirty &= (uint8_t)~bit;
    }
    return cache->bound[texmap];
}

bool gx_texture_cache_flat_texel(GXTextureCache *cache, uint8_t texmap, uint8_t texel[4]) {
    const GX2Texture *texture = gx_texture_cache_get_texture(cache, texmap);
    if (!texture) return false;
    for (uint32_t i = 0; i < GX_TEXTURE_COPY_CAP; ++i)
        if (texture == &cache->copy[i].texture) return false;
    const GXTextureCacheEntry *entry = (const GXTextureCacheEntry *)(const void *)
        ((const uint8_t *)texture - offsetof(GXTextureCacheEntry, texture));
    if (entry->flat) memcpy(texel, entry->texel, 4);
    return entry->flat;
}

GX2Sampler *gx_texture_cache_get_sampler(GXTextureCache *cache, uint8_t texmap) {
    if (!cache || texmap >= GX_TEXTURE_MAX_UNITS) return NULL;
    const GXTextureUnit *unit = &cache->unit[texmap];
    if (!cache->sampler_valid[texmap] || cache->sampler_mode0[texmap] != unit->mode0 ||
        cache->sampler_mode1[texmap] != unit->mode1) {
        gx_texture_sampler_from_unit(&cache->sampler[texmap], unit);
        cache->sampler_mode0[texmap] = unit->mode0;
        cache->sampler_mode1[texmap] = unit->mode1;
        cache->sampler_valid[texmap] = true;
    }
    return &cache->sampler[texmap];
}

// Self test
static int px_eq(const uint8_t *p, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return p[0] == r && p[1] == g && p[2] == b && p[3] == a;
}

typedef struct {
    uint8_t bytes[256];
} GXTextureTestMemory;

static const uint8_t *texture_test_read(void *user, uint32_t ea, uint32_t size) {
    GXTextureTestMemory *memory = user;
    if (ea > sizeof(memory->bytes) || size > sizeof(memory->bytes) - ea) return NULL;
    return memory->bytes + ea;
}

int gx_texture_selftest(void) {
    uint8_t out[8 * 8 * 4];

    // Sizes
    if (gx_texture_encoded_size(4, 4, GX_TF_RGBA8) != 64) return 0;
    if (gx_texture_encoded_size(8, 8, GX_TF_CMPR) != 32) return 0;
    if (gx_texture_encoded_size(8, 8, GX_TF_I4) != 32) return 0;
    // Non-tile dimensions round up (i.e. 5x3 RGB565 -> 8x4 texels * 2B = 64B).
    if (gx_texture_encoded_size(5, 3, GX_TF_RGB565) != 64) return 0;

    // I4
    {
        uint8_t src[8 * 8 / 2] = {0};
        src[0] = 0x5A;
        memset(out, 0, sizeof(out));
        gx_texture_decode(out, src, 8, 8, GX_TF_I4, NULL, 0);
        if (!px_eq(out + 0, 0x55, 0x55, 0x55, 0x55)) return 0;
        if (!px_eq(out + 4, 0xAA, 0xAA, 0xAA, 0xAA)) return 0;
    }
    // I8
    {
        uint8_t src[8 * 4 * 2] = {0};
        src[0] = 0x3C;
        memset(out, 0, sizeof(out));
        gx_texture_decode(out, src, 8, 4, GX_TF_I8, NULL, 0);
        if (!px_eq(out, 0x3C, 0x3C, 0x3C, 0x3C)) return 0;
    }
    {
        uint8_t src[16 * 8], wide[16 * 8 * 4], narrow[24 * 8];
        for (uint32_t i = 0; i < sizeof src; ++i) src[i] = (uint8_t)(i * 7u + 1u);
        gx_texture_decode(wide, src, 16, 8, GX_TF_I8, NULL, 0);
        memset(narrow, 0, sizeof narrow);
        gx_texture_untile_i8(narrow, 24, src, 13, 7);
        for (uint32_t y = 0; y < 8; ++y)
            for (uint32_t x = 0; x < 24; ++x)
                if (narrow[y * 24 + x] != (x < 13 && y < 7 ? wide[(y * 16 + x) * 4] : 0)) return 0;
    }
    // IA4
    {
        uint8_t src[8 * 4] = {0};
        src[0] = 0x2F;
        memset(out, 0, sizeof(out));
        gx_texture_decode(out, src, 8, 4, GX_TF_IA4, NULL, 0);
        if (!px_eq(out, 0xFF, 0xFF, 0xFF, 0x22)) return 0;
    }
    // IA8
    {
        uint8_t src[4 * 4 * 2] = {0};
        src[0] = 0x40; src[1] = 0x80;
        memset(out, 0, sizeof(out));
        gx_texture_decode(out, src, 4, 4, GX_TF_IA8, NULL, 0);
        if (!px_eq(out, 0x80, 0x80, 0x80, 0x40)) return 0;
    }
    // RGB565
    {
        uint8_t src[4 * 4 * 2] = {0};
        src[0] = 0xF8; src[1] = 0x00;
        memset(out, 0, sizeof(out));
        gx_texture_decode(out, src, 4, 4, GX_TF_RGB565, NULL, 0);
        if (!px_eq(out, 0xFF, 0x00, 0x00, 0xFF)) return 0;
    }
    // RGB5A3
    {
        uint8_t src[4 * 4 * 2] = {0};
        src[0] = 0xFC; src[1] = 0x00;  // pixel 0
        src[2] = 0x0F; src[3] = 0xFF;  // pixel 1
        memset(out, 0, sizeof(out));
        gx_texture_decode(out, src, 4, 4, GX_TF_RGB5A3, NULL, 0);
        if (!px_eq(out + 0, 0xFF, 0x00, 0x00, 0xFF)) return 0;
        if (!px_eq(out + 4, 0xFF, 0xFF, 0xFF, 0x00)) return 0;
    }
    // RGBA8
    {
        uint8_t src[4 * 4 * 4] = {0};
        src[0] = 0x11; src[1] = 0x22; src[32] = 0x33; src[33] = 0x44;
        memset(out, 0, sizeof(out));
        gx_texture_decode(out, src, 4, 4, GX_TF_RGBA8, NULL, 0);
        if (!px_eq(out, 0x22, 0x33, 0x44, 0x11)) return 0;
    }
    // C8 with an RGB565 palette
    {
        uint8_t src[8 * 4] = {0};
        uint8_t pal[256 * 2] = {0};
        src[0] = 0x01;
        pal[2] = 0x07; pal[3] = 0xE0;  // entry 1 = green
        memset(out, 0, sizeof(out));
        gx_texture_decode(out, src, 8, 4, GX_TF_C8, pal, GX_TLUT_RGB565);
        if (!px_eq(out, 0x00, 0xFF, 0x00, 0xFF)) return 0;
    }
    // C4
    {
        uint8_t src[8 * 8 / 2] = {0};
        uint8_t pal[16 * 2] = {0};
        src[0] = 0x30;                 // texel 0 = entry 3, texel 1 = entry 0
        pal[6] = 0xF8; pal[7] = 0x00;  // entry 3, red
        memset(out, 0, sizeof(out));
        gx_texture_decode(out, src, 8, 8, GX_TF_C4, pal, GX_TLUT_RGB565);
        if (!px_eq(out, 0xFF, 0x00, 0x00, 0xFF)) return 0;
    }
    // C14X2 with an RGB565 palette
    {
        uint8_t src[4 * 4 * 2] = {0};
        uint8_t pal[16384 * 2] = {0};
        src[0] = 0xC0; src[1] = 0x05;  // big-endian 0xC005 & 0x3FFF = 5
        pal[10] = 0x00; pal[11] = 0x1F;  // entry 5, blue
        memset(out, 0, sizeof(out));
        gx_texture_decode(out, src, 4, 4, GX_TF_C14X2, pal, GX_TLUT_RGB565);
        if (!px_eq(out, 0x00, 0x00, 0xFF, 0xFF)) return 0;
    }
    // CMPR
    {
        uint8_t src[32] = {0};
        src[0] = 0xFF; src[1] = 0xFF;  // color1 = white
        // color2 and indices left zero
        memset(out, 0, sizeof(out));
        gx_texture_decode(out, src, 8, 8, GX_TF_CMPR, NULL, 0);
        if (!px_eq(out, 0xFF, 0xFF, 0xFF, 0xFF)) return 0;
    }
    // CMPR transparent path
    {
        uint8_t src[32] = {0};
        src[2] = 0xFF; src[3] = 0xFF;  // color2 = white, color1 = 0
        src[4] = 0xC0;                 // row 0 texel 0 = index 3
        memset(out, 0, sizeof(out));
        gx_texture_decode(out, src, 8, 8, GX_TF_CMPR, NULL, 0);
        if (!px_eq(out, 127, 127, 127, 0)) return 0;
    }

    {
        GXTextureTestMemory memory = {0};
        GXTextureCache cache;
        if (!gx_texture_cache_init(&cache, texture_test_read, &memory)) return 0;

        memory.bytes[0x40] = 0x12;
        memory.bytes[0x41] = 0x34;
        gx_texture_cache_apply_bp(&cache, 0x64, 0x04);  // source 0x80
        gx_texture_cache_apply_bp(&cache, 0x65, 0x01 | (1u << 10));
        if (cache.tmem[0x200] != 0x00 || cache.tmem[0x201] != 0x00) {
            gx_texture_cache_destroy(&cache);
            return 0;
        }
        memory.bytes[0x80] = 0xAB;
        memory.bytes[0x81] = 0xCD;
        gx_texture_cache_apply_bp(&cache, 0x65, 0x01 | (1u << 10));
        if (cache.tmem[0x200] != 0xAB || cache.tmem[0x201] != 0xCD) {
            gx_texture_cache_destroy(&cache);
            return 0;
        }

        gx_texture_cache_apply_bp(&cache, 0xA0, (2u << 5));
        gx_texture_cache_apply_bp(&cache, 0xE0, 0xFFFFFFu);
        if (cache.unit[4].mode0 != (2u << 5)) {
            gx_texture_cache_destroy(&cache);
            return 0;
        }
        gx_texture_cache_apply_bp(&cache, 0xA4, (32u << 8));
        gx_texture_cache_apply_bp(&cache, 0xA8, 7u | (7u << 10) | ((uint32_t)GX_TF_C4 << 20));
        gx_texture_cache_apply_bp(&cache, 0xAC, 0);
        gx_texture_cache_apply_bp(&cache, 0xB0, 0);
        gx_texture_cache_apply_bp(&cache, 0xB4, 2u);  // guest source 0x40
        gx_texture_cache_apply_bp(&cache, 0xB8, 2u | ((uint32_t)GX_TLUT_RGB565 << 10));
        GXTextureDesc desc;
        if (!texture_desc_from_unit(&cache.unit[4], &desc) || desc.width != 8 ||
            desc.height != 8 || desc.levels != 3 || desc.source_ea != 0x40 ||
            desc.source_size != 96 || desc.tlut_offset != 0x400 || desc.tlut_size != 32) {
            gx_texture_cache_destroy(&cache);
            return 0;
        }

        // A texture invalidate makes every unit look at guest memory again. Ugh.
        cache.unit_dirty = 0;
        const uint32_t epoch = cache.epoch;
        gx_texture_cache_apply_bp(&cache, 0x66, 0);
        if (cache.epoch == epoch || cache.unit_dirty != 0xFF ||
            hash_bytes(memory.bytes, 64) == hash_bytes(memory.bytes, 63)) {
            gx_texture_cache_destroy(&cache);
            return 0;
        }

        GXTextureCopyDesc copy = {.dst_size = 64, .dst_stride = 32, .width = 8, .height = 8, .scale = 1,
                                  .format = GX_COPY_R8};
        GXTextureCopyDesc small = copy;
        small.dst_size = 32;
        small.height = 4;
        const GXTextureCopy *first = gx_texture_cache_begin_copy(&cache, &copy);
        const GXTextureCopy *second = gx_texture_cache_begin_copy(&cache, &small);
        const bool kept = first && second && first != second && !first->valid && second->valid &&
                          gx_texture_cache_begin_copy(&cache, &copy) == first &&
                          gx_texture_cache_begin_copy(&cache, &small) == second;
        gx_texture_cache_destroy(&cache);
        if (!kept) return 0;
    }

    // EFB-copy encode
    {
        uint8_t linear[8 * 8 * 4];
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                uint8_t *px = linear + (y * 8 + x) * 4;
                px[0] = (uint8_t)(x * 32 + 7);
                px[1] = (uint8_t)(y * 32 + 3);
                px[2] = (uint8_t)((x ^ y) * 16);
                px[3] = (uint8_t)(x < 4 ? 0xFF : 0x40);
            }

        uint8_t encoded[8 * 8 * 4];
        uint8_t decoded[8 * 8 * 4];

        // RGBA8
        if (gx_texture_encode_copy(encoded, linear, 8, 8, 8 * 4, GX_COPY_RGBA8, false) !=
            gx_texture_encoded_size(8, 8, GX_TF_RGBA8))
            return 0;
        gx_texture_decode(decoded, encoded, 8, 8, GX_TF_RGBA8, NULL, 0);
        if (memcmp(decoded, linear, sizeof(linear)) != 0) return 0;

        // RGB565
        gx_texture_encode_copy(encoded, linear, 8, 8, 8 * 4, GX_COPY_RGB565, false);
        gx_texture_decode(decoded, encoded, 8, 8, GX_TF_RGB565, NULL, 0);
        for (int i = 0; i < 8 * 8; ++i) {
            if ((decoded[i * 4 + 0] >> 3) != (linear[i * 4 + 0] >> 3)) return 0;
            if ((decoded[i * 4 + 1] >> 2) != (linear[i * 4 + 1] >> 2)) return 0;
            if (decoded[i * 4 + 3] != 0xFF) return 0;
        }

        // I8
        gx_texture_encode_copy(encoded, linear, 8, 8, 8 * 4, GX_COPY_R8, false);
        gx_texture_decode(decoded, encoded, 8, 8, GX_TF_I8, NULL, 0);
        if (decoded[0] != linear[0]) return 0;
        gx_texture_encode_copy(encoded, linear, 8, 8, 8 * 4, GX_COPY_R8, true);
        gx_texture_decode(decoded, encoded, 8, 8, GX_TF_I8, NULL, 0);
        if (decoded[0] != rgb_to_i(linear[0], linear[1], linear[2])) return 0;

        // IA8
        gx_texture_encode_copy(encoded, linear, 8, 8, 8 * 4, GX_COPY_RA8, false);
        gx_texture_decode(decoded, encoded, 8, 8, GX_TF_IA8, NULL, 0);
        if (decoded[3] != linear[3] || decoded[0] != linear[0]) return 0;
    }

    return 1;
}
