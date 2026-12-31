#include "configuration.h"
#if HAS_SCREEN
#include "MeshService.h"
#include "NodeDB.h"
#include "RadarFullLayout.h"
#include "RadarRenderer.h"
#include "UIRenderer.h"
#include "gps/GeoCoord.h"
#include "graphics/ScreenFonts.h"
#include "graphics/SharedUIDisplay.h"
#include "graphics/images.h"
#include "main.h" // global std::unique_ptr<graphics::Screen> screen
#include <algorithm>
#include <cmath>

namespace graphics
{
namespace RadarRenderer
{

// ---------------------------------------------------------------------------
// Runtime state (toggled by radarBearingsMenu)
// ---------------------------------------------------------------------------

static bool s_forceNorthUp = false; // override IMU → fixed north-up
static int s_zoomLevel = 0;         // -2..+2, 0 = auto
static bool s_labelsOnly = false;

bool isNorthUp()
{
    return s_forceNorthUp;
}

void toggleNorthUp()
{
    s_forceNorthUp = !s_forceNorthUp;
}

bool isLabelsOnly()
{
    return s_labelsOnly;
}

void toggleLabelsOnly()
{
    s_labelsOnly = !s_labelsOnly;
}

void zoomIn()
{
    if (s_zoomLevel > -2)
        s_zoomLevel--;
}

void zoomOut()
{
    if (s_zoomLevel < 2)
        s_zoomLevel++;
}

// ---------------------------------------------------------------------------
// Scale helpers
// ---------------------------------------------------------------------------

/**
 * Return the smallest value from the scale table that is >= maxDistM,
 * then apply the zoom offset.  All values are multiples of 3 so that
 * dividing by 3 (for ring labels) always yields whole numbers.
 */
static float niceScaleMeters(float maxDistM, int zoomLevel)
{
    static const float scales[] = {30, 60, 90, 150, 300, 600, 900, 1500, 3000, 6000, 9000, 15000, 30000, 90000, 300000};
    constexpr int N = sizeof(scales) / sizeof(scales[0]);

    int idx = 0;
    while (idx < N - 1 && maxDistM > scales[idx])
        idx++;

    idx = std::max(0, std::min(N - 1, idx + zoomLevel));
    return scales[idx];
}

/** Format metres as a compact string (metric or imperial). */
static void formatDistM(char *buf, size_t len, float metres)
{
    const bool imperial = (config.display.units == meshtastic_Config_DisplayConfig_DisplayUnits_IMPERIAL);
    if (imperial) {
        const float miles = metres / 1609.34f;
        if (miles < 0.1f)
            snprintf(buf, len, "%dft", (int)(metres * 3.28084f));
        else if (miles < 10.0f)
            snprintf(buf, len, "%.1fmi", miles);
        else
            snprintf(buf, len, "%dmi", (int)(miles + 0.5f));
    } else {
        if (metres < 1000.0f)
            snprintf(buf, len, "%dm", (int)metres);
        else if (metres < 10000.0f)
            snprintf(buf, len, "%.1fkm", metres / 1000.0f);
        else
            snprintf(buf, len, "%dkm", (int)(metres / 1000.0f + 0.5f));
    }
}

/** Format a ring radius as a bare number, unit taken from the outer-ring range. */
static void formatRingNum(char *buf, size_t len, float metres, float scale)
{
    const bool imperial = (config.display.units == meshtastic_Config_DisplayConfig_DisplayUnits_IMPERIAL);
    if (imperial) {
        if (scale / 1609.34f < 0.1f)
            snprintf(buf, len, "%d", (int)(metres * 3.28084f)); // feet
        else if (scale / 1609.34f < 10.0f)
            snprintf(buf, len, "%.1f", metres / 1609.34f);
        else
            snprintf(buf, len, "%d", (int)(metres / 1609.34f + 0.5f));
    } else {
        if (scale < 1000.0f)
            snprintf(buf, len, "%d", (int)metres);
        else if (scale < 10000.0f)
            snprintf(buf, len, "%.1f", metres / 1000.0f);
        else
            snprintf(buf, len, "%d", (int)(metres / 1000.0f + 0.5f));
    }
}

// ---------------------------------------------------------------------------
// Node marker shapes
// ---------------------------------------------------------------------------

/** Half-extent of a marker glyph: bigger stroke on high-res panels, 3x3 on tiny ones. */
static int markerRadius()
{
    if (currentResolution == ScreenResolution::High)
        return 3;
    return (currentResolution == ScreenResolution::UltraLow) ? 1 : 2;
}

static bool thickMarkers()
{
    return currentResolution == ScreenResolution::High;
}

/** Draw a marker stroke; high-res panels use a 2x2 pen so shapes stay symmetric. */
static void markerLine(OLEDDisplay *display, int x0, int y0, int x1, int y1)
{
    display->drawLine(x0, y0, x1, y1);
    if (!thickMarkers())
        return;
    display->drawLine(x0 + 1, y0, x1 + 1, y1);
    display->drawLine(x0, y0 + 1, x1, y1 + 1);
    display->drawLine(x0 + 1, y0 + 1, x1 + 1, y1 + 1);
}

/**
 * Draw one of ten distinct markers centred at (px, py).
 *
 *   0  ■  filled square      5  △  triangle up
 *   1  +  axis-aligned cross 6  ▽  triangle down
 *   2  ×  diagonal cross     7  -  horizontal bar
 *   3  □  hollow square      8  ○  hollow circle
 *   4  ◆  diamond            9+ *  asterisk
 *
 * Shapes fit within a (2r+1) box, r from markerRadius().
 */
static void drawMarker(OLEDDisplay *display, int px, int py, uint8_t sym)
{
    const int r = markerRadius();
    const int f = (r + 1) / 2; // filled-square half-extent, kept visually lighter
    switch (sym) {
    case 0: // ■
        display->fillRect(px - f, py - f, 2 * f + 1, 2 * f + 1);
        break;
    case 1: // +
        markerLine(display, px - r, py, px + r, py);
        markerLine(display, px, py - r, px, py + r);
        break;
    case 2: // ×
        markerLine(display, px - r, py - r, px + r, py + r);
        markerLine(display, px + r, py - r, px - r, py + r);
        break;
    case 3: // □
        if (thickMarkers()) {
            display->drawRect(px - f, py - f, 2 * f + 1, 2 * f + 1);
            display->drawRect(px - f + 1, py - f + 1, 2 * f - 1, 2 * f - 1);
        } else {
            markerLine(display, px - r, py - r, px + r, py - r);
            markerLine(display, px + r, py - r, px + r, py + r);
            markerLine(display, px + r, py + r, px - r, py + r);
            markerLine(display, px - r, py + r, px - r, py - r);
        }
        break;
    case 4: // ◆ diamond
        markerLine(display, px, py - r, px + r, py);
        markerLine(display, px + r, py, px, py + r);
        markerLine(display, px, py + r, px - r, py);
        markerLine(display, px - r, py, px, py - r);
        break;
    case 5: // △ triangle up
        markerLine(display, px, py - r, px + r, py + r);
        markerLine(display, px, py - r, px - r, py + r);
        markerLine(display, px - r, py + r, px + r, py + r);
        break;
    case 6: // ▽ triangle down
        markerLine(display, px, py + r, px + r, py - r);
        markerLine(display, px, py + r, px - r, py - r);
        markerLine(display, px - r, py - r, px + r, py - r);
        break;
    case 7: // - horizontal bar
        markerLine(display, px - r, py, px + r, py);
        break;
    case 8: // ○ hollow circle
        display->drawCircle(px, py, r);
        if (thickMarkers())
            display->drawCircle(px, py, r - 1);
        break;
    default: // * asterisk (+ and × combined)
        markerLine(display, px - r, py, px + r, py);
        markerLine(display, px, py - r, px, py + r);
        markerLine(display, px - r, py - r, px + r, py + r);
        markerLine(display, px + r, py - r, px - r, py + r);
        break;
    }
}

/** Short name, or the last 4 hex digits of the node number when there is none. */
static void nodeLabel(char *buf, size_t len, const meshtastic_NodeInfoLite *node)
{
    if (nodeInfoLiteHasUser(node) && node->short_name[0])
        snprintf(buf, len, "%s", node->short_name);
    else
        snprintf(buf, len, "%04X", (uint16_t)(node->num & 0xFFFF));
}

// Compact panels: list column width (marker + name + distance) and the cap height of FONT_TINY.
static constexpr int kCompactListW = 37;

/** Distance in at most ~4 tiny glyphs: "350m", "1.2k", "12k", or "500'", "1.2mi". */
static void formatDistCompact(char *buf, size_t len, float metres)
{
    if (config.display.units == meshtastic_Config_DisplayConfig_DisplayUnits_IMPERIAL) {
        const float miles = metres / 1609.34f;
        if (miles < 0.1f)
            snprintf(buf, len, "%d'", (int)(metres * 3.28084f));
        else if (miles < 10.0f)
            snprintf(buf, len, "%.1fmi", miles);
        else
            snprintf(buf, len, "%dmi", (int)(miles + 0.5f));
    } else if (metres < 1000.0f) {
        snprintf(buf, len, "%dm", (int)metres);
    } else if (metres < 10000.0f) {
        snprintf(buf, len, "%.1fk", metres / 1000.0f);
    } else {
        snprintf(buf, len, "%dk", (int)(metres / 1000.0f + 0.5f));
    }
}
static constexpr int kTinyCapH = 5;

/** Compact panels: marker + short name + compact distance per row, no scale. */
template <typename Entries>
static void drawCompactList(OLEDDisplay *display, int16_t x, int16_t y, const Entries &entries, int plottedCount, int maxRows)
{
    // Rows spread over the panel height; the block stays put as the count changes.
    const int rowPitch = std::min(9, (SCREEN_HEIGHT - kTinyCapH) / std::max(1, maxRows - 1));
    const int topY = (SCREEN_HEIGHT - ((maxRows - 1) * rowPitch + kTinyCapH)) / 2;
    display->setFont(FONT_TINY);
    display->setTextAlignment(TEXT_ALIGN_LEFT);

    if (plottedCount == 0) {
        const int blockTop = y + (SCREEN_HEIGHT - (rowPitch + kTinyCapH)) / 2;
        display->setTextAlignment(TEXT_ALIGN_CENTER);
        display->drawString(x + kCompactListW / 2, blockTop, "No");
        display->drawString(x + kCompactListW / 2, blockTop + rowPitch, "nodes");
        display->setTextAlignment(TEXT_ALIGN_LEFT);
        return;
    }

    const int symOffsetY = kTinyCapH / 2;
    for (int i = 0; i < plottedCount; i++) {
        const int rowY = y + topY + rowPitch * i;
        drawMarker(display, x + markerRadius(), rowY + symOffsetY, (uint8_t)i);
        char name[10];
        nodeLabel(name, sizeof(name), entries[i].node);
        display->drawString(x + 2 * markerRadius() + 2, rowY, name);

        char dist[10];
        formatDistCompact(dist, sizeof(dist), entries[i].distM);
        display->setTextAlignment(TEXT_ALIGN_RIGHT);
        display->drawString(x + kCompactListW - 2, rowY, dist);
        display->setTextAlignment(TEXT_ALIGN_LEFT);
    }
}

/** Plot a node on the radar at the correct bearing/distance position. */
static void plotNode(OLEDDisplay *display, int cx, int cy, int radius, float bearingRad, float headingRad, float norm,
                     uint8_t markerIdx, int &px, int &py)
{
    const float rel = bearingRad - headingRad;
    px = cx + (int)(radius * norm * sinf(rel));
    py = cy - (int)(radius * norm * cosf(rel));
    drawMarker(display, px, py, markerIdx);
}

/** True for markers drawn with the 2x2 pen, whose ink sits half a pixel below their centre. */
static bool penMarker(uint8_t sym)
{
    return thickMarkers() && sym != 0 && sym != 3 && sym != 8;
}

/** Short name beside each marker, closest first; a label with no free spot is dropped, its marker stays. */
static void drawNodeLabels(OLEDDisplay *display, const uint8_t *font, const std::vector<LabelBox> &markers,
                           const std::vector<const meshtastic_NodeInfoLite *> &nodes, const LabelBox &bounds,
                           std::vector<LabelBox> taken)
{
    display->setFont(font);
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    const int h = _fontHeight(font) - 1;
    const int r = markerRadius();
    for (size_t i = 0; i < nodes.size(); i++) {
        char name[10] = "";
        nodeLabel(name, sizeof(name), nodes[i]);
        for (char *c = name; *c; c++) {
            if (*c == '\n' || *c == '\r')
                *c = ' ';
        }
        const int w = display->getStringWidth(name);
        const int px = (markers[i].x0 + markers[i].x1) / 2;
        const int py = (markers[i].y0 + markers[i].y1) / 2 - 1 + (penMarker((uint8_t)i) ? 1 : 0);
        std::vector<LabelBox> blocked = taken;
        for (size_t j = 0; j < markers.size(); j++) {
            if (j != i)
                blocked.push_back(markers[j]);
        }
        LabelBox box;
        if (!placeLabel(px, py, r, w, h, bounds, blocked, box))
            continue;
        display->setColor(BLACK);
        display->fillRect(box.x0, box.y0, box.x1 - box.x0, box.y1 - box.y0);
        display->setColor(WHITE);
        display->drawString(box.x0, box.y0, name);
        taken.push_back(box);
    }
}

// ---------------------------------------------------------------------------
// Overlay renderer
// ---------------------------------------------------------------------------

/**
 * Draw the radar overlay (header + content) for the compass/position screen.
 *
 * Layout (128×64 OLED example):
 *   - Header row: "Radar <scale>" - drawn here so the title can include the
 *     current outer-ring range
 *   - Right side: circular radar with 2 px padding on all sides
 *   - Left side: node list (closest nodes, as many rows as fit up to 10)
 *
 * Called from NodeListRenderer::drawDynamicListScreen_Location when
 * config.display.bearings_view_radar is true.  The caller draws the footer; this
 * function owns the header and content area.
 */
void drawRadarOverlay(OLEDDisplay *display, int16_t x, int16_t y)
{
    const bool compact = graphics::isCompactPanel(display);
    const bool labelsOnly = s_labelsOnly && !compact;
    const int headerH = compact ? 0 : FONT_HEIGHT_SMALL - 1;
    const int sw = SCREEN_WIDTH;
    const int sh = SCREEN_HEIGHT;

    // Single layout - the radar circle always uses the full height below the
    // header (matches the dense layout from before any footer reservation
    // existed) so its size doesn't shift when the BT/API icon appears.  Only
    // the list rows on the left reserve space, since they live in the same
    // column as the icon and would otherwise be clipped at the bottom.  The
    // reservation is icon-height + 1 px (the +1 leaves a single pixel of
    // breathing room above the icon); most font glyphs don't fill the bottom
    // of their bbox, so the last row's visible ink lands flush with the icon
    // instead of leaving the previous 3-4 px of unused descender space.
    const int footerScale = (currentResolution == ScreenResolution::High) ? 2 : 1;
    const int listFooterH = (connection_icon_height * footerScale) + 1;

    const int contentH = sh - headerH;               // full-height area for the radar
    const int listContentH = contentH - listFooterH; // shorter area for list rows
    const int pad = (currentResolution == ScreenResolution::High) ? 9 : 4;

    // -----------------------------------------------------------------------
    // GPS - bail gracefully if unavailable.  No fix → no scale to report,
    // so the header stays plain.
    // -----------------------------------------------------------------------
    const meshtastic_NodeInfoLite *ourNode = nodeDB->getMeshNode(nodeDB->getNodeNum());
    meshtastic_PositionLite ourPos;
    if (!ourNode || !nodeDB->copyNodePosition(ourNode->num, ourPos) || (ourPos.latitude_i == 0 && ourPos.longitude_i == 0)) {
        graphics::drawCommonHeader(display, x, y, "Radar");
        display->setFont(FONT_SMALL);
        display->setTextAlignment(TEXT_ALIGN_CENTER);
        display->drawString(x + sw / 2, y + sh / 2 - FONT_HEIGHT_SMALL / 2, "No GPS fix");
        graphics::drawCommonFooter(display, x, y, false);
        return;
    }

    const double myLat = ourPos.latitude_i * 1e-7;
    const double myLon = ourPos.longitude_i * 1e-7;

    // Heading-up only with a compass; GPS track heading spins on stationary jitter, so no-compass stays north-up.
    const bool headingUp = screen->hasHeading() && !s_forceNorthUp;
    const float headingRad = headingUp ? screen->getHeading() * DEG_TO_RAD : 0.0f;

    // -----------------------------------------------------------------------
    // Collect remote nodes with valid positions.
    // -----------------------------------------------------------------------
    struct Entry {
        meshtastic_NodeInfoLite *node;
        float distM;
        float bearingRad;
    };

    // Only the nearest entries can appear in the list or radar.
    constexpr int kMaxEntries = 10;
    Entry entries[kMaxEntries]{};
    int entryCount = 0;

    const bool favoritesOnly = config.display.radar_favorites_only;

    const int numNodes = nodeDB->getNumMeshNodes();
    for (int i = 0; i < numNodes; i++) {
        meshtastic_NodeInfoLite *n = nodeDB->getMeshNodeByIndex(i);
        if (!n || n->num == nodeDB->getNodeNum())
            continue;
        if (favoritesOnly && !nodeInfoLiteIsFavorite(n))
            continue;
        // Skip stale nodes - otherwise we plot ghosts at their last-known
        // position long after they have gone offline.  Uses the firmware-wide
        // "online" threshold (NUM_ONLINE_SECS, 2 hrs) so the radar matches what
        // the rest of the UI counts as an online node.
        if (sinceLastSeen(n) >= NUM_ONLINE_SECS)
            continue;
        meshtastic_PositionLite nodePos;
        if (!nodeDB->copyNodePosition(n->num, nodePos))
            continue;
        if (nodePos.latitude_i == 0 && nodePos.longitude_i == 0)
            continue;

        const double nodeLat = nodePos.latitude_i * 1e-7;
        const double nodeLon = nodePos.longitude_i * 1e-7;
        const float dist = GeoCoord::latLongToMeter(myLat, myLon, nodeLat, nodeLon);
        const float brg = GeoCoord::bearing(myLat, myLon, nodeLat, nodeLon);

        int insertAt = 0;
        while (insertAt < entryCount && !(dist < entries[insertAt].distM))
            ++insertAt;
        if (insertAt == kMaxEntries)
            continue;
        const int last = std::min(entryCount, kMaxEntries - 1);
        for (int j = last; j > insertAt; --j)
            entries[j] = entries[j - 1];
        entries[insertAt] = {n, dist, brg};
        if (entryCount < kMaxEntries)
            ++entryCount;
    }

    // Auto-scale from only the nodes we will actually plot, so a single
    // far-away node can't push the scale into a high bucket and squash all
    // the close nodes into an invisible cluster at the centre.
    // Short high-res landscape panels (e.g. 250x122 e-ink): smaller font, two list columns.
    const bool shortPanel = currentResolution == ScreenResolution::High && sh < 150;
    const uint8_t *listFont = shortPanel ? FONT_SMALL_LOCAL : FONT_SMALL;
    int listFontH = shortPanel ? _fontHeight(FONT_SMALL_LOCAL) : FONT_HEIGHT_SMALL;
    const int listCols = shortPanel ? 2 : 1;
    constexpr int kListTopPad = 5;
    // Short panels keep rows clear of each other; elsewhere rows may overlap the bbox (ink is half of it).
    const int kMinRowPitch = shortPanel ? listFontH - 2 : FONT_HEIGHT_SMALL / 2 + 1;
    const int minDim = std::min(sw, sh);
    const int kMaxPlotted = shortPanel       ? std::max(1, std::min(10, listCols * ((listContentH - kListTopPad) / kMinRowPitch)))
                            : (minDim > 128) ? 8
                                             : 5;
    float maxDistM = 1.0f;
    const int plottedCount = std::min(entryCount, kMaxPlotted);
    for (int i = 0; i < plottedCount; i++) {
        if (entries[i].distM > maxDistM)
            maxDistM = entries[i].distM;
    }

    const float scale = niceScaleMeters(maxDistM, s_zoomLevel);

    // List is measured first so the radar can make room for the widest name + distance.
    const int rowsPerCol = (kMaxPlotted + listCols - 1) / listCols;
    const int rowPitch = std::max(kMinRowPitch, (listContentH - kListTopPad) / rowsPerCol);
    const int listRows = std::min(plottedCount, listCols * std::max(1, (listContentH - kListTopPad) / rowPitch));

    const int nameOffset = 7 + 2 * markerRadius();
    constexpr int kNameDistGap = 6;
    constexpr int kListRadarGap = 4;
    constexpr int kMinRadarPad = 4;
    int maxNameW = 0;
    int maxDistW = 0;
    auto listNeedW = [&](bool distFloor) {
        display->setFont(listFont);
        maxNameW = 0;
        maxDistW = distFloor ? display->getStringWidth("999m") : 0;
        for (int i = 0; i < listRows; i++) {
            char buf[10] = "";
            nodeLabel(buf, sizeof(buf), entries[i].node);
            maxNameW = std::max(maxNameW, (int)display->getStringWidth(buf));
            formatDistM(buf, sizeof(buf), entries[i].distM);
            maxDistW = std::max(maxDistW, (int)display->getStringWidth(buf));
        }
        return listCols * (nameOffset + maxNameW + kNameDistGap + maxDistW) + (listCols - 1) * kNameDistGap;
    };

    // -----------------------------------------------------------------------
    // Radar circle - right side, padded, centred in the area below the header.
    // -----------------------------------------------------------------------
    // Capped at half the width so the node list keeps a usable column.
    // Compact: everything right of the tiny-font list column.
    const int fullDiam = compact      ? std::min(sh - 2, sw - kCompactListW)
                         : labelsOnly ? std::min(contentH - 2 * pad, sw - 2 * pad)
                                      : std::min(contentH - 2 * pad, sw / 2);
    const int minDiam = fullDiam * 3 / 4;
    int radarDiam = fullDiam;
    int radarPad = pad;
    // Radar gives way to the list (edge padding, then size down to minDiam; past that a smaller list font).
    auto fitRadar = [&]() {
        const int avail = sw - pad - fullDiam - kListRadarGap;
        // Shrink only for real overlap; once shrinking, size for "999m" so the radar doesn't jump as distances change.
        const int deficit = listNeedW(false) <= avail ? 0 : listNeedW(true) - avail;
        const int fromPad = std::max(0, std::min(deficit, pad - kMinRadarPad));
        radarPad = pad - fromPad;
        radarDiam = fullDiam - std::max(0, deficit - fromPad);
        return radarDiam >= minDiam;
    };
    if (!compact && !labelsOnly && !fitRadar() && listFont != FONT_SMALL_LOCAL) {
        listFont = FONT_SMALL_LOCAL;
        listFontH = _fontHeight(FONT_SMALL_LOCAL);
        fitRadar();
    }
    radarDiam = std::max(radarDiam, minDiam);

    const int radarRadius = radarDiam / 2;
    const int radarCX = compact ? x + sw - 1 - radarRadius : labelsOnly ? x + sw / 2 : x + sw - radarPad - radarRadius;
    const int radarCY = y + headerH + contentH / 2;

    // Node list panel fills the space to the left of the radar circle.
    const int listRight = radarCX - radarRadius - kListRadarGap;

    // -----------------------------------------------------------------------
    // Header - "Radar <scale>", drawn now that we know the outer-ring range.
    // Keeps the scale legible in the title bar instead of overlapping the
    // inner ring.
    // -----------------------------------------------------------------------
    // Compact panels have no header and skip the scale entirely.
    if (compact) {
        drawCompactList(display, x, y, entries, plottedCount, kMaxPlotted);
    } else {
        char scaleBuf[12] = "";
        formatDistM(scaleBuf, sizeof(scaleBuf), scale);
        char titleBuf[24];
        snprintf(titleBuf, sizeof(titleBuf), "Radar %s", scaleBuf);
        graphics::drawCommonHeader(display, x, y, titleBuf);
    }

    // -----------------------------------------------------------------------
    // Draw radar chrome: concentric range rings (two on compact panels).
    // -----------------------------------------------------------------------
    const int ringCount = compact ? 2 : 3;
    for (int ring = 1; ring <= ringCount; ring++)
        display->drawCircle(radarCX, radarCY, (radarRadius * ring) / ringCount);

    // -----------------------------------------------------------------------
    // Ring distance labels - high-res only; numbers only, no unit suffix,
    // smallest available font, right-aligned flush inside the SE arc point.
    // All 3 rings labelled; the outer ring number echoes the header scale.
    // -----------------------------------------------------------------------
    std::vector<LabelBox> takenBoxes = {{radarCX, radarCY, radarCX + 1, radarCY + 1}};
    if (currentResolution == ScreenResolution::High) {
        display->setFont(FONT_SMALL_LOCAL);
        display->setTextAlignment(TEXT_ALIGN_CENTER);
        const int kRingFontH = _fontHeight(FONT_SMALL_LOCAL);
        const float oppNBrg = -headingRad + static_cast<float>(M_PI); // 180° from N
        for (int ring = 1; ring <= 3; ring++) {
            const int ringR = (radarRadius * ring) / 3;
            char ringLabel[12];
            formatRingNum(ringLabel, sizeof(ringLabel), scale * ring / 3.0f, scale);
            // Centred on the ring arc, opposite N - just inside the line.
            const int lx = radarCX + (int)(ringR * sinf(oppNBrg));
            const int ly = radarCY - (int)(ringR * cosf(oppNBrg)) - kRingFontH;
            display->drawString(lx, ly, ringLabel);
            const int halfW = display->getStringWidth(ringLabel) / 2 + 1;
            takenBoxes.push_back({lx - halfW, ly, lx + halfW, ly + kRingFontH});
        }
    }

    // -----------------------------------------------------------------------
    // North indicator - rotates in heading-up mode.
    // Top edge of the N glyph just touches ring 3 from inside; on compact
    // panels a tiny N sits midway between the two rings.
    // -----------------------------------------------------------------------
    {
        const float northBrg = -headingRad;
        const uint8_t *nFont = compact ? FONT_TINY : shortPanel ? FONT_SMALL_LOCAL : FONT_SMALL;
        const int nHalfH = compact ? kTinyCapH / 2 : _fontHeight(nFont) / 2;
        const int nRadius = compact ? (radarRadius * 3) / 4 : radarRadius - nHalfH;
        const int nx = radarCX + (int)(nRadius * sinf(northBrg));
        const int ny = radarCY - (int)(nRadius * cosf(northBrg));
        display->setFont(nFont);
        display->setTextAlignment(TEXT_ALIGN_CENTER);
        display->drawString(nx, ny - nHalfH, "N");
        const int nHalfW = display->getStringWidth("N") / 2 + 1;
        takenBoxes.push_back({nx - nHalfW, ny - nHalfH, nx + nHalfW, ny + nHalfH});
    }

    // Own-node marker: single pixel at centre.
    display->setPixel(radarCX, radarCY);

    // -----------------------------------------------------------------------
    // Plot remote nodes - cap at kMaxPlotted to match the list panel.
    //
    // Marker symbol is the sort-position index (0..9) so every plotted node
    // gets a unique shape and matches its row in the list panel.  Using the
    // node number modulo N caused symbol collisions when several plotted
    // nodes shared a residue.
    // -----------------------------------------------------------------------
    std::vector<LabelBox> markerBoxes;
    std::vector<const meshtastic_NodeInfoLite *> plottedNodes;
    const int mr = markerRadius() + 1;
    for (int i = 0; i < plottedCount; i++) {
        const Entry &e = entries[i];
        int px = 0, py = 0;
        plotNode(display, radarCX, radarCY, radarRadius, e.bearingRad, headingRad, std::min(e.distM / scale, 1.0f), (uint8_t)i,
                 px, py);
        markerBoxes.push_back({px - mr, py - mr, px + mr + 1, py + mr + 1});
        plottedNodes.push_back(e.node);
    }

    if (labelsOnly) {
        drawNodeLabels(display, FONT_SMALL_LOCAL, markerBoxes, plottedNodes, {x, y + headerH, x + sw, y + sh - listFooterH},
                       takenBoxes);
        graphics::drawCommonFooter(display, x, y, false);
        return;
    }

    // Compact list was drawn with the header step above.
    if (compact)
        return;

    // -----------------------------------------------------------------------
    // Node list (left panel) - up to 10 closest nodes.
    //
    // Each row: marker symbol (matches the radar dot) | short name | distance.
    // -----------------------------------------------------------------------
    display->setFont(listFont);
    const int colW = (listRight - x) / listCols;
    // Distances sit just after the longest name, not at the far column edge.
    const int distOffset = nameOffset + maxNameW + kNameDistGap;

    // Marker centred on the visible text height, not the taller glyph bbox.
    const int symOffsetY = (listFontH - 2) / 2;

    for (int i = 0; i < listRows; i++) {
        const Entry &e = entries[i];
        // Fill column by column so the closest nodes stay in the first column.
        const int colX = x + colW * (i / rowsPerCol);
        const int colRight = colX + colW - (i / rowsPerCol + 1 < listCols ? kNameDistGap : 0);
        const int rowY = y + headerH + kListTopPad + rowPitch * (i % rowsPerCol);
        const int symCX = colX + 4 + markerRadius(); // 4 px left margin + marker centre
        const int symCY = rowY + symOffsetY;

        drawMarker(display, symCX, symCY, (uint8_t)i);

        char name[10];
        nodeLabel(name, sizeof(name), e.node);

        char dist[10] = "";
        formatDistM(dist, sizeof(dist), e.distM);

        display->setTextAlignment(TEXT_ALIGN_LEFT);
        display->drawString(colX + nameOffset, rowY, name);
        // Fall back to right-aligning at the column edge if a long name would push it past the column.
        if (colX + distOffset + (int)display->getStringWidth(dist) <= colRight) {
            display->drawString(colX + distOffset, rowY, dist);
        } else {
            display->setTextAlignment(TEXT_ALIGN_RIGHT);
            display->drawString(colRight, rowY, dist);
            display->setTextAlignment(TEXT_ALIGN_LEFT);
        }
    }

    // No active nodes in range - the radar above is intentionally empty (rings
    // only).  Tell the user why, centred in the list-panel column so it doesn't
    // overlap the radar circle on the right.
    if (entryCount == 0) {
        display->setFont(FONT_SMALL);
        display->setTextAlignment(TEXT_ALIGN_CENTER);
        const int panelCX = x + (radarCX - radarRadius - x) / 2; // keep x outside the division
        const int blockTop = y + headerH + (listContentH - 2 * FONT_HEIGHT_SMALL) / 2;
        display->drawString(panelCX, blockTop, "No active");
        display->drawString(panelCX, blockTop + FONT_HEIGHT_SMALL, "nodes");
        display->setTextAlignment(TEXT_ALIGN_LEFT);
    }

    // No background wipe, so the radar arc and last list row stay intact.
    graphics::drawCommonFooter(display, x, y, false);
}

} // namespace RadarRenderer
} // namespace graphics
#endif // HAS_SCREEN
