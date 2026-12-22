// DEBUG_HEAP turns LOG_HEAP on, so the level is covered too.
#define DEBUG_HEAP
#include "calls.h"
#include "configuration.h"

int logEveryLevel()
{
    int evaluations = 0;
    LOG_DEBUG("debug %d", ++evaluations);
    LOG_INFO("info %d", ++evaluations);
    LOG_WARN("warn %d", ++evaluations);
    LOG_ERROR("error %d", ++evaluations);
    LOG_CRIT("crit %d", ++evaluations);
    LOG_TRACE("trace %d", ++evaluations);
    LOG_HEAP("heap %d", ++evaluations);
    return evaluations;
}
