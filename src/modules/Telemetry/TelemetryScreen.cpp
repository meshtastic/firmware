#include "TelemetryScreen.h"

#if HAS_TELEMETRY_SCREEN
#include "MeshService.h"
#include "NodeDB.h"
#include "Router.h"
#include "TelemetryDisplayDemo.h"
#include "Throttle.h"
#include "UptimeClock.h"

#if HAS_SCREEN
#include "graphics/draw/TelemetryRenderer.h"
#include <OLEDDisplayUi.h>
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

void Readings::clearLocal()
{
    if (local.packet != nullptr)
        packetPool.release(local.packet);
    local.packet = nullptr;
    local.atMs = 0;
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
    // A failed local sample may expose an older remote fallback without changing arrival order.
    return source == Source::LocalSensor || (source == Source::Mesh && !meshIsNewest);
}

bool decode(const meshtastic_MeshPacket *packet, pb_size_t variantTag, meshtastic_Telemetry &telemetry)
{
    const bool decoded = packet &&
                         pb_decode_from_bytes(packet->decoded.payload.bytes, packet->decoded.payload.size,
                                              &meshtastic_Telemetry_msg, &telemetry) &&
                         telemetry.which_variant == variantTag;
#if defined(ENVIRONMENT_DISPLAY_DEMO) && ENVIRONMENT_DISPLAY_DEMO && HAS_SCREEN
    if (!decoded)
        telemetry = meshtastic_Telemetry_init_zero;
    if (variantTag == meshtastic_Telemetry_environment_metrics_tag)
        fillDemo(telemetry.variant.environment_metrics);
    else if (variantTag == meshtastic_Telemetry_air_quality_metrics_tag)
        fillDemo(telemetry.variant.air_quality_metrics);
    else
        return decoded;
    telemetry.which_variant = variantTag;
    return true;
#else
    return decoded;
#endif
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

size_t Pages::current(size_t count, uint32_t intervalMs, bool *changed)
{
    if (changed)
        *changed = false;
    if (!count) {
        reset();
        return 0;
    }
    if (!started || index >= count) {
        index = 0;
        started = true;
        lastPageMs = Time::getMillis();
        if (changed)
            *changed = true;
    } else if (count > 1 && Throttle::hasElapsed(lastPageMs, intervalMs)) {
        index = (index + 1) % count;
        lastPageMs = Time::getMillis();
        if (changed)
            *changed = true;
    }
    return index;
}

#if HAS_SCREEN
void draw(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y, const char *title, const char *sender,
          uint32_t atMs, const std::vector<Row> &rows, int selected, Source source, Pages &pages, bool local)
{
    const uint32_t now = Time::getMillis();
#if defined(ENVIRONMENT_DISPLAY_DEMO) && ENVIRONMENT_DISPLAY_DEMO
    sender = "DEMO";
    local = false;
    atMs = now - 60000;
#endif
    if (state && state->frameState == IN_TRANSITION)
        pages.reset();
    graphics::TelemetryRenderer::draw(display, x, y, title, sender, (now - atMs) / 1000, rows, selected, source, pages, local);
}
#endif

} // namespace telemetryscreen
#endif
