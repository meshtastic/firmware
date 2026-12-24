#pragma once

#include "mesh/generated/meshtastic/telemetry.pb.h"

/// Logs every field a reading carries as name=value on one line, one shared call instead of a format string per module
void logTelemetry(const char *what, const char *from, const meshtastic_Telemetry &t);
