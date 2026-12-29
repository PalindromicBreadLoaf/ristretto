// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ui/font.h"

#include <coreinit/memory.h>

FT_Face ui_font(void) {
    static FT_Library library;
    static FT_Face face;
    void *font;
    uint32_t size;
    if (face) return face;
    if (!OSGetSharedData(OS_SHAREDDATATYPE_FONT_STANDARD, 0, &font, &size) || (!library && FT_Init_FreeType(&library)))
        return NULL;
    return FT_New_Memory_Face(library, font, (FT_Long)size, 0, &face) == 0 ? face : NULL;
}

uint32_t ui_next_char(const char **text) {
    const uint8_t *p = (const uint8_t *)*text;
    uint32_t c = *p++, more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (c >= 0x80) c = more ? c & (0x3Fu >> more) : 0xFFFDu;
    for (; more; --more) {
        if ((*p & 0xC0u) != 0x80u) {
            c = 0xFFFDu;
            break;
        }
        c = c << 6 | (*p++ & 0x3Fu);
    }
    *text = (const char *)p;
    return c;
}
