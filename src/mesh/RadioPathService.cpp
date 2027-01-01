#include "configuration.h"
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
#include "BeaconTargetResolver.h"
#include "Channels.h"
#include "DisplayFormatters.h"
#include "MeshTypes.h"
#include "NodeDB.h"
#include "RadioInterface.h"
#include "RadioListenSet.h"
#include "RadioPathService.h"
#include "Router.h"
#include "Throttle.h"
#include "TransparentPaths.h"
#include "UptimeClock.h"
#include "concurrency/LockGuard.h"
#include "configuration.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <pb_encode.h>

RadioPathService radioPathService;

void RadioPathService::reset()
{
    {
        concurrency::LockGuard guard(&lock);
        for (auto &entry : entries)
            entry = Entry{};
        pathCount = 0;
        for (auto &ref : beaconTargets)
            ref = PathRef{};
        for (auto &channel : pathChannels)
            channel = RADIO_PATH_CHANNEL_INVALID;
        appliedBeacon = BeaconSnapshot{};
        appliedBeaconValid = false;
        resetPlacementLocked();
        clientPaths.reset();
        clientPathsPublished = false;
        appliedTransmitOnly = 0;
        remoteDetectors = 0;
        singlePathCache.store(true, std::memory_order_relaxed);
        // Serials stay monotonic across reset so an old reference cannot alias a fresh path.
    }
    channels.clearPathTable();
}

RadioPathService::Entry *RadioPathService::findLocked(PathRef ref)
{
    if (!ref.valid() || ref.id >= MAX_RADIO_PATHS)
        return nullptr;
    Entry &entry = entries[ref.id];
    if (!entry.valid || entry.generation != ref.generation)
        return nullptr;
    return &entry;
}

const RadioPathService::Entry *RadioPathService::findLocked(PathRef ref) const
{
    if (!ref.valid() || ref.id >= MAX_RADIO_PATHS)
        return nullptr;
    const Entry &entry = entries[ref.id];
    if (!entry.valid || entry.generation != ref.generation)
        return nullptr;
    return &entry;
}

bool RadioPathService::retainLocked(PathRef ref)
{
    Entry *entry = findLocked(ref);
    if (!entry || entry->refs == UINT16_MAX)
        return false;
    entry->refs++;
    return true;
}

bool RadioPathService::releaseLocked(PathRef ref)
{
    Entry *entry = findLocked(ref);
    if (!entry || entry->refs == 0)
        return false;
    entry->refs--;
    return true;
}

bool RadioPathService::isPinnedLocked() const
{
    for (const auto &entry : entries)
        if (entry.valid && entry.refs)
            return true;
    return false;
}

void RadioPathService::resetPlacementLocked()
{
    for (uint8_t i = 0; i < MESHTASTIC_MAX_RADIOS; i++) {
        receivePlacedMasks[i] = 0;
        homePaths[i] = i == 0 ? 0 : RADIO_PATH_INVALID_ID;
    }
}

uint8_t RadioPathService::receivePlacedLocked() const
{
    uint8_t mask = 0;
    for (uint8_t placed : receivePlacedMasks)
        mask |= placed;
    return mask;
}

void RadioPathService::updateSinglePathCacheLocked()
{
    uint8_t selectable = 0;
    for (uint8_t i = 0; i < pathCount; i++) {
        bool canReceive = entries[i].role != RadioPathRole::BeaconTarget;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS_BEACON_RX)
        canReceive = canReceive || (receivePlacedLocked() & (uint8_t)(1u << i));
#endif
        if (entries[i].valid && canReceive)
            selectable++;
    }
    singlePathCache.store(selectable <= 1, std::memory_order_relaxed);
}

bool RadioPathService::publish(const RadioPath *paths, uint8_t count)
{
    if (!paths || count > MAX_RADIO_PATHS)
        return false;
    concurrency::LockGuard guard(&lock);
    return publishLocked(paths, count);
}

bool RadioPathService::publishLocked(const RadioPath *paths, uint8_t count)
{
    if (isPinnedLocked() || commitSerial == UINT32_MAX)
        return false;
    commitSerial++;
    for (auto &entry : entries)
        entry = Entry{};
    for (uint8_t i = 0; i < count; i++) {
        entries[i].path = paths[i];
        entries[i].generation = commitSerial;
        entries[i].valid = true;
        entries[i].role = i == 0 ? RadioPathRole::Lead : RadioPathRole::Derived;
    }
    pathCount = count;
    resetPlacementLocked();
    updateSinglePathCacheLocked();
    return true;
}

void RadioPathService::captureBeaconSnapshot()
{
    BeaconSnapshot snap;
    const bool enabled = moduleConfig.has_mesh_beacon;
    snap.enabled = enabled;
    if (enabled) {
        snap.count = moduleConfig.mesh_beacon.broadcast_targets_count > 4 ? 4 : moduleConfig.mesh_beacon.broadcast_targets_count;
        for (uint8_t i = 0; i < snap.count; i++) {
            const auto &bt = moduleConfig.mesh_beacon.broadcast_targets[i];
            snap.targets[i].has_preset = bt.has_preset;
            snap.targets[i].preset = bt.preset;
            snap.targets[i].region = bt.region;
            snap.targets[i].has_channel_index = bt.has_channel_index;
            snap.targets[i].channel_index = bt.channel_index;
            snap.targets[i].has_frequency_slot = bt.has_frequency_slot;
            snap.targets[i].frequency_slot = bt.frequency_slot;
        }
    }
    appliedBeacon = snap;
    appliedBeaconValid = true;
}

bool RadioPathService::beaconPathsChanged() const
{
    concurrency::LockGuard guard(&lock);
    if (!appliedBeaconValid)
        return true;
    const bool enabled = moduleConfig.has_mesh_beacon;
    if (appliedBeacon.enabled != enabled)
        return true;
    if (!enabled)
        return false;
    const uint8_t count =
        moduleConfig.mesh_beacon.broadcast_targets_count > 4 ? 4 : moduleConfig.mesh_beacon.broadcast_targets_count;
    if (appliedBeacon.count != count)
        return true;
    for (uint8_t i = 0; i < count; i++) {
        const auto &bt = moduleConfig.mesh_beacon.broadcast_targets[i];
        const auto &old = appliedBeacon.targets[i];
        if (old.has_preset != bt.has_preset || old.preset != bt.preset || old.region != bt.region ||
            old.has_channel_index != bt.has_channel_index || old.channel_index != bt.channel_index ||
            old.has_frequency_slot != bt.has_frequency_slot || old.frequency_slot != bt.frequency_slot)
            return true;
    }
    return false;
}

uint32_t RadioPathService::generation() const
{
    concurrency::LockGuard guard(&lock);
    return commitSerial;
}

uint32_t RadioPathService::channelRevision() const
{
    concurrency::LockGuard guard(&lock);
    return commitSerial;
}

uint8_t RadioPathService::publishedPathCount() const
{
    concurrency::LockGuard guard(&lock);
    return pathCount;
}

bool RadioPathService::singlePath() const
{
    return singlePathCache.load(std::memory_order_relaxed);
}

void RadioPathService::setCommitSerialForTest(uint32_t serial)
{
    concurrency::LockGuard guard(&lock);
    commitSerial = serial;
}

PathRef RadioPathService::refFor(uint8_t id) const
{
    concurrency::LockGuard guard(&lock);
    if (id >= MAX_RADIO_PATHS || !entries[id].valid)
        return PathRef{};
    return PathRef{entries[id].generation, id};
}

