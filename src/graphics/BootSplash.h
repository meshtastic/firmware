#pragma once

#include "mesh/FactoryProfile.h"
#include <stdint.h>

namespace graphics
{

// What a branded boot screen draws: text, font size 0 small / 1 medium / 2 large, and an optional XBM image.
struct BootSplash {
    const char *text;
    uint8_t fontSize;
    uint16_t width;
    uint16_t height;
    const uint8_t *xbm; // nullptr for a text-only splash
};

// View of a profile splash; `p` must outlive `out`.
inline void bootSplashFromProfile(const meshtastic_FactoryProfile_OemSplash &p, BootSplash &out)
{
    out = {p.text, (uint8_t)p.font_size, p.image_width, p.image_height, p.image_xbm.size ? p.image_xbm.bytes : nullptr};
}

// A flasher-written profile's splash wins over the compile-time userPrefs one. False when there is neither.
inline bool getBootSplash(BootSplash &out)
{
    if (const meshtastic_FactoryProfile_OemSplash *p = factoryProfileSplash()) {
        bootSplashFromProfile(*p, out);
        return true;
    }
#if defined(USERPREFS_OEM_TEXT) && defined(USERPREFS_OEM_IMAGE_DATA)
    static const uint8_t xbm[] = USERPREFS_OEM_IMAGE_DATA;
#ifdef USERPREFS_OEM_FONT_SIZE
    const uint8_t fontSize = USERPREFS_OEM_FONT_SIZE;
#else
    const uint8_t fontSize = 1;
#endif
    out = {USERPREFS_OEM_TEXT, fontSize, USERPREFS_OEM_IMAGE_WIDTH, USERPREFS_OEM_IMAGE_HEIGHT, xbm};
    return true;
#else
    return false;
#endif
}

} // namespace graphics
