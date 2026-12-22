#pragma once

#include "configuration.h"

#if HAS_TELEMETRY

#include "ProtobufModule.h"
#include "mesh/generated/meshtastic/telemetry.pb.h"

/// Unpacks TelemetryRecordHistory batches from other nodes: the newest reading becomes the sender's latest telemetry,
/// goes to the telemetry screens, and reaches the phone as plain Telemetry for clients that do not read batches
class TelemetryHistoryModule : public ProtobufModule<meshtastic_TelemetryRecordHistory>
{
  public:
    TelemetryHistoryModule()
        : ProtobufModule("TelemetryHistory", meshtastic_PortNum_TELEMETRY_HISTORY_APP, &meshtastic_TelemetryRecordHistory_msg)
    {
    }

  protected:
    bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_TelemetryRecordHistory *h) override;
};

#endif