static bool sameBeaconPhy(const RadioPath &a, const RadioPath &b)
{
    return a.region == b.region && a.slot == b.slot && a.preset == b.preset && a.usePreset == b.usePreset &&
           a.spreadFactor == b.spreadFactor && a.codingRate == b.codingRate && a.syncWord == b.syncWord &&
           a.preambleLength == b.preambleLength && a.flags == b.flags && std::fabs(a.frequencyMHz - b.frequencyMHz) < 1e-4f &&
           std::fabs(a.bandwidthKHz - b.bandwidthKHz) < 1e-4f && a.power == b.power;
}

struct BuiltRadioPaths {
    RadioPath paths[MAX_RADIO_PATHS];
    int8_t parentIds[MAX_RADIO_PATHS];
    uint8_t pathChannels[MAX_RADIO_PATHS] = {};
    uint8_t channelMasks[MAX_NUM_CHANNELS] = {};
    uint8_t targetIds[4] = {RADIO_PATH_INVALID_ID, RADIO_PATH_INVALID_ID, RADIO_PATH_INVALID_ID, RADIO_PATH_INVALID_ID};
    bool offDefaultSlots[MAX_RADIO_PATHS] = {};
    uint8_t count = 0;
};

static bool buildRadioPaths(RadioPathRebuildMode mode, BuiltRadioPaths &out, bool logOmissions)
{
    RadioPathResolveOptions options;
    options.licensed = devicestate.owner.is_licensed;
#ifdef REGULATORY_LORA_REGIONCODE
    options.regulatoryPin = REGULATORY_LORA_REGIONCODE;
#endif

    for (auto &parent : out.parentIds)
        parent = -1;
    out.pathChannels[0] = channels.getNumChannels() ? channels.getPrimaryIndex() : 0;

    const char *rawPrimary = channels.getNumChannels() ? channels.getByIndex(channels.getPrimaryIndex()).settings.name : "";
    RadioPathResolution res;
    RadioPathResolveOptions ownOptions = options;
    ownOptions.ownSettings = true;
    if (!resolveRadioPath(config.lora, rawPrimary, ownOptions, true, res)) {
        LOG_WARN("Radio paths: no lead path");
        return false;
    }
    out.paths[out.count++] = res.path;
    const RadioPath lead = res.path;
    for (uint8_t ch = 0; ch < channels.getNumChannels() && ch < MAX_NUM_CHANNELS; ch++) {
        const meshtastic_Channel &c = channels.getByIndex((ChannelIndex)ch);
        if (c.has_settings && c.role != meshtastic_Channel_Role_DISABLED)
            out.channelMasks[ch] |= 1u; // every enabled configured channel defaults to the lead path
    }

    // A client's paths replace the device's own beacon targets and sidebands: the client runs the mesh
    if (radioPathService.appendClientPaths(lead, out.paths, out.count)) {
        for (uint8_t i = 1; i < out.count; i++)
            out.pathChannels[i] = RADIO_PATH_CHANNEL_INVALID;
        return true;
    }

    const RegionInfo *leadRegion = getRegion(lead.region);
    const uint32_t homeSlot = radioPathResolveFrequencySlot(config.lora, rawPrimary, leadRegion);

    if (mode != RadioPathRebuildMode::LeadOnly && moduleConfig.has_mesh_beacon) {
        const auto &bcfg = moduleConfig.mesh_beacon;
        const uint8_t targetCount = std::min<pb_size_t>(bcfg.broadcast_targets_count, RADIO_PATH_VISITS);
        if (targetCount == 0)
            out.targetIds[0] = 0; // empty target list beacons on the lead path
        for (uint8_t ti = 0; ti < targetCount; ti++) {
            const auto &bt = bcfg.broadcast_targets[ti];
            const BeaconTargetResolution resolved = resolveBeaconTarget(config.lora, channels, homeSlot, &bt);
            if (resolved.skip != BeaconTargetSkip::None)
                continue;
            const BeaconTarget &tgt = resolved.target;
            if (tgt.homeRadio && tgt.slot == homeSlot) {
                // Same running radio and slot: use path 0, which carries the running frequency (including override).
                out.targetIds[ti] = 0;
                out.channelMasks[tgt.channelIndex] |= 1u;
                continue;
            }
            meshtastic_Config_LoRaConfig probe = config.lora;
            probe.use_preset = tgt.usePreset;
            probe.modem_preset = tgt.preset;
            probe.region = tgt.region;
            probe.override_frequency = 0;
            probe.channel_num = tgt.channelNum;
            if (!resolveRadioPath(probe, tgt.channelName, options, true, res))
                continue;
            uint8_t existing = RADIO_PATH_INVALID_ID;
            for (uint8_t i = 0; i < out.count; i++)
                if (sameBeaconPhy(out.paths[i], res.path)) {
                    existing = i;
                    break;
                }
            if (existing != RADIO_PATH_INVALID_ID) {
                out.targetIds[ti] = existing;
                out.channelMasks[tgt.channelIndex] |= (uint8_t)(1u << existing);
                continue;
            }
            if (out.count >= MAX_RADIO_PATHS) {
                LOG_WARN("Radio paths: no row for beacon target %u", (unsigned)ti);
                continue; // a later target may still share a row
            }
            out.targetIds[ti] = out.count;
            out.pathChannels[out.count] = tgt.channelIndex;
            out.channelMasks[tgt.channelIndex] |= (uint8_t)(1u << out.count);
            out.paths[out.count++] = res.path;
        }
    }

#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    // Automatic side detectors require a detected LR2021; never put a single-PHY SX126x/SX12xx into multipath.
    if (mode == RadioPathRebuildMode::Full && radioPathService.hearsSeveralSfs() && out.count < MAX_RADIO_PATHS && leadRegion &&
        !leadRegion->wideLora) {
        const uint8_t baseCount = out.count;
        ListenCandidate candidates[MAX_RADIO_PATHS];
        uint8_t candidateCount = 0;
        uint8_t reservedIds = 0;
        for (uint8_t i = 0; i < baseCount; i++) {
#if MESHTASTIC_EXCLUDE_RADIO_PATHS_BEACON_RX
            if (i != 0) {
                reservedIds |= (uint8_t)(1u << i);
                continue;
            }
#endif
            candidates[candidateCount].path = out.paths[i];
            candidates[candidateCount].pathId = i;
            candidates[candidateCount].kind = i == 0 ? ListenCandidateKind::Lead : ListenCandidateKind::Explicit;
            candidates[candidateCount].order = i;
            candidateCount++;
        }
        ListenSetBuildOptions listenOptions;
        listenOptions.autoSidebands = true;
        listenOptions.reservedPathIds = reservedIds;
        const ListenSetPlan plan = buildListenSet(candidates, candidateCount, listenOptions);
        if (logOmissions) {
            for (uint8_t o = 0; o < plan.omissionCount; o++) {
                const ListenSetOmission &omitted = plan.omissions[o];
                LOG_INFO("Sideband omitted path %u SF%u reason %u", (unsigned)omitted.pathId, (unsigned)omitted.spreadFactor,
                         (unsigned)omitted.reason);
            }
        }
        for (uint8_t e = 0; e < plan.count && out.count < MAX_RADIO_PATHS; e++) {
            const ListenSetEntry &entry = plan.entries[e];
            if (entry.pathId < baseCount)
                continue; // existing lead and target paths stay authoritative
            out.parentIds[out.count] = 0;
            out.pathChannels[out.count] = RADIO_PATH_CHANNEL_INVALID; // no members unless a matching channel claims it
            out.paths[out.count++] = entry.path;
        }
    }
#endif

    // Automatic sidebands do not inherit parent masks. A channel explicitly named for the preset
    // matching a sideband's bandwidth/SF belongs to that sideband only; blank/ordinary
    // named channels stay on path 0. The slot match only marks an off-default-slot join.
    radioPathAssignSidebandChannels(out.paths, out.parentIds, out.count, out.channelMasks, out.pathChannels, channels,
                                    out.offDefaultSlots);
    return true;
}

