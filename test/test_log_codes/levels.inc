// The including file sets CODE_DEBUG, CODE_INFO, CODE_WARN, CODE_ERROR and CASE_NAME.
#undef MESHTASTIC_LOG_CODE_DEBUG
#undef MESHTASTIC_LOG_CODE_INFO
#undef MESHTASTIC_LOG_CODE_WARN
#undef MESHTASTIC_LOG_CODE_ERROR
#undef RADIO_DEBUG
#define MESHTASTIC_LOG_CODE_DEBUG CODE_DEBUG
#define MESHTASTIC_LOG_CODE_INFO CODE_INFO
#define MESHTASTIC_LOG_CODE_WARN CODE_WARN
#define MESHTASTIC_LOG_CODE_ERROR CODE_ERROR
#define RADIO_DEBUG 1

#include "capture.h"
#include "configuration.h"

#undef DEBUG_PORT
#define DEBUG_PORT logCapture

int CASE_NAME()
{
    int evaluations = 0;
    LOG_DEBUG("debug %d", ++evaluations);
    LOG_DEBUG_RADIO("radio %d", ++evaluations);
    LOG_INFO("info %d", ++evaluations);
    LOG_WARN("warn %d", ++evaluations);
    LOG_ERROR("error %d", ++evaluations);
    LOG_CRIT("crit %d", ++evaluations);
    LOG_TRACE("trace %d", ++evaluations);
    return evaluations;
}
