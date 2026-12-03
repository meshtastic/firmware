#pragma once
// The due times that belong to the module as a whole: the advert schedule, a pending advert answer
// and the next wake. The component calls stay in runOnce so their order stays visible.
#if __has_include("sqlite3.h")

#include "mesh/generated/meshtastic/portnums.pb.h"
#include "sfpp/SfppHash.h"

#include <cstdint>
#include <cstring>

class SfppScheduler
{
  public:
    // A request for an advert: answered on the next tick, from runOnce, on its own port.
    void noteAdvertRequested(const uint8_t *root, meshtastic_PortNum port);
    bool advertAnswerPending() const { return advertAnswerPending_; }
    const uint8_t *advertAnswerRoot() const { return advertAnswerRoot_; }
    meshtastic_PortNum advertAnswerPort() const { return advertAnswerPort_; }
    void clearAdvertAnswer() { advertAnswerPending_ = false; }
    // Drop a pending answer for a root that is no longer served.
    void forgetRoot()
    {
        advertAnswerPending_ = false;
        memset(advertAnswerRoot_, 0, sizeof(advertAnswerRoot_));
    }
    uint32_t lastAdvertAnswerMs() const { return advertAnswerMs_; }

    bool advertDue(uint32_t nowMs) const;
    // A refused scheduled advert is retried after the shorter retry gap, not a whole interval later.
    void noteAdvertSent(uint32_t nowMs, uint32_t advertIntervalMs, bool refused);
    // An answered advert is a whole advert: the next scheduled one waits a full interval.
    void noteAdvertAnswerSent(uint32_t nowMs, uint32_t advertIntervalMs);

    // The host clock probe runs at its own interval, never once per tick.
    bool clockProbeDue(uint32_t nowMs) const;
    void noteClockProbed(uint32_t nowMs, uint32_t intervalMs);

    // Maintenance runs at its interval, immediately after a clock-quality change, and on every tick
    // while a started sweep still owes slices.
    bool maintenanceDue(uint32_t nowMs) const;
    void noteClockQualityChange() { clockChangePending_ = true; }
    void beginMaintenanceSweep();
    bool maintenanceHeals() const { return sweepHeals_; }
    void finishMaintenanceSweep(uint32_t nowMs, uint32_t intervalMs);
    uint32_t nextMaintenanceAt() const { return nextMaintenanceMs_; }
    // Milliseconds until maintenance is due; 0 when it is now. A listen-only archive, which never
    // schedules an advert, uses this instead of nextWake's advert term.
    uint32_t maintenanceWait(uint32_t nowMs) const;

    // The next run due among the advert deadline, a pending serve queue, an in-flight pull, a due
    // hole and the maintenance due time, floored at the drain minimum.
    int32_t nextWake(uint32_t nowMs, bool queuePending, bool pullInFlight, bool holeDue, uint32_t holeDueAt,
                     bool maintenancePending, uint32_t maintenanceDueAt, uint32_t drainIntervalMs) const;

#ifdef PIO_UNIT_TESTING
    // Makes the scheduled advert due on the next tick, as if its interval had passed.
    void forceAdvertNow() { advertScheduled_ = false; }
#endif

  private:
    bool advertScheduled_ = false; // false until the first advert: the first tick sends one
    uint32_t nextAdvertMs_ = 0;
    uint32_t advertAnswerMs_ = 0; // last advert sent in answer to a request
    bool advertAnswerPending_ = false;
    uint8_t advertAnswerRoot_[SFPP_HASH_SIZE] = {0};
    meshtastic_PortNum advertAnswerPort_ = meshtastic_PortNum_UNKNOWN_APP;

    bool probeScheduled_ = false;
    uint32_t nextProbeMs_ = 0;
    bool maintenanceScheduled_ = false;
    uint32_t nextMaintenanceMs_ = 0;
    bool sweepActive_ = false;
    bool sweepHeals_ = false;
    bool sweepHealedPending_ = false;
    // The first sweep heals rows stamped before the clock arrived, so it starts ready to heal.
    bool clockChangePending_ = true;
};

#endif