#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
static void logOffDefaultSidebandChannels(const BuiltRadioPaths &built)
{
    for (uint8_t i = 1; i < built.count; i++) {
        if (!built.offDefaultSlots[i] || built.pathChannels[i] == RADIO_PATH_CHANNEL_INVALID ||
            built.pathChannels[i] >= channels.getNumChannels())
            continue;
        const RadioPath &path = built.paths[i];
        meshtastic_Config_LoRaConfig_ModemPreset preset;
        if (!radioPathPresetForBandwidthAndSf(path.region, path.bandwidthKHz, path.spreadFactor, preset))
            continue;
        const uint32_t defaultSlot = radioPathPresetDefaultSlot(path.region, preset);
        if (!defaultSlot)
            continue;
        const char *name = channels.getByIndex(built.pathChannels[i]).settings.name;
        const uint32_t slot = radioPathSlotNumber(path);
        if (slot)
            LOG_INFO("Sideband channel %s is on slot %u, not its default slot %u (SF%u)", name, (unsigned)slot,
                     (unsigned)defaultSlot, (unsigned)path.spreadFactor);
        else
            LOG_INFO("Sideband channel %s is on a custom frequency %.3f MHz, not its default slot %u (SF%u)", name,
                     (double)path.frequencyMHz, (unsigned)defaultSlot, (unsigned)path.spreadFactor);
    }
}
#endif

void RadioPathService::setClientPaths(const RadioPath *paths, uint8_t count, uint8_t transmitOnly)
{
    std::unique_ptr<ClientPaths> next;
    if (paths && count && count <= MAX_RADIO_PATHS) {
        next.reset(new ClientPaths());
        std::copy(paths, paths + count, next->paths);
        next->count = count;
        next->transmitOnly = transmitOnly;
    }
    concurrency::LockGuard guard(&lock);
    clientPaths.swap(next);
}

bool RadioPathService::appendClientPaths(const RadioPath &lead, RadioPath *paths, uint8_t &count) const
{
    concurrency::LockGuard guard(&lock);
    if (!clientPaths || !sameBeaconPhy(clientPaths->paths[0], lead))
        return false;
    for (uint8_t i = 1; i < clientPaths->count; i++)
        paths[count++] = clientPaths->paths[i];
    return true;
}

bool RadioPathService::clientPathsApply() const
{
    concurrency::LockGuard guard(&lock);
    return clientPaths && clientPathsPublished;
}

bool RadioPathService::pathTransmitOnly(PathRef ref) const
{
    concurrency::LockGuard guard(&lock);
    return findLocked(ref) && (appliedTransmitOnly & (uint8_t)(1u << ref.id));
}

bool RadioPathService::hearsSeveralSfs() const
{
    return radioType == LR2021_RADIO || remoteDetectors > 1;
}

bool RadioPathService::settingsMatchTable() const
{
    BuiltRadioPaths built;
    if (!buildRadioPaths(RadioPathRebuildMode::Full, built, false))
        return false;
    {
        concurrency::LockGuard guard(&lock);
        const bool client = clientPaths && sameBeaconPhy(clientPaths->paths[0], built.paths[0]);
        if (client != clientPathsPublished || (client && clientPaths->transmitOnly != appliedTransmitOnly))
            return false;
    }
    // With one path every channel is on it, so only its settings count
    if (built.count > 1)
        for (uint8_t ch = 0; ch < channels.getNumChannels() && ch < MAX_NUM_CHANNELS; ch++)
            if (built.channelMasks[ch] && built.channelMasks[ch] != channels.pathMaskFor(ch))
                return false;
    concurrency::LockGuard guard(&lock);
    if (built.count != pathCount)
        return false;
    for (uint8_t i = 0; i < built.count; i++) {
        const RadioPath &live = entries[i].path, &next = built.paths[i];
        const RadioPathRole role =
            i == 0 ? RadioPathRole::Lead : (built.parentIds[i] >= 0 ? RadioPathRole::Derived : RadioPathRole::BeaconTarget);
        if (!entries[i].valid || entries[i].role != role || !sameBeaconPhy(live, next) || live.rxGain != next.rxGain ||
            live.fem != next.fem || live.nominalPower != next.nominalPower ||
            live.frequencyOffsetMHz != next.frequencyOffsetMHz || (i && pathChannels[i] != built.pathChannels[i]))
            return false;
    }
    for (uint8_t i = 0; i < RADIO_PATH_VISITS; i++) {
        const uint8_t liveId = beaconTargets[i].valid() ? beaconTargets[i].id : RADIO_PATH_INVALID_ID;
        if (liveId != built.targetIds[i])
            return false;
    }
    return true;
}

bool RadioPathService::refreshChannels()
{
    BuiltRadioPaths built;
    if (!buildRadioPaths(RadioPathRebuildMode::Full, built, false))
        return true;
    const bool changed = channels.applyPathTable(built.paths, built.count, built.channelMasks, channelRevision());
    concurrency::LockGuard guard(&lock);
    pathChannels[0] = built.pathChannels[0]; // the primary may have moved to another slot
    return changed;
}

bool RadioPathService::rebuildFromSettings(RadioPathRebuildMode mode)
{
    BuiltRadioPaths built;
    if (!buildRadioPaths(mode, built, true))
        return false;

    {
        // Entries, roles and own channels in one step, so no reader sees new paths with the old meaning
        concurrency::LockGuard guard(&lock);
        if (built.count > MAX_RADIO_PATHS || !publishLocked(built.paths, built.count)) {
            LOG_WARN("Path rebuild refused: busy");
            return false;
        }
        for (uint8_t i = 0; i < MAX_RADIO_PATHS; i++)
            pathChannels[i] = i < built.count ? built.pathChannels[i] : RADIO_PATH_CHANNEL_INVALID;
        for (uint8_t i = 0; i < MAX_RADIO_PATHS; i++) {
            if (i >= built.count) {
                entries[i].role = RadioPathRole::BeaconTarget;
                entries[i].sidebandOffDefaultSlot = false;
                continue;
            }
            entries[i].role =
                i == 0 ? RadioPathRole::Lead : (built.parentIds[i] >= 0 ? RadioPathRole::Derived : RadioPathRole::BeaconTarget);
            entries[i].sidebandOffDefaultSlot = built.offDefaultSlots[i];
        }
        for (uint8_t i = 0; i < 4; i++)
            beaconTargets[i] = built.targetIds[i] == RADIO_PATH_INVALID_ID
                                   ? PathRef{}
                                   : PathRef{entries[built.targetIds[i]].generation, built.targetIds[i]};
        clientPathsPublished = clientPaths && sameBeaconPhy(clientPaths->paths[0], built.paths[0]);
        appliedTransmitOnly = clientPathsPublished ? clientPaths->transmitOnly : 0;
        updateSinglePathCacheLocked();
        captureBeaconSnapshot();
    }
    channels.applyPathTable(built.paths, built.count, built.channelMasks, channelRevision());
#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    logOffDefaultSidebandChannels(built);
#endif
    return true;
}

