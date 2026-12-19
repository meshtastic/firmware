#include "TelemetryScreen.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "Router.h"

#if HAS_SCREEN
#include "graphics/ScreenFonts.h"
#include "graphics/SharedUIDisplay.h"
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
}

void Readings::storeRemote(const meshtastic_MeshPacket &mp)
{
    mesh.store(mp);
    if (nodeDB->isFavorite(getFrom(&mp)))
        favorite.store(mp);
}

const meshtastic_MeshPacket *Readings::shown(Source source, uint32_t &atMs) const
{
    const Slot *slot = &local;
    if (source == Source::FavoriteNodesOnly)
        slot = &favorite;
    else if (source == Source::Mesh && mesh.packet != nullptr &&
             (local.packet == nullptr || (int32_t)(mesh.atMs - local.atMs) > 0))
        slot = &mesh;
    atMs = slot->atMs;
    return slot->packet;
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
} // namespace

void draw(OLEDDisplay *display, int16_t x, int16_t y, const char *title, const char *sender, uint32_t atMs,
          const std::vector<Row> &rows, int selected, Source source)
{
    display->clear();
    display->setFont(FONT_SMALL);
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    const int *lines = graphics::getTextPositions(display);

    // The sender goes in the header, so a reading from another node is never mistaken for ours
    String header = title;
    if (sender != nullptr && !rows.empty())
        header += String(" ") + sender;
    graphics::drawCommonHeader(display, x, y, header.c_str());

    // The render list is the gate: a field that draws can never report "No Telemetry"
    if (rows.empty()) {
        static const char *const emptyBySource[] = {"No local reading", "No Telemetry", "No favorite reading"};
        display->drawString(x, lines[1], emptyBySource[(uint8_t)source]);
        graphics::drawCommonFooter(display, x, y);
        return;
    }

    // === Left: every reading, one per row, paging every few seconds when they don't all fit ===
    const int top = lines[1];
    int maxRows = 0;
    while (maxRows < 6 && lines[1 + maxRows] + FONT_HEIGHT_SMALL - 3 <= SCREEN_HEIGHT)
        maxRows++;
    const size_t pages = (rows.size() + maxRows - 1) / maxRows;
    const size_t first = (millis() / 4000 % pages) * maxRows;
    const int colW = SCREEN_WIDTH * 45 / 100;

    for (size_t i = first; i < rows.size() && i < first + maxRows; i++) {
        const int rowY = lines[1 + (i - first)];
        display->setTextAlignment(TEXT_ALIGN_LEFT);
        display->drawString(x, rowY, rows[i].label);
        display->setTextAlignment(TEXT_ALIGN_RIGHT);
        display->drawString(x + colW - 5, rowY, rows[i].value);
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

    // Drawn twice a pixel apart: the large font is a thin 16pt on nRF52, which reads weak at this size
    const int bigY = top + FONT_HEIGHT_SMALL - 3;
    display->setFont(FONT_LARGE);
    display->setTextAlignment(TEXT_ALIGN_CENTER);
    display->drawString(centerX, bigY, big.value);
    display->drawString(centerX + 1, bigY, big.value);
    display->setFont(FONT_SMALL);
    if (big.caption != nullptr)
        display->drawString(centerX, bigY + FONT_HEIGHT_LARGE - 3, big.caption);

    display->setTextAlignment(TEXT_ALIGN_RIGHT);
    display->drawString(x + SCREEN_WIDTH, lines[maxRows], agoString((millis() - atMs) / 1000) + " ago");
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    graphics::drawCommonFooter(display, x, y);
}
#endif

} // namespace telemetryscreen
