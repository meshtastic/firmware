// Defines no log code flag, so this file gets the defaults of DebugConfiguration.h.
#if !defined(MESHTASTIC_LOG_CODE_DEBUG) && !defined(MESHTASTIC_LOG_CODE_INFO) && !defined(MESHTASTIC_LOG_CODE_WARN) &&           \
    !defined(MESHTASTIC_LOG_CODE_ERROR)
#define NO_FLAGS_DEFINED true
#else
#define NO_FLAGS_DEFINED false
#endif

#include "capture.h"
#include "configuration.h"

#undef DEBUG_PORT
#define DEBUG_PORT logCapture

bool logWithNoFlagsDefined()
{
    LOG_DEBUG("debug %d", 1);
    LOG_INFO("info %d", 2);
    LOG_WARN("warn %d", 3);
    LOG_ERROR("error %d", 4);
    return NO_FLAGS_DEFINED;
}
