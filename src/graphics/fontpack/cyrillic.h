// Cyrillic input (Russian and Ukrainian): the phone layout for the on-screen keyboard, the ЙЦУКЕН positions for a
// physical QWERTY keyboard. Plain C99, no allocation.
//
// On-screen keyboard (the phones' rows):
//   й ц у к е н г ш щ з х      long press: е → ё є, и → і ї, ь → ъ, г → ґ (a popup when there are several);
//   ф ы в а п р о л д ж э      on the top row, the key's digit too (1 to 0)
//   ⇧ я ч с м и т ь б ю .
//   , ? ! - ' " : ; ( ) (mode)
//
// Physical keyboard: q w e r … m type й ц у к … ь, as on a Russian PC. The prefix key, then h j e b u o m i y r g,
// types х ж э б ю ё ъ і ї є ґ (a capital after Shift)
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CY_ROWS 3           // rows of letters
#define CY_COLS 11          // columns of the layout
#define CY_MAX_ALTERNATES 3 // a long press's choices, the top row's digit included

// The letter at a row (0 to 2) and column (0 to 10) of the on-screen layout, lower case; 0 where there's none (⇧, .)
uint32_t cy_letter(int row, int col);

// The capital of a Cyrillic letter (а..я, ѐ..џ, ґ); any other code point unchanged
uint32_t cy_upper(uint32_t cp);

// True for a Cyrillic letter cy_upper changes
bool cy_is_lower(uint32_t cp);

// A long press on a letter key (lower case): its other letters, then the digit on the top row (row 0, else -1 for
// none). Their count; 0 when the key has none (it types its letter)
int cy_alternates(uint32_t letter, int row, int col, uint32_t out[CY_MAX_ALTERNATES]);

// A physical key's letter in the ЙЦУКЕН layout: 'q'..'z' and 'Q'..'Z' (a capital); 0 for any other character
uint32_t cy_from_qwerty(char c);

// After the prefix key, the letter of a physical key ('h' х, 'j' ж, 'e' э, 'b' б, 'u' ю, 'o' ё, 'm' ъ, 'i' і, 'y' ї,
// 'r' є, 'g' ґ; a capital for 'H'...); 0 for any other character
uint32_t cy_from_prefixed(char c);

// The prefixed keys and their letters, for a hint: "h х  j ж …"; a static string
const char *cy_prefix_hint(void);

#ifdef __cplusplus
}
#endif
