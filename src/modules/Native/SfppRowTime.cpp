#if __has_include("sqlite3.h")

#include "SfppRowTime.h"

#include "SfppInternal.h"
#include "SfppStore.h"

#include "RTC.h"
#include "platform/portduino/PortduinoGlue.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

namespace sfpptime
{

// Retention applies to canon rows.
static constexpr uint32_t kRetentionS = 48 * 60 * 60;

uint32_t configuredRetentionS()
{
    uint32_t hours = portduino_config.sfpp_retention_hours;
    if (hours < 1)
        hours = 1;
    if (hours > 72)
        hours = 72;
    return hours * 60 * 60;
}

// The advert window is the elapsed-age interval [margin, window]. age is a lower bound: a row is
// not settled while its clock margin reaches past the far edge, and a row no clock can date never
// takes part in a comparison.
bool withinWindow(const RowAge &age, uint32_t windowS, uint32_t marginS)
{
    if (!age.has_reference || age.age < marginS)
        return false;
    if (age.margin > windowS)
        return false;
    return age.age <= windowS - age.margin;
}

} // namespace sfpptime

using sfpptime::configuredRetentionS;
using sfpptime::kRetentionS;

bool SfppStore::withinWindow(const RowAge &age, uint32_t windowS, uint32_t marginS)
{
    return sfpptime::withinWindow(age, windowS, marginS);
}

void SfppStore::initTimeState()
{
    prevBootId = prevLastUptime = prevLastEpoch = 0;
    prevOsBoot.clear();
    osBoot = sfppOsBootId();
    sqlite3_reset(timeStateReadStmt);
    if (sqlite3_step(timeStateReadStmt) == SQLITE_ROW) {
        prevBootId = (uint32_t)sqlite3_column_int64(timeStateReadStmt, 0);
        prevLastUptime = (uint32_t)sqlite3_column_int64(timeStateReadStmt, 1);
        prevLastEpoch = (uint32_t)sqlite3_column_int64(timeStateReadStmt, 2);
        const unsigned char *text = sqlite3_column_text(timeStateReadStmt, 3);
        if (text != nullptr)
            prevOsBoot = (const char *)text;
    }
    sqlite3_reset(timeStateReadStmt);

    bootId = prevBootId == UINT32_MAX ? 1 : prevBootId + 1;
    if (bootId == 0)
        bootId = 1;
    bootEpoch = getValidTime(RTCQualityNTP, false);
    lastSeenUptime = sfppUptimeSecs();
    lastSeenEpoch = bootEpoch;
    writeTimeState();
}

void SfppStore::writeTimeState()
{
    sqlite3_reset(timeStateWriteStmt);
    sqlite3_bind_int64(timeStateWriteStmt, 1, (sqlite3_int64)bootId);
    sqlite3_bind_int64(timeStateWriteStmt, 2, (sqlite3_int64)bootEpoch);
    sqlite3_bind_int64(timeStateWriteStmt, 3, (sqlite3_int64)lastSeenUptime);
    sqlite3_bind_int64(timeStateWriteStmt, 4, (sqlite3_int64)lastSeenEpoch);
    sqlite3_bind_text(timeStateWriteStmt, 5, osBoot.c_str(), (int)osBoot.size(), SQLITE_TRANSIENT);
    sqlite3_step(timeStateWriteStmt);
    sqlite3_reset(timeStateWriteStmt);
}

void SfppStore::updateTimeState()
{
    const uint32_t nowUptime = sfppUptimeSecs();
    const uint32_t nowEpoch = getValidTime(RTCQualityNTP, false);
    if (nowEpoch) {
        lastSeenEpoch = nowEpoch;
        // A clock that arrived after boot still pins the boot start for ageing epoch rows.
        if (bootEpoch == 0)
            bootEpoch = nowEpoch > nowUptime ? nowEpoch - nowUptime : 0;
    }
    lastSeenUptime = nowUptime;
    writeTimeState();
}

uint32_t SfppStore::estimateEpochNow() const
{
    const uint32_t proper = getValidTime(RTCQualityNTP, false);
    if (proper)
        return proper;
    // Mesh/device time may age an existing epoch but never stamps a new row.
    const uint32_t rough = getValidTime(RTCQualityDevice, false);
    if (rough)
        return rough;
    const uint32_t nowUptime = sfppUptimeSecs();
    if (bootEpoch > 0)
        return bootEpoch + nowUptime;
    if (lastSeenEpoch > 0)
        return lastSeenEpoch + (nowUptime - lastSeenUptime);
    return 0;
}

SfppStore::RowTime SfppStore::nowTime() const
{
    // Every stamp and window is UTC, so a host timezone change cannot move a row's age.
    RowTime t;
    const uint32_t nowEpoch = getValidTime(RTCQualityNTP, false);
    if (nowEpoch) {
        t.basis = kTimeBasisEpoch;
        t.stamp = nowEpoch;
    } else {
        t.basis = kTimeBasisUptime;
        t.stamp = sfppUptimeSecs();
        t.boot_id = bootId;
    }
    return t;
}

