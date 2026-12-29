// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_AUDIO_DSP_HLE_H
#define RISTRETTO_AUDIO_DSP_HLE_H

#include <stdbool.h>
#include <stdint.h>

// HLE of the DSP's mailbox

#define DSP_HLE_UCODE_ROM  0x00000000u
#define DSP_HLE_UCODE_INIT 0x00000001u

void dsp_hle_reset(void);

void dsp_hle_set_halted(bool halted);
void dsp_hle_load_ucode(uint32_t crc);

void dsp_hle_cpu_mail(uint32_t mail);

uint16_t dsp_hle_read_mail_hi(void);
uint16_t dsp_hle_read_mail_lo(void);

void dsp_hle_update(void);

uint32_t dsp_hle_ector_crc(const uint8_t *data, uint32_t len);

uint32_t dsp_hle_current_ucode(void);

bool dsp_hle_selftest(void);

#endif  // RISTRETTO_AUDIO_DSP_HLE_H
