// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RISTRETTO_UI_SOUND_ARCHIVE_H
#define RISTRETTO_UI_SOUND_ARCHIVE_H

#include <stdbool.h>
#include <stdint.h>

#include "ui/banner_archive.h"

// Play the music and sound effects of a BRSAR.

#define SOUND_ARCHIVE_RATE 32000u

typedef struct SoundArchive SoundArchive;

SoundArchive *sound_archive_open(BannerSpan file);
void sound_archive_close(SoundArchive *a);

bool sound_archive_music(SoundArchive *a, const char *name);
bool sound_archive_effect(SoundArchive *a, const char *name);

bool sound_archive_busy(const SoundArchive *a);

void sound_archive_hold_music(SoundArchive *a, bool hold);

void sound_archive_read(SoundArchive *a, float *mix, uint32_t frames);

float sound_between(const float h[4], float t);

#endif  // RISTRETTO_UI_SOUND_ARCHIVE_H
