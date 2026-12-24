#include "configuration.h"
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
#include "RadioListenSet.h"
#include <algorithm>
#include <cmath>
#include <iterator>

uint8_t lr2021DetectionFactor(uint8_t sf)
{
    static const uint8_t factors[] = {10, 10, 12, 12, 14, 14, 16, 16};
    if (sf < 5 || sf > 12)
        return 0;
    return factors[sf - 5];
}

bool lr2021LdroRecommended(uint8_t sf, float bwKHz)
{
    if (sf == 11 && bwKHz <= 125.0f)
        return true;
    if (sf == 12 && bwKHz <= 250.0f)
        return true;
    return false;
}

bool lr2021AutoLdro(uint8_t sf, float bwKHz)
{
    return radioPathLdroEnabled(sf, bwKHz);
}

static uint8_t minimumPreambleSymbols(uint8_t sf)
{
    return (sf == 5 || sf == 6) ? 12 : 8;
}

static bool sameFreqBw(const RadioPath &a, const RadioPath &b)
{
    return std::fabs(a.frequencyMHz - b.frequencyMHz) < 1e-4f && std::fabs(a.bandwidthKHz - b.bandwidthKHz) < 1e-4f;
}

ListenSetIssue validateListenSet(const RadioPath *paths, uint8_t count, ListenSetOrder order)
{
    if (!paths || count == 0)
        return count > LR2021_MAX_DETECTORS ? ListenSetIssue::TooManyDetectors : ListenSetIssue::None;
    if (count > LR2021_MAX_DETECTORS)
        return ListenSetIssue::TooManyDetectors;

    const RadioPath &first = paths[0];
    if (!(first.bandwidthKHz > 0.0f) || !std::isfinite(first.bandwidthKHz) || !std::isfinite(first.frequencyMHz))
        return ListenSetIssue::BandwidthInvalid;

    uint8_t minSf = first.spreadFactor;
    uint8_t maxSf = first.spreadFactor;
    uint64_t factorSum = 0;
    for (uint8_t i = 0; i < count; i++) {
        const RadioPath &p = paths[i];
        if (p.spreadFactor < LORA_SF_MIN || p.spreadFactor > LORA_SF_MAX)
            return ListenSetIssue::SpreadingFactorOutOfRange;
        if (p.syncWord > 0xff)
            return ListenSetIssue::SyncWordInvalid;
        if (!sameFreqBw(p, first))
            return ListenSetIssue::RfMismatch;
        const bool explicitHeader = (p.flags & RADIO_PATH_FLAG_EXPLICIT_HEADER) != 0;
        const bool firstExplicit = (first.flags & RADIO_PATH_FLAG_EXPLICIT_HEADER) != 0;
        const bool crc = (p.flags & RADIO_PATH_FLAG_CRC) != 0;
        const bool firstCrc = (first.flags & RADIO_PATH_FLAG_CRC) != 0;
        if (explicitHeader != firstExplicit || (!explicitHeader && p.codingRate != first.codingRate))
            return ListenSetIssue::HeaderMismatch;
        if (crc != firstCrc)
            return ListenSetIssue::CrcMismatch;
        if (p.preambleLength < minimumPreambleSymbols(p.spreadFactor))
            return ListenSetIssue::PreambleInvalid;
        for (uint8_t j = 0; j < i; j++)
            if (paths[j].spreadFactor == p.spreadFactor)
                return ListenSetIssue::DuplicateSpreadingFactor;
        if (p.spreadFactor < minSf)
            minSf = p.spreadFactor;
        if (p.spreadFactor > maxSf)
            maxSf = p.spreadFactor;
        factorSum += lr2021DetectionFactor(p.spreadFactor);
    }

    if (maxSf - minSf > 4)
        return ListenSetIssue::SpreadTooWide;

    if (order == ListenSetOrder::Rx) {
        for (uint8_t i = 1; i < count; i++)
            if (paths[i].spreadFactor <= paths[i - 1].spreadFactor)
                return ListenSetIssue::WrongMainOrder;
    } else if (order == ListenSetOrder::Cad) {
        for (uint8_t i = 1; i < count; i++)
            if (paths[i].spreadFactor >= paths[i - 1].spreadFactor)
                return ListenSetIssue::WrongMainOrder;
    }

    const uint8_t mainSf = order == ListenSetOrder::Unordered ? minSf : paths[0].spreadFactor;
    const uint8_t sides = count - 1;
    if (sides > LR2021_MAX_SIDES)
        return ListenSetIssue::TooManyDetectors;
    if (first.bandwidthKHz > 500.0f && sides > 2)
        return ListenSetIssue::BandwidthSidesLimit;
    if (mainSf >= 10 && sides > 1)
        return ListenSetIssue::MainSpreadingFactorSidesLimit;

    const uint64_t bwHz = (uint64_t)std::ceil((double)first.bandwidthKHz * 1000.0);
    if (bwHz == 0 || factorSum * bwHz >= LR2021_DETECTION_BUDGET)
        return ListenSetIssue::DetectionBudgetExceeded;
    return ListenSetIssue::None;
}

