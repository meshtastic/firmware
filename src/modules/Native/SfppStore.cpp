#if __has_include("sqlite3.h")

#include "MeshService.h"
#include "RTC.h"
#include "SHA256.h"
#include "SfppInternal.h"
#include "StoreForwardPlusPlus.h"
#include "UptimeClock.h"
#include "concurrency/LockGuard.h"
#include "mesh/CryptoEngine.h"
#include "mesh/Throttle.h"
#include "meshUtils.h"
#include "modules/RoutingModule.h"
#include "sfpp/SfppFrame.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <pb_decode.h>
#include <pb_encode.h>
#include <utility>
#include <vector>

using sfpptime::configuredRetentionS;

static int readSchemaVersion(sqlite3 *db, bool &hasTables)
{
    int version = 0;
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        version = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    st = nullptr;
    hasTables = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master WHERE type='table' LIMIT 1;", -1, &st, NULL) == SQLITE_OK)
        hasTables = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return version;
}

SfppStore::~SfppStore()
{
    closeStore();
}

void SfppStore::closeStore()
{
    sqlite3_stmt **statements[] = {
        &canon_insert_stmt,      &scratch_insert_stmt,    &identityCanonStmt,     &identityScratchStmt,
        &replaceCanonCopyStmt,   &replaceScratchCopyStmt, &checkDupMessageHash,   &checkScratch,
        &removeScratch,          &fromScratchStmt,        &getHashFromRootStmt,   &addRootToMappingsStmt,
        &getFullRootHashStmt,    &getScratchCountStmt,    &scratchTimeRowsStmt,   &deleteScratchRowidStmt,
        &canonTimeRowsStmt,      &deleteCanonRowidStmt,   &bucketSummaryStmt,     &bucketIdsStmt,
        &windowSummaryStmt,      &windowIdsStmt,          &countCanonObjectsStmt, &windowObjectByShortIdStmt,
        &getObjectByShortIdStmt, &deleteCanonStmt,        &unindexedObjectsStmt,  &setObjectIndexStmt,
        &timeStateReadStmt,      &timeStateWriteStmt,     &restampChannelStmt,    &restampScratchStmt,
        &restampDirectStmt,      &updateChannelTimeStmt,  &updateScratchTimeStmt, &updateDirectTimeStmt,
        &canonObjectRowsStmt,    &canonStateByHashStmt,   &authStatsStmt,         &settledInsertStmt,
        &settledDeleteKeyStmt,   &settledDeleteRowidStmt, &settledLoadStmt,       &cipherForHashStmt,
        &holesInsertStmt,        &holesDeleteStmt,        &holesDeleteRowidStmt,  &holesLoadStmt,
        &holeSourcesDeleteStmt,  &holeSourceInsertStmt,   &holeSourcesLoadStmt,   &maintenanceTimeRowsStmt,
    };
    for (sqlite3_stmt **stmt : statements) {
        if (*stmt)
            sqlite3_finalize(*stmt);
        *stmt = nullptr;
    }
    if (ppDb)
        sqlite3_close(ppDb);
    ppDb = nullptr;
    usable_ = false;
}

// Logs why the store cannot be used and leaves it closed; SF++ then stays off, the daemon runs on.
bool SfppStore::failOpen(const char *why)
{
    LOG_ERROR("StoreForwardpp store unusable, SF++ disabled: %s (%s)", why, ppDb ? sqlite3_errmsg(ppDb) : "no handle");
    closeStore();
    return false;
}