bool RadioPathService::pathSidebandOffDefaultSlot(PathRef ref) const
{
    concurrency::LockGuard guard(&lock);
    const Entry *entry = findLocked(ref);
    return entry && entry->sidebandOffDefaultSlot;
}

uint8_t RadioPathService::automaticSidebandPresets(AutoSidebandPreset *out, uint8_t maxCount) const
{
#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    if (!out || maxCount == 0 || !hearsSeveralSfs())
        return 0;
    BuiltRadioPaths built;
    if (!buildRadioPaths(RadioPathRebuildMode::Full, built, false))
        return 0;
    const uint8_t leadSf = built.paths[0].spreadFactor;
    struct PresetChoice {
        const char *name;
        uint8_t spreadFactor;
    };
    PresetChoice choices[MAX_RADIO_PATHS];
    uint8_t choiceCount = 0;
    for (uint8_t i = 1; i < built.count && choiceCount < MAX_RADIO_PATHS; i++) {
        if (built.parentIds[i] < 0)
            continue;
        const char *name = radioPathSidebandChannelName(built.paths[i]);
        if (!name || !*name)
            continue;
        bool duplicate = false;
        for (uint8_t j = 0; j < choiceCount; j++)
            if (strcmp(choices[j].name, name) == 0) {
                duplicate = true;
                break;
            }
        if (!duplicate)
            choices[choiceCount++] = {name, built.paths[i].spreadFactor};
    }
    auto distance = [leadSf](uint8_t sf) { return sf > leadSf ? sf - leadSf : leadSf - sf; };
    std::stable_sort(choices, choices + choiceCount, [&](const PresetChoice &a, const PresetChoice &b) {
        const int da = distance(a.spreadFactor);
        const int db = distance(b.spreadFactor);
        return da != db ? da < db : a.spreadFactor < b.spreadFactor;
    });
    uint8_t n = 0;
    for (uint8_t i = 0; i < choiceCount && n < maxCount; i++) {
        out[n] = AutoSidebandPreset{};
        strncpy(out[n].name, choices[i].name, sizeof(out[n].name) - 1);
        out[n].spreadFactor = choices[i].spreadFactor;
        n++;
    }
    return n;
#else
    (void)out;
    (void)maxCount;
    return 0;
#endif
}

void RadioPathService::noteReceivePlacedPaths(const PathRef *refs, uint8_t count, uint8_t radio)
{
    if (radio >= MESHTASTIC_MAX_RADIOS)
        return;
    concurrency::LockGuard guard(&lock);
    uint8_t &receivePlacedMask = receivePlacedMasks[radio];
    receivePlacedMask = 0;
    if (refs)
        for (uint8_t i = 0; i < count && i < MAX_RADIO_PATHS; i++) {
            const Entry *entry = refs[i].valid() && refs[i].id < MAX_RADIO_PATHS ? findLocked(refs[i]) : nullptr;
#if MESHTASTIC_EXCLUDE_RADIO_PATHS_BEACON_RX
            if (entry && entry->role == RadioPathRole::BeaconTarget)
                continue;
#endif
            if (entry)
                receivePlacedMask |= (uint8_t)(1u << refs[i].id);
        }
    updateSinglePathCacheLocked();
}

void RadioPathService::setPlacement(const RadioPlacement &placement)
{
    concurrency::LockGuard guard(&lock);
    for (uint8_t i = 0; i < pathCount; i++)
        entries[i].radio = placement.radioOf[i] < MESHTASTIC_MAX_RADIOS ? placement.radioOf[i] : 0;
    for (uint8_t i = 0; i < MESHTASTIC_MAX_RADIOS; i++)
        homePaths[i] = placement.home[i];
}

uint8_t RadioPathService::radioForPath(PathRef ref) const
{
    concurrency::LockGuard guard(&lock);
    const Entry *entry = findLocked(ref);
    return entry ? entry->radio : 0;
}

PathRef RadioPathService::homePath(uint8_t radio) const
{
    return radio < MESHTASTIC_MAX_RADIOS ? refFor(homePaths[radio]) : PathRef{};
}

bool RadioPathService::pathMayListen(PathRef ref) const
{
#if MESHTASTIC_EXCLUDE_RADIO_PATHS_BEACON_RX
    if (pathRole(ref) == RadioPathRole::BeaconTarget)
        return false;
#endif
    return !pathTransmitOnly(ref);
}

RadioPathService::TxAttempt *RadioPathService::attemptOf(const RadioInterface &iface)
{
    const uint8_t radio = iface.getRadioIndex();
    return radio < MESHTASTIC_MAX_RADIOS && txAttempts[radio].iface == &iface ? &txAttempts[radio] : nullptr;
}

const RadioPathService::TxAttempt *RadioPathService::attemptOf(const RadioInterface &iface) const
{
    return const_cast<RadioPathService *>(this)->attemptOf(iface);
}

PathRef RadioPathService::beaconPathForTarget(uint8_t targetIndex) const
{
    concurrency::LockGuard guard(&lock);
    if (targetIndex >= 4)
        return PathRef{};
    return beaconTargets[targetIndex];
}

bool RadioPathService::resolve(PathRef ref, RadioPath &out) const
{
    concurrency::LockGuard guard(&lock);
    const Entry *entry = findLocked(ref);
    if (!entry)
        return false;
    out = entry->path;
    return true;
}

bool RadioPathService::isLive(PathRef ref) const
{
    concurrency::LockGuard guard(&lock);
    return findLocked(ref) != nullptr;
}

uint8_t RadioPathService::ownChannelForPath(PathRef ref) const
{
    concurrency::LockGuard guard(&lock);
    const Entry *entry = findLocked(ref);
    if (!entry || ref.id >= pathCount)
        return RADIO_PATH_CHANNEL_INVALID;
    return pathChannels[ref.id];
}

uint8_t RadioPathService::copyPublishedPaths(RadioPath *paths, PathRef *refs, uint8_t maxCount) const
{
    if (!paths || !refs || maxCount == 0)
        return 0;
    concurrency::LockGuard guard(&lock);
    uint8_t n = 0;
    for (uint8_t i = 0; i < pathCount && i < maxCount && i < MAX_RADIO_PATHS; i++) {
        if (!entries[i].valid)
            continue;
        paths[n] = entries[i].path;
        refs[n] = PathRef{entries[i].generation, i};
        n++;
    }
    return n;
}

PathRef RadioPathService::leadPath() const
{
    return refFor(0);
}

float RadioPathService::activeDutyCycleLimit() const
{
    RadioPath paths[MAX_RADIO_PATHS];
    PathRef refs[MAX_RADIO_PATHS];
    const uint8_t count = copyPublishedPaths(paths, refs, MAX_RADIO_PATHS);
    float limit = 100.0f;
    for (uint8_t i = 0; i < count; i++) {
        // A beacon that only visits its target is held to that region when it is sent, and nothing else is
        if (pathRole(refs[i]) == RadioPathRole::BeaconTarget && !pathReceives(refs[i]))
            continue;
        const RegionInfo *region = getRegion(paths[i].region);
        if (region && region->code == paths[i].region)
            limit = std::min(limit, getEffectiveDutyCycle(region));
    }
    return limit;
}

