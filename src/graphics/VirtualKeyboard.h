#pragma once

#include "configuration.h"
#include "graphics/fontpack/FontPacks.h" // HAS_STROKE_INPUT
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

    // Input modes besides the letters, when what they need is installed: strokes (筆). In letter mode ';' becomes the
    // mode key (a long press still types ';'); the mode has an EN key back to the letters
    enum InputMode { MODE_LETTERS, MODE_STROKES };
    InputMode letterModeKey(const VirtualKey &key) const; // the mode a letter-layout key opens, MODE_LETTERS for none
    static const char *modeLabel(InputMode mode);
    void enterMode(InputMode mode);
    bool handleModeKey(); // true when the press was the letters' mode key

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

    bool insertText(const std::string &text); // whole or not at all, within the length limit
    std::string keyLabel(int row, int col);   // a key's label in the current layout ("" for none)
    void drawLabeledKey(OLEDDisplay *display, const std::string &keyText, bool isAction, bool selected, int16_t x, int16_t y,
                        int16_t width, int16_t height, bool isLastCol); // wider than 255 on large screens
    int textWidth(OLEDDisplay *display, const std::string &s);          // through the font packs when there are any
    void drawText(OLEDDisplay *display, int x, int y, const std::string &s);
};

} // namespace graphics