bool SfppStore::openStore(const uint8_t *derivedRoot, bool haveDerived)
{
    bool ok = true;
    std::string db_path = portduino_config.sfpp_db_path + "storeforwardpp.db";
    LOG_INFO("Opening StoreForwardpp DB at %s", db_path.c_str());
    int res = sqlite3_open(db_path.c_str(), &ppDb);
    if (res != SQLITE_OK)
        return failOpen("cannot open the database");
    if (sqlite3_db_readonly(ppDb, "main"))
        return failOpen("the database opened read-only");

    bool hasTables = false;
    const int foundVersion = readSchemaVersion(ppDb, hasTables);
    if (hasTables && foundVersion != kSchemaVersion) {
        const std::string aside = db_path + ".v" + std::to_string(foundVersion) + "-" + std::to_string(getTime());
        LOG_WARN("StoreForwardpp DB schema %d, expected %d: moving it to %s and starting empty", foundVersion, kSchemaVersion,
                 aside.c_str());
        sqlite3_close(ppDb);
        ppDb = nullptr;
        if (std::rename(db_path.c_str(), aside.c_str()) != 0)
            return failOpen("cannot move the old database aside");
        std::rename((db_path + "-journal").c_str(), (aside + "-journal").c_str());
        res = sqlite3_open(db_path.c_str(), &ppDb);
        if (res != SQLITE_OK)
            return failOpen("cannot reopen the database");
    }

    // A v2 store belongs to the channel root it was built under. If it has channel mappings and none
    // is our derived root, the channel name or key changed: move it aside and start a fresh store.
    {
        bool hasChannelMapping = false;
        bool matchesDerived = false;
        if (haveDerived) {
            sqlite3_stmt *stmt = nullptr;
            // A fresh file has no mappings table yet, so this simply finds nothing.
            if (sqlite3_prepare_v2(ppDb, "select root_hash from mappings where chain_type=?;", -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_int(stmt, 1, mapping_types::channel_mapping);
                while (sqlite3_step(stmt) == SQLITE_ROW) {
                    hasChannelMapping = true;
                    const uint8_t *root = (const uint8_t *)sqlite3_column_blob(stmt, 0);
                    const int len = sqlite3_column_bytes(stmt, 0);
                    if (root && len == (int)SFPP_HASH_SIZE && memcmp(root, derivedRoot, SFPP_HASH_SIZE) == 0)
                        matchesDerived = true;
                }
            }
            if (stmt)
                sqlite3_finalize(stmt);
        }
        if (haveDerived && hasChannelMapping && !matchesDerived) {
            const std::string aside = db_path + ".root-" + std::to_string(getTime());
            LOG_WARN("StoreForwardpp channel root changed: moving %s aside and starting empty", aside.c_str());
            sqlite3_close(ppDb);
            ppDb = nullptr;
            if (std::rename(db_path.c_str(), aside.c_str()) != 0)
                return failOpen("cannot move the old database aside");
            std::rename((db_path + "-journal").c_str(), (aside + "-journal").c_str());
            res = sqlite3_open(db_path.c_str(), &ppDb);
            if (res != SQLITE_OK)
                return failOpen("cannot reopen the database");
        }
    }
    char *err = nullptr;

    res = sqlite3_exec(ppDb, "         \
        CREATE TABLE IF NOT EXISTS     \
        channel_messages(              \
        destination INT NOT NULL,      \
        sender INT NOT NULL,           \
        packet_id INT NOT NULL,        \
        rx_time INT NOT NULL,          \
        root_hash BLOB NOT NULL,       \
        encrypted_bytes BLOB NOT NULL, \
        message_hash BLOB NOT NULL,    \
        short_id INT,                  \
        checksum INT,                  \
        time_basis INT NOT NULL DEFAULT 0, \
        boot_id INT NOT NULL DEFAULT 0,    \
        age_margin INT NOT NULL DEFAULT 0, \
        bucket INT DEFAULT 0,          \
        auth_class INT NOT NULL DEFAULT 2, \
        auth_state INT NOT NULL DEFAULT 0, \
        PRIMARY KEY (message_hash)     \
        );",
                       NULL, NULL, &err);
    if (res != SQLITE_OK) {
        LOG_ERROR("Failed to create table: %s", sqlite3_errmsg(ppDb));
        ok = false;
    }
    if (err != nullptr)
        LOG_ERROR("%s", err);
    sqlite3_free(err);

    res = sqlite3_exec(ppDb, "         \
        CREATE TABLE IF NOT EXISTS     \
        local_messages(                \
        destination INT NOT NULL,      \
        sender INT NOT NULL,           \
        packet_id INT NOT NULL,        \
        rx_time INT NOT NULL,          \
        root_hash BLOB NOT NULL,       \
        encrypted_bytes BLOB NOT NULL, \
        message_hash BLOB NOT NULL,    \
        time_basis INT NOT NULL DEFAULT 0, \
        boot_id INT NOT NULL DEFAULT 0,    \
        age_margin INT NOT NULL DEFAULT 0, \
        PRIMARY KEY (message_hash)     \
        );",
                       NULL, NULL, &err);
    if (res != SQLITE_OK) {
        LOG_ERROR("Failed to create table: %s", sqlite3_errmsg(ppDb));
        ok = false;
    }
    if (err != nullptr)
        LOG_ERROR("%s", err);
    sqlite3_free(err);

    // create table DMs
    res = sqlite3_exec(ppDb, "         \
        CREATE TABLE IF NOT EXISTS     \
        direct_messages(               \
        destination INT NOT NULL,      \
        sender INT NOT NULL,           \
        packet_id INT NOT NULL,        \
        rx_time INT NOT NULL,          \
        root_hash BLOB NOT NULL,       \
        encrypted_bytes BLOB NOT NULL, \
        message_hash BLOB NOT NULL,    \
        time_basis INT NOT NULL DEFAULT 0, \
        boot_id INT NOT NULL DEFAULT 0,    \
        age_margin INT NOT NULL DEFAULT 0, \
        PRIMARY KEY (message_hash)     \
        );",
                       NULL, NULL, &err);

    if (res != SQLITE_OK) {
        LOG_ERROR("Failed to create table: %s", sqlite3_errmsg(ppDb));
        ok = false;
    }
    if (err != nullptr)
        LOG_ERROR("%s", err);
    sqlite3_free(err);

    // mappings table -- connects the root hashes to channel hashes and DM identifiers. Keyed by the
    // root, not the 1-byte identifier, so two channels that share a hash keep separate stores.
    // The type column keeps its stored name, chain_type, so archives already on disk open unchanged.
    res = sqlite3_exec(ppDb, "         \
        CREATE TABLE IF NOT EXISTS     \
        mappings(                      \
        chain_type INT NOT NULL,       \
        identifier INT NOT NULL,       \
        root_hash BLOB NOT NULL,       \
        PRIMARY KEY (root_hash)        \
        );",
                       NULL, NULL, &err);

    if (res != SQLITE_OK) {
        LOG_ERROR("Failed to create table: %s", sqlite3_errmsg(ppDb));
        ok = false;
    }
    if (err != nullptr)
        LOG_ERROR("%s", err);
    sqlite3_free(err);

    // One row of time state: the boot in progress and the last uptime/epoch seen in it, so a restart
    // can age a previous boot's rows and add the downtime when both ends had a proper clock.
    res = sqlite3_exec(ppDb, "         \
        CREATE TABLE IF NOT EXISTS     \
        time_state(                    \
        id INT PRIMARY KEY,            \
        boot_id INT NOT NULL DEFAULT 0,    \
        boot_epoch INT NOT NULL DEFAULT 0, \
        last_uptime INT NOT NULL DEFAULT 0,\
        last_epoch INT NOT NULL DEFAULT 0, \
        os_boot TEXT NOT NULL DEFAULT '' \
        );",
                       NULL, NULL, &err);
    if (res != SQLITE_OK) {
        LOG_ERROR("Failed to create table: %s", sqlite3_errmsg(ppDb));
        ok = false;
    }
    if (err != nullptr)
        LOG_ERROR("%s", err);
    sqlite3_free(err);

    // Settled hashes and holes outlive a restart when the node had a proper clock when they settled.
    // The three-part key is the same identity the in-memory set replaces on: root, short ID, reason.
    res = sqlite3_exec(ppDb, "         \
        CREATE TABLE IF NOT EXISTS     \
        settled(                       \
        root_hash BLOB NOT NULL,       \
        message_hash BLOB,             \
        short_id INT NOT NULL,         \
        checksum INT NOT NULL,         \
        rx_time INT NOT NULL,          \
        time_basis INT NOT NULL DEFAULT 0, \
        boot_id INT NOT NULL DEFAULT 0,    \
        age_margin INT NOT NULL DEFAULT 0, \
        reason INT NOT NULL,           \
        PRIMARY KEY (root_hash, short_id, reason) \
        );",
                       NULL, NULL, &err);
    if (res != SQLITE_OK) {
        LOG_ERROR("Failed to create settled table: %s", sqlite3_errmsg(ppDb));
        ok = false;
    }
    if (err != nullptr)
        LOG_ERROR("%s", err);
    sqlite3_free(err);

    // The hole ledger's rows, with their sources beside them. A hole is stored as the wall time it
    // was first seen; its monotonic stamps are translated when it is saved and loaded.
    res = sqlite3_exec(ppDb, "         \
        CREATE TABLE IF NOT EXISTS     \
        holes(                         \
        root_hash BLOB NOT NULL,       \
        short_id INT NOT NULL,         \
        first_seen INT NOT NULL,       \
        age_at_seen INT NOT NULL,      \
        attempts INT NOT NULL,         \
        next_retry INT NOT NULL,       \
        state INT NOT NULL,            \
        in_flight_peer INT NOT NULL,   \
        revived INT NOT NULL,          \
        revived_on_summary INT NOT NULL, \
        PRIMARY KEY (root_hash, short_id) \
        );",
                       NULL, NULL, &err);
    if (res != SQLITE_OK) {
        LOG_ERROR("Failed to create holes table: %s", sqlite3_errmsg(ppDb));
        ok = false;
    }
    if (err != nullptr)
        LOG_ERROR("%s", err);
    sqlite3_free(err);

    res = sqlite3_exec(ppDb, "         \
        CREATE TABLE IF NOT EXISTS     \
        hole_sources(                  \
        root_hash BLOB NOT NULL,       \
        short_id INT NOT NULL,         \
        peer INT NOT NULL,             \
        attempts INT NOT NULL,         \
        struck INT NOT NULL,           \
        PRIMARY KEY (root_hash, short_id, peer) \
        );",
                       NULL, NULL, &err);
    if (res != SQLITE_OK) {
        LOG_ERROR("Failed to create hole sources table: %s", sqlite3_errmsg(ppDb));
        ok = false;
    }
    if (err != nullptr)
        LOG_ERROR("%s", err);
    sqlite3_free(err);

    if (!ok)
        return failOpen("cannot create the tables");

    // Every statement is prepared once here; one that fails would make its every later use a silent no-op.
    auto prepare = [&](const char *sql, sqlite3_stmt **stmt) {
        if (sqlite3_prepare_v2(ppDb, sql, -1, stmt, NULL) != SQLITE_OK) {
            LOG_ERROR("StoreForwardpp cannot prepare: %s", sqlite3_errmsg(ppDb));
            ok = false;
        }
    };

    // prepared statements *should* make this faster.
    prepare("INSERT INTO channel_messages (destination, sender, packet_id, root_hash, \
        encrypted_bytes, message_hash, rx_time, short_id, checksum, time_basis, boot_id, age_margin, bucket, \
        auth_class, auth_state) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            &canon_insert_stmt);

    prepare("select message_hash, auth_state, auth_class, rx_time, time_basis, boot_id, age_margin "
            "from channel_messages where sender=? and packet_id=? and destination=? "
            "and substr(root_hash,1,?)=? order by rowid limit 1;",
            &identityCanonStmt);
    prepare("select message_hash from local_messages where sender=? and packet_id=? and destination=? "
            "and substr(root_hash,1,?)=? order by rowid limit 1;",
            &identityScratchStmt);
    prepare("update channel_messages set encrypted_bytes=?, message_hash=?, short_id=?, checksum=?, bucket=?, "
            "auth_class=?, auth_state=? where message_hash=?;",
            &replaceCanonCopyStmt);
    prepare("update local_messages set encrypted_bytes=?, message_hash=? where message_hash=?;", &replaceScratchCopyStmt);

    // Both identifiers are stored beside the object, so summarising a bucket never rehashes and a
    // restart costs a query rather than a pass over the store.
    prepare("select short_id, checksum from channel_messages \
        where substr(root_hash,1,?)=? and bucket=? and short_id is not null;",
            &bucketSummaryStmt);

    prepare("select message_hash from channel_messages where short_id is null limit 128;", &unindexedObjectsStmt);

    prepare("update channel_messages set short_id=?, checksum=? where message_hash=?;", &setObjectIndexStmt);

    prepare("select short_id from channel_messages \
        where substr(root_hash,1,?)=? and bucket=? and short_id is not null order by short_id;",
            &bucketIdsStmt);

    // Whole-window queries span every content bucket. The age is applied after the read because the
    // stamps have several bases and only rowAge() can compare them.
    prepare("select short_id, checksum, rx_time, time_basis, boot_id, age_margin, auth_state from channel_messages \
        where substr(root_hash,1,?)=? and short_id is not null;",
            &windowSummaryStmt);

    prepare("select short_id, rx_time, time_basis, boot_id, age_margin, auth_state from channel_messages \
        where substr(root_hash,1,?)=? and short_id is not null;",
            &windowIdsStmt);

    prepare("select count(*) from channel_messages where substr(root_hash,1,?)=?;", &countCanonObjectsStmt);

    prepare("select destination, sender, packet_id, encrypted_bytes, rx_time, time_basis, boot_id, \
        age_margin, auth_class, auth_state from channel_messages where substr(root_hash,1,?)=? and short_id=?;",
            &windowObjectByShortIdStmt);

    prepare("select destination, sender, packet_id, encrypted_bytes, message_hash, rx_time, \
        time_basis, boot_id, age_margin, auth_class, auth_state from channel_messages where substr(root_hash,1,?)=? and bucket=? and short_id=?;",
            &getObjectByShortIdStmt);

    prepare("delete from channel_messages where message_hash=?;", &deleteCanonStmt);

    prepare("INSERT INTO local_messages (destination, sender, packet_id, root_hash, \
        encrypted_bytes, message_hash, rx_time, time_basis, boot_id, age_margin) \
        VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            &scratch_insert_stmt);

    prepare("select destination, sender, packet_id, encrypted_bytes, message_hash, rx_time, root_hash, \
        time_basis, boot_id, age_margin from local_messages where root_hash=? order by rx_time asc;", // earliest first
            &fromScratchStmt);

    prepare("SELECT COUNT(*) from channel_messages where substr(message_hash,1,?)=?", &checkDupMessageHash);

    prepare("SELECT COUNT(*) from local_messages where substr(message_hash,1,?)=?", &checkScratch);

    prepare("DELETE from local_messages where substr(message_hash,1,?)=?", &removeScratch);

    prepare("select identifier from mappings where substr(root_hash,1,?)=?;", &getHashFromRootStmt);

    prepare("INSERT OR REPLACE INTO mappings (chain_type, identifier, root_hash) VALUES(?, ?, ?);", &addRootToMappingsStmt);

    prepare("select root_hash from mappings where substr(root_hash,1,?)=?;", &getFullRootHashStmt);

    prepare("SELECT count(*) FROM local_messages WHERE substr(root_hash,1,?)=?;", &getScratchCountStmt);

    prepare("select rowid, rx_time, time_basis, boot_id, age_margin from local_messages;", &scratchTimeRowsStmt);

    prepare("DELETE FROM local_messages WHERE rowid=?;", &deleteScratchRowidStmt);

    prepare("select rowid, rx_time, time_basis, boot_id, age_margin from channel_messages "
            "where substr(root_hash,1,?)=?;",
            &canonTimeRowsStmt);
    prepare("select rowid, rx_time, time_basis, boot_id, age_margin from channel_messages "
            "where substr(root_hash,1,?)=? and rowid > ? order by rowid limit ?;",
            &maintenanceTimeRowsStmt);

    prepare("select rowid, message_hash, short_id, checksum, rx_time, time_basis, boot_id, age_margin "
            "from channel_messages where substr(root_hash,1,?)=?;",
            &canonObjectRowsStmt);

    prepare("select auth_state from channel_messages where substr(message_hash,1,?)=? limit 1;", &canonStateByHashStmt);
    prepare("select encrypted_bytes from channel_messages where substr(message_hash,1,?)=? limit 1;", &cipherForHashStmt);
    prepare("select auth_class, auth_state, count(*) from channel_messages where substr(root_hash,1,?)=? "
            "group by auth_class, auth_state;",
            &authStatsStmt);

    prepare("DELETE FROM channel_messages WHERE rowid=?;", &deleteCanonRowidStmt);

    prepare("select boot_id, last_uptime, last_epoch, os_boot from time_state where id=1;", &timeStateReadStmt);
    prepare("INSERT OR REPLACE INTO time_state (id, boot_id, boot_epoch, last_uptime, last_epoch, os_boot) "
            "VALUES(1, ?, ?, ?, ?, ?);",
            &timeStateWriteStmt);

    prepare("select rowid, rx_time, time_basis, boot_id, age_margin from channel_messages;", &restampChannelStmt);
    prepare("select rowid, rx_time, time_basis, boot_id, age_margin from local_messages;", &restampScratchStmt);
    prepare("select rowid, rx_time, time_basis, boot_id, age_margin from direct_messages;", &restampDirectStmt);
    prepare("update channel_messages set rx_time=?, time_basis=?, boot_id=?, age_margin=? where rowid=?;",
            &updateChannelTimeStmt);
    prepare("update local_messages set rx_time=?, time_basis=?, boot_id=?, age_margin=? where rowid=?;", &updateScratchTimeStmt);
    prepare("update direct_messages set rx_time=?, time_basis=?, boot_id=?, age_margin=? where rowid=?;", &updateDirectTimeStmt);

    prepare("INSERT OR REPLACE INTO settled (root_hash, message_hash, short_id, checksum, rx_time, time_basis, "
            "boot_id, age_margin, reason) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?);",
            &settledInsertStmt);
    prepare("DELETE FROM settled WHERE root_hash=? AND short_id=? AND reason=?;", &settledDeleteKeyStmt);
    prepare("DELETE FROM settled WHERE rowid=?;", &settledDeleteRowidStmt);
    prepare("select rowid, root_hash, message_hash, short_id, checksum, rx_time, time_basis, boot_id, age_margin, "
            "reason from settled;",
            &settledLoadStmt);

    prepare("INSERT OR REPLACE INTO holes (root_hash, short_id, first_seen, age_at_seen, attempts, next_retry, state, "
            "in_flight_peer, revived, revived_on_summary) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            &holesInsertStmt);
    prepare("DELETE FROM holes WHERE root_hash=? AND short_id=?;", &holesDeleteStmt);
    prepare("DELETE FROM holes WHERE rowid=?;", &holesDeleteRowidStmt);
    prepare("select rowid, root_hash, short_id, first_seen, age_at_seen, attempts, next_retry, state, in_flight_peer, "
            "revived, revived_on_summary from holes order by rowid;",
            &holesLoadStmt);
    prepare("DELETE FROM hole_sources WHERE root_hash=? AND short_id=?;", &holeSourcesDeleteStmt);
    prepare("INSERT OR REPLACE INTO hole_sources (root_hash, short_id, peer, attempts, struck) VALUES(?, ?, ?, ?, ?);",
            &holeSourceInsertStmt);
    prepare("select peer, attempts, struck from hole_sources where root_hash=? and short_id=? order by rowid;",
            &holeSourcesLoadStmt);

    if (!ok)
        return failOpen("cannot prepare the statements");
    // Stamped only once the schema and every statement are known good.
    if (sqlite3_exec(ppDb, ("PRAGMA user_version = " + std::to_string(kSchemaVersion) + ";").c_str(), NULL, NULL, NULL) !=
        SQLITE_OK)
        return failOpen("cannot stamp the schema version");
    usable_ = true;

    initTimeState();
    restampPreviousBoot();
    backfillSetIndex();
    loadSettled();
    return true;
}

void SfppStore::trimCanonByRetention(uint8_t *root_hash, size_t root_hash_len)
{
    std::vector<sqlite3_int64> drop;
    sqlite3_reset(canonTimeRowsStmt);
    sqlite3_bind_int(canonTimeRowsStmt, 1, root_hash_len);
    sqlite3_bind_blob(canonTimeRowsStmt, 2, root_hash, root_hash_len, SQLITE_STATIC);
    while (sqlite3_step(canonTimeRowsStmt) == SQLITE_ROW) {
        RowTime t;
        const sqlite3_int64 rowid = sqlite3_column_int64(canonTimeRowsStmt, 0);
        t.stamp = (uint32_t)sqlite3_column_int64(canonTimeRowsStmt, 1);
        t.basis = (uint8_t)sqlite3_column_int64(canonTimeRowsStmt, 2);
        t.boot_id = (uint32_t)sqlite3_column_int64(canonTimeRowsStmt, 3);
        t.margin = (uint32_t)sqlite3_column_int64(canonTimeRowsStmt, 4);
        if (storedAgeS(t) >= configuredRetentionS())
            drop.push_back(rowid);
    }
    sqlite3_reset(canonTimeRowsStmt);

    for (sqlite3_int64 rowid : drop) {
        sqlite3_reset(deleteCanonRowidStmt);
        sqlite3_bind_int64(deleteCanonRowidStmt, 1, rowid);
        sqlite3_step(deleteCanonRowidStmt);
        sqlite3_reset(deleteCanonRowidStmt);
    }
    pruneSettledByRetention();
}

bool SfppStore::enforceRowCap(const uint8_t *root_hash, size_t root_hash_len)
{
    const uint32_t cap = portduino_config.sfpp_max_rows;
    if (cap == 0)
        return false;
    if (countCanonObjects(root_hash, root_hash_len) <= cap)
        return false;

    struct Candidate {
        sqlite3_int64 rowid;
        uint8_t hash[SFPP_HASH_SIZE];
        pinsketch::Element id;
        uint64_t checksum;
        RowTime time;
        uint32_t age;
        bool dateless;
    };
    std::vector<Candidate> rows;

    sqlite3_reset(canonObjectRowsStmt);
    sqlite3_bind_int(canonObjectRowsStmt, 1, (int)root_hash_len);
    sqlite3_bind_blob(canonObjectRowsStmt, 2, root_hash, (int)root_hash_len, SQLITE_STATIC);
    while (sqlite3_step(canonObjectRowsStmt) == SQLITE_ROW) {
        Candidate row = {};
        row.rowid = sqlite3_column_int64(canonObjectRowsStmt, 0);
        const uint8_t *hash = (const uint8_t *)sqlite3_column_blob(canonObjectRowsStmt, 1);
        if (hash)
            memcpy(row.hash, hash, SFPP_HASH_SIZE);
        row.id = (pinsketch::Element)sqlite3_column_int64(canonObjectRowsStmt, 2);
        row.checksum = (uint64_t)sqlite3_column_int64(canonObjectRowsStmt, 3);
        row.time.stamp = (uint32_t)sqlite3_column_int64(canonObjectRowsStmt, 4);
        row.time.basis = (uint8_t)sqlite3_column_int(canonObjectRowsStmt, 5);
        row.time.boot_id = (uint32_t)sqlite3_column_int64(canonObjectRowsStmt, 6);
        row.time.margin = (uint32_t)sqlite3_column_int64(canonObjectRowsStmt, 7);
        const RowAge age = rowAge(row.time);
        row.age = age.age;
        row.dateless = !age.has_reference && row.time.basis == kTimeBasisEpoch && age.age == 0;
        rows.push_back(row);
    }
    sqlite3_reset(canonObjectRowsStmt);

    if (rows.size() <= cap)
        return false;

    std::sort(rows.begin(), rows.end(), [](const Candidate &a, const Candidate &b) {
        if (a.dateless != b.dateless)
            return a.dateless; // a row no clock can date goes before any row that still has an age
        if (a.age != b.age)
            return a.age > b.age;
        return a.rowid < b.rowid;
    });

    const size_t drop = rows.size() - cap;
    for (size_t i = 0; i < drop; i++) {
        sqlite3_reset(deleteCanonRowidStmt);
        sqlite3_bind_int64(deleteCanonRowidStmt, 1, rows[i].rowid);
        sqlite3_step(deleteCanonRowidStmt);
        sqlite3_reset(deleteCanonRowidStmt);
        settleEvicted(root_hash, root_hash_len, rows[i].hash, rows[i].id, rows[i].checksum, rows[i].time);
    }
    return true;
}

bool SfppStore::maintenanceSlice(const uint8_t *root_hash, size_t root_hash_len, uint32_t budget, bool heal)
{
    if (budget == 0)
        budget = 1;
    if (maintenancePhase_ == MaintenancePhase::Idle)
        maintenancePhase_ = MaintenancePhase::Time;

    if (maintenancePhase_ == MaintenancePhase::Time) {
        if (!maintenanceTimeSlice(root_hash, root_hash_len, budget, heal))
            return false;
        maintenancePhase_ = MaintenancePhase::Cap;
    }
    if (!rowCapSlice(root_hash, root_hash_len, budget))
        return false;
    maintenancePhase_ = MaintenancePhase::Idle;
    return true;
}

// The retention and boot-healing cursor share one ordered scan of this root's rows. Each tick reads
// at most `budget` rows, so a large store is swept over several ticks instead of every tick.
bool SfppStore::maintenanceTimeSlice(const uint8_t *root_hash, size_t root_hash_len, uint32_t budget, bool heal)
{
    const uint32_t nowEpoch = clock_.wallNowS();
    const bool canHeal = heal && nowEpoch != 0;
    const uint32_t retentionS = configuredRetentionS();
    std::vector<sqlite3_int64> drop;
    std::vector<std::pair<sqlite3_int64, RowTime>> healRows;
    uint32_t scanned = 0;

    sqlite3_reset(maintenanceTimeRowsStmt);
    sqlite3_bind_int(maintenanceTimeRowsStmt, 1, (int)root_hash_len);
    sqlite3_bind_blob(maintenanceTimeRowsStmt, 2, root_hash, (int)root_hash_len, SQLITE_STATIC);
    sqlite3_bind_int64(maintenanceTimeRowsStmt, 3, maintenanceCursor_);
    sqlite3_bind_int64(maintenanceTimeRowsStmt, 4, (sqlite3_int64)budget);
    while (sqlite3_step(maintenanceTimeRowsStmt) == SQLITE_ROW) {
        RowTime t;
        const sqlite3_int64 rowid = sqlite3_column_int64(maintenanceTimeRowsStmt, 0);
        t.stamp = (uint32_t)sqlite3_column_int64(maintenanceTimeRowsStmt, 1);
        t.basis = (uint8_t)sqlite3_column_int(maintenanceTimeRowsStmt, 2);
        t.boot_id = (uint32_t)sqlite3_column_int64(maintenanceTimeRowsStmt, 3);
        t.margin = (uint32_t)sqlite3_column_int64(maintenanceTimeRowsStmt, 4);
        maintenanceCursor_ = rowid;
        scanned++;

        if (storedAgeS(t) >= retentionS) {
            drop.push_back(rowid);
            continue;
        }
        if (canHeal && t.basis != kTimeBasisEpoch) {
            const RowAge age = rowAge(t);
            RowTime next;
            next.basis = kTimeBasisEpoch;
            next.stamp = age.age < nowEpoch ? nowEpoch - age.age : 0;
            next.margin = t.margin;
            healRows.emplace_back(rowid, next);
        }
    }
    sqlite3_reset(maintenanceTimeRowsStmt);

    // Apply after the read finishes, as the other passes do, rather than while the cursor steps.
    for (sqlite3_int64 rowid : drop) {
        sqlite3_reset(deleteCanonRowidStmt);
        sqlite3_bind_int64(deleteCanonRowidStmt, 1, rowid);
        sqlite3_step(deleteCanonRowidStmt);
        sqlite3_reset(deleteCanonRowidStmt);
    }
    for (const auto &change : healRows) {
        sqlite3_reset(updateChannelTimeStmt);
        sqlite3_bind_int64(updateChannelTimeStmt, 1, (sqlite3_int64)change.second.stamp);
        sqlite3_bind_int64(updateChannelTimeStmt, 2, (sqlite3_int64)change.second.basis);
        sqlite3_bind_int64(updateChannelTimeStmt, 3, (sqlite3_int64)change.second.boot_id);
        sqlite3_bind_int64(updateChannelTimeStmt, 4, (sqlite3_int64)change.second.margin);
        sqlite3_bind_int64(updateChannelTimeStmt, 5, change.first);
        sqlite3_step(updateChannelTimeStmt);
        sqlite3_reset(updateChannelTimeStmt);
    }

    if (scanned == budget)
        return false; // there may be more rows; the next tick resumes past the cursor

    maintenanceCursor_ = 0;
    pruneSettledByRetention();
    if (canHeal) {
        // Settled entries made before the clock arrived become epoch too, and can outlive a restart.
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
    return true;
}

// The row cap selects and sorts one candidate list, then deletes a bounded batch per tick. The list
// is built after retention has finished, so the two passes never act on the same row.
bool SfppStore::rowCapSlice(const uint8_t *root_hash, size_t root_hash_len, uint32_t budget)
{
    const uint32_t cap = portduino_config.sfpp_max_rows;
    if (cap == 0) {
        capCandidates_.clear();
        capCursor_ = capExcess_ = 0;
        return true;
    }

    if (capCandidates_.empty() && capExcess_ == 0) {
        if (countCanonObjects(root_hash, root_hash_len) <= cap)
            return true;

        sqlite3_reset(canonObjectRowsStmt);
        sqlite3_bind_int(canonObjectRowsStmt, 1, (int)root_hash_len);
        sqlite3_bind_blob(canonObjectRowsStmt, 2, root_hash, (int)root_hash_len, SQLITE_STATIC);
        while (sqlite3_step(canonObjectRowsStmt) == SQLITE_ROW) {
            CapCandidate row = {};
            row.rowid = sqlite3_column_int64(canonObjectRowsStmt, 0);
            const uint8_t *hash = (const uint8_t *)sqlite3_column_blob(canonObjectRowsStmt, 1);
            if (hash)
                memcpy(row.hash, hash, SFPP_HASH_SIZE);
            row.id = (pinsketch::Element)sqlite3_column_int64(canonObjectRowsStmt, 2);
            row.checksum = (uint64_t)sqlite3_column_int64(canonObjectRowsStmt, 3);
            row.time.stamp = (uint32_t)sqlite3_column_int64(canonObjectRowsStmt, 4);
            row.time.basis = (uint8_t)sqlite3_column_int(canonObjectRowsStmt, 5);
            row.time.boot_id = (uint32_t)sqlite3_column_int64(canonObjectRowsStmt, 6);
            row.time.margin = (uint32_t)sqlite3_column_int64(canonObjectRowsStmt, 7);
            const RowAge age = rowAge(row.time);
            row.age = age.age;
            row.dateless = !age.has_reference && row.time.basis == kTimeBasisEpoch && age.age == 0;
            capCandidates_.push_back(row);
        }
        sqlite3_reset(canonObjectRowsStmt);

        if (capCandidates_.size() <= cap) {
            capCandidates_.clear();
            return true;
        }
        std::sort(capCandidates_.begin(), capCandidates_.end(), [](const CapCandidate &a, const CapCandidate &b) {
            if (a.dateless != b.dateless)
                return a.dateless; // a row no clock can date goes before any row that still has an age
            if (a.age != b.age)
                return a.age > b.age;
            return a.rowid < b.rowid;
        });
        capExcess_ = capCandidates_.size() - cap;
        capCursor_ = 0;
    }

    uint32_t removed = 0;
    while (capCursor_ < capCandidates_.size() && removed < budget && capExcess_ > 0) {
        const CapCandidate &row = capCandidates_[capCursor_++];
        sqlite3_reset(deleteCanonRowidStmt);
        sqlite3_bind_int64(deleteCanonRowidStmt, 1, row.rowid);
        sqlite3_step(deleteCanonRowidStmt);
        sqlite3_reset(deleteCanonRowidStmt);
        settleEvicted(root_hash, root_hash_len, row.hash, row.id, row.checksum, row.time);
        capExcess_--;
        removed++;
    }

    if (capExcess_ == 0 || capCursor_ >= capCandidates_.size()) {
        capCandidates_.clear();
        capCursor_ = capExcess_ = 0;
        return true;
    }
    return false;
}

void SfppStore::backfillSetIndex()
{
    uint32_t indexed = 0;

    // One batch per pass: the select finds rows the update then fills, so re-running it is how the
    // loop advances. A store written before these columns existed converges in one pass per 128 rows.
    while (true) {
        std::vector<std::pair<uint32_t, uint64_t>> derived;
        std::vector<std::vector<uint8_t>> hashes;

        sqlite3_reset(unindexedObjectsStmt);
        while (sqlite3_step(unindexedObjectsStmt) == SQLITE_ROW) {
            const uint8_t *hash = (const uint8_t *)sqlite3_column_blob(unindexedObjectsStmt, 0);
            const int len = sqlite3_column_bytes(unindexedObjectsStmt, 0);
            if (hash == nullptr || len <= 0)
                continue;
            hashes.emplace_back(hash, hash + len);
            derived.emplace_back(sfppsr::shortId(hash, len), sfppsr::checksumContribution(hash, len));
        }
        sqlite3_reset(unindexedObjectsStmt);

        if (hashes.empty())
            break;

        for (size_t i = 0; i < hashes.size(); i++) {
            sqlite3_reset(setObjectIndexStmt);
            sqlite3_bind_int64(setObjectIndexStmt, 1, derived[i].first);
            sqlite3_bind_int64(setObjectIndexStmt, 2, (sqlite3_int64)derived[i].second);
            sqlite3_bind_blob(setObjectIndexStmt, 3, hashes[i].data(), hashes[i].size(), NULL);
            if (sqlite3_step(setObjectIndexStmt) != SQLITE_DONE) {
                LOG_ERROR("StoreForwardpp cannot index object: %s", sqlite3_errmsg(ppDb));
                sqlite3_reset(setObjectIndexStmt);
                return; // an update that does not stick would loop the select forever
            }
            indexed++;
        }
        sqlite3_reset(setObjectIndexStmt);
    }

    if (indexed > 0)
        LOG_INFO("StoreForwardpp indexed %u existing objects for set reconciliation", indexed);
}

//
bool SfppStore::addToScratch(stored_object &lo, bool senderCopy)
{
    IdentityHit hit;
    if (findIdentityCopy(lo.to, lo.from, lo.id, lo.root_hash, hit)) {
        if (memcmp(hit.hash, lo.message_hash, SFPP_HASH_SIZE) == 0)
            return true;
        if (!senderCopy)
            return true; // first copy wins unless the sender's copy arrives
        if (isInDB(lo.message_hash, SFPP_HASH_SIZE)) {
            LOG_WARN("StoreForwardpp identity copy would collide with another object");
            return true;
        }
        return replaceIdentityCopy(hit, lo.message_hash, lo.encrypted_bytes, lo.encrypted_len);
    }

    // push a message into the canonical store
    // destination
    sqlite3_bind_int64(scratch_insert_stmt, 1, (sqlite3_int64)lo.to);
    // sender
    sqlite3_bind_int64(scratch_insert_stmt, 2, (sqlite3_int64)lo.from);
    // packet_id
    sqlite3_bind_int64(scratch_insert_stmt, 3, (sqlite3_int64)lo.id);
    // root_hash
    sqlite3_bind_blob(scratch_insert_stmt, 4, lo.root_hash, SFPP_HASH_SIZE, NULL);
    // encrypted_bytes
    sqlite3_bind_blob(scratch_insert_stmt, 5, lo.encrypted_bytes, lo.encrypted_len, NULL);
    // message_hash
    sqlite3_bind_blob(scratch_insert_stmt, 6, lo.message_hash, SFPP_HASH_SIZE, NULL);
    // rx_time
    sqlite3_bind_int(scratch_insert_stmt, 7, lo.rx_time);
    sqlite3_bind_int64(scratch_insert_stmt, 8, (sqlite3_int64)lo.time_basis);
    sqlite3_bind_int64(scratch_insert_stmt, 9, (sqlite3_int64)lo.boot_id);
    sqlite3_bind_int64(scratch_insert_stmt, 10, (sqlite3_int64)lo.age_margin);

    int res = sqlite3_step(scratch_insert_stmt);
    if (res != SQLITE_OK) {
        const char *_error_mesg = sqlite3_errmsg(ppDb);
        LOG_WARN("StoreForwardpp step %u, %s", res, _error_mesg);
    }
    sqlite3_reset(scratch_insert_stmt);
    return true;
}

bool SfppStore::isInDB(const uint8_t *message_hash_bytes, size_t message_hash_len)
{
    if (message_hash_len < SFPP_SHORT_HASH_SIZE)
        return false;
    sqlite3_bind_int(checkDupMessageHash, 1, message_hash_len);
    sqlite3_bind_blob(checkDupMessageHash, 2, message_hash_bytes, message_hash_len, NULL);
    sqlite3_step(checkDupMessageHash);
    int numberFound = sqlite3_column_int(checkDupMessageHash, 0);
    sqlite3_reset(checkDupMessageHash);
    if (numberFound > 0)
        return true;
    return false;
}

bool SfppStore::isInScratch(uint8_t *message_hash_bytes, size_t message_hash_len)
{
    if (message_hash_len < SFPP_SHORT_HASH_SIZE)
        return false;
    sqlite3_bind_int(checkScratch, 1, message_hash_len);
    sqlite3_bind_blob(checkScratch, 2, message_hash_bytes, message_hash_len, NULL);
    sqlite3_step(checkScratch);
    int numberFound = sqlite3_column_int(checkScratch, 0);
    sqlite3_reset(checkScratch);
    if (numberFound > 0)
        return true;
    return false;
}

void SfppStore::removeFromScratch(const uint8_t *message_hash_bytes, size_t message_hash_len)
{
    printBytes("StoreForwardpp removing from scratch: ", message_hash_bytes, message_hash_len);
    sqlite3_bind_int(removeScratch, 1, message_hash_len);
    sqlite3_bind_blob(removeScratch, 2, message_hash_bytes, message_hash_len, NULL);
    sqlite3_step(removeScratch);
    sqlite3_reset(removeScratch);
}

bool SfppStore::lookUpFullRootHash(uint8_t *partial_root_hash, size_t partial_root_hash_len, uint8_t *full_root_hash)
{
    printBytes("StoreForwardpp partial_root_hash", partial_root_hash, partial_root_hash_len);
    sqlite3_bind_int(getFullRootHashStmt, 1, partial_root_hash_len);
    sqlite3_bind_blob(getFullRootHashStmt, 2, partial_root_hash, partial_root_hash_len, NULL);
    bool found = false;
    if (sqlite3_step(getFullRootHashStmt) == SQLITE_ROW) {
        const uint8_t *tmp_root_hash = (const uint8_t *)sqlite3_column_blob(getFullRootHashStmt, 0);
        if (tmp_root_hash != nullptr && sqlite3_column_bytes(getFullRootHashStmt, 0) == (int)SFPP_HASH_SIZE) {
            LOG_DEBUG("StoreForwardpp Found full root hash!");
            memcpy(full_root_hash, tmp_root_hash, SFPP_HASH_SIZE);
            found = true;
        }
    }
    sqlite3_reset(getFullRootHashStmt);
    return found;
}

uint32_t SfppStore::getScratchCount(uint8_t *root_hash, size_t root_hash_len)
{
    sqlite3_bind_int(getScratchCountStmt, 1, root_hash_len);
    sqlite3_bind_blob(getScratchCountStmt, 2, root_hash, root_hash_len, NULL);

    int res = sqlite3_step(getScratchCountStmt);
    if (res != SQLITE_OK && res != SQLITE_DONE && res != SQLITE_ROW) {
        LOG_ERROR("StoreForwardpp getScratchCountStmt sqlite error %u, %s", res, sqlite3_errmsg(ppDb));
    }
    uint32_t count = sqlite3_column_int(getScratchCountStmt, 0);
    sqlite3_reset(getScratchCountStmt);
    return count;
}

uint32_t SfppStore::pruneScratchQueue()
{
    // Very little utility in holding on to very old scratch messages.
    constexpr uint32_t scratchMaxAgeS = 60 * 60 * 6;
    std::vector<sqlite3_int64> drop;
    sqlite3_reset(scratchTimeRowsStmt);
    while (sqlite3_step(scratchTimeRowsStmt) == SQLITE_ROW) {
        RowTime t;
        const sqlite3_int64 rowid = sqlite3_column_int64(scratchTimeRowsStmt, 0);
        t.stamp = (uint32_t)sqlite3_column_int64(scratchTimeRowsStmt, 1);
        t.basis = (uint8_t)sqlite3_column_int(scratchTimeRowsStmt, 2);
        t.boot_id = (uint32_t)sqlite3_column_int64(scratchTimeRowsStmt, 3);
        t.margin = (uint32_t)sqlite3_column_int64(scratchTimeRowsStmt, 4);
        if (rowAge(t).age >= scratchMaxAgeS)
            drop.push_back(rowid);
    }
    sqlite3_reset(scratchTimeRowsStmt);

    for (sqlite3_int64 rowid : drop) {
        sqlite3_reset(deleteScratchRowidStmt);
        sqlite3_bind_int64(deleteScratchRowidStmt, 1, rowid);
        sqlite3_step(deleteScratchRowidStmt);
        sqlite3_reset(deleteScratchRowidStmt);
    }
    return (uint32_t)drop.size();
}

bool SfppStore::findIdentityCopy(uint32_t to, uint32_t from, uint32_t id, const uint8_t *root_hash, IdentityHit &hit)
{
    auto lookup = [&](sqlite3_stmt *stmt, bool canon) {
        sqlite3_reset(stmt);
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)from);
        sqlite3_bind_int64(stmt, 2, (sqlite3_int64)id);
        sqlite3_bind_int64(stmt, 3, (sqlite3_int64)to);
        sqlite3_bind_int(stmt, 4, SFPP_HASH_SIZE);
        sqlite3_bind_blob(stmt, 5, root_hash, SFPP_HASH_SIZE, SQLITE_STATIC);
        bool found = false;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const uint8_t *hash = (const uint8_t *)sqlite3_column_blob(stmt, 0);
            if (hash && sqlite3_column_bytes(stmt, 0) == (int)SFPP_HASH_SIZE) {
                memcpy(hit.hash, hash, SFPP_HASH_SIZE);
                hit.canon = canon;
                if (canon) {
                    hit.state = (uint8_t)sqlite3_column_int(stmt, 1);
                    hit.authClass = (uint8_t)sqlite3_column_int(stmt, 2);
                    hit.time.stamp = (uint32_t)sqlite3_column_int64(stmt, 3);
                    hit.time.basis = (uint8_t)sqlite3_column_int(stmt, 4);
                    hit.time.boot_id = (uint32_t)sqlite3_column_int64(stmt, 5);
                    hit.time.margin = (uint32_t)sqlite3_column_int64(stmt, 6);
                } else {
                    hit.state = AuthStateActive;
                    hit.authClass = AuthUnsigned;
                    hit.time = RowTime{};
                }
                found = true;
            }
        }
        sqlite3_reset(stmt);
        return found;
    };
    return lookup(identityCanonStmt, true) || lookup(identityScratchStmt, false);
}

bool SfppStore::getCipherByHash(const uint8_t *hash, std::vector<uint8_t> &out)
{
    out.clear();
    sqlite3_reset(cipherForHashStmt);
    sqlite3_bind_int(cipherForHashStmt, 1, SFPP_HASH_SIZE);
    sqlite3_bind_blob(cipherForHashStmt, 2, hash, SFPP_HASH_SIZE, SQLITE_STATIC);
    bool found = false;
    if (sqlite3_step(cipherForHashStmt) == SQLITE_ROW) {
        const uint8_t *cipher = (const uint8_t *)sqlite3_column_blob(cipherForHashStmt, 0);
        const int len = sqlite3_column_bytes(cipherForHashStmt, 0);
        if (cipher != nullptr && len > 0) {
            out.assign(cipher, cipher + len);
            found = true;
        }
    }
    sqlite3_reset(cipherForHashStmt);
    return found;
}

bool SfppStore::sameMessageContent(ChannelIndex channel, const uint8_t *cipherA, size_t lenA, const uint8_t *cipherB, size_t lenB,
                                   uint32_t to, uint32_t from, uint32_t id)
{
    if (lenA == 0 || lenB == 0)
        return false;
    std::vector<uint8_t> a(cipherA, cipherA + lenA);
    std::vector<uint8_t> b(cipherB, cipherB + lenB);
    uint8_t plainA[MAX_BLOCKSIZE];
    uint8_t plainB[MAX_BLOCKSIZE];
    size_t plainLenA = 0;
    size_t plainLenB = 0;
    {
        concurrency::LockGuard g(cryptLock);
        if (!sfppDecryptChannelCipher(channel, a, to, from, id, plainA, plainLenA) ||
            !sfppDecryptChannelCipher(channel, b, to, from, id, plainB, plainLenB))
            return false;
    }

    meshtastic_Data dataA = meshtastic_Data_init_zero;
    meshtastic_Data dataB = meshtastic_Data_init_zero;
    if (!pb_decode_from_bytes(plainA, plainLenA, &meshtastic_Data_msg, &dataA) ||
        !pb_decode_from_bytes(plainB, plainLenB, &meshtastic_Data_msg, &dataB))
        return false;
    if (dataA.portnum != meshtastic_PortNum_TEXT_MESSAGE_APP || dataB.portnum != meshtastic_PortNum_TEXT_MESSAGE_APP)
        return false;

    // Re-encoding drops fields this build does not know, which is exactly the difference a relay
    // that re-encoded an old frame leaves behind. What remains is the message both copies carry.
    uint8_t encodedA[MAX_BLOCKSIZE];
    uint8_t encodedB[MAX_BLOCKSIZE];
    const size_t encodedLenA = pb_encode_to_bytes(encodedA, sizeof(encodedA), &meshtastic_Data_msg, &dataA);
    const size_t encodedLenB = pb_encode_to_bytes(encodedB, sizeof(encodedB), &meshtastic_Data_msg, &dataB);
    return encodedLenA != 0 && encodedLenA == encodedLenB && memcmp(encodedA, encodedB, encodedLenA) == 0;
}

bool SfppStore::replaceIdentityCopy(const IdentityHit &hit, const uint8_t *hash, const uint8_t *cipher, size_t cipherLen,
                                    uint8_t authClass, uint8_t authState)
{
    if (hit.canon) {
        sqlite3_reset(replaceCanonCopyStmt);
        sqlite3_bind_blob(replaceCanonCopyStmt, 1, cipher, (int)cipherLen, SQLITE_STATIC);
        sqlite3_bind_blob(replaceCanonCopyStmt, 2, hash, SFPP_HASH_SIZE, SQLITE_STATIC);
        sqlite3_bind_int64(replaceCanonCopyStmt, 3, (sqlite3_int64)sfppsr::shortId(hash, SFPP_HASH_SIZE));
        sqlite3_bind_int64(replaceCanonCopyStmt, 4, (sqlite3_int64)sfppsr::checksumContribution(hash, SFPP_HASH_SIZE));
        sqlite3_bind_int(replaceCanonCopyStmt, 5, (int)sfppsr::contentBucket(hash, SFPP_HASH_SIZE));
        sqlite3_bind_int(replaceCanonCopyStmt, 6, (int)authClass);
        sqlite3_bind_int(replaceCanonCopyStmt, 7, (int)authState);
        sqlite3_bind_blob(replaceCanonCopyStmt, 8, hit.hash, SFPP_HASH_SIZE, SQLITE_STATIC);
        const int res = sqlite3_step(replaceCanonCopyStmt);
        sqlite3_reset(replaceCanonCopyStmt);
        return res == SQLITE_OK || res == SQLITE_DONE;
    }

    sqlite3_reset(replaceScratchCopyStmt);
    sqlite3_bind_blob(replaceScratchCopyStmt, 1, cipher, (int)cipherLen, SQLITE_STATIC);
    sqlite3_bind_blob(replaceScratchCopyStmt, 2, hash, SFPP_HASH_SIZE, SQLITE_STATIC);
    sqlite3_bind_blob(replaceScratchCopyStmt, 3, hit.hash, SFPP_HASH_SIZE, SQLITE_STATIC);
    const int res = sqlite3_step(replaceScratchCopyStmt);
    sqlite3_reset(replaceScratchCopyStmt);
    return res == SQLITE_OK || res == SQLITE_DONE;
}

bool SfppStore::insertCanonObject(uint32_t to, uint32_t from, uint32_t packetId, const uint8_t *cipher, size_t cipherLen,
                                  const uint8_t *hash, const RowTime &time, const uint8_t *root_hash, uint32_t bucket,
                                  ChannelIndex channel, bool senderCopy, uint8_t authClass, uint8_t authState,
                                  bool *becameDeliverable)
{
    if (becameDeliverable)
        *becameDeliverable = false;
    IdentityHit hit;
    if (findIdentityCopy(to, from, packetId, root_hash, hit) && hit.canon) {
        const bool upgrade = authState == AuthStateActive && hit.state != AuthStateActive;
        if (memcmp(hit.hash, hash, SFPP_HASH_SIZE) != 0 && hit.state != AuthStateHole) {
            std::vector<uint8_t> heldCipher;
            if (getCipherByHash(hit.hash, heldCipher) &&
                sameMessageContent(channel, heldCipher.data(), heldCipher.size(), cipher, cipherLen, to, from, packetId)) {
                // One message, two ciphertexts: keep the lower hash everywhere and count the other
                // as matched, so two archives that heard different copies compare equal.
                const bool newWins = memcmp(hash, hit.hash, SFPP_HASH_SIZE) < 0;
                if (newWins) {
                    settleRow(root_hash, SFPP_HASH_SIZE, hit.hash, sfppsr::shortId(hit.hash, SFPP_HASH_SIZE),
                              sfppsr::checksumContribution(hit.hash, SFPP_HASH_SIZE), SettledReason::Matched, hit.time);
                    if (isInDB(hash, SFPP_HASH_SIZE)) {
                        LOG_WARN("StoreForwardpp identity copy would collide with another object");
                        return true;
                    }
                    const uint8_t chosenState = std::min<uint8_t>(hit.state, authState);
                    const uint8_t chosenClass = chosenState == hit.state ? hit.authClass : authClass;
                    if (!replaceIdentityCopy(hit, hash, cipher, cipherLen, chosenClass, chosenState))
                        return false;
                    if (becameDeliverable && chosenState == AuthStateActive && hit.state != AuthStateActive)
                        *becameDeliverable = true;
                    return true;
                }
                settleRow(root_hash, SFPP_HASH_SIZE, hash, sfppsr::shortId(hash, SFPP_HASH_SIZE),
                          sfppsr::checksumContribution(hash, SFPP_HASH_SIZE), SettledReason::Matched, hit.time);
                return true;
            }
            LOG_INFO("StoreForwardpp identity copy has different content, keeping the first-copy rule");
        }
        if (memcmp(hit.hash, hash, SFPP_HASH_SIZE) == 0) {
            if (!upgrade)
                return true;
            if (!replaceIdentityCopy(hit, hash, cipher, cipherLen, authClass, authState))
                return false;
            if (becameDeliverable)
                *becameDeliverable = true;
            return true;
        }
        if (!upgrade && !senderCopy)
            return true; // first copy wins unless the sender's copy arrives or a verified copy upgrades
        if (isInDB(hash, SFPP_HASH_SIZE)) {
            LOG_WARN("StoreForwardpp identity copy would collide with another object");
            return true;
        }
        if (!replaceIdentityCopy(hit, hash, cipher, cipherLen, authClass, authState))
            return false;
        if (becameDeliverable && upgrade)
            *becameDeliverable = true;
        return true;
    }
    if (isInDB(hash, SFPP_HASH_SIZE))
        return true;

    sqlite3_reset(canon_insert_stmt);
    sqlite3_bind_int64(canon_insert_stmt, 1, (sqlite3_int64)to);
    sqlite3_bind_int64(canon_insert_stmt, 2, (sqlite3_int64)from);
    sqlite3_bind_int64(canon_insert_stmt, 3, (sqlite3_int64)packetId);
    sqlite3_bind_blob(canon_insert_stmt, 4, root_hash, SFPP_HASH_SIZE, SQLITE_STATIC);
    sqlite3_bind_blob(canon_insert_stmt, 5, cipher, (int)cipherLen, SQLITE_STATIC);
    sqlite3_bind_blob(canon_insert_stmt, 6, hash, SFPP_HASH_SIZE, SQLITE_STATIC);
    sqlite3_bind_int64(canon_insert_stmt, 7, (sqlite3_int64)time.stamp);
    sqlite3_bind_int64(canon_insert_stmt, 8, (sqlite3_int64)sfppsr::shortId(hash, SFPP_HASH_SIZE));
    sqlite3_bind_int64(canon_insert_stmt, 9, (sqlite3_int64)sfppsr::checksumContribution(hash, SFPP_HASH_SIZE));
    sqlite3_bind_int64(canon_insert_stmt, 10, (sqlite3_int64)time.basis);
    sqlite3_bind_int64(canon_insert_stmt, 11, (sqlite3_int64)time.boot_id);
    sqlite3_bind_int64(canon_insert_stmt, 12, (sqlite3_int64)time.margin);
    sqlite3_bind_int(canon_insert_stmt, 13, (int)sfppsr::contentBucket(hash, SFPP_HASH_SIZE));
    sqlite3_bind_int(canon_insert_stmt, 14, (int)authClass);
    sqlite3_bind_int(canon_insert_stmt, 15, (int)authState);

    const int res = sqlite3_step(canon_insert_stmt);
    sqlite3_reset(canon_insert_stmt);
    if (res != SQLITE_OK && res != SQLITE_DONE) {
        LOG_ERROR("StoreForwardpp cannot store a canonical object: %s", sqlite3_errmsg(ppDb));
        return false;
    }
    if (becameDeliverable && authState == AuthStateActive)
        *becameDeliverable = true;
    return true;
}

bool SfppStore::storeRecoveredObject(const sfppframe::Replay &replay, const uint8_t *root_hash, uint32_t bucket,
                                     uint8_t authClass, uint8_t authState, ChannelIndex channel, bool *becameDeliverable)
{
    uint8_t hash[SFPP_HASH_SIZE];
    sfppframe::messageHash(replay.ciphertext.data(), replay.ciphertext.size(), replay.to, replay.from, replay.id, hash);

    RowTime time;
    if (!timeFromAge(replay.heardAgoS, time))
        return false;
    const bool keepContent = authState != AuthStateHole;
    static const uint8_t emptyCipher = 0;
    const uint8_t *cipher = keepContent ? replay.ciphertext.data() : &emptyCipher;
    const size_t cipherLen = keepContent ? replay.ciphertext.size() : 0;
    if (!insertCanonObject(replay.to, replay.from, replay.id, cipher, cipherLen, hash, time, root_hash, bucket, channel, false,
                           authClass, authState, becameDeliverable))
        return false;
    // The object is canonical now, so a scratch copy (a writer-missed offer) is no longer needed.
    removeFromScratch(hash, SFPP_HASH_SIZE);
    return true;
}

ChannelHash SfppStore::getChannelHashFromRoot(uint8_t *_root_hash, size_t _root_hash_len)
{
    sqlite3_bind_int(getHashFromRootStmt, 1, _root_hash_len);
    sqlite3_bind_blob(getHashFromRootStmt, 2, _root_hash, _root_hash_len, NULL);
    sqlite3_step(getHashFromRootStmt);
    ChannelHash tmp_hash = (ChannelHash)sqlite3_column_int(getHashFromRootStmt, 0);
    sqlite3_reset(getHashFromRootStmt);
    return tmp_hash;
}

void SfppStore::addRootToMappings(ChannelHash _ch_hash, uint8_t *_root_hash)
{
    int type = mapping_types::channel_mapping;
    sqlite3_bind_int(addRootToMappingsStmt, 1, type);
    sqlite3_bind_int(addRootToMappingsStmt, 2, _ch_hash);
    sqlite3_bind_blob(addRootToMappingsStmt, 3, _root_hash, SFPP_HASH_SIZE, NULL);
    auto rc = sqlite3_step(addRootToMappingsStmt);
    LOG_WARN("StoreForwardpp result %u, %s", rc, sqlite3_errmsg(ppDb));
    sqlite3_reset(addRootToMappingsStmt);
}

void SfppStore::deleteCanon(const uint8_t *message_hash)
{
    sqlite3_reset(deleteCanonStmt);
    sqlite3_bind_blob(deleteCanonStmt, 1, message_hash, SFPP_HASH_SIZE, SQLITE_STATIC);
    sqlite3_step(deleteCanonStmt);
    sqlite3_reset(deleteCanonStmt);
}

bool SfppStore::bucketHoldsShortId(const uint8_t *root_hash, uint32_t bucket, pinsketch::Element id)
{
    sqlite3_reset(getObjectByShortIdStmt);
    sqlite3_bind_int(getObjectByShortIdStmt, 1, SFPP_HASH_SIZE);
    sqlite3_bind_blob(getObjectByShortIdStmt, 2, root_hash, SFPP_HASH_SIZE, SQLITE_STATIC);
    sqlite3_bind_int(getObjectByShortIdStmt, 3, (int)bucket);
    sqlite3_bind_int64(getObjectByShortIdStmt, 4, (sqlite3_int64)id);
    const bool held = sqlite3_step(getObjectByShortIdStmt) == SQLITE_ROW;
    sqlite3_reset(getObjectByShortIdStmt);
    return held;
}

std::vector<SfppStore::ObjectRow> SfppStore::collectObjectsByShortId(const uint8_t *root_hash, uint32_t bucket,
                                                                     pinsketch::Element id)
{
    std::vector<ObjectRow> rows;
    sqlite3_reset(getObjectByShortIdStmt);
    sqlite3_bind_int(getObjectByShortIdStmt, 1, SFPP_HASH_SIZE);
    sqlite3_bind_blob(getObjectByShortIdStmt, 2, root_hash, SFPP_HASH_SIZE, NULL);
    sqlite3_bind_int(getObjectByShortIdStmt, 3, (int)bucket);
    sqlite3_bind_int64(getObjectByShortIdStmt, 4, (sqlite3_int64)id);

    while (sqlite3_step(getObjectByShortIdStmt) == SQLITE_ROW) {
        ObjectRow row;
        row.to = (uint32_t)sqlite3_column_int64(getObjectByShortIdStmt, 0);
        row.from = (uint32_t)sqlite3_column_int64(getObjectByShortIdStmt, 1);
        row.id = (uint32_t)sqlite3_column_int64(getObjectByShortIdStmt, 2);
        const uint8_t *enc = (const uint8_t *)sqlite3_column_blob(getObjectByShortIdStmt, 3);
        const int encLen = sqlite3_column_bytes(getObjectByShortIdStmt, 3);
        row.time.stamp = (uint32_t)sqlite3_column_int64(getObjectByShortIdStmt, 5);
        row.time.basis = (uint8_t)sqlite3_column_int(getObjectByShortIdStmt, 6);
        row.time.boot_id = (uint32_t)sqlite3_column_int64(getObjectByShortIdStmt, 7);
        row.time.margin = (uint32_t)sqlite3_column_int64(getObjectByShortIdStmt, 8);
        if (enc != nullptr && encLen > 0)
            row.cipher.assign(enc, enc + encLen);
        row.authClass = (uint8_t)sqlite3_column_int(getObjectByShortIdStmt, 9);
        row.authState = (uint8_t)sqlite3_column_int(getObjectByShortIdStmt, 10);
        rows.push_back(std::move(row));
    }
    sqlite3_reset(getObjectByShortIdStmt);
    return rows;
}

void SfppStore::collectScratchMatches(const uint8_t *root_hash, uint32_t bucket, const std::vector<pinsketch::Element> &ids,
                                      std::vector<ScratchRow> &matches, std::vector<std::vector<uint8_t>> &corrupt)
{
    sqlite3_reset(fromScratchStmt);
    sqlite3_bind_blob(fromScratchStmt, 1, root_hash, SFPP_HASH_SIZE, NULL);
    while (sqlite3_step(fromScratchStmt) == SQLITE_ROW) {
        const uint8_t *stored = (const uint8_t *)sqlite3_column_blob(fromScratchStmt, 4);
        if (stored == nullptr || sqlite3_column_bytes(fromScratchStmt, 4) != (int)SFPP_HASH_SIZE)
            continue;
        const uint8_t *cipher = (const uint8_t *)sqlite3_column_blob(fromScratchStmt, 3);
        const int cipherLen = sqlite3_column_bytes(fromScratchStmt, 3);
        if (cipher == nullptr || cipherLen <= 0)
            continue;

        const uint32_t to = (uint32_t)sqlite3_column_int64(fromScratchStmt, 0);
        const uint32_t from = (uint32_t)sqlite3_column_int64(fromScratchStmt, 1);
        const uint32_t id = (uint32_t)sqlite3_column_int64(fromScratchStmt, 2);

        // The stored hash is only an index; recompute it from the object and refuse a mismatch.
        uint8_t computed[SFPP_HASH_SIZE];
        sfppframe::messageHash(cipher, (size_t)cipherLen, to, from, id, computed);
        if (memcmp(computed, stored, SFPP_HASH_SIZE) != 0) {
            corrupt.emplace_back(stored, stored + SFPP_HASH_SIZE);
            continue;
        }

        // A short ID only names a row in this bucket; a collision in another bucket is not a match.
        // The whole-window sentinel spans every content bucket.
        if (bucket != sfppsr::kWholeSetBucket && sfppsr::contentBucket(computed, SFPP_HASH_SIZE) != bucket)
            continue;
        const pinsketch::Element sid = sfppsr::shortId(computed, SFPP_HASH_SIZE);
        if (std::find(ids.begin(), ids.end(), sid) == ids.end())
            continue;

        ScratchRow row;
        row.to = to;
        row.from = from;
        row.id = id;
        row.cipher.assign(cipher, cipher + cipherLen);
        memcpy(row.hash, computed, SFPP_HASH_SIZE);
        row.time.stamp = (uint32_t)sqlite3_column_int64(fromScratchStmt, 5);
        row.time.basis = (uint8_t)sqlite3_column_int(fromScratchStmt, 7);
        row.time.boot_id = (uint32_t)sqlite3_column_int64(fromScratchStmt, 8);
        row.time.margin = (uint32_t)sqlite3_column_int64(fromScratchStmt, 9);
        matches.push_back(row);
    }
    sqlite3_reset(fromScratchStmt);
}

#endif // has include sqlite3
