#include "TelemetryRenderer.h"

#if HAS_SCREEN && HAS_TELEMETRY_SCREEN
#include "MeshService.h"
#include "PowerStatus.h"
#include "graphics/Screen.h"
#include "graphics/ScreenFonts.h"
#include "graphics/SharedUIDisplay.h"
#include "graphics/TFTColorRegions.h"
#include "graphics/draw/UIRenderer.h"
#include "graphics/images.h"

namespace graphics
{
namespace TelemetryRenderer
{
using telemetryscreen::Icon;
using telemetryscreen::Row;

static const uint8_t iaqFaces[][28] PROGMEM = {
    {0xf0, 0x03, 0x0c, 0x0c, 0x02, 0x10, 0x02, 0x10, 0x11, 0x22, 0x29, 0x25, 0x01, 0x20,
     0x01, 0x20, 0xf9, 0x27, 0x09, 0x24, 0x12, 0x12, 0xe2, 0x11, 0x0c, 0x0c, 0xf0, 0x03},
    {0xf0, 0x03, 0x0c, 0x0c, 0x02, 0x10, 0x02, 0x10, 0x01, 0x20, 0x11, 0x22, 0x01, 0x20,
     0x01, 0x20, 0x01, 0x20, 0x11, 0x22, 0xe2, 0x11, 0x02, 0x10, 0x0c, 0x0c, 0xf0, 0x03},
    {0xf0, 0x03, 0x0c, 0x0c, 0x02, 0x10, 0x02, 0x10, 0x01, 0x20, 0x11, 0x22, 0x01, 0x20,
     0x01, 0x20, 0x01, 0x20, 0xf1, 0x23, 0x02, 0x10, 0x02, 0x10, 0x0c, 0x0c, 0xf0, 0x03},
    {0xf0, 0x03, 0x0c, 0x0c, 0x02, 0x10, 0x1a, 0x16, 0x21, 0x21, 0x11, 0x22, 0x01, 0x20,
     0x01, 0x20, 0x01, 0x20, 0xc1, 0x20, 0x22, 0x11, 0x12, 0x12, 0x0c, 0x0c, 0xf0, 0x03},
    {0xf0, 0x03, 0x0c, 0x0c, 0x02, 0x10, 0x02, 0x10, 0x09, 0x24, 0x11, 0x22, 0x09, 0x24,
     0x01, 0x20, 0x01, 0x20, 0x51, 0x25, 0xaa, 0x12, 0x02, 0x10, 0x0c, 0x0c, 0xf0, 0x03},
    {0xf0, 0x03, 0x0c, 0x0c, 0x02, 0x10, 0x02, 0x10, 0x29, 0x25, 0x11, 0x22, 0x29, 0x25,
     0x01, 0x20, 0xf9, 0x27, 0x09, 0x24, 0x0a, 0x14, 0xfa, 0x17, 0x0c, 0x0c, 0xf0, 0x03},
    {0xf0, 0x03, 0x0c, 0x0c, 0x02, 0x10, 0x02, 0x10, 0x29, 0x25, 0x11, 0x22, 0x29, 0x25,
     0x01, 0x20, 0xc1, 0x20, 0x21, 0x21, 0x22, 0x11, 0x22, 0x11, 0xcc, 0x0c, 0xf0, 0x03}};

static const uint8_t thermometer[] PROGMEM = {0x0c, 0x12, 0x1a, 0x1a, 0x1a, 0x1a, 0x1a, 0x1a, 0x21, 0x2d, 0x2d, 0x12, 0x0c};
static const uint8_t humidity[] PROGMEM = {0x08, 0x08, 0x08, 0x14, 0x14, 0x22, 0x22, 0x41, 0x41, 0x41, 0x22, 0x1c};
// Pixel adaptation of Those Icons / Flaticon: https://www.flaticon.com/free-icon/barometer_481430
static const uint8_t pressure[] PROGMEM = {0xf0, 0x00, 0x0c, 0x03, 0x62, 0x04, 0x02, 0x04, 0x01, 0x08, 0x63, 0x0c,
                                           0x61, 0x08, 0x61, 0x08, 0x62, 0x04, 0x92, 0x04, 0x90, 0x00, 0x60, 0x00};
static const uint8_t house[] PROGMEM = {0x08, 0x1c, 0x3e, 0x63, 0x2a, 0x3e};
static const uint8_t antenna[] PROGMEM = {0x22, 0x14, 0x08, 0x08, 0x08, 0x1c};

static const uint8_t voltage[] PROGMEM = {0x20, 0x00, 0x30, 0x00, 0x18, 0x00, 0x0c, 0x00, 0xfe, 0x00, 0x30, 0x00,
                                          0x18, 0x00, 0x0c, 0x00, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00};
static const uint8_t current[] PROGMEM = {0xf8, 0x01, 0x04, 0x02, 0x02, 0x04, 0x61, 0x08, 0x91, 0x08, 0x91, 0x08,
                                          0xf1, 0x08, 0x91, 0x08, 0x91, 0x08, 0x02, 0x04, 0x04, 0x02, 0xf8, 0x01};
static const uint8_t light[] PROGMEM = {0x20, 0x00, 0x24, 0x01, 0xf8, 0x00, 0x04, 0x01, 0x02, 0x02, 0x03, 0x06,
                                        0x02, 0x02, 0x04, 0x01, 0xf8, 0x00, 0x24, 0x01, 0x20, 0x00, 0x00, 0x00};
static const uint8_t whiteLight[] PROGMEM = {0x20, 0x00, 0x24, 0x01, 0xf8, 0x00, 0x04, 0x01, 0x02, 0x02, 0x03, 0x06,
                                             0x02, 0x00, 0x84, 0x08, 0xb8, 0x08, 0xa4, 0x0a, 0xa0, 0x0a, 0x00, 0x05};
static const uint8_t weight[] PROGMEM = {0xf0, 0x00, 0x08, 0x01, 0x08, 0x01, 0xf0, 0x00, 0xfc, 0x03, 0x04, 0x02,
                                         0x02, 0x04, 0x02, 0x04, 0x01, 0x08, 0x01, 0x08, 0x01, 0x08, 0xff, 0x0f};
static const uint8_t distance[] PROGMEM = {0x00, 0x00, 0xff, 0x0f, 0x01, 0x08, 0x55, 0x09, 0x55, 0x09, 0x01, 0x08,
                                           0xff, 0x0f, 0x00, 0x00, 0x01, 0x08, 0xff, 0x0f, 0x01, 0x08, 0x00, 0x00};
static const uint8_t radiation[] PROGMEM = {0x00, 0x00, 0xf0, 0x00, 0xf0, 0x00, 0xf0, 0x00, 0x00, 0x00, 0x60, 0x00,
                                            0x60, 0x00, 0x0c, 0x03, 0x0e, 0x07, 0x0f, 0x0f, 0x06, 0x06, 0x00, 0x00};

static constexpr int16_t iconColumnWidth = 12;

static constexpr int16_t rightPadding = 1;

static const uint8_t pm1[] PROGMEM = {0x4c, 0x01, 0xd4, 0x01, 0xcc, 0x01, 0x44, 0x01, 0x44, 0x01, 0x00, 0x00,
                                      0x20, 0x00, 0x30, 0x00, 0x20, 0x00, 0x20, 0x00, 0x70, 0x00, 0x00, 0x00};
static const uint8_t pm25[] PROGMEM = {0x4c, 0x01, 0xd4, 0x01, 0xcc, 0x01, 0x44, 0x01, 0x44, 0x01, 0x00, 0x00,
                                       0x03, 0x07, 0x04, 0x01, 0x02, 0x03, 0x01, 0x04, 0x27, 0x03, 0x00, 0x00};
static const uint8_t pm10[] PROGMEM = {0x4c, 0x01, 0xd4, 0x01, 0xcc, 0x01, 0x44, 0x01, 0x44, 0x01, 0x00, 0x00,
                                       0xc8, 0x01, 0x4c, 0x01, 0x48, 0x01, 0x48, 0x01, 0xdc, 0x01, 0x00, 0x00};
static const uint8_t co2[] PROGMEM = {0xdc, 0x01, 0x44, 0x01, 0x44, 0x01, 0x44, 0x01, 0xdc, 0x01, 0x00, 0x00,
                                      0x30, 0x00, 0x40, 0x00, 0x20, 0x00, 0x10, 0x00, 0x70, 0x00, 0x00, 0x00};
static const uint8_t hcho[] PROGMEM = {0xd4, 0x01, 0x54, 0x00, 0x5c, 0x00, 0x54, 0x00, 0xd4, 0x01, 0x00, 0x00,
                                       0xd4, 0x01, 0x54, 0x01, 0x5c, 0x01, 0x54, 0x01, 0xd4, 0x01, 0x00, 0x00};
static const uint8_t voc[] PROGMEM = {0xd4, 0x01, 0x54, 0x01, 0x54, 0x01, 0x54, 0x01, 0xc8, 0x01, 0x00, 0x00,
                                      0x70, 0x00, 0x10, 0x00, 0x10, 0x00, 0x10, 0x00, 0x70, 0x00, 0x00, 0x00};
static const uint8_t nox[] PROGMEM = {0xd4, 0x01, 0x5c, 0x01, 0x5c, 0x01, 0x5c, 0x01, 0xd4, 0x01, 0x00, 0x00,
                                      0x00, 0x00, 0x50, 0x00, 0x20, 0x00, 0x50, 0x00, 0x00, 0x00, 0x00, 0x00};

struct Glyph {
    const uint8_t *bitmap;
    uint8_t width, height;
};

static Glyph glyphFor(telemetryscreen::Icon icon)
{
    static const Glyph glyphs[] = {
        {nullptr, 0, 0},    {thermometer, 6, 13}, {humidity, 7, 12}, {pressure, 12, 12},   {icon_air_quality, 8, 8},
        {voltage, 10, 12},  {current, 12, 12},    {light, 12, 12},   {whiteLight, 12, 12}, {weight, 12, 12},
        {distance, 12, 12}, {radiation, 12, 12},  {pm1, 12, 12},     {pm25, 12, 12},       {pm10, 12, 12},
        {co2, 12, 12},      {hcho, 12, 12},       {voc, 12, 12},     {nox, 12, 12}};
    const auto index = static_cast<size_t>(icon);
    Glyph glyph = index < sizeof(glyphs) / sizeof(glyphs[0]) ? glyphs[index] : glyphs[0];
    const uint8_t stride = (glyph.width + 7) / 8;
    auto blank = [&](uint8_t row) {
        for (uint8_t i = 0; i < stride; ++i)
            if (pgm_read_byte(glyph.bitmap + row * stride + i))
                return false;
        return true;
    };
    while (glyph.height && blank(glyph.height - 1))
        --glyph.height;
    while (glyph.height && blank(0)) {
        glyph.bitmap += stride;
        --glyph.height;
    }
    return glyph;
}

struct InkBounds {
    int16_t top;
    int16_t height;
};

static int16_t textWidth(OLEDDisplay *display, const String &text)
{
    return display->getStringWidth(text.c_str(), text.length(), true);
}

// Font height includes padding; use the actual glyph rows for bottom alignment and stacked units.
static InkBounds inkBounds(const uint8_t *font, const String &text)
{
    const uint8_t first = pgm_read_byte(font + 2);
    const uint8_t count = pgm_read_byte(font + 3);
    const uint8_t bytesPerColumn = (pgm_read_byte(font + 1) + 7) / 8;
    int16_t top = pgm_read_byte(font + 1), bottom = -1;
    for (size_t i = 0; i < text.length(); ++i) {
        uint16_t c = static_cast<uint8_t>(text.c_str()[i]);
        if ((c & 0xe0) == 0xc0 && i + 1 < text.length())
            c = ((c & 0x1f) << 6) | (static_cast<uint8_t>(text.c_str()[++i]) & 0x3f);
        if (c < first || c >= first + count)
            continue;
        const uint8_t *entry = font + 4 + (c - first) * 4;
        const uint16_t offset = (pgm_read_byte(entry) << 8) | pgm_read_byte(entry + 1);
        const uint8_t length = pgm_read_byte(entry + 2);
        for (uint8_t j = 0; j < length; ++j) {
            const uint8_t bits = pgm_read_byte(font + 4 + count * 4 + offset + j);
            for (uint8_t bit = 0; bit < 8; ++bit) {
                if (bits & (1 << bit)) {
                    const int16_t row = (j % bytesPerColumn) * 8 + bit;
                    top = std::min(top, row);
                    bottom = std::max(bottom, row);
                }
            }
        }
    }
    return bottom < 0 ? InkBounds{0, 0} : InkBounds{top, static_cast<int16_t>(bottom - top + 1)};
}

struct Cell {
    int16_t x, y, width, height;
};

struct Layout {
    Cell body;
    uint8_t columns, rows;
    int16_t featuredHeight;
    size_t capacity() const { return columns * rows; }
    size_t pageCount(size_t count) const { return count <= 1 ? 1 : (count - 1 + capacity() - 1) / capacity(); }
    Cell cell(size_t slot, size_t count) const
    {
        if (!slot)
            return {body.x, body.y, body.width, count == 1 ? body.height : featuredHeight};
        const size_t row = (slot - 1) / columns;
        const size_t rowColumns = std::min<size_t>(columns, count - 1 - row * columns);
        const int16_t width = body.width / rowColumns;
        const int16_t height = (body.height - featuredHeight) / rows;
        return {static_cast<int16_t>(body.x + (slot - 1) % columns * width),
                static_cast<int16_t>(body.y + featuredHeight + row * height), width, height};
    }
};

struct Font {
    const uint8_t *data;
    InkBounds digits;
};

static int16_t scaled(int16_t value, uint16_t scale)
{
    return (static_cast<int32_t>(value) * scale + 99) / 100;
}

// Enlarge the existing font bitmaps, as other BaseUI graphic pages do.
static void drawScaledText(OLEDDisplay *display, int16_t x, int16_t y, const String &text, const Font &font, uint16_t scale)
{
    const uint8_t first = pgm_read_byte(font.data + 2), count = pgm_read_byte(font.data + 3);
    const uint8_t rasterHeight = (pgm_read_byte(font.data + 1) + 7) / 8;
    int16_t advance = 0;
    for (size_t c = 0; c < text.length(); ++c) {
        const uint8_t code = text.c_str()[c];
        if (code < first || code >= first + count)
            continue;
        const uint8_t *entry = font.data + 4 + (code - first) * 4;
        const uint16_t offset = (pgm_read_byte(entry) << 8) | pgm_read_byte(entry + 1);
        if (offset != 0xffff) {
            for (uint16_t i = 0; i < pgm_read_byte(entry + 2); ++i) {
                const uint8_t bits = pgm_read_byte(font.data + 4 + count * 4 + offset + i);
                for (uint8_t bit = 0; bit < 8; ++bit) {
                    const int16_t row = (i % rasterHeight) * 8 + bit - font.digits.top;
                    if (row >= 0 && row < font.digits.height && (bits & (1U << bit))) {
                        const int16_t column = advance + i / rasterHeight;
                        const int16_t left = scaled(column, scale), top = scaled(row, scale);
                        display->fillRect(x + left, y + top, scaled(column + 1, scale) - left, scaled(row + 1, scale) - top);
                    }
                }
            }
        }
        advance += pgm_read_byte(entry + 3);
    }
}

struct TextLayout {
    Font font;
    Glyph glyph;
    const uint8_t *badge;
    InkBounds unit, label;
    String suffix;
    int16_t valueWidth, suffixWidth, glyphWidth, glyphHeight, iconWidth, baseValueWidth;
    bool numeric;
    bool stacked;
    uint16_t scale;
    InkBounds digits;
    int16_t offset() const { return glyph.bitmap ? iconWidth + 1 : 0; }
    int16_t lineHeight() const { return std::max({digits.height, glyphHeight, static_cast<int16_t>(badge ? 14 : 0)}); }
};

static int16_t unitDescent(const Font &small, const InkBounds &unit, bool featured)
{
    const int16_t baseline = small.digits.top + small.digits.height;
    // Reserve the same descender space for featured values, including units without a descending letter.
    const int16_t reserve =
        featured && currentResolution == ScreenResolution::High ? pgm_read_byte(small.data + 1) - baseline : 0;
    return std::max<int16_t>(reserve, unit.top + unit.height - baseline);
}

static String suffix(const Row &row, bool featured)
{
    String text = row.unit;
    if (featured && row.caption && row.iaqBand < 0)
        text += String(" ") + row.caption;
    return text;
}

static void prepare(OLEDDisplay *display, const Row &row, const Font &font, const Font &small, bool featured, TextLayout &text)
{
    text.font = font;
    text.glyph = glyphFor(row.icon);
    text.badge = row.iaqBand >= 0 && row.iaqBand < 7 ? iaqFaces[row.iaqBand] : nullptr;
    text.suffix = suffix(row, featured);
    text.unit = inkBounds(small.data, text.suffix);
    text.label = text.glyph.bitmap ? InkBounds{0, 0} : inkBounds(small.data, row.label);
    display->setFont(small.data);
    text.suffixWidth = textWidth(display, text.suffix);
    display->setFont(font.data);
    text.baseValueWidth = textWidth(display, row.value);
    text.numeric = true;
    for (size_t i = 0; i < row.value.length(); ++i) {
        const char c = row.value[i];
        if (!isDigit(c) && c != '.' && c != '-' && c != '+') {
            text.numeric = false;
            break;
        }
    }
}

static bool fitPrepared(const Cell &cell, const Font &small, bool featured, TextLayout &text, uint16_t scale,
                        int16_t columnWidth = 0)
{
    const auto &font = text.font;
    text.scale = text.numeric ? scale : 100;
    text.digits = text.scale == 100 ? font.digits : InkBounds{0, scaled(font.digits.height, text.scale)};
    text.valueWidth = scaled(text.baseValueWidth, text.scale);
    // Whole multiples preserve the bitmap's pixel pattern; grid icons stay within their shared column.
    int16_t iconScale = text.glyph.height ? std::max<int16_t>(1, text.digits.height / text.glyph.height) : 1;
    if (columnWidth && text.glyph.width)
        iconScale = std::min<int16_t>(iconScale, std::max<int16_t>(1, columnWidth / text.glyph.width));
    text.glyphHeight = text.glyph.height * iconScale;
    text.glyphWidth = text.glyph.width * iconScale;
    text.iconWidth = columnWidth ? columnWidth : std::max(iconColumnWidth, text.glyphWidth);
    const int16_t available = cell.width - text.offset() - rightPadding;
    text.stacked = text.valueWidth + (text.badge ? 16 : text.suffixWidth + (text.suffix.length() ? 1 : 0)) > available;
    const int16_t height = cell.height - (text.label.height ? text.label.height + 1 : 0);
    if (text.glyphHeight > height || (text.badge && height < 14))
        return false;
    if (text.stacked)
        return !text.badge && text.suffix.length() && text.valueWidth <= available && text.suffixWidth <= available &&
               text.lineHeight() + text.unit.height <= height;
    return text.lineHeight() + unitDescent(small, text.unit, featured) <= height;
}

static bool fit(OLEDDisplay *display, const Row &row, const Cell &cell, const Font &font, const Font &small, bool featured,
                TextLayout &text, uint16_t scale = 100, int16_t columnWidth = 0)
{
    prepare(display, row, font, small, featured, text);
    return fitPrepared(cell, small, featured, text, scale, columnWidth);
}

static void clippedLine(OLEDDisplay *display, const Cell &cell, int16_t y, const String &text)
{
    char line[128];
    UIRenderer::truncateStringWithEmotes(display, text.c_str(), line, sizeof(line), cell.width - rightPadding);
    display->drawString(cell.x, y - inkBounds(FONT_SMALL, line).top, line);
}

static void drawTextCell(OLEDDisplay *display, const Row &row, const Cell &cell, const Font &small, bool featured)
{
    display->setFont(small.data);
    const String unit = suffix(row, featured);
    if (cell.height >= 2 * small.digits.height + 2) {
        clippedLine(display, cell, cell.y, String(row.label) + (unit.length() ? String(" ") + unit : String("")));
        clippedLine(display, cell, cell.y + cell.height - inkBounds(small.data, row.value).height, row.value);
    } else
        clippedLine(display, cell, cell.y,
                    String(row.label) + ": " + row.value + (unit.length() ? String(" ") + unit : String("")));
}

static void drawGlyph(OLEDDisplay *display, int16_t x, int16_t y, const TextLayout &text)
{
    const auto &glyph = text.glyph;
    if (!glyph.bitmap)
        return;
    x += (text.iconWidth - text.glyphWidth) / 2;
    const int16_t scale = text.glyphHeight / glyph.height;
    if (scale == 1) {
        display->drawXbm(x, y, glyph.width, glyph.height, glyph.bitmap);
        return;
    }
    const int stride = (glyph.width + 7) / 8;
    for (uint8_t row = 0; row < glyph.height; ++row) {
        for (uint8_t col = 0; col < glyph.width; ++col) {
            if (pgm_read_byte(glyph.bitmap + row * stride + col / 8) & (1U << (col % 8))) {
                display->fillRect(x + col * scale, y + row * scale, scale, scale);
            }
        }
    }
}

static void drawCell(OLEDDisplay *display, const Row &row, Cell cell, const TextLayout &text, const Font &small, bool featured,
                     int16_t rowTop)
{
    if (featured && text.glyph.bitmap) {
        const int16_t trailing = text.badge ? 16 : text.suffixWidth + (text.suffix.length() ? 1 : 0);
        const int16_t width = text.offset() +
                              (text.stacked ? std::max(text.valueWidth, text.suffixWidth) : text.valueWidth + trailing) +
                              rightPadding;
        cell.x += (cell.width - width) / 2;
        cell.width = width;
    }
    const int16_t labelHeight = text.label.height ? text.label.height + 1 : 0;
    const int16_t gap = text.stacked && text.digits.height + text.unit.height + labelHeight < cell.height ? 1 : 0;
    const int16_t descent = unitDescent(small, text.unit, featured);
    const int16_t lineHeight = text.lineHeight();
    const int16_t contentHeight = lineHeight + (text.stacked ? text.unit.height + gap : descent);
    const int16_t lineTop =
        cell.y + labelHeight +
        (featured ? (cell.height - labelHeight - contentHeight) / 2
                  : std::min<int16_t>(rowTop, std::max<int16_t>(0, cell.height - labelHeight - contentHeight)));
    const int16_t valueTop = lineTop + (lineHeight - text.digits.height) / 2;
    if (labelHeight) {
        display->setFont(small.data);
        clippedLine(display, cell, cell.y, row.label);
    }
    drawGlyph(display, cell.x, lineTop + (lineHeight - text.glyphHeight) / 2, text);
    const int16_t valueX = cell.x + text.offset();
    display->setFont(text.font.data);
    if (text.scale != 100)
        drawScaledText(display, valueX, valueTop, row.value, text.font, text.scale);
    else
        display->drawString(valueX, valueTop - text.digits.top, row.value);
    if (text.badge)
        display->drawXbm(valueX + text.valueWidth + 2, lineTop + (lineHeight - 14) / 2, 14, 14, text.badge);
    display->setFont(small.data);
    const int16_t unitY = text.stacked ? valueTop + text.digits.height + gap - text.unit.top
                                       : valueTop + text.digits.height - small.digits.top - small.digits.height;
    const int16_t unitX = text.stacked ? cell.x + cell.width - rightPadding - text.suffixWidth
                                       : valueX + text.valueWidth + (text.suffix.length() ? 1 : 0);
    display->drawString(unitX, unitY, text.suffix);
}

static int16_t drawHeader(OLEDDisplay *display, int16_t x, int16_t y, const char *screenTitle, const char *sender,
                          uint32_t ageSecs, bool local)
{
    const bool compact = isCompactPanel(display);
    const bool oled = !compact && !isTFTColoringEnabled() && !BASEUI_EINK_LAYOUT && currentResolution == ScreenResolution::Low &&
                      BASEUI_HEADER_LR_MARGIN == 0;
    display->setFont(FONT_SMALL);
    String title = local ? String("Local ") + screenTitle : String(sender ? sender : screenTitle);
    if (!local) {
        title += " - ";
        title += ageSecs < 60     ? String(ageSecs) + "s"
                 : ageSecs < 3600 ? String(ageSecs / 60) + "m"
                                  : String(ageSecs / 3600) + "h";
    }
    const bool separate = compact || (!oled && textWidth(display, title) + 9 + 6 * FONT_HEIGHT_SMALL >
                                                   display->getWidth() - 2 * BASEUI_HEADER_LR_MARGIN);
    const int16_t sourceTop =
        compact ? 0 : std::max<int16_t>(getTextPositions(display)[1], FONT_HEIGHT_SMALL + BASEUI_HEADER_MARGIN + 1);
    drawCommonHeader(display, x, y, oled || separate ? "" : title.c_str(), oled, false, oled);
    if (oled || separate) {
        const int charge = powerStatus->getBatteryChargePercent();
        const int16_t sourceX =
            oled ? 16 + (charge == 101 ? 0 : textWidth(display, String(charge) + "%")) + config.display.heading_bold
                 : BASEUI_BODY_LR_MARGIN;
        const int16_t sourceY = separate ? sourceTop : 0;
        if (oled) {
            display->setColor(BLACK);
            display->fillRect(x + sourceX - 2, y, display->getWidth() - sourceX + 2, sourceTop);
            display->setColor(WHITE);
        }
        char clipped[64];
        UIRenderer::truncateStringWithEmotes(display, title.c_str(), clipped, sizeof(clipped),
                                             display->getWidth() - BASEUI_BODY_LR_MARGIN - sourceX - 9);
        display->drawXbm(x + sourceX, y + sourceY + (FONT_HEIGHT_SMALL - 6) / 2, 7, 6, local ? house : antenna);
        UIRenderer::drawStringWithEmotes(display, x + sourceX + 9, y + sourceY, clipped, FONT_HEIGHT_SMALL, 1, false);
    }
    return sourceTop + (separate ? FONT_HEIGHT_SMALL + 1 : 0) + BASEUI_BELOW_HEADER_MARGIN;
}

void draw(OLEDDisplay *display, int16_t x, int16_t y, const char *title, const char *sender, uint32_t ageSecs,
          const std::vector<Row> &values, int selected, telemetryscreen::Source source, telemetryscreen::Pages &pages, bool local)
{
    display->clear();
    display->setColor(WHITE);
    display->setTextAlignment(TEXT_ALIGN_LEFT);
#if GRAPHICS_TFT_COLORING_ENABLED
    resetTFTColorRegions(display->getWidth(), display->getHeight());
#endif
    static const Font small{FONT_SMALL, inkBounds(FONT_SMALL, "0123456789")};
    static const Font medium{FONT_MEDIUM, inkBounds(FONT_MEDIUM, "0123456789")};
    static const Font large{FONT_LARGE, inkBounds(FONT_LARGE, "0123456789")};
    if (values.empty()) {
        static const char *const empty[] = {"No local reading", "No Telemetry", "No favorite reading"};
        pages.reset();
        drawCommonHeader(display, x, y, title);
        display->setFont(small.data);
        const int16_t textY = y + getTextPositions(display)[1] + BASEUI_BELOW_HEADER_MARGIN;
        const Cell message{static_cast<int16_t>(x + BASEUI_BODY_LR_MARGIN), textY,
                           static_cast<int16_t>(display->getWidth() - 2 * BASEUI_BODY_LR_MARGIN),
                           static_cast<int16_t>(display->getHeight() - textY)};
        if (message.height >= inkBounds(small.data, empty[static_cast<uint8_t>(source)]).height)
            clippedLine(display, message, textY, empty[static_cast<uint8_t>(source)]);
        drawCommonFooter(display, x, y);
        return;
    }
    // Keep the featured reading clear of the common header.
    const bool oled = currentResolution == ScreenResolution::Low && !isTFTColoringEnabled() && !BASEUI_EINK_LAYOUT;
    const int16_t top = drawHeader(display, x, y, title, sender, ageSecs, local) + (oled ? 0 : isTFTColoringEnabled() ? 4 : 1);
    const int footer = !isCompactPanel(display) && service && isAPIConnected(service->api_state)
                           ? connection_icon_height * (currentResolution == ScreenResolution::High ? 2 : 1)
                           : 0;
    const int bottom = ROUNDED_SCREEN ? BASEUI_HEADER_MARGIN + BASEUI_BELOW_HEADER_MARGIN : 0;
    const int16_t height = display->getHeight() - top - std::max(footer, bottom);
    if (height < small.digits.height || display->getWidth() - 2 * BASEUI_BODY_LR_MARGIN < 20)
        return;
    const int16_t width = display->getWidth() - 2 * BASEUI_BODY_LR_MARGIN - 4;
    const bool wide = currentResolution == ScreenResolution::High;
    uint16_t gridScale = wide ? 115 : 100;
    int16_t unitWidth = 0, unitDescent = 0;
    display->setFont(small.data);
    if (wide) {
        for (const auto &row : values) {
            unitWidth = std::max<int16_t>(unitWidth, row.iaqBand >= 0 ? 16 : textWidth(display, row.unit));
            const auto ink = inkBounds(small.data, row.unit);
            unitDescent = std::max<int16_t>(unitDescent, ink.top + ink.height - small.digits.top - small.digits.height);
        }
    }
    display->setFont(medium.data);
    // Reserve inline units on wide panels; compact panels can stack them below the value.
    const int16_t cellWidth = std::max(iconColumnWidth, scaled(medium.digits.height, gridScale)) + 1 +
                              textWidth(display, wide ? "000" : "0000") + (wide ? unitWidth + 1 : 0) + rightPadding;
    const int16_t digitHeight = scaled(medium.digits.height, gridScale);
    const int16_t cellHeight = std::max<int16_t>(14, digitHeight + (wide ? unitDescent : small.digits.height) + 2);
    const size_t remaining = std::max<size_t>(1, values.size() - 1);
    const uint8_t columns = std::min<size_t>(remaining, std::max<int16_t>(1, width / cellWidth));
    int16_t featuredHeight = std::min<int16_t>(std::max<int16_t>(wide ? 2 * digitHeight : FONT_HEIGHT_LARGE, height / 3),
                                               std::max<int16_t>(height / 2, height - cellHeight));
    if (oled)
        featuredHeight = std::max<int16_t>(small.digits.height, featuredHeight - 2);
    const uint8_t rows =
        std::min<size_t>((remaining + columns - 1) / columns, std::max<int16_t>(1, (height - featuredHeight) / cellHeight));
    Layout layout{{static_cast<int16_t>(x + BASEUI_BODY_LR_MARGIN + 1), static_cast<int16_t>(y + top), width, height},
                  columns,
                  rows,
                  featuredHeight};
    selected = std::max(0, std::min(selected, static_cast<int>(values.size()) - 1));
    auto reading = [&](size_t position) -> const Row & {
        return values[position == 0 ? selected : position <= static_cast<size_t>(selected) ? position - 1 : position];
    };
    TextLayout text;
    auto fitsGrid = [&](const Font &font, uint16_t scale) {
        for (size_t i = 1; i < values.size(); ++i)
            if (!fit(display, reading(i), layout.cell(1 + (i - 1) % layout.capacity(), values.size()), font, small, false, text,
                     scale, std::max(iconColumnWidth, scaled(font.digits.height, scale))) ||
                (wide && text.stacked))
                return false;
        return true;
    };
    if (gridScale != 100 && !fitsGrid(medium, gridScale))
        gridScale = 100;
    const Font *grid = gridScale == 100 && !fitsGrid(medium, 100) ? &small : &medium;
    const int16_t gridIconWidth = std::max(iconColumnWidth, scaled(grid->digits.height, gridScale));
    const size_t count = layout.pageCount(values.size());
#ifdef USE_EINK
    bool pageChanged;
    const size_t page = pages.current(count, 30000, &pageChanged);
    // Queue the page through the existing responsive refresh path, including busy-panel retries.
    if (pageChanged)
        EINK_ADD_FRAMEFLAG(display, RESPONSIVE);
#else
    const size_t page = pages.current(count);
#endif
    const size_t first = 1 + page * layout.capacity();
    const size_t end = std::min(values.size(), first + layout.capacity());
    int16_t rowTop = 1;
    for (size_t slot = 0; slot <= end - first; ++slot) {
        const size_t i = slot ? first + slot - 1 : 0;
        auto cell = layout.cell(slot, end - first + 1);
        if (!slot && values.size() > 1)
            cell.height = std::max<int16_t>(0, cell.height - (wide ? 6 : 1));
        const auto &row = reading(i);
        // Every value in a row shares its top, even when only some units wrap.
        if (slot && (slot - 1) % columns == 0) {
            rowTop = 1;
            const size_t rowFirst = first + (slot - 1) / columns * columns;
            for (size_t j = rowFirst; j < std::min(end, rowFirst + columns); ++j) {
                TextLayout peer;
                if (fit(display, reading(j), cell, *grid, small, false, peer, gridScale, gridIconWidth)) {
                    const int16_t h = peer.lineHeight() + (peer.stacked ? peer.unit.height + 1 : 0);
                    rowTop = std::min<int16_t>(rowTop, std::max<int16_t>(0, cell.height - h));
                }
            }
        }
        bool enlarged = false;
        if (i == 0 && wide) {
            prepare(display, row, large, small, true, text);
            for (uint16_t scale = 400; scale > 100; scale -= 5) {
                if (fitPrepared(cell, small, true, text, scale) && text.scale > 100) {
                    enlarged = true;
                    break;
                }
            }
        }
        if (enlarged ||
            fit(display, row, cell, i == 0 ? large : *grid, small, i == 0, text, i == 0 ? 100 : gridScale,
                i == 0 ? 0 : gridIconWidth) ||
            (i == 0 &&
             (fit(display, row, cell, medium, small, true, text) || fit(display, row, cell, small, small, true, text)))) {
            drawCell(display, row, cell, text, small, !slot, rowTop);
        } else
            drawTextCell(display, row, cell, small, i == 0);
    }
    if (count > 1) {
        const int16_t thumb = std::max<size_t>(1, height / count);
        display->drawVerticalLine(x + display->getWidth() - BASEUI_BODY_LR_MARGIN - 2, y + top + page * height / count, thumb);
    }
    drawCommonFooter(display, x, y, false);
}

} // namespace TelemetryRenderer
} // namespace graphics
#endif
