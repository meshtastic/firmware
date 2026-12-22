#pragma once

#include "RadioPath.h"
#include <cstdint>

constexpr uint8_t LR2021_MAX_DETECTORS = 4;
constexpr uint8_t LR2021_MAX_SIDES = 3;
constexpr uint64_t LR2021_DETECTION_BUDGET = 32000000ULL;

enum class ListenSetIssue : uint8_t {
    None = 0,
    TooManyDetectors,
    DuplicateSpreadingFactor,
    SpreadingFactorOutOfRange,
    SpreadTooWide,
    BandwidthSidesLimit,
    MainSpreadingFactorSidesLimit,
    DetectionBudgetExceeded,
    RfMismatch,
    BandwidthInvalid,
    HeaderMismatch,
    CrcMismatch,
    PreambleInvalid,
    SyncWordInvalid,
    WrongMainOrder,
};

enum class ListenSetOrder : uint8_t { Unordered, Rx, Cad };

enum class ListenOmissionReason : uint8_t {
    DuplicateSpreadingFactor,
    SpreadingFactorOutOfRange,
    SpreadTooWide,
    BandwidthSidesLimit,
    MainSpreadingFactorSidesLimit,
    DetectionBudgetExceeded,
    RfMismatch,
    HeaderMismatch,
    CrcMismatch,
    PreambleInvalid,
    SyncWordInvalid,
    Capacity,
    AutoSidebandsDisabled,
    WideBandPolicy,
};

enum class ListenCandidateKind : uint8_t { Intended, Explicit, Automatic };

struct ListenCandidate {
    RadioPath path;
    uint8_t pathId = RADIO_PATH_INVALID_ID;
    ListenCandidateKind kind = ListenCandidateKind::Explicit;
    uint8_t order = 0;
};

struct ListenSetEntry {
    uint8_t pathId = RADIO_PATH_INVALID_ID;
    uint8_t detector = 0xff;
    RadioPath path;
};

struct ListenSetOmission {
    uint8_t pathId = RADIO_PATH_INVALID_ID;
    uint8_t spreadFactor = 0;
    ListenOmissionReason reason = ListenOmissionReason::Capacity;
};

struct ListenSetPlan {
    ListenSetEntry entries[LR2021_MAX_DETECTORS];
    uint8_t count = 0;
    uint32_t revision = 0;
    ListenSetOmission omissions[16];
    uint8_t omissionCount = 0;
};

struct ListenSetBuildOptions {
    bool autoSidebands = true;
    uint32_t revision = 0;
    uint8_t reservedPathIds = 0; // path IDs excluded from placement but kept unavailable to automatic sidebands
};

// LR2021 detection factor for SF5..12 (LR20xx_DS_V2.2 9.3 p153: 10,10,12,12,14,14,16,16).
uint8_t lr2021DetectionFactor(uint8_t sf);

// Recommended LDRO combinations (9.9.1 p158): SF11 at <=125 kHz or SF12 at <=250 kHz.
bool lr2021LdroRecommended(uint8_t sf, float bwKHz);

// TX-compatible LDRO rule: symbol time >= 16 ms.
bool lr2021AutoLdro(uint8_t sf, float bwKHz);

// Pure validator for an LR2021 multi-SF set; order selects RX (smallest main) or CAD (largest main).
ListenSetIssue validateListenSet(const RadioPath *paths, uint8_t count, ListenSetOrder order = ListenSetOrder::Unordered);

// Pure RX listen-set builder: priority order intended, explicit, then automatic derived sidebands;
// sorts selected entries by SF (smallest SF is detector 0) while keeping stable logical path IDs.
ListenSetPlan buildListenSet(const ListenCandidate *candidates, uint8_t candidateCount, const ListenSetBuildOptions &options);

// Map the LR2021 one-hot RX detector status to its captured path; invalid or multi-bit is unattributed.
bool lr2021RxContextForDetector(uint8_t detectorStatus, const PathRef *paths, uint8_t count, uint8_t radio, RxContext &out);
