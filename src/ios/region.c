// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ios/region.h"

#include <stdio.h>
#include <string.h>

// setting.txt format and values yoinked from Dolphin's SettingsHandler and Boot_BS2Emu.
#define SETTING_KEY 0x73B5DBFAu

typedef struct {
    const char *area, *video, *game, *code;
    uint16_t languages;
    uint8_t  default_language;
} Region;

static const Region kJapan  = {"JPN", "NTSC", "JP", "LJH", 1u << 0, 0};
static const Region kUsa    = {"USA", "NTSC", "US", "LU", 1u << 1 | 1u << 3 | 1u << 4, 1};
static const Region kEurope = {"EUR", "PAL", "EU", "LEH", 0x7Eu, 1};
static const Region kKorea  = {"KOR", "NTSC", "KR", "LKH", 1u << 9, 9};

static const Region *find_region(char code) {
    switch (code) {
    case 'J': case 'W': return &kJapan;
    case 'E': case 'N': return &kUsa;
    case 'K': case 'Q': case 'T': return &kKorea;
    default:            return &kEurope;
    }
}

static uint32_t next_key(uint32_t key) { return key << 1 | key >> 31; }

static void decode(const uint8_t in[SETTING_TXT_SIZE], char text[SETTING_TXT_SIZE + 1u]) {
    uint32_t key = SETTING_KEY, n = 0;
    for (uint32_t i = 0; i < SETTING_TXT_SIZE && in[i]; ++i, key = next_key(key)) {
        const char c = (char)(in[i] ^ key);
        if (c != '\r')
            text[n++] = c;
    }
    text[n] = '\0';
}

typedef struct {
    uint8_t *out;
    uint32_t at, key;
} Encoder;

static void encode_line(Encoder *e, const char *line) {
    for (;;) {
        const Encoder start = *e;
        bool zero = false;
        for (const char *p = line; *p && e->at < SETTING_TXT_SIZE; ++p, e->key = next_key(e->key)) {
            e->out[e->at] = (uint8_t)(*p ^ e->key);
            zero |= e->out[e->at++] == 0;
        }
        if (!zero || start.at + 1u >= SETTING_TXT_SIZE)
            return;
        *e = start;
        e->out[e->at++] = (uint8_t)('\n' ^ e->key);
        e->key = next_key(e->key);
    }
}

bool region_match_setting_txt(char region, uint8_t data[SETTING_TXT_SIZE]) {
    const Region *r = find_region(region);
    const struct { const char *name, *value; } fields[] = {
        {"AREA", r->area}, {"VIDEO", r->video}, {"GAME", r->game}, {"CODE", r->code},
    };
    char text[SETTING_TXT_SIZE + 1u], line[SETTING_TXT_SIZE + 8u];
    decode(data, text);

    snprintf(line, sizeof line, "GAME=%s\n", r->game);
    if (strstr(text, line))
        return false;

    Encoder e = {data, 0, SETTING_KEY};
    memset(data, 0, SETTING_TXT_SIZE);
    for (char *p = strtok(text, "\n"); p; p = strtok(NULL, "\n")) {
        snprintf(line, sizeof line, "%s\r\n", p);
        for (uint32_t i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
            const size_t n = strlen(fields[i].name);
            if (strncmp(p, fields[i].name, n) == 0 && p[n] == '=')
                snprintf(line, sizeof line, "%s=%s\r\n", fields[i].name, fields[i].value);
        }
        encode_line(&e, line);
    }
    return true;
}

uint8_t region_match_language(char region, uint8_t language) {
    const Region *r = find_region(region);
    return language < 16u && (r->languages & (1u << language)) ? language : r->default_language;
}

bool region_selftest(void) {
    static const char *const lines[] = {"AREA=JPN\r\n", "MODEL=RVL-001(JPN)\r\n", "CODE=LJH\r\n",
                                        "SERNO=123456789\r\n", "VIDEO=NTSC\r\n", "GAME=JP\r\n"};
    uint8_t data[SETTING_TXT_SIZE] = {0}, copy[SETTING_TXT_SIZE];
    char text[SETTING_TXT_SIZE + 1u];
    Encoder e = {data, 0, SETTING_KEY};
    for (uint32_t i = 0; i < sizeof lines / sizeof lines[0]; ++i)
        encode_line(&e, lines[i]);
    memcpy(copy, data, sizeof copy);

    bool ok = !region_match_setting_txt('J', data) && memcmp(copy, data, sizeof copy) == 0;
    ok &= region_match_setting_txt('P', data);
    decode(data, text);
    ok &= strstr(text, "AREA=EUR\n") && strstr(text, "VIDEO=PAL\n") && strstr(text, "GAME=EU\n") &&
          strstr(text, "CODE=LEH\n") && strstr(text, "SERNO=123456789\n");
    ok &= !region_match_setting_txt('P', data);

    ok &= region_match_language('E', 0) == 1 && region_match_language('E', 3) == 3 &&
          region_match_language('J', 1) == 0 && region_match_language('P', 6) == 6;
    return ok;
}
