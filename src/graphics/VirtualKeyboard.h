#pragma once

#include "configuration.h"
#include "graphics/fontpack/FontPacks.h" // HAS_STROKE_INPUT, HAS_HANGUL_INPUT, HAS_CYRILLIC_INPUT
#if HAS_HANGUL_INPUT
#include "graphics/fontpack/hangul.h"
#endif
#if HAS_CYRILLIC_INPUT
#include "graphics/fontpack/cyrillic.h"
#endif
#include <OLEDDisplay.h>
#include <functional>
#include <string>

namespace graphics
{

enum VirtualKeyType { VK_CHAR, VK_BACKSPACE, VK_ENTER, VK_SHIFT, VK_ESC, VK_SPACE };

struct VirtualKey {
    char character;
    VirtualKeyType type;
    uint8_t x;
    uint8_t y;
    uint8_t width;
    uint8_t height;
};

class VirtualKeyboard
{
  public:
    VirtualKeyboard();
    ~VirtualKeyboard();

    void draw(OLEDDisplay *display, int16_t offsetX, int16_t offsetY);
    void setInputText(const std::string &text);
    void setHeader(const std::string &header);
    void setCallback(std::function<void(const std::string &)> callback);

    // Navigation methods for encoder input
    void moveCursorUp();
    void moveCursorDown();
    void moveCursorLeft();
    void moveCursorRight();
    void handlePress();
    void handleLongPress();

    // Timeout management
    void resetTimeout();
    bool isTimedOut() const;

  private:
    static const uint8_t KEYBOARD_ROWS = 4;
    static const uint8_t KEYBOARD_COLS = 12;
    static const uint8_t KEY_WIDTH = 9;
    static const uint8_t KEY_HEIGHT = 9;        // Compressed to fit 4 rows on 64px displays
    static const uint8_t KEYBOARD_START_Y = 26; // Start just below input box bottom
    static constexpr size_t kMaxTextBytes = 160;

    VirtualKey keyboard[KEYBOARD_ROWS][KEYBOARD_COLS];

    std::string inputText;
    std::string headerText;
    std::function<void(const std::string &)> onTextEntered;

    uint8_t cursorRow;
    uint8_t cursorCol;

    // Where draw() put the keys, for the long-press popup: each column's x and width, the top of the first row, the row
    // height
    int16_t drawnColX[KEYBOARD_COLS] = {};
    int16_t drawnColW[KEYBOARD_COLS] = {};
    int16_t drawnTop = 0;
    int16_t drawnRowH = 0;
    // Timeout management for auto-exit
    uint32_t lastActivityTime;
    static const uint32_t TIMEOUT_MS = 60000; // 1 minute timeout

    void initializeKeyboard();
    void drawKey(OLEDDisplay *display, const VirtualKey &key, bool selected, int16_t x, int16_t y, int16_t w, int16_t h,
                 bool isLastCol);
    void drawActionKey(OLEDDisplay *display, VirtualKeyType type, bool selected, int x, int y, int w, int h);
    void drawInputArea(OLEDDisplay *display, int16_t offsetX, int16_t offsetY, int16_t keyboardStartY);

    // Unified cursor movement helper
    void moveCursorDelta(int dRow, int dCol);

    char getCharForKey(const VirtualKey &key, bool isLongPress = false);
    void insertCharacter(char c);
    void deleteCharacter();
    void submitText();

    // Input modes besides the letters, each when what it needs is installed: strokes (筆), Korean (한) and Cyrillic (Кир).
    // In letter mode ';' ',' '?' become their keys (a long press still types the character; a long press on '.' gives
    // the ones replaced); each mode has an EN key back to the letters
    enum InputMode { MODE_LETTERS, MODE_STROKES, MODE_HANGUL, MODE_CYRILLIC };
    InputMode letterModeKey(const VirtualKey &key) const; // the mode a letter-layout key opens, MODE_LETTERS for none
    static const char *modeLabel(InputMode mode);
    void enterMode(InputMode mode);
    bool handleModeKey();        // true when the press was one of the letters' mode keys
    bool openPunctuationPopup(); // '.' long press: false when no mode key replaced any punctuation

