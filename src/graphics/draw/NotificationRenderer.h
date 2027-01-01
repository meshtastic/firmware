#pragma once

#include "OLEDDisplay.h"
#include "OLEDDisplayUi.h"
#include "graphics/Screen.h"
#include "graphics/VirtualKeyboard.h"
#include "modules/OnScreenKeyboardModule.h"
#include <functional>
#include <memory>
#include <string>
#define MAX_LINES 5

namespace graphics
{

class NotificationRenderer
{
  public:
    static InputEvent inEvent;
    static char inKeypress;
    static int8_t curSelected;
    static char alertBannerMessage[256];
    static uint32_t alertBannerUntil; // 0 is a special case meaning forever
    static const char **optionsArrayPtr;
    static const int *optionsEnumPtr;
    static uint8_t alertBannerOptions; // last x lines are selectable options
    static std::function<void(int)> alertBannerCallback;
    static uint32_t numDigits;
    static uint32_t currentNumber;
    static char alphanumericValue[16]; // working buffer for the alphanumeric_picker
    static VirtualKeyboard *virtualKeyboard;
    static std::function<void(const std::string &)> textInputCallback;
#if HAS_CONTACT_QR
    static std::unique_ptr<uint8_t[]> contactQrModules;
    static int16_t contactQrSize;
    static char contactQrShortName[8];
    static char contactQrLongName[40];
    static char contactQrNodeId[12];
#endif

    static bool pauseBanner;

    enum BannerFont : uint8_t { BANNER_FONT_DEFAULT = 0, BANNER_FONT_SMALL, BANNER_FONT_MEDIUM, BANNER_FONT_LARGE };

    static char alertBannerLines[MAX_LINES + 1][64]; // parsed text per line
    static uint8_t alertBannerLineCount;
    static BannerFont alertBannerLineFonts[MAX_LINES + 1];
    static void parseBannerMessageWithFonts(const char *message);
    // Decide what text and font a banner line actually renders with: parsed (tag-stripped)
    // line if the cache covers it, otherwise the raw line with any leading font tag stripped
    // on the fly. Exposed for unit tests.
    static const char *resolveBannerLine(uint16_t lineIndex, const char *rawLine, BannerFont &lineFont);
    static void resetBanner();
    static void drawBannercallback(OLEDDisplay *display, OLEDDisplayUiState *state);
    static void drawAlertBannerOverlay(OLEDDisplay *display, OLEDDisplayUiState *state);
    static void drawCharPicker(OLEDDisplay *display, OLEDDisplayUiState *state); // number, hex and alphanumeric pickers
    static void drawNodePicker(OLEDDisplay *display, OLEDDisplayUiState *state);
    static void drawTextInput(OLEDDisplay *display, OLEDDisplayUiState *state);
    static void drawContactQR(OLEDDisplay *display, OLEDDisplayUiState *state);
    static void clearContactQR();
    static void drawNotificationBox(OLEDDisplay *display, OLEDDisplayUiState *state, const char *lines[MAX_LINES + 1],
                                    uint16_t totalLines, uint8_t firstOptionToShow, uint16_t maxWidth = 0);

    static void drawCriticalFaultFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y);
    static void drawSSLScreen(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y);
    static void drawFrameFirmware(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y);
    static bool isOverlayBannerShowing();
    static bool isMenuShowing();

    static graphics::notificationTypeEnum current_notification_type;
};

} // namespace graphics
