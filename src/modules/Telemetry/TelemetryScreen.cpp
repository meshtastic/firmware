#include "TelemetryScreen.h"

#if HAS_TELEMETRY_SCREEN
#include "MeshService.h"
#include "NodeDB.h"
#include "Router.h"

#if HAS_SCREEN
#include "graphics/Screen.h"
#include "graphics/ScreenFonts.h"
#include "graphics/SharedUIDisplay.h"
#include "graphics/draw/ClockRenderer.h"
#include "graphics/images.h"
#include <OLEDDisplay.h>
#endif

namespace telemetryscreen
{

void Readings::Slot::store(const meshtastic_MeshPacket &mp)
{
    if (packet != nullptr)
        packetPool.release(packet);
    packet = packetPool.allocCopy(mp);
    atMs = millis();
}

Readings::~Readings()
{
    for (Slot *slot : {&local, &mesh, &favorite})
        if (slot->packet != nullptr)
            packetPool.release(slot->packet);
}

void Readings::storeLocal(const meshtastic_MeshPacket &mp)
{
    local.store(mp);
    meshIsNewest = false;
}

void Readings::storeRemote(const meshtastic_MeshPacket &mp)
{
    if (getFrom(&mp) == nodeDB->getNodeNum())
        return;
    mesh.store(mp);
    meshIsNewest = true;
    if (nodeDB->isFavorite(getFrom(&mp)))
        favorite.store(mp);
}

const meshtastic_MeshPacket *Readings::shown(Source source, uint32_t &atMs) const
{
    const Slot *slot = &local;
    if (source == Source::FavoriteNodesOnly)
        slot = mesh.packet && nodeDB->isFavorite(getFrom(mesh.packet)) ? &mesh : &favorite;
    else if (source == Source::Mesh && mesh.packet != nullptr && (local.packet == nullptr || meshIsNewest))
        slot = &mesh;
    atMs = slot->atMs;
    // A node unfavorited since it sent no longer belongs to Favorite Nodes Only
    if (source == Source::FavoriteNodesOnly && slot->packet != nullptr && !nodeDB->isFavorite(getFrom(slot->packet)))
        return nullptr;
    return slot->packet;
}

bool Readings::isShowingLocal(Source source) const
{
    uint32_t atMs;
    return source != Source::FavoriteNodesOnly && shown(source, atMs) == local.packet;
}

bool decode(const meshtastic_MeshPacket *packet, pb_size_t variantTag, meshtastic_Telemetry &telemetry)
{
    return packet &&
           pb_decode_from_bytes(packet->decoded.payload.bytes, packet->decoded.payload.size, &meshtastic_Telemetry_msg,
                                &telemetry) &&
           telemetry.which_variant == variantTag;
}

int selectRow(const std::vector<Row> &rows, uint8_t wantedMetric, std::initializer_list<uint8_t> autoOrder)
{
    auto find = [&](uint8_t metric) -> int {
        for (size_t i = 0; i < rows.size(); i++)
            if (rows[i].metric == metric)
                return (int)i;
        return -1;
    };
    int selected = wantedMetric ? find(wantedMetric) : -1;
    for (uint8_t metric : autoOrder)
        if (selected < 0)
            selected = find(metric);
    return selected < 0 ? 0 : selected;
}

#if HAS_SCREEN
namespace
{
String agoString(uint32_t secs)
{
    return secs < 60 ? String(secs) + "s" : secs < 3600 ? String(secs / 60) + "m" : String(secs / 3600) + "h";
}

// A value the clock's segmented digits can draw: digits, a point, a minus
bool segmentable(const String &v)
{
    if (v.length() == 0)
        return false;
    for (size_t i = 0; i < v.length(); i++)
        if (!isDigit(v[i]) && v[i] != '.' && v[i] != '-')
            return false;
    return true;
}

// Below this the segments are a pixel thick and read worse than the font
#define SEGMENT_MIN_SCALE 0.6f

int segmentedHeight(float scale)
{
    return (int)(SEGMENT_WIDTH * scale) * 2 + (int)(SEGMENT_HEIGHT * scale) * 3 + 8;
}

int segmentedCharWidth(char c, float scale)
{
    const int segH = SEGMENT_HEIGHT * scale;
    const int segW = SEGMENT_WIDTH * scale;
    return c == '.' ? segH + 4 : c == '-' ? segW + 6 : segH * 2 + segW + 6;
}

int segmentedWidth(const String &v, float scale)
{
    int w = 0;
    for (size_t i = 0; i < v.length(); i++)
        w += segmentedCharWidth(v[i], scale);
    return w;
}

void drawSegmented(OLEDDisplay *display, int x, int y, const String &v, float scale)
{
    const int segW = SEGMENT_WIDTH * scale, segH = SEGMENT_HEIGHT * scale, h = segmentedHeight(scale);
    for (size_t i = 0; i < v.length(); i++) {
        const char c = v[i];
        if (c == '.')
            display->fillRect(x, y + h - segH, segH, segH);
        else if (c == '-')
            display->fillRect(x + 2, y + (h - segH) / 2, segW, segH);
        else
            graphics::ClockRenderer::drawSegmentedDisplayCharacter(display, x, y, c - '0', scale);
        x += segmentedCharWidth(c, scale);
    }
}
} // namespace

void draw(OLEDDisplay *display, int16_t x, int16_t y, const char *title, const char *sender, uint32_t atMs,
          const std::vector<Row> &rows, int selected, Source source)
{
    display->clear();
    display->setFont(FONT_SMALL);
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    const int *lines = graphics::getTextPositions(display);

    // The sender goes in the header, so a reading from another node is never mistaken for ours.
    // Compact panels draw no header: there it takes the first body row.
    const bool compact = graphics::isCompactPanel(display);
    String header = title;
    if (sender != nullptr && !rows.empty() && !compact)
        header += String(" ") + sender;
    graphics::drawCommonHeader(display, x, y, header.c_str());
    int firstLine = 1;
    if (compact && sender != nullptr && !rows.empty()) {
        display->drawString(x, lines[1], sender);
        firstLine = 2;
    }

    // The render list is the gate: a field that draws can never report "No Telemetry"
    if (rows.empty()) {
        static const char *const emptyBySource[] = {"No local reading", "No Telemetry", "No favorite reading"};
        display->drawString(x, lines[1], emptyBySource[(uint8_t)source]);
        graphics::drawCommonFooter(display, x, y);
        return;
    }

    // === Left: every reading, one per row, paging every few seconds when they don't all fit ===
    const int top = lines[firstLine];
    // Wide screens have room for the units in the list and draw the selected value in large segmented digits
    const bool wide = graphics::currentResolution == graphics::ScreenResolution::High;
    auto rowsAbove = [&](int bottom) {
        int n = 0;
        while (firstLine + n < 7 && lines[firstLine + n] + FONT_HEIGHT_SMALL - 3 <= bottom)
            n++;
        return max(n, 1);
    };
    // The right panel takes the full height; the list stops above the connection icon the footer draws bottom-left
    // while a client is connected, sized as drawCommonFooter() sizes it
    const int bodyRows = rowsAbove(SCREEN_HEIGHT);
    const bool footer = !compact && graphics::isAPIConnected(service ? service->api_state : 0);
    const int maxRows = footer ? rowsAbove(SCREEN_HEIGHT - (connection_icon_height + 1) * (wide ? 2 : 1)) : bodyRows;
    const size_t pages = (rows.size() + maxRows - 1) / maxRows;
    const size_t first = (millis() / 4000 % pages) * maxRows;
    const int colW = SCREEN_WIDTH * (wide ? 56 : 45) / 100;
    int unitW = 0;
    if (wide) // over every page, so the values stay put when the list pages
        for (const Row &r : rows)
            unitW = max(unitW, (int)display->getStringWidth(r.unit));
    // Units end clear of the selection marker
    const int valueRight = x + colW - (unitW ? unitW + 11 : 5);

    for (size_t i = first; i < rows.size() && i < first + maxRows; i++) {
        const int rowY = lines[firstLine + (i - first)];
        display->setTextAlignment(TEXT_ALIGN_LEFT);
        display->drawString(x, rowY, rows[i].label);
        if (unitW)
            display->drawString(valueRight + 3, rowY, rows[i].unit);
        display->setTextAlignment(TEXT_ALIGN_RIGHT);
        display->drawString(valueRight, rowY, rows[i].value);
        if ((int)i == selected) {
            const int midY = rowY + FONT_HEIGHT_SMALL / 2;
            display->fillTriangle(x + colW - 3, midY - 3, x + colW - 3, midY + 3, x + colW, midY);
        }
    }
    display->drawLine(x + colW, top + 2, x + colW, SCREEN_HEIGHT - 2);

    // === Right: the selected reading, large ===
    const Row &big = rows[selected];
    const int panelX = x + colW + 4;
    const int centerX = panelX + (SCREEN_WIDTH - colW - 4) / 2;
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    display->drawString(panelX, top, big.label);
    display->setTextAlignment(TEXT_ALIGN_RIGHT);
    display->drawString(x + SCREEN_WIDTH, top, big.unit);

    const int ageY = lines[firstLine + bodyRows - 1];
    // As large as fits between the label row and the caption and age rows; a value too long to stay readable
    // in segments falls back to the font
    const int panelW = SCREEN_WIDTH - colW - 8;
    const int digitsTop = top + FONT_HEIGHT_SMALL;
    const int segCaptionY = big.caption != nullptr ? ageY - FONT_HEIGHT_SMALL + 3 : ageY;
    auto fits = [&](float scale) {
        return digitsTop + segmentedHeight(scale) <= segCaptionY - 2 && segmentedWidth(big.value, scale) <= panelW;
    };
    const bool canSegment = wide && segmentable(big.value);
    float scale = 2.0f;
    while (canSegment && scale > SEGMENT_MIN_SCALE && !fits(scale))
        scale -= 0.05f;
    const bool segmented = canSegment && fits(scale);

    int captionY;
    bool showAge;
    if (segmented) {
        drawSegmented(display, centerX - segmentedWidth(big.value, scale) / 2, digitsTop, big.value, scale);
        captionY = segCaptionY;
        showAge = true;
    } else {
        // Drawn twice a pixel apart: the large font is a thin 16pt on nRF52, which reads weak at this size
        const int bigY = top + FONT_HEIGHT_SMALL - 3;
        display->setFont(FONT_LARGE);
        display->setTextAlignment(TEXT_ALIGN_CENTER);
        display->drawString(centerX, bigY, big.value);
        display->drawString(centerX + 1, bigY, big.value);
        display->setFont(FONT_SMALL);
        captionY = bigY + FONT_HEIGHT_LARGE - 3;
        // Only where a row is free below the large value and its caption: on 64x32 the last row runs into them
        showAge = ageY >= captionY + (big.caption != nullptr ? FONT_HEIGHT_SMALL - 3 : 0);
    }

    display->setTextAlignment(TEXT_ALIGN_CENTER);
    if (big.caption != nullptr)
        display->drawString(centerX, captionY, big.caption);
    display->setTextAlignment(TEXT_ALIGN_RIGHT);
    if (showAge)
        display->drawString(x + SCREEN_WIDTH, ageY, agoString((millis() - atMs) / 1000) + " ago");
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    graphics::drawCommonFooter(display, x, y);
}
#endif

} // namespace telemetryscreen

#endif