static bool sameTxPath(const RadioPath &a, const RadioPath &b)
{
    return std::fabs(a.frequencyMHz - b.frequencyMHz) < 1e-4f && std::fabs(a.bandwidthKHz - b.bandwidthKHz) < 1e-4f &&
           a.spreadFactor == b.spreadFactor && a.codingRate == b.codingRate && a.syncWord == b.syncWord &&
           a.preambleLength == b.preambleLength && a.flags == b.flags && a.region == b.region && a.slot == b.slot;
}

bool RadioPathService::prepareTx(RadioInterface &iface, meshtastic_MeshPacket &p)
{
    auto beginAttempt = [&]() {
        if (iface.getRadioIndex() < MESHTASTIC_MAX_RADIOS)
            txAttempts[iface.getRadioIndex()] = TxAttempt{&iface, false, false};
    };
    PacketContext ctx;
    const PacketContextLookup lookup = packetPool.lookupPacketContext(&p, ctx);
    if (lookup == PacketContextLookup::NotPool) {
        LOG_ERROR("Drop TX 0x%08x: non-pool packet", p.id);
        return false;
    }
    const bool single = singlePath();
    if (lookup == PacketContextLookup::NoContext || !(ctx.flags & PACKET_CONTEXT_BOUND) || !ctx.path.valid() ||
        (single && ctx.expiryMs == 0)) {
        beginAttempt();
        return true; // ordinary traffic is inert; only beacon-owned packets are validated/switched
    }
    if (!validatePacketContext(&p)) {
        if (single)
            LOG_WARN("Drop beacon 0x%08x: stale path", p.id);
        else
            LOG_WARN("Drop TX 0x%08x: stale path", p.id);
        return false;
    }
    if (single && pathRole(ctx.path) != RadioPathRole::BeaconTarget) {
        beginAttempt();
        return true; // beacon target sharing the lead path's settings needs validation, no retune
    }
    RadioPath target;
    if (!resolve(ctx.path, target))
        return false;
    beginAttempt();
    if (!sameTxPath(target, iface.getResolvedPath())) {
        // Arm restoration before programming: a partial driver failure may have moved the PHY.
        if (TxAttempt *attempt = attemptOf(iface))
            attempt->switched = true;
        if (!iface.reconfigureWithPath(target, ctx.path)) {
            if (single)
                LOG_WARN("Beacon TX target program failed, drop 0x%08x", p.id);
            else
                LOG_WARN("TX target program failed, drop 0x%08x", p.id);
            return false;
        }
    }
    return true;
}

bool RadioPathService::txAttemptActive(const RadioInterface &iface) const
{
    return attemptOf(iface) != nullptr;
}

bool RadioPathService::txAttemptActiveOn(PathRef path) const
{
    return txAttempts[radioForPath(path)].iface != nullptr;
}

void RadioPathService::noteTxListenSetLost(const RadioInterface &iface)
{
    if (TxAttempt *attempt = attemptOf(iface))
        attempt->listenSetLost = true;
}

bool RadioPathService::txAttemptSwitched(const RadioInterface &iface) const
{
    const TxAttempt *attempt = attemptOf(iface);
    return attempt && attempt->switched;
}

void RadioPathService::restoreListen(RadioInterface &iface)
{
    TxAttempt *attempt = attemptOf(iface);
    if (!attempt)
        return;
    const bool restore = attempt->switched || attempt->listenSetLost;
    *attempt = TxAttempt{};
    if (restore && !iface.reconfigure()) {
        LOG_ERROR("Restore listen path failed; radio offline");
        if (iface.retriesListening())
            return;
        iface.disable();
        if (iface.getRadioIndex() != 0)
            noteReceivePlacedPaths(nullptr, 0, iface.getRadioIndex()); // nobody hears its paths now
    }
}

void RadioPathService::finishTx(RadioInterface &iface, meshtastic_MeshPacket &p, TxOutcome outcome)
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    transparentPaths.noteTxFinished(p, outcome);
#else
    (void)p;
    (void)outcome;
#endif
    restoreListen(iface);
}

uint8_t RadioPathService::packetPathRank(const meshtastic_MeshPacket &p) const
{
    PacketContext ctx;
    const PacketContextLookup lookup = packetPool.lookupPacketContext(&p, ctx);
    if (lookup != PacketContextLookup::Present || !ctx.path.valid() || !isLive(ctx.path))
        return 1; // no path, unknown or stale: default rank, behind the live lead path
    return ctx.path.id == 0 ? 0 : 1;
}

bool RadioPathService::usesTargetPathDutyLimit(const meshtastic_MeshPacket &p) const
{
    if (!singlePath())
        return true;
    PacketContext ctx;
    const PacketContextLookup lookup = packetPool.lookupPacketContext(&p, ctx);
    return lookup == PacketContextLookup::Present && ctx.path.valid() && (ctx.flags & PACKET_CONTEXT_BOUND) &&
           ctx.expiryMs != 0 && pathRole(ctx.path) == RadioPathRole::BeaconTarget;
}

float RadioPathService::txDutyCycleLimit(const RadioInterface &iface, const meshtastic_MeshPacket &p) const
{
    (void)iface;
    PacketContext ctx;
    const PacketContextLookup lookup = packetPool.lookupPacketContext(&p, ctx);
    if (lookup == PacketContextLookup::NotPool) {
        LOG_ERROR("Refuse TX duty check: non-pool packet");
        return 0.0f;
    }
    const bool single = singlePath();
    if (!usesTargetPathDutyLimit(p))
        return getEffectiveDutyCycle(myRegion); // one path is held to the committed region alone
    RadioPath target;
    bool haveTarget = false;
    const bool beaconTarget =
        (ctx.flags & PACKET_CONTEXT_BOUND) && ctx.expiryMs != 0 && pathRole(ctx.path) == RadioPathRole::BeaconTarget;
    if (lookup == PacketContextLookup::Present && ctx.path.valid() && (!single || beaconTarget))
        haveTarget = resolve(ctx.path, target);
    return getEffectiveDutyCycle(haveTarget ? &target : nullptr);
}

static bool sameWirePath(PathRef a, PathRef b, uint8_t channel)
{
    if (!a.valid() || !b.valid())
        return false;
    if (a == b)
        return true;
    if (channel >= channels.getNumChannels())
        return false;
    const int16_t ha = channels.hashForPath(channel, a);
    const int16_t hb = channels.hashForPath(channel, b);
    return ha >= 0 && ha == hb;
}

static bool onlyReceivesOnPath(uint8_t channel, PathRef path)
{
    return channel < channels.getNumChannels() && !channels.channelOnPath(channel, path) &&
           channels.channelReceivesOnPath(channel, path);
}

static uint8_t channelForWireHash(PathRef path, uint8_t wireHash)
{
    for (uint8_t i = 0; i < channels.getNumChannels() && i < MAX_NUM_CHANNELS; i++)
        if (channels.channelOnPath(i, path) && channels.hashForPath(i, path) == (int16_t)wireHash)
            return i;
    return RADIO_PATH_CHANNEL_INVALID;
}

