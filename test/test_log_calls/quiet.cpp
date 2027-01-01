// The two levels that a device build leaves out by default, off as they are there.
#undef DEBUG_HEAP
#undef MESHTASTIC_TRACE_LOGGING
#define MESHTASTIC_TRACE_LOGGING 0
#include "calls.h"
#include "configuration.h"

int logTraceAndHeapOff()
{
    int evaluations = 0;
    LOG_TRACE("trace %d", ++evaluations);
    LOG_HEAP("heap %d", ++evaluations);
    return evaluations;
}
