#include "configuration.h"

#if (defined(USE_LR2021) || defined(ARCH_PORTDUINO)) && RADIOLIB_EXCLUDE_LR2021 != 1

#include "LR2021Interface.h"
#include "RadioPathService.h"
#include "error.h"
#include <cmath>
#include <cstdio>

LR2021Interface::LR2021Interface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                                 RADIOLIB_PIN_TYPE busy)
    : LR20x0Interface(hal, cs, irq, rst, busy)
{
}

bool LR2021Interface::wideLora()
{
    return true;
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
uint8_t LR2021Interface::armedReceivePaths(RadioPath *out, uint8_t maxCount) const
{
    if (!out || maxCount == 0)
        return 0;
    uint8_t count = 0;
    if (appliedValid && appliedCount > 0) {
        for (uint8_t i = 0; i < appliedCount && count < maxCount; i++) {
            RadioPath path;
            if (radioPathService.resolve(appliedPaths[i], path))
                out[count++] = path;
            else if (i == 0)
                out[count++] = getResolvedPath();
        }
    }
    if (count == 0) {
        out[0] = getResolvedPath();
        count = 1;
    }
    return count;
}

bool LR2021Interface::init()
{
    const bool ok = LR20x0Interface<LR2021Patched>::init();
    if (!ok)
        return false;
    // A single detector is already programmed and receiving from the base init. Do not run the
    // multi-detector listener path on top of it: one path needs no extra clear
    // or reprogramming commands.
    if (radioPathService.publishedPathCount() == 1) {
        const PathRef ref = radioPathService.refFor(0);
        desiredCount = appliedCount = ref.valid() ? 1 : 0;
        desiredPaths[0] = appliedPaths[0] = ref;
        desiredValid = appliedValid = ref.valid() && radioPathService.isLive(ref);
        appliedGeneration = radioPathService.generation();
        if (appliedValid)
            radioPathService.noteReceivePlacedPaths(appliedPaths, appliedCount, radioIndex);
#if RADIO_DEBUG
        LOG_INFO("LR2021 listen set: %u listening, main detector SF%u", (unsigned)appliedCount,
                 (unsigned)getResolvedPath().spreadFactor);
#endif
        return true;
    }
    if (reconfigure())
        return true;
    undoStart();    // the base init() has started receiving, and a radio whose init() fails is destroyed
    lora.standby(); // or the chip would go on receiving with nobody to read it
    return false;
}

int16_t LR2021Interface::launchTransmit(size_t numbytes)
{
    // Switching the interleaving turns the side detectors off (LR20xx DS V2.2, SetLoraModulationParams): restore them after
    if (appliedCount > 1 && needsInterleavingSwitch(numbytes))
        radioPathService.noteTxListenSetLost(*this);
    return LR20x0Interface<LR2021Patched>::launchTransmit(numbytes);
}

int16_t LR2021Interface::clearSideDetectors()
{
    // RadioLib's setSideDetector(nullptr, 0) is a no-op; send the explicit zero-list clear commands.
    int16_t state = module.SPIwriteStream(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG, nullptr, 0, true, true);
    if (state == RADIOLIB_ERR_NONE)
        state = module.SPIwriteStream(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_SYNCWORD, nullptr, 0, true, true);
    return state;
}

int16_t LR2021Interface::standbyAndClearSideDetectors()
{
    int16_t state = lora.standby(RADIOLIB_LR2021_STANDBY_RC);
    if (state != RADIOLIB_ERR_NONE)
        return state;
    return clearSideDetectors();
}

int16_t LR2021Interface::applySideDetectors(const ListenSetPlan &plan, bool &sideConfigCleared)
{
    sideConfigCleared = false;
    if (plan.count <= 1) {
        sideConfigCleared = true;
        return RADIOLIB_ERR_NONE;
    }
    int16_t state = lora.standby(RADIOLIB_LR2021_STANDBY_RC);
    if (state != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR2021 side detector standby failed: %s%d", radioLibErr, state);
        return state;
    }
    LR2021LoRaSideDetector_t cfg[LR2021_MAX_SIDE_DETECTORS] = {};
    for (uint8_t i = 1; i < plan.count; i++) {
        const RadioPath &path = plan.entries[i].path;
        auto &det = cfg[i - 1];
        det.sf = path.spreadFactor;
        det.ldro = (path.flags & RADIO_PATH_FLAG_LDRO) != 0;
        det.invertIQ = (path.flags & RADIO_PATH_FLAG_INVERT_IQ) != 0;
        det.syncWord = (uint8_t)path.syncWord;
    }
    state = lora.setSideDetector(cfg, plan.count - 1);
    if (state != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR2021 side detector program failed: %s%d", radioLibErr, state);
        const int16_t clearState = clearSideDetectors();
        sideConfigCleared = clearState == RADIOLIB_ERR_NONE;
        if (!sideConfigCleared)
            LOG_ERROR("LR2021 side detector clear after failed program failed: %s%d", radioLibErr, clearState);
    } else {
        sideConfigCleared = true;
    }
    return state;
}

void LR2021Interface::logListenSet(const ListenSetPlan &plan)
{
    if (plan.count <= 1)
        return;
    char sides[32] = {};
    size_t len = 0;
    unsigned leadSf = 0; // stays 0 if the lead path could not be placed
    for (uint8_t i = 0; i < plan.count; i++) {
        if (plan.entries[i].pathId == 0)
            leadSf = plan.entries[i].path.spreadFactor;
        if (i == 0)
            continue;
        const int n =
            snprintf(sides + len, sizeof(sides) - len, "%sSF%u", i > 1 ? " " : "", (unsigned)plan.entries[i].path.spreadFactor);
        if (n <= 0 || (size_t)n >= sizeof(sides) - len)
            break;
        len += (size_t)n;
    }
    LOG_INFO("LR2021 listen set: lead SF%u, main detector SF%u, side detectors %s", leadSf,
             (unsigned)plan.entries[0].path.spreadFactor, sides);
}

void LR2021Interface::buildPublishedListenSet(ListenSetPlan &plan, PathRef *refs, uint8_t &publishedCount) const
{
    RadioPath paths[MAX_RADIO_PATHS];
    publishedCount = radioPathService.copyPublishedPaths(paths, refs, MAX_RADIO_PATHS);
    if (publishedCount == 0) {
        plan = ListenSetPlan{};
        return;
    }
    ListenCandidate candidates[MAX_RADIO_PATHS];
    uint8_t candidateCount = 0;
    const PathRef home = radioPathService.homePath(radioIndex);
    for (uint8_t i = 0; i < publishedCount; i++) {
        if (radioPathService.radioForPath(refs[i]) != radioIndex)
            continue;
        if (i != 0 && radioPathService.pathTransmitOnly(refs[i]))
            continue;
#if MESHTASTIC_EXCLUDE_RADIO_PATHS_BEACON_RX
        if (i != 0 && radioPathService.pathRole(refs[i]) == RadioPathRole::BeaconTarget)
            continue;
#endif
        candidates[candidateCount].path = paths[i];
        candidates[candidateCount].pathId = i;
        candidates[candidateCount].kind = refs[i] == home ? ListenCandidateKind::Lead : ListenCandidateKind::Explicit;
        candidates[candidateCount].order = i;
        candidateCount++;
    }
    ListenSetBuildOptions options;
    options.autoSidebands = false;
    options.revision = radioPathService.generation();
    plan = buildListenSet(candidates, candidateCount, options);
}

void LR2021Interface::clearAppliedMap(bool updateReceiveMask)
{
    for (uint8_t i = 0; i < LR2021_MAX_DETECTORS; i++)
        appliedPaths[i] = PathRef{};
    appliedCount = 0;
    appliedValid = false;
    appliedGeneration = radioPathService.generation();
    if (updateReceiveMask)
        radioPathService.noteReceivePlacedPaths(nullptr, 0, radioIndex);
}

void LR2021Interface::setAppliedSingle(const PathRef &ref, bool armed, bool updateReceiveMask)
{
    for (uint8_t i = 0; i < LR2021_MAX_DETECTORS; i++)
        appliedPaths[i] = PathRef{};
    const bool known = ref.valid() && radioPathService.isLive(ref);
    if (known) {
        appliedPaths[0] = ref;
        appliedCount = 1;
    } else {
        appliedCount = 0;
    }
    appliedValid = armed && known;
    appliedGeneration = radioPathService.generation();
    if (!updateReceiveMask)
        return;
    if (appliedValid)
        radioPathService.noteReceivePlacedPaths(appliedPaths, appliedCount, radioIndex);
    else
        radioPathService.noteReceivePlacedPaths(nullptr, 0, radioIndex);
}

void LR2021Interface::setAppliedPlan(const ListenSetPlan &plan, const PathRef *refs, bool armed, bool updateDesired)
{
    PathRef mapped[LR2021_MAX_DETECTORS] = {};
    bool allKnown = plan.count > 0;
    for (uint8_t i = 0; i < plan.count && i < LR2021_MAX_DETECTORS; i++) {
        const uint8_t id = plan.entries[i].pathId;
        if (id < MAX_RADIO_PATHS && refs[id].valid() && radioPathService.isLive(refs[id]))
            mapped[i] = refs[id];
        else
            allKnown = false;
    }
    if (updateDesired) {
        for (uint8_t i = 0; i < LR2021_MAX_DETECTORS; i++)
            desiredPaths[i] = PathRef{};
        for (uint8_t i = 0; i < plan.count && i < LR2021_MAX_DETECTORS; i++)
            desiredPaths[i] = mapped[i];
        desiredCount = plan.count;
        desiredValid = allKnown;
    }
    for (uint8_t i = 0; i < LR2021_MAX_DETECTORS; i++)
        appliedPaths[i] = PathRef{};
    for (uint8_t i = 0; i < plan.count && i < LR2021_MAX_DETECTORS; i++)
        appliedPaths[i] = mapped[i];
    appliedCount = plan.count;
    appliedValid = armed && allKnown;
    appliedGeneration = radioPathService.generation();
    if (appliedValid)
        radioPathService.noteReceivePlacedPaths(appliedPaths, appliedCount, radioIndex);
    else
        radioPathService.noteReceivePlacedPaths(nullptr, 0, radioIndex);
}

bool LR2021Interface::reconfigure()
{
    // Program parameters, side detectors and the applied detector map under one radio sequence; arm RX only after map
    // publication.
    RadioSequence seq(this);
    recoveryArmed = false;
    if (hasPendingPathOverride()) {
        // Explicit target path (TX/beacon): single PHY only. Only clear sides explicitly when a
        // multi-detector set could be programmed; modulation programming already disables sides.
        if (appliedCount > 1 || desiredCount > 1) {
            int16_t clearState = standbyAndClearSideDetectors();
            if (clearState != RADIOLIB_ERR_NONE) {
                LOG_ERROR("LR2021 side detector clear failed: %s%d", radioLibErr, clearState);
                appliedValid = false;
                return false;
            }
        }
        deferReconfigureStartReceive = true;
        const bool ok = LR20x0Interface<LR2021Patched>::reconfigure();
        if (!ok) {
            LOG_ERROR("LR2021 target path reconfig failed");
            clearAppliedMap(false);
            return false;
        }
        const PathRef ref = pendingPathRefOverride();
        if (!armReceive()) {
            LOG_ERROR("LR2021 target path arm failed");
            setAppliedSingle(ref, false, false);
            return false;
        }
        if (recoveryArmedReceive())
            return false;
        setAppliedSingle(ref, true, false);
        return true;
    }

    ListenSetPlan plan;
    PathRef refs[MAX_RADIO_PATHS];
    uint8_t count = 0;
    buildPublishedListenSet(plan, refs, count);
    if (count == 0) {
        int16_t clearState = standbyAndClearSideDetectors();
        if (clearState != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR2021 side detector clear failed: %s%d", radioLibErr, clearState);
            clearAppliedMap();
            return false;
        }
        deferReconfigureStartReceive = true;
        const bool ok = LR20x0Interface<LR2021Patched>::reconfigure();
        if (!ok)
            LOG_ERROR("LR2021 empty listen-set reconfig failed");
        clearAppliedMap();
        const bool armed = armReceive();
        if (!armed)
            LOG_ERROR("LR2021 empty listen-set arm failed");
        return ok && armed;
    }
    if (plan.count == 0) {
        LOG_ERROR("LR2021 listen set empty");
        return false;
    }

    const ListenSetEntry &main = plan.entries[0];
    if (main.pathId >= count || !refs[main.pathId].valid()) {
        LOG_ERROR("LR2021 listen set has no main detector");
        return false;
    }

    if (plan.count > 1 || appliedCount > 1 || desiredCount > 1) {
        int16_t clearState = standbyAndClearSideDetectors();
        if (clearState != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR2021 side detector clear failed: %s%d", radioLibErr, clearState);
            appliedValid = false;
            radioPathService.noteReceivePlacedPaths(nullptr, 0, radioIndex);
            return false;
        }
    }
    setPendingPathOverride(main.path, refs[main.pathId]);
    deferReconfigureStartReceive = true;
    const bool ok = LR20x0Interface<LR2021Patched>::reconfigure();
    if (!ok) {
        LOG_ERROR("LR2021 listen-set reconfig failed");
        clearAppliedMap();
        return false;
    }
    if (plan.count > 1) {
        bool sideConfigCleared = false;
        const int16_t sideState = applySideDetectors(plan, sideConfigCleared);
        if (sideState != RADIOLIB_ERR_NONE) {
            const bool armed = armReceive();
            if (recoveryArmedReceive())
                return false;
            if (sideConfigCleared && armed)
                setAppliedSingle(refs[main.pathId], true);
            else if (sideConfigCleared)
                setAppliedSingle(refs[main.pathId], false);
            else
                clearAppliedMap();
            return false;
        }
    }

    if (!armReceive()) {
        LOG_ERROR("LR2021 listen-set arm failed");
        setAppliedPlan(plan, refs, false, true);
        return false;
    }
    if (recoveryArmedReceive())
        return true;
    setAppliedPlan(plan, refs, true, true);
    logListenSet(plan);
    return true;
}

bool LR2021Interface::recoverChipStateLoss()
{
    recoveryArmed = false;
    const bool txAttempt = radioPathService.txAttemptActive(*this);
    if (!LR20x0Interface<LR2021Patched>::fullBegin(getFreq())) {
        if (txAttempt) {
            clearAppliedMap(false);
            if (!radioPathService.singlePath())
                radioPathService.noteTxListenSetLost(*this);
        } else {
            clearAppliedMap();
        }
        return false;
    }
    if (txAttempt) {
        setAppliedSingle(appliedPath, false, false);
        if (!radioPathService.singlePath())
            radioPathService.noteTxListenSetLost(*this);
        return true;
    }
    const PathRef mainRef = appliedPath;
    // Not singlePath(): a recovery that lost the side detectors also reads as one path, with the main one on another SF
    if (radioPathService.publishedPathCount() <= 1) {
        const PathRef ref = radioPathService.refFor(0);
        if (ref.valid() && radioPathService.isLive(ref))
            setAppliedSingle(ref, true);
        else
            clearAppliedMap();
        return true;
    }
    setAppliedSingle(mainRef, false);

    ListenSetPlan plan;
    PathRef refs[MAX_RADIO_PATHS];
    uint8_t count = 0;
    buildPublishedListenSet(plan, refs, count);
    if (plan.count == 0 || plan.entries[0].pathId >= count || !refs[plan.entries[0].pathId].valid()) {
        LOG_ERROR("LR2021 listen set unavailable during recovery");
        return false;
    }
    const ListenSetEntry &main = plan.entries[0];
    const PathRef mainPlannedRef = refs[main.pathId];
    if (appliedPath != mainPlannedRef) {
        setPendingPathOverride(main.path, mainPlannedRef);
        deferReconfigureStartReceive = true;
        if (!LR20x0Interface<LR2021Patched>::reconfigure()) {
            LOG_ERROR("LR2021 recovery main path program failed");
            clearAppliedMap();
            return false;
        }
        setAppliedSingle(mainPlannedRef, false);
    }
    if (plan.count > 1) {
        bool sideConfigCleared = false;
        const int16_t sideState = applySideDetectors(plan, sideConfigCleared);
        if (sideState != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR2021 recovery listen-set program failed");
            if (sideConfigCleared)
                setAppliedSingle(mainPlannedRef, false);
            else
                clearAppliedMap();
            return false;
        }
    }
    if (!armReceive()) {
        LOG_ERROR("LR2021 recovery RX arm failed");
        setAppliedPlan(plan, refs, false, true);
        return false;
    }
    setAppliedPlan(plan, refs, true, true);
    logListenSet(plan);
    recoveryArmed = true;
    return true;
}

bool LR2021Interface::recoveryArmedReceive() const
{
    return recoveryArmed;
}

PathRef LR2021Interface::appliedPathForDetector(uint8_t detector) const
{
    if (!appliedValid || detector >= appliedCount)
        return PathRef{};
    return appliedPaths[detector];
}

bool LR2021Interface::readRxDetector(uint8_t &detector) const
{
    detector = 0xff;
    if (!appliedValid || appliedCount == 0)
        return false;
    if (appliedCount == 1) {
        detector = 0; // the side detectors are off, so there is nothing to ask the chip
        return true;
    }
    uint8_t cr = 0;
    bool crc = false;
    int16_t state =
        const_cast<LR2021Patched &>(lora).getLoRaPacketStatus(&cr, &crc, nullptr, nullptr, nullptr, nullptr, &detector);
    return state == RADIOLIB_ERR_NONE && detector != 0xff;
}

#endif

#endif
