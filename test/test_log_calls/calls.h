#pragma once

#include <string>
#include <vector>

// Each in its own file, because the flags are read when DebugConfiguration.h is included.
// They log once per level and return how many of their values were evaluated.
int logEveryLevel();
int logEveryLevelMuted();
int logTraceAndHeapOff();
int logToReplacedPort(std::vector<std::string> &lines);