bool SfppStore::timeFromAge(uint32_t heardAgo, RowTime &out) const
{
    out = nowTime();
    if (heardAgo > configuredRetentionS() + kTimeMarginS)
        return false; // an age past the retention horizon (with the clock margin) is not plausible
    out.margin = 0;
    if (heardAgo <= out.stamp) {
        out.stamp -= heardAgo;
        return true;
    }
    if (out.basis == kTimeBasisEpoch)
        return false; // an epoch before 1970 is not plausible
    // Older than this OS boot: keep it as its age when the boot began.
    out.basis = kTimeBasisAge;
    out.stamp = heardAgo - out.stamp;
    out.boot_id = 0;
    return true;
}

SfppStore::RowAge SfppStore::rowAge(const RowTime &t) const
{
    RowAge a;
    a.margin = kTimeMarginS + t.margin;
    const uint32_t nowUptime = sfppUptimeSecs();

    if (t.basis == kTimeBasisEpoch) {
        a.has_epoch = true;
        a.epoch = t.stamp;
        a.estimate_epoch = t.stamp;
        const uint32_t nowEpoch = estimateEpochNow();
        if (nowEpoch == 0) {
            a.margin = kRetentionS; // no reference to date against; keep the row out of every trim
            a.has_reference = false;
            return a;
        }
        if (t.stamp > nowEpoch + a.margin) {
            a.margin += t.stamp - nowEpoch;
        } else {
            a.age = t.stamp < nowEpoch ? nowEpoch - t.stamp : 0;
        }
        return a;
    }

    if (t.basis == kTimeBasisUptime) {
        if (t.boot_id == bootId) {
            if (t.stamp > nowUptime + a.margin)
                a.margin += t.stamp - nowUptime;
            else
                a.age = t.stamp < nowUptime ? nowUptime - t.stamp : 0;
        } else {
            // A row from a boot that was not restamped: age it to the previous end, add the gap we
            // know about and the uptime since this boot started.
            const uint32_t atEnd = (t.boot_id == prevBootId && prevLastUptime > t.stamp) ? prevLastUptime - t.stamp : 0;
            const uint32_t down =
                (bootEpoch > 0 && prevLastEpoch > 0 && bootEpoch >= prevLastEpoch) ? bootEpoch - prevLastEpoch : 0;
            a.age = atEnd > UINT32_MAX - down ? UINT32_MAX : atEnd + down;
            a.age = a.age > UINT32_MAX - nowUptime ? UINT32_MAX : a.age + nowUptime;
        }
    } else {
        a.age = t.stamp > UINT32_MAX - nowUptime ? UINT32_MAX : t.stamp + nowUptime;
    }

    const uint32_t nowEpoch = estimateEpochNow();
    if (nowEpoch == 0) {
        a.margin = kRetentionS;
        a.has_reference = false;
    } else if (nowEpoch > a.age) {
        a.estimate_epoch = nowEpoch - a.age;
    }
    return a;
}

uint32_t SfppStore::storedAgeS(const RowTime &t) const
{
    const RowAge a = rowAge(t);
    if (a.has_reference || t.basis != kTimeBasisEpoch || prevLastEpoch == 0)
        return a.age;
    // No clock now, but this row was stored before the last epoch this store saw: age it from there.
    uint32_t age = prevLastEpoch > t.stamp ? prevLastEpoch - t.stamp : 0;
    const uint32_t nowUptime = sfppUptimeSecs();
    return age > UINT32_MAX - nowUptime ? UINT32_MAX : age + nowUptime;
}

