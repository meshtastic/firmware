#pragma once

#ifndef ARCH_PORTDUINO_WASM

#include "yaml-cpp/yaml.h"
#include <string>
#include <vector>

struct WisBlockFinding {
    bool error;
    std::string message;
};

void wisblockNoteFile(const YAML::Node &doc, const std::string &file);
bool wisblockResolve();
const std::vector<WisBlockFinding> &wisblockFindings();
const std::string &wisblockSourceFile();

#endif