static ListenOmissionReason omissionForIssue(ListenSetIssue issue)
{
    switch (issue) {
    case ListenSetIssue::DuplicateSpreadingFactor:
        return ListenOmissionReason::DuplicateSpreadingFactor;
    case ListenSetIssue::SpreadingFactorOutOfRange:
        return ListenOmissionReason::SpreadingFactorOutOfRange;
    case ListenSetIssue::SpreadTooWide:
        return ListenOmissionReason::SpreadTooWide;
    case ListenSetIssue::BandwidthSidesLimit:
        return ListenOmissionReason::BandwidthSidesLimit;
    case ListenSetIssue::MainSpreadingFactorSidesLimit:
        return ListenOmissionReason::MainSpreadingFactorSidesLimit;
    case ListenSetIssue::DetectionBudgetExceeded:
        return ListenOmissionReason::DetectionBudgetExceeded;
    case ListenSetIssue::RfMismatch:
    case ListenSetIssue::BandwidthInvalid:
        return ListenOmissionReason::RfMismatch;
    case ListenSetIssue::HeaderMismatch:
        return ListenOmissionReason::HeaderMismatch;
    case ListenSetIssue::CrcMismatch:
        return ListenOmissionReason::CrcMismatch;
    case ListenSetIssue::PreambleInvalid:
        return ListenOmissionReason::PreambleInvalid;
    case ListenSetIssue::SyncWordInvalid:
        return ListenOmissionReason::SyncWordInvalid;
    default:
        return ListenOmissionReason::Capacity;
    }
}

static void addOmission(ListenSetPlan &plan, uint8_t pathId, uint8_t sf, ListenOmissionReason reason)
{
    if (plan.omissionCount >= sizeof(plan.omissions) / sizeof(plan.omissions[0]))
        return;
    ListenSetOmission &o = plan.omissions[plan.omissionCount++];
    o.pathId = pathId;
    o.spreadFactor = sf;
    o.reason = reason;
}

static RadioPath deriveSidebandPath(const RadioPath &parent, uint8_t sf)
{
    RadioPath path = parent;
    path.spreadFactor = sf;
    path.flags &= ~RADIO_PATH_FLAG_LDRO;
    if (radioPathLdroEnabled(sf, path.bandwidthKHz))
        path.flags |= RADIO_PATH_FLAG_LDRO;
    // A preset-mode parent gives its sideband the region-offered preset that actually has this
    // bandwidth and SF, for naming; custom parents keep their identity. Frequency, bandwidth,
    // sync word and coding rate stay the parent's.
    if (parent.usePreset) {
        meshtastic_Config_LoRaConfig_ModemPreset preset;
        if (radioPathPresetForBandwidthAndSf(parent.region, parent.bandwidthKHz, sf, preset))
            path.preset = preset;
    }
    return path;
}

static bool isWidePolicyPath(const RadioPath &path)
{
    const RegionInfo *region = getRegion(path.region);
    return region && region->wideLora;
}

