#if __has_include("sqlite3.h")

#include "SfppClock.h"
#include "SfppInternal.h"
#include "SfppStore.h"

#include "DebugConfiguration.h"

#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace
{

// A monotonic stamp and a wall stamp describe the same instant while the clock is known good; the
// hole table keeps the wall one so a restart can age it, and translates back on load.
sqlite3_int64 wallForMono(uint32_t monoMs, uint32_t nowMonoMs, uint32_t nowWallS)
{
    const int64_t deltaMs = (int64_t)(int32_t)(monoMs - nowMonoMs);
    const int64_t deltaS = deltaMs >= 0 ? deltaMs / 1000 : -((-deltaMs) / 1000);
    return (sqlite3_int64)nowWallS + deltaS;
}

uint32_t monoForWall(sqlite3_int64 wallS, uint32_t nowMonoMs, uint32_t nowWallS)
{
    const int64_t deltaS = wallS - (int64_t)nowWallS;
    const int64_t mono = (int64_t)nowMonoMs + deltaS * 1000;
    if (mono <= 0)
        return 0;
    if (mono >= (int64_t)UINT32_MAX)
        return UINT32_MAX;
    return (uint32_t)mono;
}

} // namespace

// A clockless archive never writes a hole; only an archive with good time persists one.
void SfppStore::saveHole(const sfppledger::LedgerHoleRecord &record)
{
    const uint32_t nowWall = clock_.wallNowS();
    if (!usable_ || nowWall == 0 || nowTime().basis != kTimeBasisEpoch)
        return;

    // The hole row and its sources are one write: a crash never leaves a partial record behind.
    if (sqlite3_exec(ppDb, "BEGIN;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        LOG_ERROR("StoreForwardpp cannot begin a hole transaction: %s", sqlite3_errmsg(ppDb));
        return;
    }

    bool ok = true;
    const uint32_t nowMono = clock_.monoNowMs();
    sqlite3_reset(holesInsertStmt);
    sqlite3_bind_blob(holesInsertStmt, 1, record.root, SFPP_HASH_SIZE, SQLITE_STATIC);
    sqlite3_bind_int64(holesInsertStmt, 2, (sqlite3_int64)record.id);
    sqlite3_bind_int64(holesInsertStmt, 3, wallForMono(record.firstSeenMs, nowMono, nowWall));
    sqlite3_bind_int64(holesInsertStmt, 4, (sqlite3_int64)record.ageAtSeenS);
    sqlite3_bind_int64(holesInsertStmt, 5, (sqlite3_int64)record.attempts);
    sqlite3_bind_int64(holesInsertStmt, 6, wallForMono(record.nextRetryMs, nowMono, nowWall));
    sqlite3_bind_int64(holesInsertStmt, 7, (sqlite3_int64)record.state);
    sqlite3_bind_int64(holesInsertStmt, 8, (sqlite3_int64)record.inFlightPeer);
    sqlite3_bind_int64(holesInsertStmt, 9, record.revived ? 1 : 0);
    sqlite3_bind_int64(holesInsertStmt, 10, record.revivedOnSummary ? 1 : 0);
    const int res = sqlite3_step(holesInsertStmt);
    if (res != SQLITE_OK && res != SQLITE_DONE) {
        LOG_ERROR("StoreForwardpp cannot persist a hole: %s", sqlite3_errmsg(ppDb));
        ok = false;
    }
    sqlite3_reset(holesInsertStmt);

    if (ok) {
        sqlite3_reset(holeSourcesDeleteStmt);
        sqlite3_bind_blob(holeSourcesDeleteStmt, 1, record.root, SFPP_HASH_SIZE, SQLITE_STATIC);
        sqlite3_bind_int64(holeSourcesDeleteStmt, 2, (sqlite3_int64)record.id);
        if (sqlite3_step(holeSourcesDeleteStmt) != SQLITE_DONE) {
            LOG_ERROR("StoreForwardpp cannot clear a hole's sources: %s", sqlite3_errmsg(ppDb));
            ok = false;
        }
        sqlite3_reset(holeSourcesDeleteStmt);
    }

    for (const auto &source : record.sources) {
        if (!ok)
            break;
        sqlite3_reset(holeSourceInsertStmt);
        sqlite3_bind_blob(holeSourceInsertStmt, 1, record.root, SFPP_HASH_SIZE, SQLITE_STATIC);
        sqlite3_bind_int64(holeSourceInsertStmt, 2, (sqlite3_int64)record.id);
        sqlite3_bind_int64(holeSourceInsertStmt, 3, (sqlite3_int64)source.peer);
        sqlite3_bind_int64(holeSourceInsertStmt, 4, (sqlite3_int64)source.attempts);
        sqlite3_bind_int64(holeSourceInsertStmt, 5, source.struck ? 1 : 0);
        if (sqlite3_step(holeSourceInsertStmt) != SQLITE_DONE) {
            LOG_ERROR("StoreForwardpp cannot persist a hole's source: %s", sqlite3_errmsg(ppDb));
            ok = false;
        }
        sqlite3_reset(holeSourceInsertStmt);
    }

    if (ok) {
        if (sqlite3_exec(ppDb, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
            LOG_ERROR("StoreForwardpp cannot commit a hole transaction: %s", sqlite3_errmsg(ppDb));
            // keep the next write's BEGIN clean, and report a rollback that also fails
            if (sqlite3_exec(ppDb, "ROLLBACK;", nullptr, nullptr, nullptr) != SQLITE_OK)
                LOG_ERROR("StoreForwardpp cannot roll back a hole transaction: %s", sqlite3_errmsg(ppDb));
        }
    } else if (sqlite3_exec(ppDb, "ROLLBACK;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        LOG_ERROR("StoreForwardpp cannot roll back a hole transaction: %s", sqlite3_errmsg(ppDb));
    }
}

void SfppStore::dropHole(const uint8_t *root, pinsketch::Element id)
{
    if (!usable_)
        return;
    for (sqlite3_stmt *stmt : {holeSourcesDeleteStmt, holesDeleteStmt}) {
        sqlite3_reset(stmt);
        sqlite3_bind_blob(stmt, 1, root, SFPP_HASH_SIZE, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 2, (sqlite3_int64)id);
        sqlite3_step(stmt);
        sqlite3_reset(stmt);
    }
}

bool SfppStore::loadHoles(std::vector<sfppledger::LedgerHoleRecord> &out)
{
    out.clear();
    if (!usable_)
        return false;
    uint32_t nowWall = clock_.wallNowS();
    if (nowWall == 0) {
        // A clockless boot dates the rows from the last epoch this store saw, as the settled set does.
        if (prevLastEpoch == 0)
            return false; // no reference to place the stamps against; start empty
        const uint32_t nowUptime = clock_.uptimeSecs();
        nowWall = prevLastEpoch > UINT32_MAX - nowUptime ? UINT32_MAX : prevLastEpoch + nowUptime;
    }
    const uint32_t nowMono = clock_.monoNowMs();

    std::vector<sqlite3_int64> drop;
    sqlite3_reset(holesLoadStmt);
    while (sqlite3_step(holesLoadStmt) == SQLITE_ROW) {
        const sqlite3_int64 rowid = sqlite3_column_int64(holesLoadStmt, 0);
        const uint8_t *root = (const uint8_t *)sqlite3_column_blob(holesLoadStmt, 1);
        if (root == nullptr || sqlite3_column_bytes(holesLoadStmt, 1) != (int)SFPP_HASH_SIZE) {
            drop.push_back(rowid);
            continue;
        }

        sfppledger::LedgerHoleRecord record;
        memcpy(record.root, root, SFPP_HASH_SIZE);
        record.id = (pinsketch::Element)sqlite3_column_int64(holesLoadStmt, 2);
        record.firstSeenMs = monoForWall(sqlite3_column_int64(holesLoadStmt, 3), nowMono, nowWall);
        // The last session can stamp a hole a few seconds past its final time_state write; that
        // instant belongs to the past, so clamp it rather than let it age the hole backwards.
        if (record.firstSeenMs > nowMono)
            record.firstSeenMs = nowMono;
        record.ageAtSeenS = (uint32_t)sqlite3_column_int64(holesLoadStmt, 4);
        record.attempts = (uint16_t)sqlite3_column_int64(holesLoadStmt, 5);
        record.nextRetryMs = monoForWall(sqlite3_column_int64(holesLoadStmt, 6), nowMono, nowWall);
        record.state = (sfppledger::HoleState)sqlite3_column_int(holesLoadStmt, 7);
        record.inFlightPeer = (uint32_t)sqlite3_column_int64(holesLoadStmt, 8);
        record.revived = sqlite3_column_int(holesLoadStmt, 9) != 0;
        record.revivedOnSummary = sqlite3_column_int(holesLoadStmt, 10) != 0;

        sqlite3_reset(holeSourcesLoadStmt);
        sqlite3_bind_blob(holeSourcesLoadStmt, 1, record.root, SFPP_HASH_SIZE, SQLITE_STATIC);
        sqlite3_bind_int64(holeSourcesLoadStmt, 2, (sqlite3_int64)record.id);
        while (sqlite3_step(holeSourcesLoadStmt) == SQLITE_ROW) {
            sfppledger::LedgerSourceRecord source;
            source.peer = (uint32_t)sqlite3_column_int64(holeSourcesLoadStmt, 0);
            source.attempts = (uint16_t)sqlite3_column_int64(holeSourcesLoadStmt, 1);
            source.struck = sqlite3_column_int(holeSourcesLoadStmt, 2) != 0;
            record.sources.push_back(source);
        }
        sqlite3_reset(holeSourcesLoadStmt);
        out.push_back(std::move(record));
    }
    sqlite3_reset(holesLoadStmt);

    for (sqlite3_int64 rowid : drop) {
        sqlite3_reset(holesDeleteRowidStmt);
        sqlite3_bind_int64(holesDeleteRowidStmt, 1, rowid);
        sqlite3_step(holesDeleteRowidStmt);
        sqlite3_reset(holesDeleteRowidStmt);
    }
    return true;
}

#endif
