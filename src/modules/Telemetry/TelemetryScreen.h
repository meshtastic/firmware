#pragma once

#include "configuration.h"
#include "mesh/generated/meshtastic/mesh.pb.h"
#include <Arduino.h>
#include <initializer_list>
#include <vector>

// The screen code shared by the environment and air quality telemetry frames, left out with both modules
#define HAS_TELEMETRY_SCREEN                                                                                                     \
    (HAS_TELEMETRY && HAS_SENSOR && (!MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR || !MESHTASTIC_EXCLUDE_AIR_QUALITY_SENSOR))

#if HAS_TELEMETRY_SCREEN

class OLEDDisplay;

// Shared layout and display-source handling for the telemetry screens (environment, air quality)
namespace telemetryscreen
{

enum class Source : uint8_t {
    LocalSensor = 0,
    Mesh = 1,
    FavoriteNodesOnly = 2,
};

// One reading on the screen; metric is the owning module's metric id, 0 meaning Auto
struct Row {
    uint8_t metric;
    const char *label;
    String value;
    const char *unit;
    const char *caption = nullptr; // a band word drawn under the large value
};

// Latest reading per display source, each with the uptime it arrived at: rx_time needs a valid clock
class Readings
{
  public:
    Readings() = default;
    Readings(const Readings &) = delete;
    Readings &operator=(const Readings &) = delete;
    ~Readings();
    void storeLocal(const meshtastic_MeshPacket &mp);
    // Ignores packets attributed to this node: a client's telemetry is not our sensor's reading
    void storeRemote(const meshtastic_MeshPacket &mp);
    // Mesh shows whichever arrived last, ours or another node's. isLocal: the reading is our sensor's
    const meshtastic_MeshPacket *shown(Source source, uint32_t &atMs, bool *isLocal = nullptr) const;

  private:
    struct Slot {
        meshtastic_MeshPacket *packet = nullptr;
        uint32_t atMs = 0;
        void store(const meshtastic_MeshPacket &mp);
    };
    Slot local, mesh, favorite;
    bool meshIsNewest = false; // order by arrival, not by uptime difference, which wraps
};

// Decodes a stored reading; false when there is none or it holds another metrics variant
bool decode(const meshtastic_MeshPacket *packet, pb_size_t variantTag, meshtastic_Telemetry &telemetry);

// Index of the row to draw large: the wanted metric, else the first of autoOrder present, else row 0
int selectRow(const std::vector<Row> &rows, uint8_t wantedMetric, std::initializer_list<uint8_t> autoOrder);

#if HAS_SCREEN
// Header with title and sender, rows listed on the left, the selected one large on the right
void draw(OLEDDisplay *display, int16_t x, int16_t y, const char *title, const char *sender, uint32_t atMs,
          const std::vector<Row> &rows, int selected, Source source);
#endif

} // namespace telemetryscreen

#endif