bool RadioPathService::selectTx(meshtastic_MeshPacket &p, const TxIntent &intent)
{
    PacketContext ctx;
    const PacketContextLookup lookup = packetPool.lookupPacketContext(&p, ctx);
    if (lookup == PacketContextLookup::NotPool) {
        LOG_ERROR("Drop TX 0x%08x: non-pool packet", p.id);
        return false;
    }
    if (singlePath())
        return false;
    const PathRef lead = leadPath();
    if (!lead.valid())
        return false;

    if (lookup == PacketContextLookup::Present) {
        if ((ctx.flags & PACKET_CONTEXT_BOUND) && ctx.path.valid()) {
            if (p.which_payload_variant != meshtastic_MeshPacket_decoded_tag)
                return validatePacketContext(&p);
            const bool answerBinding = ctx.channelIndex == p.channel && channels.channelReceivesOnPath(p.channel, ctx.path);
            if (!p.pki_encrypted && !answerBinding &&
                (p.channel >= channels.getNumChannels() || !channels.channelOnPath(p.channel, ctx.path))) {
                const ChannelIndex ch = channelForPath(ctx.path, p.channel);
                if (ch != RADIO_PATH_CHANNEL_INVALID)
                    p.channel = ch;
            }
            return true;
        }
        if ((ctx.flags & PACKET_CONTEXT_RX_TAGGED) && ctx.path.valid() && (ctx.rxFlags & RX_CONTEXT_VALID)) {
            RxContext rx;
            rx.path = ctx.path;
            rx.airtimeMs = ctx.rxAirtimeMs;
            rx.radio = ctx.rxRadio;
            rx.detector = ctx.rxDetector;
            rx.flags = ctx.rxFlags;
            if (!validateRxContext(rx))
                return false;
            const PathRef arrival = ctx.path;
            if (p.which_payload_variant == meshtastic_MeshPacket_encrypted_tag) {
                // Encrypted relays keep the ciphertext and wire hash; convert the captured arrival into a TX binding.
                uint8_t ch = channelForWireHash(arrival, p.channel);
                if (ch == RADIO_PATH_CHANNEL_INVALID)
                    ch = channelForPath(arrival, RADIO_PATH_CHANNEL_INVALID);
                return bindPacket(&p, arrival, ch);
            }
            // A relay re-encoded here (traceroute) must not move from a receive-only channel to the path's own one
            if (!p.pki_encrypted && onlyReceivesOnPath(p.channel, arrival))
                return bindPacket(&p, arrival);
            uint8_t ch = channelForPath(arrival, p.channel);
            if (!p.pki_encrypted && ch != RADIO_PATH_CHANNEL_INVALID)
                p.channel = ch;
            return bindPacket(&p, arrival, ch);
        }
    }
    if (p.which_payload_variant != meshtastic_MeshPacket_decoded_tag)
        return false;

    // Choose by receive placement, not role: the lead path always receives; side paths need a detector on some radio.
    auto selectForChannel = [&](ChannelIndex channel) -> PathRef {
        const uint8_t pathCount = publishedPathCount();
        for (uint8_t id = 0; id < pathCount; id++) {
            const PathRef ref = refFor(id);
            if (ref.valid() && channels.channelOnPath(channel, ref) && pathReceives(ref))
                return ref;
        }
        return PathRef{};
    };

    if (intent.fromMqttDownlink) {
        const ChannelIndex requested = p.channel;
        if (requested >= channels.getNumChannels())
            return false;
        PathRef selected = lead;
        if (!channels.channelOnPath(requested, selected)) {
            selected = selectForChannel(requested);
            if (!selected.valid())
                return false;
        }
        return bindPacket(&p, selected, requested);
    }

    if (!intent.localOrigin && !isFromUs(&p))
        return false;

    const ChannelIndex requested = p.channel;
    if (requested >= channels.getNumChannels())
        return false; // preserve an invalid requested channel so encode reports NO_CHANNEL

    ChannelIndex channel;
    PathRef selected = lead;
    PathRef fallback;
    const bool pkiPacket = !isBroadcast(p.to) && (p.pki_encrypted || willUsePki(&p));

    if (isBroadcast(p.to)) {
        if (intent.explicitChannel)
            channel = requested;
        else if (requested == 0)
            channel = leadPathChannel();
        else
            channel = channelForPath(lead, requested);
        if (channel >= channels.getNumChannels())
            return false;
        if (!channels.channelOnPath(channel, selected)) {
            selected = selectForChannel(channel);
            if (!selected.valid())
                return false;
        }
    } else {
        NodeRfEvidence evidence; // a copy: reception can move or drop the stored one while we choose
        const NodeRfEvidence *ev =
            (nodeDB && p.to != 0 && p.to != nodeDB->getNodeNum() && nodeDB->getRfEvidence(p.to, evidence)) ? &evidence : nullptr;
        const uint8_t pathCount = publishedPathCount();
        uint8_t chosenId = RADIO_PATH_INVALID_ID;
        const bool explicitSideOnly = intent.explicitChannel && !pkiPacket && !channels.channelOnPath(requested, lead);
        if (ev) {
            const uint8_t eligible = ev->directMask | ev->provenMask;
            auto compatible = [&](uint8_t id) -> bool {
                if (!(eligible & (uint8_t)(1u << id)))
                    return false;
                const PathRef ref = refFor(id);
                if (!ref.valid() || !pathReceives(ref) || nodeDB->isPathSuppressed(p.to, ref, Time::stampMillis()))
                    return false;
                if (intent.explicitChannel && !pkiPacket && !channels.channelOnPath(requested, ref))
                    return false;
                const bool weakProbe = id != 0 && !(ev->provenMask & (uint8_t)(1u << id));
                // An inferred side path needs want_ack + usable fallback; an explicit side-only channel authorises it.
                if (weakProbe && !p.want_ack && !explicitSideOnly)
                    return false;
                return true;
            };
            if (ev->lastPath < pathCount && compatible(ev->lastPath))
                chosenId = ev->lastPath;
            if (chosenId == RADIO_PATH_INVALID_ID) {
                for (uint8_t id = 1; id < pathCount; id++) {
                    if (id != ev->lastPath && compatible(id)) {
                        chosenId = id;
                        break;
                    }
                }
            }
        }
        if (chosenId != RADIO_PATH_INVALID_ID) {
            const PathRef ref = refFor(chosenId);
            bool channelOk = true;
            if (intent.explicitChannel && !pkiPacket && !channels.channelOnPath(requested, ref))
                channelOk = false;
            if (channelOk) {
                ChannelIndex cand = RADIO_PATH_CHANNEL_INVALID;
                if (intent.explicitChannel && !pkiPacket)
                    cand = requested; // preserve explicit channel 0 instead of last-heard evidence
                else if (requested != 0 && channels.channelOnPath(requested, ref))
                    cand = requested;
                else if (ev->lastChannel < channels.getNumChannels() && channels.channelOnPath(ev->lastChannel, ref))
                    cand = ev->lastChannel;
                if (cand == RADIO_PATH_CHANNEL_INVALID)
                    cand = channelForPath(ref, RADIO_PATH_CHANNEL_INVALID);
                selected = ref;
                channel = cand;
                const bool weakEvidence = chosenId != 0 && !(ev->provenMask & (uint8_t)(1u << chosenId));
                const bool leadEvidence = ((ev->directMask | ev->provenMask) & 1u) != 0;
                const bool compatibleFallback = p.want_ack && (pkiPacket ? leadEvidence : sameWirePath(ref, lead, channel));
                const bool explicitSideHere = intent.explicitChannel && !pkiPacket && !channels.channelOnPath(requested, lead);
                // Inferred side paths probe only with a usable fallback; PKI with sideband-only evidence stays
                // there; an explicit side-only channel goes there and retries there.
                if (weakEvidence && !compatibleFallback && !pkiPacket && !explicitSideHere) {
                    selected = lead;
                    channel = intent.explicitChannel ? requested : channelForPath(lead, requested);
                    fallback = PathRef{};
                } else if (compatibleFallback) {
                    fallback = lead;
                }
            } else {
                channel = intent.explicitChannel ? requested : channelForPath(lead, requested);
            }
        } else if (explicitSideOnly) {
            // A message on a side-only channel goes out on its receiving path and retries there.
            const PathRef side = selectForChannel(requested);
            if (!side.valid())
                return false;
            selected = side;
            channel = requested;
        } else {
            channel = intent.explicitChannel ? requested : channelForPath(lead, requested);
        }
        // A PKI DM has no channel member requirement: a sideband with no members still carries it.
        if (channel >= channels.getNumChannels()) {
            if (!pkiPacket)
                return false;
            channel = RADIO_PATH_CHANNEL_INVALID;
        } else if (!pkiPacket && !channels.channelOnPath(channel, selected)) {
            if (intent.explicitChannel)
                return false;
            channel = channelForPath(lead, requested);
            if (channel >= channels.getNumChannels())
                return false;
        }
    }
    if (!p.pki_encrypted && (!pkiPacket || channel != RADIO_PATH_CHANNEL_INVALID))
        p.channel = channel;
    return bindPacket(&p, selected, channel, -1, 0xff, 0, fallback);
}

