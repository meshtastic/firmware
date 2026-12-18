#pragma once

#include "configuration.h"

// Font packs: glyphs for the code points the built-in fonts don't have (CJK, ...), installed at run time as .mfp files
// (see https://github.com/Kongduino/MeshtasticFontPacks). Set MESHTASTIC_EXCLUDE_FONTPACKS to leave them out.
// Not on nRF52, unless the board keeps its packs in a flash of its own (FONTPACK_FLASH_SLOTS): their filesystem (28 KB)
// can't hold a pack and the room the device keeps free (FONTPACK_FS_RESERVE)
#if HAS_SCREEN && !MESHTASTIC_EXCLUDE_FONTPACKS && (!defined(ARCH_NRF52) || defined(FONTPACK_FLASH_SLOTS))
#include "FSCommon.h"
#ifdef FSCom
#define HAS_FONTPACKS 1
#endif
#endif
#ifndef HAS_FONTPACKS
#define HAS_FONTPACKS 0
#endif

// Input methods built on the font packs: stroke input (五笔画, StrokeInput), Korean (나랏글 on the on-screen keyboard, 2벌식 on a
// keyboard; hangul.h) and Cyrillic (cyrillic.h), all in every build; each shows only when what it needs is installed (a stroke
// dictionary; a pack with Hangul; Cyrillic: a pack with it, or a built-in font that has it, OLED_RU/OLED_UA). A board short of
// flash leaves one out with -DFONTPACK_INPUT_STROKES=0, -DFONTPACK_INPUT_HANGUL=0 or -DFONTPACK_INPUT_CYRILLIC=0
#ifndef FONTPACK_INPUT_STROKES
#define FONTPACK_INPUT_STROKES 1
#endif
#ifndef FONTPACK_INPUT_HANGUL
#define FONTPACK_INPUT_HANGUL 1
#endif
#define HAS_STROKE_INPUT (HAS_FONTPACKS && FONTPACK_INPUT_STROKES)
#define HAS_HANGUL_INPUT (HAS_FONTPACKS && FONTPACK_INPUT_HANGUL)
#ifndef FONTPACK_INPUT_CYRILLIC
#define FONTPACK_INPUT_CYRILLIC 1
#endif
#define HAS_CYRILLIC_INPUT (HAS_FONTPACKS && FONTPACK_INPUT_CYRILLIC)

#if HAS_FONTPACKS

#include "graphics/fontpack/FontStore.h"
#include <OLEDDisplay.h>
#include <memory>
#include <stddef.h>
#include <stdint.h>

namespace graphics
{
namespace FontPacks
{

/// Where the packs are installed
constexpr const char *kFontDir = "/fonts";

/// True when at least one valid pack is installed. The first call loads the packs from kFontDir.
bool available();

/// Drops the loaded packs; they are loaded again at their next use
void reload();

/// Asks for a reload at the next use of the packs, from any thread
void requestReload();

/// The longest pack file name, ".mfp" included: it fits the paths the packs are opened by
constexpr size_t kMaxPackName = 48;

/// True for a path where a pack is installed: kFontDir/<name>.mfp, the name at most kMaxPackName bytes
bool isPackPath(const char *path);

/// True for a path in kFontDir, or kFontDir itself, however written ("/fonts/x", "//fonts/./x")
bool isInFontDir(const char *path);

/// Where the stroke dictionary is installed (StrokeInput). It's received and kept like a pack (a flash slot, else a
/// file), checked as a dictionary, and never loaded as a pack
constexpr const char *kStrokeDictPath = "/fonts/strokes.msd";

/// True for a path installed through FontPacks (beginReceive...endReceive, remove): a pack or the stroke dictionary
bool isInstallPath(const char *path);

/// An installed file that isn't a pack (the stroke dictionary): in its flash slot, else its file, read under the packs'
/// lock (the flash powers down when idle). nullptr when it isn't installed
std::unique_ptr<FontStore> openInstalled(const char *path);

/// Starts receiving a pack for packPath (a file transfer): into a partial file, or into a free slot of the board's
/// flash. False: refused (no free slot...)
bool beginReceive(const char *packPath);

/// Stores the next bytes of the pack being received
bool receive(const uint8_t *data, uint32_t len);

/// Ends the transfer: checks the pack (structure and CRC), then puts it in place of the pack of that name, which can be
/// in use. False: refused, nothing changed
bool endReceive();

/// Abandons the pack being received
void abortReceive();

/// Removes an installed pack (file or flash slot), which can be in use. Any thread except the screen's
bool remove(const char *packPath);

/// Removes every installed pack (files and flash slots), which can be in use; the stroke dictionary stays. Returns how
/// many were removed. Any thread except the screen's
int removeAll();

/// True when the built-in fonts draw this code point themselves (ASCII, Latin-1, and the script of a language build
/// such as OLED_RU); the packs are only used for the others
bool builtinCovers(uint32_t cp);

/// True when a code point is drawn from the packs: packs are installed and the built-in fonts don't have it
inline bool handles(uint32_t cp)
{
    return !builtinCovers(cp) && available();
}

/// True when an installed pack has a glyph for the code point
bool hasGlyph(uint32_t cp);

/// True when the code point is drawn as itself, by the built-in fonts or a pack (not as a box)
inline bool canDraw(uint32_t cp)
{
    return builtinCovers(cp) || hasGlyph(cp);
}

/// The pixels a code point takes on the line: its glyph's advance, or the width of the box drawn when no pack has it
int advance(uint32_t cp);

/// Draws a code point on a line of text whose top is y and height fontHeight (a box when no pack has it).
/// Returns the advance.
int draw(OLEDDisplay *display, int x, int y, int fontHeight, uint32_t cp);

/// The line height of the packs (the tallest), 0 when none is installed
int lineHeight();

/// Decodes the UTF-8 character at s (at most len bytes): its code point, and its length in charLen. An invalid
/// sequence gives U+FFFD and a length of 1.
uint32_t decodeUtf8(const char *s, size_t len, size_t &charLen);

} // namespace FontPacks
} // namespace graphics

#endif
