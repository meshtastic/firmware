#if __has_include("sqlite3.h")

#include "SfppClock.h"
#include "SfppInternal.h"
#include "SfppStore.h"

#include "DebugConfiguration.h"
#include "RTC.h"
#include "platform/portduino/PortduinoGlue.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

using sfpptime::configuredRetentionS;

void SfppStore::pruneSettledByRetention()
{
    const uint32_t retention = configuredRetentionS();
    for (auto it = settled.begin(); it != settled.end();) {
        if (storedAgeS(it->time) < retention) {
            ++it;
            continue;
        }
        forgetSettled(it->root, SFPP_HASH_SIZE, it->id, it->reason);
        it = settled.erase(it);
    }
}

size_t SfppStore::settledCeiling() const
{
    const uint32_t rows = portduino_config.sfpp_max_rows;
    if (rows == 0)
        return 0; // time retention is the only bound
    // A tiny row cap evicts faster than retention removes settled entries. Eight times the cap,
    // with a small floor, keeps the whole window for any normal cap while still refusing a runaway.
    const uint64_t scaled = (uint64_t)rows * 8;
    constexpr size_t floorCount = 1024;
    return scaled > std::numeric_limits<size_t>::max() ? std::numeric_limits<size_t>::max()
                                                       : (size_t)(scaled > floorCount ? scaled : floorCount);
}

void SfppStore::persistSettled(const SettledRow &row)
{
    // Only an epoch stamp ages correctly after a restart (the settled table is not restamped), so an
    // uptime- or age-based entry, or any entry made without a proper clock, stays in memory only.
    if (row.time.basis != kTimeBasisEpoch || clock_.wallNowS() == 0)
        return;
    sqlite3_reset(settledInsertStmt);
    sqlite3_bind_blob(settledInsertStmt, 1, row.root, SFPP_HASH_SIZE, SQLITE_STATIC);
    if (row.hasHash)
        sqlite3_bind_blob(settledInsertStmt, 2, row.hash, SFPP_HASH_SIZE, SQLITE_STATIC);
    else
        sqlite3_bind_null(settledInsertStmt, 2);
    sqlite3_bind_int64(settledInsertStmt, 3, (sqlite3_int64)row.id);
    sqlite3_bind_int64(settledInsertStmt, 4, (sqlite3_int64)row.checksum);
    sqlite3_bind_int64(settledInsertStmt, 5, (sqlite3_int64)row.time.stamp);
    sqlite3_bind_int64(settledInsertStmt, 6, (sqlite3_int64)row.time.basis);
    sqlite3_bind_int64(settledInsertStmt, 7, (sqlite3_int64)row.time.boot_id);
    sqlite3_bind_int64(settledInsertStmt, 8, (sqlite3_int64)row.time.margin);
    sqlite3_bind_int64(settledInsertStmt, 9, (sqlite3_int64)row.reason);
    const int res = sqlite3_step(settledInsertStmt);
    if (res != SQLITE_OK && res != SQLITE_DONE)
        LOG_ERROR("StoreForwardpp cannot persist a settled entry: %s", sqlite3_errmsg(ppDb));
    sqlite3_reset(settledInsertStmt);
}

void SfppStore::forgetSettled(const uint8_t *root_hash, size_t root_hash_len, pinsketch::Element id, SettledReason reason)
{
    sqlite3_reset(settledDeleteKeyStmt);
    sqlite3_bind_blob(settledDeleteKeyStmt, 1, root_hash, (int)(root_hash_len < SFPP_HASH_SIZE ? root_hash_len : SFPP_HASH_SIZE),
                      SQLITE_STATIC);
    sqlite3_bind_int64(settledDeleteKeyStmt, 2, (sqlite3_int64)id);
    sqlite3_bind_int64(settledDeleteKeyStmt, 3, (sqlite3_int64)reason);
    sqlite3_step(settledDeleteKeyStmt);
    sqlite3_reset(settledDeleteKeyStmt);
}

void SfppStore::settleRow(const uint8_t *root_hash, size_t root_hash_len, const uint8_t *hash, pinsketch::Element id,
                          uint64_t checksum, SettledReason reason, const RowTime &time)
{
    // Re-settling the same reason replaces the entry instead of counting it twice.
    settled.erase(std::remove_if(settled.begin(), settled.end(),
                                 [&](const SettledRow &row) {
                                     return row.id == id && row.reason == reason &&
                                            memcmp(row.root, root_hash, root_hash_len) == 0;
                                 }),
                  settled.end());
    pruneSettledByRetention();
    // Retention, not a fixed count, is the normal bound. The optional ceiling only guards a
    // runaway; the oldest entry goes first, exactly as a row would.
    const size_t ceiling = settledCeiling();
    if (ceiling != 0 && settled.size() >= ceiling) {
        size_t oldest = 0;
        uint32_t oldestAge = rowAge(settled[0].time).age;
        for (size_t i = 1; i < settled.size(); i++) {
            const uint32_t age = rowAge(settled[i].time).age;
            if (age > oldestAge) {
                oldestAge = age;
                oldest = i;
            }
        }
        forgetSettled(settled[oldest].root, SFPP_HASH_SIZE, settled[oldest].id, settled[oldest].reason);
        settled.erase(settled.begin() + oldest);
    }
    SettledRow row = {};
    memcpy(row.root, root_hash, root_hash_len < SFPP_HASH_SIZE ? root_hash_len : SFPP_HASH_SIZE);
    row.hasHash = hash != nullptr;
    if (hash)
        memcpy(row.hash, hash, SFPP_HASH_SIZE);
    row.id = id;
    row.checksum = checksum;
    row.time = time;
    row.reason = reason;
    settled.push_back(row);
    persistSettled(row);
}

