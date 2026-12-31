// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "options.h"

#include <stdio.h>
#include <string.h>
#include <whb/log.h>

#define MAX_VALUES 3u

static const struct {
    const char *key, *values[MAX_VALUES];
} kOptions[OPTION_COUNT] = {
    [OPTION_RESOLUTION] = {"resolution", {"480p", "960p"}},
    [OPTION_ASPECT]     = {"aspect", {"16:9", "4:3"}},
    [OPTION_GAMEPAD]    = {"gamepad", {"nunchuk", "upright", "sideways"}},
    [OPTION_LOG]        = {"log", {"on", "off"}},
};

static uint8_t s_values[OPTION_COUNT];
static char s_path[256];

static uint32_t count_values(Option option) {
    uint32_t count = 0;
    while (count < MAX_VALUES && kOptions[option].values[count]) ++count;
    return count;
}

static void read_line(char *line, uint8_t values[OPTION_COUNT]) {
    line[strcspn(line, "\r\n")] = '\0';
    char *value = strchr(line, '=');
    if (!value) return;
    *value++ = '\0';
    for (uint32_t i = 0; i < OPTION_COUNT; ++i) {
        if (strcmp(line, kOptions[i].key) != 0) continue;
        for (uint32_t v = 0; v < count_values((Option)i); ++v)
            if (strcmp(value, kOptions[i].values[v]) == 0) values[i] = (uint8_t)v;
    }
}

static uint8_t neighbour(Option option, uint8_t value, int32_t step) {
    const int32_t count = (int32_t)count_values(option);
    return (uint8_t)((((int32_t)value + step) % count + count) % count);
}

void options_load(const char *path) {
    snprintf(s_path, sizeof s_path, "%s", path);
    FILE *f = fopen(s_path, "r");
    if (!f) return;
    char line[64];
    while (fgets(line, sizeof line, f)) read_line(line, s_values);
    fclose(f);
}

static void save(void) {
    FILE *f = s_path[0] ? fopen(s_path, "w") : NULL;
    bool ok = f != NULL;
    for (uint32_t i = 0; f && i < OPTION_COUNT; ++i)
        ok &= fprintf(f, "%s=%s\n", kOptions[i].key, kOptions[i].values[s_values[i]]) > 0;
    if (f && fclose(f) != 0) ok = false;
    if (!ok) WHBLogPrint("options: could not be saved");
}

uint32_t options_get(Option option) {
    return s_values[option];
}

void options_step(Option option, int32_t step) {
    s_values[option] = neighbour(option, s_values[option], step);
    save();
}

void options_log(void) {
    for (uint32_t i = 0; i < OPTION_COUNT; ++i)
        WHBLogPrintf("options: %s=%s", kOptions[i].key, kOptions[i].values[s_values[i]]);
}

bool options_selftest(void) {
    uint8_t values[OPTION_COUNT] = {0};
    char lines[][32] = {"resolution=960p\r\n", "aspect=5:4\n", "gamepad=sideways", "log\n", "future=1\n", ""};
    for (uint32_t i = 0; i < sizeof lines / sizeof lines[0]; ++i) read_line(lines[i], values);
    return values[OPTION_RESOLUTION] == RESOLUTION_960P && values[OPTION_ASPECT] == ASPECT_WIDE &&
           values[OPTION_GAMEPAD] == GAMEPAD_SIDEWAYS && values[OPTION_LOG] == LOG_ON &&
           neighbour(OPTION_GAMEPAD, GAMEPAD_SIDEWAYS, 1) == GAMEPAD_NUNCHUK &&
           neighbour(OPTION_GAMEPAD, GAMEPAD_NUNCHUK, -1) == GAMEPAD_SIDEWAYS;
}