uint8_t RadioPathService::channelForPacket(const meshtastic_MeshPacket &p) const
{
    uint8_t ch = p.channel;
    // Once a packet is bound, its channel is settled: channel 0 then means the primary, not "none given"
    PacketContext ctx;
    if (packetPool.owns(&p) && packetPool.lookupPacketContext(&p, ctx) == PacketContextLookup::Present &&
        (ctx.flags & PACKET_CONTEXT_BOUND))
        return ch;
    if (nodeDB && isFromUs(&p) && !ch && !p.pki_encrypted && !isBroadcast(p.to)) {
        if (!singlePath()) {
            uint8_t pathId = RADIO_PATH_INVALID_ID, pairChannel = RADIO_PATH_CHANNEL_INVALID;
            if (nodeDB->getLastHeardPair(p.to, pathId, pairChannel) && pairChannel < channels.getNumChannels())
                return pairChannel;
        }
        const meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(p.to);
        if (node && node->channel < channels.getNumChannels())
            return node->channel;
        return channels.getPrimaryIndex();
    }
    return ch;
}

bool RadioPathService::retainPath(PathRef ref)
{
    return retain(ref);
}

void RadioPathService::releasePath(PathRef ref)
{
    release(ref);
}

RxContext RadioPathService::captureRx(const RadioInterface &iface, const RxStatus &status) const
{
    if (singlePath())
        return RxContext{};
    RxContext rx;
    rx.airtimeMs = status.airtimeMs;
    rx.radio = iface.getRadioIndex();
    rx.detector = status.detectorValid ? status.detector : 0xff;
    rx.flags = RX_CONTEXT_PHYSICAL;
    if (status.detectorValid) {
        const PathRef ref = iface.appliedPathForDetector(status.detector);
        if (ref.valid() && isLive(ref)) {
            rx.path = ref;
            rx.flags |= RX_CONTEXT_VALID;
        }
    }
    return rx;
}

uint32_t RadioPathService::rxAirtimeMs(const RxContext &rx, uint32_t totalPacketLen, uint8_t rxCR, bool hasCRC,
                                       bool headerInfoValid) const
{
    if (!rxContextIsValid(rx) || singlePath())
        return 0;
    RadioPath path;
    if (!resolve(rx.path, path))
        return 0;
    if (headerInfoValid && rxCR >= 1 && rxCR <= 7) {
        uint8_t cr = rxCR;
        if (cr < 5)
            cr += 4;
        else if (cr == 7)
            cr = 8;
        path.codingRate = cr;
        if (hasCRC)
            path.flags |= RADIO_PATH_FLAG_CRC;
        else
            path.flags &= ~RADIO_PATH_FLAG_CRC;
    }
    return radioPathTimeOnAirMsec(path, totalPacketLen);
}

PathRef RadioPathService::pathOfPacket(const meshtastic_MeshPacket &p) const
{
    PacketContext ctx;
    const PacketContextLookup lookup = packetPool.lookupPacketContext(&p, ctx);
    if (lookup == PacketContextLookup::NotPool) {
        LOG_ERROR("Refuse path lookup: non-pool packet");
        return PathRef{};
    }
    if (singlePath() || lookup == PacketContextLookup::NoContext)
        return PathRef{};
    if (ctx.path.valid() && isLive(ctx.path))
        return ctx.path;
    return PathRef{};
}

RadioPathRole RadioPathService::pathRole(PathRef ref) const
{
    concurrency::LockGuard guard(&lock);
    const Entry *entry = findLocked(ref);
    return entry ? entry->role : RadioPathRole::BeaconTarget;
}

bool RadioPathService::pathReceives(PathRef ref) const
{
    if (!ref.valid() || ref.id >= MAX_RADIO_PATHS)
        return false;
    if (ref.id == 0)
        return true; // the lead path is always the node's receive anchor
    concurrency::LockGuard guard(&lock);
    return findLocked(ref) && (receivePlacedLocked() & (uint8_t)(1u << ref.id));
}

uint32_t RadioPathService::txPacketTimeMsec(RadioInterface &iface, const meshtastic_MeshPacket &p) const
{
    uint32_t totalLen = 0;
    if (p.which_payload_variant == meshtastic_MeshPacket_encrypted_tag) {
        totalLen = p.encrypted.size + sizeof(PacketHeader);
    } else {
        uint8_t bytes[MAX_LORA_PAYLOAD_LEN + 1];
        const size_t numbytes = pb_encode_to_bytes(bytes, sizeof(bytes), &meshtastic_Data_msg, &p.decoded);
        totalLen = numbytes + sizeof(PacketHeader);
    }
    PacketContext ctx;
    const PacketContextLookup lookup = packetPool.lookupPacketContext(&p, ctx);
    RadioPath path;
    if (!singlePath() && lookup == PacketContextLookup::Present && ctx.path.valid() && resolve(ctx.path, path))
        return radioPathTimeOnAirMsec(path, totalLen);
    return iface.getPacketTime(totalLen, false);
}

uint8_t RadioPathService::leadPathChannel() const
{
    const PathRef lead = leadPath();
    if (lead.valid()) {
        const uint8_t channel = ownChannelForPath(lead);
        if (channel != RADIO_PATH_CHANNEL_INVALID)
            return channel;
    }
    return channels.getPrimaryIndex();
}

uint8_t RadioPathService::channelForPath(PathRef ref, uint8_t requested)
{
    bool valid = false;
    uint8_t own = RADIO_PATH_CHANNEL_INVALID;
    {
        concurrency::LockGuard guard(&lock);
        valid = findLocked(ref) != nullptr;
        if (valid && ref.id < pathCount)
            own = pathChannels[ref.id];
    }
    if (!valid)
        return channels.getPrimaryIndex();
    if (requested < channels.getNumChannels() && channels.channelOnPath(requested, ref))
        return requested;
    if (own < channels.getNumChannels() && channels.channelOnPath(own, ref))
        return own;
    return RADIO_PATH_CHANNEL_INVALID;
}

uint8_t RadioPathService::replyChannelFor(PathRef arrival, uint8_t channel)
{
    return onlyReceivesOnPath(channel, arrival) ? channel : channelForPath(arrival, channel);
}

