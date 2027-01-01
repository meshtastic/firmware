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
struct OLEDDisplayUiState;

// Shared layout and display-source handling for the telemetry screens (environment, air quality)
namespace telemetryscreen
{

enum class Source : uint8_t {
    LocalSensor = 0,
    Mesh = 1,
    FavoriteNodesOnly = 2,
};

enum class Icon : uint8_t {
    None,
    Temperature,
    Humidity,
    Pressure,
    IAQ,
    Voltage,
    Current,
    Light,
    WhiteLight,
    Weight,
    Level,
    Radiation,
    PM1,
    PM25,
    PM10,
    CO2,
    HCHO,
    VOC,
    NOx
};

// One reading on the screen; metric is the owning module's metric id, 0 meaning Auto
struct Row {
    uint8_t metric;
    const char *label;
    String value;
    const char *unit;
    const char *caption = nullptr; // a band word drawn under the large value
    Icon icon = Icon::None;
    int8_t iaqBand = -1;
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
    void clearLocal();
    // Ignores packets attributed to this node: a client's telemetry is not our sensor's reading
    void storeRemote(const meshtastic_MeshPacket &mp);
    // Mesh shows whichever arrived last, ours or another node's
    const meshtastic_MeshPacket *shown(Source source, uint32_t &atMs) const;
    bool isShowingLocal(Source source) const;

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

class Pages
{
  public:
    void reset() { started = false; }
    size_t current(size_t count, uint32_t intervalMs = 4000, bool *changed = nullptr);

  private:
    size_t index = 0;
    uint32_t lastPageMs = 0;
    bool started = false;
};

#if HAS_SCREEN
// Both telemetry modules share the same graphical layout and page timing.
void draw(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y, const char *title, const char *sender,
          uint32_t atMs, const std::vector<Row> &rows, int selected, Source source, Pages &pages, bool local);
#endif

} // namespace telemetryscreen

#endif