ListenSetPlan buildListenSet(const ListenCandidate *candidates, uint8_t candidateCount, const ListenSetBuildOptions &options)
{
    ListenSetPlan plan;
    plan.revision = options.revision;
    if (!candidates)
        return plan;

    ListenCandidate ordered[2 * MAX_RADIO_PATHS]; // the table, and an automatic sideband per remaining SF
    uint8_t orderedCount = 0;
    const uint8_t maxOrdered = sizeof(ordered) / sizeof(ordered[0]);

    // Intended paths first, then explicit requests, each in configured/request order.
    for (auto kind : {ListenCandidateKind::Intended, ListenCandidateKind::Explicit}) {
        for (uint8_t i = 0; i < candidateCount; i++)
            if (candidates[i].kind == kind ||
                (kind == ListenCandidateKind::Explicit && candidates[i].kind == ListenCandidateKind::Automatic)) {
                if (orderedCount < maxOrdered) {
                    ordered[orderedCount] = candidates[i];
                    // Stable insertion by order then path id.
                    uint8_t pos = orderedCount;
                    while (pos > 0 &&
                           (ordered[pos - 1].order > ordered[pos].order ||
                            (ordered[pos - 1].order == ordered[pos].order && ordered[pos - 1].pathId > ordered[pos].pathId))) {
                        std::swap(ordered[pos - 1], ordered[pos]);
                        pos--;
                    }
                    orderedCount++;
                }
            }
    }

    bool usedId[MAX_RADIO_PATHS] = {};
    for (uint8_t i = 0; i < orderedCount; i++)
        if (ordered[i].pathId < MAX_RADIO_PATHS)
            usedId[ordered[i].pathId] = true;
    for (uint8_t id = 0; id < MAX_RADIO_PATHS; id++)
        if (options.reservedPathIds & (uint8_t)(1u << id))
            usedId[id] = true;

    // Automatic sidebands derive from intended paths, faster down to SF7, then slower fill.
    for (uint8_t ii = 0; ii < orderedCount; ii++) {
        if (ordered[ii].kind != ListenCandidateKind::Intended)
            continue;
        const uint8_t parentSf = ordered[ii].path.spreadFactor;
        const bool widePolicy = isWidePolicyPath(ordered[ii].path);
        auto addSideband = [&](uint8_t sf) {
            if (!options.autoSidebands) {
                addOmission(plan, RADIO_PATH_INVALID_ID, sf, ListenOmissionReason::AutoSidebandsDisabled);
                return;
            }
            if (widePolicy) {
                addOmission(plan, RADIO_PATH_INVALID_ID, sf, ListenOmissionReason::WideBandPolicy);
                return;
            }
            uint8_t id = RADIO_PATH_INVALID_ID;
            for (uint8_t candidateId = 0; candidateId < MAX_RADIO_PATHS; candidateId++)
                if (!usedId[candidateId]) {
                    id = candidateId;
                    break;
                }
            if (id == RADIO_PATH_INVALID_ID) {
                addOmission(plan, RADIO_PATH_INVALID_ID, sf, ListenOmissionReason::Capacity);
                return;
            }
            usedId[id] = true;
            if (orderedCount < maxOrdered) {
                ListenCandidate &c = ordered[orderedCount++];
                c.path = deriveSidebandPath(ordered[ii].path, sf);
                c.pathId = id;
                c.kind = ListenCandidateKind::Automatic;
                c.order = ordered[ii].order;
            }
        };
        for (int faster = (int)parentSf - 1; faster >= 7; faster--) {
            const uint8_t sf = (uint8_t)faster;
            if (sf >= 7 && sf <= 12)
                addSideband(sf);
        }
        const uint8_t slowerStart = parentSf + 1 > 7 ? parentSf + 1 : 7;
        for (uint8_t sf = slowerStart; sf <= 12; sf++)
            addSideband(sf);
    }

    // Take the best-placed SF that fits, then start again from the top: SF10 is refused beside SF11 and SF12, where the
    // main detector allows one side, but fits once SF9 is there to be the main detector.
    ListenSetEntry selected[LR2021_MAX_DETECTORS];
    uint8_t selectedCount = 0;
    bool taken[2 * MAX_RADIO_PATHS] = {};
    ListenOmissionReason refused[2 * MAX_RADIO_PATHS];
    std::fill(std::begin(refused), std::end(refused), ListenOmissionReason::Capacity);
    for (uint8_t i = 0; i < orderedCount && selectedCount < LR2021_MAX_DETECTORS;) {
        if (taken[i]) {
            i++;
            continue;
        }
        const ListenCandidate &c = ordered[i];
        // Selection validation always uses RX order (smallest SF on the main detector).
        RadioPath tentative[LR2021_MAX_DETECTORS];
        uint8_t at = selectedCount;
        for (uint8_t j = 0; j < selectedCount; j++)
            tentative[j] = selected[j].path;
        for (; at > 0 && tentative[at - 1].spreadFactor > c.path.spreadFactor; at--)
            tentative[at] = tentative[at - 1];
        tentative[at] = c.path;
        const ListenSetIssue issue = validateListenSet(tentative, selectedCount + 1, ListenSetOrder::Rx);
        if (issue != ListenSetIssue::None) {
            refused[i++] = omissionForIssue(issue);
            continue;
        }
        // Keep the entries sorted by SF, as the detectors are
        for (uint8_t j = selectedCount; j > at; j--)
            selected[j] = selected[j - 1];
        selected[at] = ListenSetEntry{c.pathId, 0xff, c.path};
        selectedCount++;
        taken[i] = true;
        i = 0;
    }
    for (uint8_t i = 0; i < orderedCount; i++)
        if (!taken[i])
            addOmission(plan, ordered[i].pathId, ordered[i].path.spreadFactor, refused[i]);

    plan.count = selectedCount;
    for (uint8_t i = 0; i < selectedCount; i++) {
        plan.entries[i] = selected[i];
        plan.entries[i].detector = i;
    }
    return plan;
}

bool lr2021RxContextForDetector(uint8_t detectorStatus, const PathRef *paths, uint8_t count, uint8_t radio, RxContext &out)
{
    out = RxContext{};
    if (!paths || count == 0 || count > LR2021_MAX_DETECTORS || detectorStatus == 0 ||
        (detectorStatus & (detectorStatus - 1)) != 0)
        return false;
    uint8_t detector = 0;
    for (uint8_t bits = detectorStatus; bits > 1; bits >>= 1)
        detector++;
    if (detector >= count || !paths[detector].valid())
        return false;
    out.path = paths[detector];
    out.airtimeMs = 0;
    out.radio = radio;
    out.detector = detector;
    out.flags = RX_CONTEXT_VALID;
    return true;
}

#endif
