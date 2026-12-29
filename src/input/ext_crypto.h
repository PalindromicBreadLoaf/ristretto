// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_INPUT_EXT_CRYPTO_H
#define RISTRETTO_INPUT_EXT_CRYPTO_H

#include <stdint.h>

// Obfuscation applied by first-party Wii Remote extensions to their register reads.
typedef struct {
    uint8_t ft[8];
    uint8_t sb[8];
} ExtCrypto;

void ext_crypto_set_key(ExtCrypto *out, const uint8_t data[16]);

void ext_crypto_encrypt(const ExtCrypto *c, uint8_t *data, uint32_t addr, uint32_t len);

#endif  // RISTRETTO_INPUT_EXT_CRYPTO_H
