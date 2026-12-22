// A file that opts out stays text even with every level flag set.
#define MESHTASTIC_LOG_TEXT_ONLY
#undef MESHTASTIC_LOG_CODE_INFO
#define MESHTASTIC_LOG_CODE_INFO 1

#include "capture.h"
#include "configuration.h"

#undef DEBUG_PORT
#define DEBUG_PORT logCapture

void logFromTextOnlyFile()
{
    LOG_INFO("info %d", 1);
}