    // Stroke input (五笔画), with a stroke dictionary and font packs installed. As on a phone's stroke keypad, the strokes
    // and the wildcard make a 3 x 2 pad on the left, with the candidate pages and the mode key under it; three rows of
    // eight candidates beside it, and a row of CJK punctuation at the bottom
#if HAS_STROKE_INPUT
    bool strokesAvailable = false;
    bool strokeMode = false;
#else
    // Left out of the build (FONTPACK_INPUT_STROKES=0): the stroke layout's code is dropped as never used
    static constexpr bool strokesAvailable = false;
    static constexpr bool strokeMode = false;
#endif
    int candidatePage = 0; // pages of kCandidatesPerPage

    bool handleStrokePress(bool isLongPress); // true when the stroke layout took the press
    void pickCandidate(int index);
    bool isEmptyCandidate(int row, int col); // a candidate cell of the stroke layout with no candidate in it

    // Korean (나랏글), with a pack that has Hangul: the phone's 12 keys, three cells wide (ㄱ ㄴ ㅏㅓ / ㄹ ㅁ ㅗㅜ / ㅅ ㅇ ㅣ /
    // 획추가 ㅡ 쌍자음), then a column with the mode key and punctuation. The syllable being composed is shown at the end
    // of the text, and finished by a space, ENTER, punctuation or the mode key
#if HAS_HANGUL_INPUT
    bool hangulAvailable = false;
    bool hangulMode = false;
    hg_state hangul{};
#else
    // Left out of the build (FONTPACK_INPUT_HANGUL=0): the Korean layout's code is dropped as never used
    static constexpr bool hangulAvailable = false;
    static constexpr bool hangulMode = false;
#endif

    bool handleHangulPress(bool isLongPress); // true when the Korean layout took the press
    void commitHangul();                      // the syllable being composed goes into the text
    std::string composingText() const;
    std::string shownText() const;        // the text, and the syllable being composed
    void stepHangulCursor(int direction); // left or right, a whole key at a time

    // Cyrillic (Russian, Ukrainian), with a font that has it: the phone's ЙЦУКЕН rows (cyrillic.h), ⇧ before я, then
    // punctuation with the mode key. A press types the letter (a capital after ⇧: one letter, or all of them when
    // pressed twice); a long press its other letters and the top row's digit, in a popup when there are several (е: ё є
    // 5, и: і ї)
#if HAS_CYRILLIC_INPUT
    bool cyrillicAvailable = false;
    bool cyrillicMode = false;
#else
    // Left out of the build (FONTPACK_INPUT_CYRILLIC=0): the Cyrillic layout's code is dropped as never used
    static constexpr bool cyrillicAvailable = false;
    static constexpr bool cyrillicMode = false;
#endif
    enum ShiftState : uint8_t { SHIFT_OFF, SHIFT_ONCE, SHIFT_LOCKED };
    ShiftState cyrillicShift = SHIFT_OFF;
    // The long-press popup: its choices, the one highlighted, the key it opened over (none open when popupCount is 0)
    static constexpr int kMaxPopup = 3;
    uint32_t popupChoices[kMaxPopup] = {};
    int popupCount = 0;
    int popupIndex = 0;
    uint8_t popupRow = 0;
    uint8_t popupCol = 0;

    bool handleCyrillicPress(bool isLongPress); // true when the Cyrillic layout took the press
    std::string choiceLabel(uint32_t cp) const; // a letter or a popup choice as typed now (a capital after ⇧)
    void typeChoice(uint32_t cp);               // with the shift applied, which a single shift then leaves
    void drawPopup(OLEDDisplay *display);

    bool insertText(const std::string &text); // whole or not at all, within the length limit
    std::string keyLabel(int row, int col);   // a key's label in the current layout ("" for none)
    void drawLabeledKey(OLEDDisplay *display, const std::string &keyText, bool isAction, bool selected, int16_t x, int16_t y,
                        int16_t width, int16_t height, bool isLastCol); // wider than 255 on large screens
    int textWidth(OLEDDisplay *display, const std::string &s);          // through the font packs when there are any
    void drawText(OLEDDisplay *display, int x, int y, const std::string &s);
};

} // namespace graphics
