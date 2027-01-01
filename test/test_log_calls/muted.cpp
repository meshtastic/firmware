#define DEBUG_MUTE
#include "calls.h"
#include "configuration.h"

int logEveryLevelMuted()
{
    int evaluations = 0;
    LOG_DEBUG("debug %d", ++evaluations);
    LOG_INFO("info %d", ++evaluations);
    LOG_WARN("warn %d", ++evaluations);
    LOG_ERROR("error %d", ++evaluations);
    LOG_CRIT("crit %d", ++evaluations);
    LOG_TRACE("trace %d", ++evaluations);
    return evaluations;
}