uint8_t RadioPathService::ackChannelFor(PathRef arrival, uint8_t channel, NodeNum to)
{
    if (!onlyReceivesOnPath(channel, arrival))
        return channelForPath(arrival, channel);
    // A PKI DM also reads as the primary: a peer known on the path's own channel gets its ACK there
    const meshtastic_NodeInfoLite *node = nodeDB ? nodeDB->getMeshNode(to) : nullptr;
    if (node && node->channel < channels.getNumChannels() && channels.channelOnPath(node->channel, arrival))
        return node->channel;
    return channel;
}

bool RadioPathService::retain(PathRef ref)
{
    concurrency::LockGuard guard(&lock);
    return retainLocked(ref);
}

bool RadioPathService::release(PathRef ref)
{
    concurrency::LockGuard guard(&lock);
    return releaseLocked(ref);
}

bool RadioPathService::isPinned() const
{
    concurrency::LockGuard guard(&lock);
    return isPinnedLocked();
}

bool RadioPathService::bindPacket(meshtastic_MeshPacket *p, PathRef path, uint8_t channelIndex, int16_t wireHashOverride,
                                  uint8_t hopOverride, uint32_t expiryMs, PathRef fallbackPath)
{
    PacketContext before;
    if (packetPool.lookupPacketContext(p, before) == PacketContextLookup::NotPool)
        return false;
    bool updated = false;
    {
        concurrency::LockGuard guard(&lock);
        const Entry *entry = findLocked(path);
        if (!entry || (entry->refs == UINT16_MAX && before.path != path))
            return false;
        const bool fallbackOk = findLocked(fallbackPath) != nullptr;
        packetPool.updatePacketContext(p, [&](PacketContext &ctx) {
            if (ctx.path != before.path || ctx.flags != before.flags)
                return false;
            if (ctx.path.valid())
                releaseLocked(ctx.path);
            if (!retainLocked(path))
                return false;
            ctx = PacketContext{};
            ctx.path = path;
            ctx.fallbackPath = fallbackOk ? fallbackPath : PathRef{};
            ctx.expiryMs = expiryMs;
            ctx.wireHashOverride = wireHashOverride;
            ctx.hopOverride = hopOverride;
            ctx.channelIndex = channelIndex;
            ctx.flags = PACKET_CONTEXT_BOUND;
            updated = true;
            return true;
        });
    }
    return updated;
}

bool RadioPathService::validatePacketContext(const PacketContext &ctx) const
{
    if (!ctx.path.valid())
        return false;
    {
        concurrency::LockGuard guard(&lock);
        if (!findLocked(ctx.path))
            return false;
    }
    if (ctx.expiryMs && Throttle::deadlinePassedAt(Time::stampMillis(), ctx.expiryMs))
        return false;
    return true;
}

bool RadioPathService::validatePacketContext(const meshtastic_MeshPacket *p) const
{
    PacketContext ctx;
    if (packetPool.lookupPacketContext(p, ctx) != PacketContextLookup::Present)
        return false;
    return validatePacketContext(ctx);
}

void RadioPathService::releasePacket(meshtastic_MeshPacket *p)
{
    concurrency::LockGuard guard(&lock);
    packetPool.updatePacketContext(p, [&](PacketContext &ctx) {
        if (ctx.path.valid())
            releaseLocked(ctx.path);
        ctx = PacketContext{};
        return true;
    });
}

bool RadioPathService::bindRxContext(meshtastic_MeshPacket *p, const RxContext &rx)
{
    PacketContext before;
    if (packetPool.lookupPacketContext(p, before) == PacketContextLookup::NotPool)
        return false;
    bool updated = false;
    {
        concurrency::LockGuard guard(&lock);
        if (!rxContextIsValid(rx))
            return false;
        const Entry *entry = findLocked(rx.path);
        if (!entry || (entry->refs == UINT16_MAX && before.path != rx.path))
            return false;
        packetPool.updatePacketContext(p, [&](PacketContext &ctx) {
            if (ctx.path != before.path || ctx.flags != before.flags)
                return false;
            if (ctx.path.valid())
                releaseLocked(ctx.path);
            if (!retainLocked(rx.path))
                return false;
            ctx = PacketContext{};
            ctx.path = rx.path;
            ctx.rxAirtimeMs = rx.airtimeMs;
            ctx.rxRadio = rx.radio;
            ctx.rxDetector = rx.detector;
            ctx.rxFlags = rx.flags;
            ctx.flags = PACKET_CONTEXT_RX_TAGGED;
            updated = true;
            return true;
        });
    }
    return updated;
}

bool RadioPathService::bindUnknownRxCapture(meshtastic_MeshPacket *p, const RxContext &rx)
{
    PacketContext ignored;
    if (packetPool.lookupPacketContext(p, ignored) == PacketContextLookup::NotPool)
        return false;
    if (!(rx.flags & RX_CONTEXT_PHYSICAL) || rxContextIsValid(rx))
        return false;
    concurrency::LockGuard guard(&lock);
    bool updated = false;
    packetPool.updatePacketContext(p, [&](PacketContext &ctx) {
        if (ctx.path.valid())
            releaseLocked(ctx.path);
        ctx = PacketContext{};
        ctx.rxAirtimeMs = rx.airtimeMs;
        ctx.rxRadio = rx.radio;
        ctx.rxDetector = rx.detector;
        ctx.rxFlags = (uint8_t)(rx.flags & ~RX_CONTEXT_VALID);
        ctx.flags = PACKET_CONTEXT_RX_UNKNOWN;
        updated = true;
        return true;
    });
    return updated;
}

bool RadioPathService::hasUnknownRxCapture(const meshtastic_MeshPacket *p) const
{
    PacketContext ctx;
    if (packetPool.lookupPacketContext(p, ctx) != PacketContextLookup::Present)
        return false;
    return (ctx.flags & PACKET_CONTEXT_RX_UNKNOWN) != 0;
}

RxContext RadioPathService::rxContextFor(const meshtastic_MeshPacket *p) const
{
    PacketContext ctx;
    if (packetPool.lookupPacketContext(p, ctx) != PacketContextLookup::Present)
        return RxContext{};
    if (!(ctx.flags & PACKET_CONTEXT_RX_TAGGED) || !ctx.path.valid() || !(ctx.rxFlags & RX_CONTEXT_VALID))
        return RxContext{};
    RxContext rx;
    rx.path = ctx.path;
    rx.airtimeMs = ctx.rxAirtimeMs;
    rx.radio = ctx.rxRadio;
    rx.detector = ctx.rxDetector;
    rx.flags = ctx.rxFlags;
    return rx;
}

bool RadioPathService::validateRxContext(const RxContext &rx) const
{
    if (!rxContextIsValid(rx))
        return false;
    concurrency::LockGuard guard(&lock);
    return findLocked(rx.path) != nullptr;
}

bool RadioPathService::markRxAuthenticated(meshtastic_MeshPacket *p)
{
    bool updated = false;
    packetPool.updatePacketContext(p, [&](PacketContext &ctx) {
        if (!(ctx.flags & PACKET_CONTEXT_RX_TAGGED) || !ctx.path.valid() || !(ctx.rxFlags & RX_CONTEXT_VALID))
            return false;
        ctx.rxFlags |= RX_CONTEXT_AUTHENTICATED;
        updated = true;
        return true;
    });
    return updated;
}

void radioPathOnPacketFree(const PathRef &ref)
{
    radioPathService.release(ref);
}

bool radioPathOnPacketClone(const PathRef &ref)
{
    return radioPathService.retain(ref);
}

#endif
