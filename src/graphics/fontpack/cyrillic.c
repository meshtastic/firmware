// Cyrillic input: see cyrillic.h
#include "cyrillic.h"

#include <stddef.h>

static const uint16_t layout[CY_ROWS][CY_COLS] = {
    {0x0439, 0x0446, 0x0443, 0x043A, 0x0435, 0x043D, 0x0433, 0x0448, 0x0449, 0x0437, 0x0445}, // й ц у к е н г ш щ з х
    {0x0444, 0x044B, 0x0432, 0x0430, 0x043F, 0x0440, 0x043E, 0x043B, 0x0434, 0x0436, 0x044D}, // ф ы в а п р о л д ж э
    {0, 0x044F, 0x0447, 0x0441, 0x043C, 0x0438, 0x0442, 0x044C, 0x0431, 0x044E, 0},           // ⇧ я ч с м и т ь б ю .
};

uint32_t cy_letter(int row, int col)
{
    if (row < 0 || row >= CY_ROWS || col < 0 || col >= CY_COLS)
        return 0;
    return layout[row][col];
}

bool cy_is_lower(uint32_t cp)
{
    return (cp >= 0x0430 && cp <= 0x045F) || cp == 0x0491;
}

uint32_t cy_upper(uint32_t cp)
{
    if (cp >= 0x0430 && cp <= 0x044F) // а..я
        return cp - 0x20;
    if (cp >= 0x0450 && cp <= 0x045F) // ѐ..џ (ё є і ї ...)
        return cp - 0x50;
    if (cp == 0x0491) // ґ
        return 0x0490;
    return cp;
}

int cy_alternates(uint32_t letter, int row, int col, uint32_t out[CY_MAX_ALTERNATES])
{
    int n = 0;
    switch (letter) {
    case 0x0435: // е: ё, є
        out[n++] = 0x0451;
        out[n++] = 0x0454;
        break;
    case 0x0438: // и: і, ї
        out[n++] = 0x0456;
        out[n++] = 0x0457;
        break;
    case 0x044C: // ь: ъ
        out[n++] = 0x044A;
        break;
    case 0x0433: // г: ґ
        out[n++] = 0x0491;
        break;
    default:
        break;
    }
    if (row == 0 && col >= 0 && col < 10)
        out[n++] = col == 9 ? '0' : (uint32_t)('1' + col);
    return n;
}

// 'a'..'z' on a Russian PC's keys
static const uint16_t qwerty[26] = {
    0x0444, 0x0438, 0x0441, 0x0432, 0x0443, 0x0430, 0x043F, 0x0440, 0x0448, 0x043E, 0x043B, 0x0434, 0x044C, // a..m
    0x0442, 0x0449, 0x0437, 0x0439, 0x043A, 0x044B, 0x0435, 0x0433, 0x043C, 0x0446, 0x0447, 0x043D, 0x044F, // n..z
};

uint32_t cy_from_qwerty(char c)
{
    if (c >= 'a' && c <= 'z')
        return qwerty[c - 'a'];
    if (c >= 'A' && c <= 'Z')
        return cy_upper(qwerty[c - 'A']);
    return 0;
}

static const struct {
    char key;
    uint16_t letter;
} prefixed[] = {
    {'h', 0x0445}, {'j', 0x0436}, {'e', 0x044D}, {'b', 0x0431}, {'u', 0x044E}, {'o', 0x0451},
    {'m', 0x044A}, {'i', 0x0456}, {'y', 0x0457}, {'r', 0x0454}, {'g', 0x0491},
};

uint32_t cy_from_prefixed(char c)
{
    const bool capital = c >= 'A' && c <= 'Z';
    const char key = capital ? (char)(c - 'A' + 'a') : c;
    for (size_t i = 0; i < sizeof(prefixed) / sizeof(prefixed[0]); i++)
        if (prefixed[i].key == key)
            return capital ? cy_upper(prefixed[i].letter) : prefixed[i].letter;
    return 0;
}

const char *cy_prefix_hint(void)
{
    return "hх jж eэ bб uю oё mъ iі yї rє gґ";
}
