#undef MESHTASTIC_LOG_CODE_INFO
#define MESHTASTIC_LOG_CODE_INFO 1

#include "capture.h"
#include "configuration.h"

#undef DEBUG_PORT
#define DEBUG_PORT logCapture

void logSharedFromAnotherFile()
{
    LOG_INFO("shared by two files %d", 2);
}