void SfppStore::settleEvicted(const uint8_t *root_hash, size_t root_hash_len, const uint8_t *hash, pinsketch::Element id,
                              uint64_t checksum, const RowTime &time)
{
    settleRow(root_hash, root_hash_len, hash, id, checksum, SettledReason::Evicted, time);
}

void SfppStore::settleHole(const uint8_t *root_hash, size_t root_hash_len, pinsketch::Element id, uint64_t checksum,
                           SettledReason reason, const RowTime &time)
{
    settleRow(root_hash, root_hash_len, nullptr, id, checksum, reason, time);
}

void SfppStore::unsettleHole(const uint8_t *root_hash, size_t root_hash_len, pinsketch::Element id, SettledReason reason)
{
    settled.erase(std::remove_if(settled.begin(), settled.end(),
                                 [&](const SettledRow &row) {
                                     return row.id == id && row.reason == reason &&
                                            memcmp(row.root, root_hash, root_hash_len) == 0;
                                 }),
                  settled.end());
    forgetSettled(root_hash, root_hash_len, id, reason);
}

void SfppStore::loadSettled()
{
    settled.clear();
    std::vector<sqlite3_int64> drop;
    sqlite3_reset(settledLoadStmt);
    while (sqlite3_step(settledLoadStmt) == SQLITE_ROW) {
        const sqlite3_int64 rowid = sqlite3_column_int64(settledLoadStmt, 0);
        const uint8_t *root = (const uint8_t *)sqlite3_column_blob(settledLoadStmt, 1);
        const int rootLen = sqlite3_column_bytes(settledLoadStmt, 1);
        if (root == nullptr || rootLen != (int)SFPP_HASH_SIZE) {
            drop.push_back(rowid);
            continue;
        }
        SettledRow row = {};
        memcpy(row.root, root, SFPP_HASH_SIZE);
        const uint8_t *hash = (const uint8_t *)sqlite3_column_blob(settledLoadStmt, 2);
        if (hash != nullptr && sqlite3_column_bytes(settledLoadStmt, 2) == (int)SFPP_HASH_SIZE) {
            memcpy(row.hash, hash, SFPP_HASH_SIZE);
            row.hasHash = true;
        }
        row.id = (pinsketch::Element)sqlite3_column_int64(settledLoadStmt, 3);
        row.checksum = (uint64_t)sqlite3_column_int64(settledLoadStmt, 4);
        row.time.stamp = (uint32_t)sqlite3_column_int64(settledLoadStmt, 5);
        row.time.basis = (uint8_t)sqlite3_column_int(settledLoadStmt, 6);
        row.time.boot_id = (uint32_t)sqlite3_column_int64(settledLoadStmt, 7);
        row.time.margin = (uint32_t)sqlite3_column_int64(settledLoadStmt, 8);
        row.reason = (SettledReason)sqlite3_column_int(settledLoadStmt, 9);
        // Only an epoch stamp ages across a restart; an older store may hold others.
        if (row.time.basis != kTimeBasisEpoch || storedAgeS(row.time) >= configuredRetentionS()) {
            drop.push_back(rowid);
            continue;
        }
        settled.push_back(row);
    }
    sqlite3_reset(settledLoadStmt);

    for (sqlite3_int64 rowid : drop) {
        sqlite3_reset(settledDeleteRowidStmt);
        sqlite3_bind_int64(settledDeleteRowidStmt, 1, rowid);
        sqlite3_step(settledDeleteRowidStmt);
        sqlite3_reset(settledDeleteRowidStmt);
    }
}

bool SfppStore::hasSettledHole(const uint8_t *root_hash, size_t root_hash_len, pinsketch::Element id, SettledReason reason) const
{
    for (const auto &row : settled)
        if (row.id == id && row.reason == reason && memcmp(row.root, root_hash, root_hash_len) == 0)
            return true;
    return false;
}

void SfppStore::collectSettledQuarantined(std::vector<SettledRef> &out) const
{
    out.clear();
    for (const auto &row : settled) {
        if (row.reason != SettledReason::Quarantined)
            continue;
        SettledRef ref = {};
        memcpy(ref.root, row.root, SFPP_HASH_SIZE);
        ref.id = row.id;
        out.push_back(ref);
    }
}

bool SfppStore::isSettledHash(const uint8_t *root_hash, size_t root_hash_len, const uint8_t *hash) const
{
    for (const auto &row : settled) {
        if ((row.reason == SettledReason::Evicted || row.reason == SettledReason::Matched) &&
            memcmp(row.root, root_hash, root_hash_len) == 0 && memcmp(row.hash, hash, SFPP_HASH_SIZE) == 0)
            return true;
    }
    return false;
}

#endif