// Restamps an earlier boot's rows: their age at its last second, plus a known gap or a wider
// margin for an unknown one. A restart within the same boot keeps its stamps.
void SfppStore::restampPreviousBoot()
{
    const uint32_t nowUptime = sfppUptimeSecs();
    // A daemon restart within the same OS boot keeps its uptime base; a new OS boot never does.
    const bool continuousBoot = prevLastUptime > 0 && nowUptime >= prevLastUptime && prevOsBoot == osBoot;
    const bool downKnown = bootEpoch > 0 && prevLastEpoch > 0 && bootEpoch >= prevLastEpoch;
    const uint32_t down = downKnown ? bootEpoch - prevLastEpoch : 0;

    auto restamp = [&](sqlite3_stmt *sel, sqlite3_stmt *upd) {
        if (!sel || !upd)
            return;
        std::vector<std::pair<sqlite3_int64, RowTime>> changes;
        sqlite3_reset(sel);
        while (sqlite3_step(sel) == SQLITE_ROW) {
            RowTime old;
            const sqlite3_int64 rowid = sqlite3_column_int64(sel, 0);
            old.stamp = (uint32_t)sqlite3_column_int64(sel, 1);
            old.basis = (uint8_t)sqlite3_column_int64(sel, 2);
            old.boot_id = (uint32_t)sqlite3_column_int64(sel, 3);
            old.margin = (uint32_t)sqlite3_column_int64(sel, 4);
            if (old.basis == kTimeBasisEpoch)
                continue; // an epoch needs no restamp: its age is now - stamp

            RowTime next = old;
            if (continuousBoot) {
                if (old.basis == kTimeBasisUptime && old.boot_id == prevBootId) {
                    next.boot_id = bootId; // same uptime base: keep the stamp, name the new module boot
                    changes.emplace_back(rowid, next);
                }
                continue;
            }

            uint32_t ageAtEnd = 0;
            if (old.basis == kTimeBasisUptime)
                ageAtEnd = (old.boot_id == prevBootId && prevLastUptime > old.stamp) ? prevLastUptime - old.stamp : 0;
            else
                ageAtEnd = old.stamp > UINT32_MAX - prevLastUptime ? UINT32_MAX : old.stamp + prevLastUptime;
            const uint32_t total = ageAtEnd > UINT32_MAX - down ? UINT32_MAX : ageAtEnd + down;

            // An unknown gap widens the margin to the retention horizon, never past it.
            const uint32_t horizon = configuredRetentionS();
            const uint32_t extra = downKnown ? 0 : horizon;
            const uint32_t widened = old.margin > UINT32_MAX - extra ? UINT32_MAX : old.margin + extra;
            next.margin = widened > horizon ? horizon : widened;
            next.boot_id = 0;
            if (bootEpoch > 0) {
                next.basis = kTimeBasisEpoch;
                next.stamp = bootEpoch > total ? bootEpoch - total : 0;
            } else {
                next.basis = kTimeBasisAge;
                next.stamp = total;
            }
            changes.emplace_back(rowid, next);
        }
        sqlite3_reset(sel);
        for (const auto &change : changes) {
            sqlite3_reset(upd);
            sqlite3_bind_int64(upd, 1, (sqlite3_int64)change.second.stamp);
            sqlite3_bind_int64(upd, 2, (sqlite3_int64)change.second.basis);
            sqlite3_bind_int64(upd, 3, (sqlite3_int64)change.second.boot_id);
            sqlite3_bind_int64(upd, 4, (sqlite3_int64)change.second.margin);
            sqlite3_bind_int64(upd, 5, change.first);
            sqlite3_step(upd);
            sqlite3_reset(upd);
        }
    };

    restamp(restampChannelStmt, updateChannelTimeStmt);
    restamp(restampScratchStmt, updateScratchTimeStmt);
    restamp(restampDirectStmt, updateDirectTimeStmt);
}

// On the first proper clock, every boot-relative row becomes an epoch with its age unchanged, so
// the 48 h trim cannot mistake an uptime stamp for an ancient epoch.
void SfppStore::healBootRelativeTimestamps()
{
    const uint32_t nowEpoch = getValidTime(RTCQualityNTP, false);
    if (nowEpoch == 0)
        return;

    auto heal = [&](sqlite3_stmt *sel, sqlite3_stmt *upd) {
        if (!sel || !upd)
            return;
        std::vector<std::pair<sqlite3_int64, RowTime>> changes;
        sqlite3_reset(sel);
        while (sqlite3_step(sel) == SQLITE_ROW) {
            RowTime old;
            const sqlite3_int64 rowid = sqlite3_column_int64(sel, 0);
            old.stamp = (uint32_t)sqlite3_column_int64(sel, 1);
            old.basis = (uint8_t)sqlite3_column_int64(sel, 2);
            old.boot_id = (uint32_t)sqlite3_column_int64(sel, 3);
            old.margin = (uint32_t)sqlite3_column_int64(sel, 4);
            if (old.basis == kTimeBasisEpoch)
                continue;

            const RowAge age = rowAge(old);
            RowTime next;
            next.basis = kTimeBasisEpoch;
            next.stamp = age.age < nowEpoch ? nowEpoch - age.age : 0;
            next.margin = old.margin;
            changes.emplace_back(rowid, next);
        }
        sqlite3_reset(sel);
        for (const auto &change : changes) {
            sqlite3_reset(upd);
            sqlite3_bind_int64(upd, 1, (sqlite3_int64)change.second.stamp);
            sqlite3_bind_int64(upd, 2, (sqlite3_int64)change.second.basis);
            sqlite3_bind_int64(upd, 3, (sqlite3_int64)change.second.boot_id);
            sqlite3_bind_int64(upd, 4, (sqlite3_int64)change.second.margin);
            sqlite3_bind_int64(upd, 5, change.first);
            sqlite3_step(upd);
            sqlite3_reset(upd);
        }
    };

    heal(restampChannelStmt, updateChannelTimeStmt);
    heal(restampScratchStmt, updateScratchTimeStmt);
    heal(restampDirectStmt, updateDirectTimeStmt);

    // Settled entries made before the clock arrived become epoch too, and can now outlive a restart.
    for (auto &row : settled) {
        if (row.time.basis == kTimeBasisEpoch)
            continue;
        const RowAge age = rowAge(row.time);
        row.time.basis = kTimeBasisEpoch;
        row.time.stamp = age.age < nowEpoch ? nowEpoch - age.age : 0;
        row.time.boot_id = 0;
        persistSettled(row);
    }
}

#endif
