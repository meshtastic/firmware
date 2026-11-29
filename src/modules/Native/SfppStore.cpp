#if __has_include("sqlite3.h")

#include "MeshService.h"
#include "RTC.h"
#include "SHA256.h"
#include "SfppFrame.h"
#include "SfppInternal.h"
#include "StoreForwardPlusPlus.h"
#include "UptimeClock.h"
#include "concurrency/LockGuard.h"
#include "mesh/CryptoEngine.h"
#include "mesh/Throttle.h"
#include "meshUtils.h"
#include "modules/RoutingModule.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <pb_decode.h>
#include <pb_encode.h>
#include <utility>
#include <vector>

// Retention applies to canon rows.
static constexpr uint32_t kRetentionS = 48 * 60 * 60;

// The configured retention, clamped to the supported 1-72 h range.
static uint32_t configuredRetentionS()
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
static bool rowWithinWindow(const SfppStore::RowAge &age, uint32_t windowS, uint32_t marginS)
{
    if (!age.has_reference || age.age < marginS)
        return false;
    if (age.margin > windowS)
        return false;
    return age.age <= windowS - age.margin;
}

// Reads PRAGMA user_version, and whether the store holds any table at all (a new file holds none).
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
    sqlite3_stmt *statements[] = {
        canon_insert_stmt,      scratch_insert_stmt,    identityCanonStmt,     identityScratchStmt,
        replaceCanonCopyStmt,   replaceScratchCopyStmt, checkDupMessageHash,   checkScratch,
        removeScratch,          updatePayloadStmt,      payloadForHashStmt,    getPayloadFromScratchStmt,
        fromScratchStmt,        fromScratchByHashStmt,  getHashFromRootStmt,   addRootToMappingsStmt,
        getFullRootHashStmt,    getScratchCountStmt,    scratchTimeRowsStmt,   deleteScratchRowidStmt,
        canonTimeRowsStmt,      deleteCanonRowidStmt,   bucketSummaryStmt,     bucketIdsStmt,
        windowSummaryStmt,      windowIdsStmt,          countCanonObjectsStmt, windowObjectByShortIdStmt,
        getObjectByShortIdStmt, deleteCanonStmt,        unindexedObjectsStmt,  setObjectIndexStmt,
        timeStateReadStmt,      timeStateWriteStmt,     restampChannelStmt,    restampScratchStmt,
        restampDirectStmt,      updateChannelTimeStmt,  updateScratchTimeStmt, updateDirectTimeStmt,
        canonObjectRowsStmt,    canonStateByHashStmt,   authStatsStmt,         settledInsertStmt,
        settledDeleteKeyStmt,   settledDeleteRowidStmt, settledLoadStmt,       cipherForHashStmt,
    };
    for (sqlite3_stmt *stmt : statements) {
        if (stmt)
            sqlite3_finalize(stmt);
    }
    if (ppDb)
        sqlite3_close(ppDb);
}

void SfppStore::openStore(const uint8_t *derivedRoot, bool haveDerived)
{
    std::string db_path = portduino_config.sfpp_db_path + "storeforwardpp.db";
    LOG_INFO("Opening StoreForwardpp DB at %s", db_path.c_str());
    int res = sqlite3_open(db_path.c_str(), &ppDb);
    if (res != SQLITE_OK) {
        LOG_ERROR("Cannot open database: %s", sqlite3_errmsg(ppDb));
        sqlite3_close(ppDb);
        ppDb = nullptr;
        exit(EXIT_FAILURE);
    }
    if (sqlite3_db_readonly(ppDb, "main")) {
        LOG_ERROR("Database opened read-only!");
        sqlite3_close(ppDb);
        ppDb = nullptr;
        exit(EXIT_FAILURE);
    }

    bool hasTables = false;
    const int foundVersion = readSchemaVersion(ppDb, hasTables);
    if (hasTables && foundVersion != kSchemaVersion) {
        const std::string aside = db_path + ".v" + std::to_string(foundVersion) + "-" + std::to_string(getTime());
        LOG_WARN("StoreForwardpp DB schema %d, expected %d: moving it to %s and starting empty", foundVersion, kSchemaVersion,
                 aside.c_str());
        sqlite3_close(ppDb);
        ppDb = nullptr;
        if (std::rename(db_path.c_str(), aside.c_str()) != 0) {
            LOG_ERROR("Cannot move the old StoreForwardpp DB aside");
            exit(EXIT_FAILURE);
        }
        std::rename((db_path + "-journal").c_str(), (aside + "-journal").c_str());
        res = sqlite3_open(db_path.c_str(), &ppDb);
        if (res != SQLITE_OK) {
            LOG_ERROR("Cannot open database: %s", sqlite3_errmsg(ppDb));
            sqlite3_close(ppDb);
            ppDb = nullptr;
            exit(EXIT_FAILURE);
        }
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
            if (std::rename(db_path.c_str(), aside.c_str()) != 0) {
                LOG_ERROR("Cannot move the old StoreForwardpp DB aside");
                exit(EXIT_FAILURE);
            }
            std::rename((db_path + "-journal").c_str(), (aside + "-journal").c_str());
            res = sqlite3_open(db_path.c_str(), &ppDb);
            if (res != SQLITE_OK) {
                LOG_ERROR("Cannot open database: %s", sqlite3_errmsg(ppDb));
                sqlite3_close(ppDb);
                ppDb = nullptr;
                exit(EXIT_FAILURE);
            }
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
        payload TEXT,                  \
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
        payload TEXT,                  \
        time_basis INT NOT NULL DEFAULT 0, \
        boot_id INT NOT NULL DEFAULT 0,    \
        age_margin INT NOT NULL DEFAULT 0, \
        PRIMARY KEY (message_hash)     \
        );",
                       NULL, NULL, &err);
    if (res != SQLITE_OK) {
        LOG_ERROR("Failed to create table: %s", sqlite3_errmsg(ppDb));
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
        payload TEXT,                  \
        time_basis INT NOT NULL DEFAULT 0, \
        boot_id INT NOT NULL DEFAULT 0,    \
        age_margin INT NOT NULL DEFAULT 0, \
        PRIMARY KEY (message_hash)     \
        );",
                       NULL, NULL, &err);

    if (res != SQLITE_OK) {
        LOG_ERROR("Failed to create table: %s", sqlite3_errmsg(ppDb));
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
        last_epoch INT NOT NULL DEFAULT 0  \
        );",
                       NULL, NULL, &err);
    if (res != SQLITE_OK) {
        LOG_ERROR("Failed to create table: %s", sqlite3_errmsg(ppDb));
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
    }
    if (err != nullptr)
        LOG_ERROR("%s", err);
    sqlite3_free(err);

    sqlite3_exec(ppDb, ("PRAGMA user_version = " + std::to_string(kSchemaVersion) + ";").c_str(), NULL, NULL, NULL);

    // prepared statements *should* make this faster.
    sqlite3_prepare_v2(ppDb, "INSERT INTO channel_messages (destination, sender, packet_id, root_hash, \
        encrypted_bytes, message_hash, rx_time, payload, short_id, checksum, time_basis, boot_id, age_margin, bucket, \
        auth_class, auth_state) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
                       -1, &canon_insert_stmt, NULL);

    sqlite3_prepare_v2(ppDb,
                       "select message_hash, auth_state, auth_class, rx_time, time_basis, boot_id, age_margin "
                       "from channel_messages where sender=? and packet_id=? and destination=? "
                       "and substr(root_hash,1,?)=? order by rowid limit 1;",
                       -1, &identityCanonStmt, NULL);
    sqlite3_prepare_v2(ppDb,
                       "select message_hash from local_messages where sender=? and packet_id=? and destination=? "
                       "and substr(root_hash,1,?)=? order by rowid limit 1;",
                       -1, &identityScratchStmt, NULL);
    sqlite3_prepare_v2(ppDb,
                       "update channel_messages set encrypted_bytes=?, message_hash=?, short_id=?, checksum=?, bucket=?, "
                       "auth_class=?, auth_state=? where message_hash=?;",
                       -1, &replaceCanonCopyStmt, NULL);
    sqlite3_prepare_v2(ppDb, "update local_messages set encrypted_bytes=?, message_hash=? where message_hash=?;", -1,
                       &replaceScratchCopyStmt, NULL);

    // Both identifiers are stored beside the object, so summarising a bucket never rehashes and a
    // restart costs a query rather than a pass over the store.
    sqlite3_prepare_v2(ppDb, "select short_id, checksum from channel_messages \
        where substr(root_hash,1,?)=? and bucket=? and short_id is not null;",
                       -1, &bucketSummaryStmt, NULL);

    sqlite3_prepare_v2(ppDb, "select message_hash from channel_messages where short_id is null limit 128;", -1,
                       &unindexedObjectsStmt, NULL);

    sqlite3_prepare_v2(ppDb, "update channel_messages set short_id=?, checksum=? where message_hash=?;", -1, &setObjectIndexStmt,
                       NULL);

    sqlite3_prepare_v2(ppDb, "select short_id from channel_messages \
        where substr(root_hash,1,?)=? and bucket=? and short_id is not null order by short_id;",
                       -1, &bucketIdsStmt, NULL);

    // Whole-window queries span every content bucket. The age is applied after the read because the
    // stamps have several bases and only rowAge() can compare them.
    sqlite3_prepare_v2(ppDb,
                       "select short_id, checksum, rx_time, time_basis, boot_id, age_margin, auth_state from channel_messages \
        where substr(root_hash,1,?)=? and short_id is not null;",
                       -1, &windowSummaryStmt, NULL);

    sqlite3_prepare_v2(ppDb, "select short_id, rx_time, time_basis, boot_id, age_margin, auth_state from channel_messages \
        where substr(root_hash,1,?)=? and short_id is not null;",
                       -1, &windowIdsStmt, NULL);

    sqlite3_prepare_v2(ppDb, "select count(*) from channel_messages where substr(root_hash,1,?)=?;", -1, &countCanonObjectsStmt,
                       NULL);

    sqlite3_prepare_v2(ppDb, "select destination, sender, packet_id, encrypted_bytes, rx_time, time_basis, boot_id, \
        age_margin, auth_class, auth_state from channel_messages where substr(root_hash,1,?)=? and short_id=?;",
                       -1, &windowObjectByShortIdStmt, NULL);

    sqlite3_prepare_v2(ppDb, "select destination, sender, packet_id, encrypted_bytes, message_hash, rx_time, \
        time_basis, boot_id, age_margin, auth_class, auth_state from channel_messages where substr(root_hash,1,?)=? and bucket=? and short_id=?;",
                       -1, &getObjectByShortIdStmt, NULL);

    sqlite3_prepare_v2(ppDb, "delete from channel_messages where message_hash=?;", -1, &deleteCanonStmt, NULL);

    sqlite3_prepare_v2(ppDb, "INSERT INTO local_messages (destination, sender, packet_id, root_hash, \
        encrypted_bytes, message_hash, rx_time, payload, time_basis, boot_id, age_margin) \
        VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
                       -1, &scratch_insert_stmt, NULL);

    sqlite3_prepare_v2(ppDb, "select destination, sender, packet_id, encrypted_bytes, message_hash, rx_time, root_hash, \
        time_basis, boot_id, age_margin from local_messages where root_hash=? order by rx_time asc;", // earliest first
                       -1, &fromScratchStmt, NULL);

    sqlite3_prepare_v2(ppDb,
                       "select destination, sender, packet_id, encrypted_bytes, message_hash, rx_time, root_hash, payload, \
        time_basis, boot_id, age_margin from local_messages \
        where substr(message_hash,1,?)=? order by rx_time asc LIMIT 1;", // earliest first
                       -1, &fromScratchByHashStmt, NULL);

    sqlite3_prepare_v2(ppDb, "SELECT COUNT(*) from channel_messages where substr(message_hash,1,?)=?", -1, &checkDupMessageHash,
                       NULL);

    sqlite3_prepare_v2(ppDb, "SELECT COUNT(*) from local_messages where substr(message_hash,1,?)=?", -1, &checkScratch, NULL);

    sqlite3_prepare_v2(ppDb, "DELETE from local_messages where substr(message_hash,1,?)=?", -1, &removeScratch, NULL);

    sqlite3_prepare_v2(ppDb, "UPDATE channel_messages SET payload=? WHERE substr(message_hash,1,?)=?", -1, &updatePayloadStmt,
                       NULL);
    sqlite3_prepare_v2(ppDb, "select payload from channel_messages where substr(message_hash,1,?)=? limit 1;", -1,
                       &payloadForHashStmt, NULL);

    sqlite3_prepare_v2(ppDb, "select identifier from mappings where substr(root_hash,1,?)=?;", -1, &getHashFromRootStmt, NULL);

    sqlite3_prepare_v2(ppDb, "INSERT OR REPLACE INTO mappings (chain_type, identifier, root_hash) VALUES(?, ?, ?);", -1,
                       &addRootToMappingsStmt, NULL);

    sqlite3_prepare_v2(ppDb, "select root_hash from mappings where substr(root_hash,1,?)=?;", -1, &getFullRootHashStmt, NULL);

    sqlite3_prepare_v2(ppDb, "SELECT count(*) FROM local_messages WHERE substr(root_hash,1,?)=?;", -1, &getScratchCountStmt,
                       NULL);

    sqlite3_prepare_v2(ppDb, "select rowid, rx_time, time_basis, boot_id, age_margin from local_messages;", -1,
                       &scratchTimeRowsStmt, NULL);

    sqlite3_prepare_v2(ppDb, "DELETE FROM local_messages WHERE rowid=?;", -1, &deleteScratchRowidStmt, NULL);

    sqlite3_prepare_v2(ppDb,
                       "select rowid, rx_time, time_basis, boot_id, age_margin from channel_messages "
                       "where substr(root_hash,1,?)=?;",
                       -1, &canonTimeRowsStmt, NULL);

    sqlite3_prepare_v2(ppDb,
                       "select rowid, message_hash, short_id, checksum, rx_time, time_basis, boot_id, age_margin "
                       "from channel_messages where substr(root_hash,1,?)=?;",
                       -1, &canonObjectRowsStmt, NULL);

    sqlite3_prepare_v2(ppDb, "select auth_state from channel_messages where substr(message_hash,1,?)=? limit 1;", -1,
                       &canonStateByHashStmt, NULL);
    sqlite3_prepare_v2(ppDb, "select encrypted_bytes from channel_messages where substr(message_hash,1,?)=? limit 1;", -1,
                       &cipherForHashStmt, NULL);
    sqlite3_prepare_v2(ppDb,
                       "select auth_class, auth_state, count(*) from channel_messages where substr(root_hash,1,?)=? "
                       "group by auth_class, auth_state;",
                       -1, &authStatsStmt, NULL);

    sqlite3_prepare_v2(ppDb, "DELETE FROM channel_messages WHERE rowid=?;", -1, &deleteCanonRowidStmt, NULL);

    sqlite3_prepare_v2(ppDb, "select boot_id, last_uptime, last_epoch from time_state where id=1;", -1, &timeStateReadStmt, NULL);
    sqlite3_prepare_v2(ppDb,
                       "INSERT OR REPLACE INTO time_state (id, boot_id, boot_epoch, last_uptime, last_epoch) "
                       "VALUES(1, ?, ?, ?, ?);",
                       -1, &timeStateWriteStmt, NULL);

    sqlite3_prepare_v2(ppDb, "select rowid, rx_time, time_basis, boot_id, age_margin from channel_messages;", -1,
                       &restampChannelStmt, NULL);
    sqlite3_prepare_v2(ppDb, "select rowid, rx_time, time_basis, boot_id, age_margin from local_messages;", -1,
                       &restampScratchStmt, NULL);
    sqlite3_prepare_v2(ppDb, "select rowid, rx_time, time_basis, boot_id, age_margin from direct_messages;", -1,
                       &restampDirectStmt, NULL);
    sqlite3_prepare_v2(ppDb, "update channel_messages set rx_time=?, time_basis=?, boot_id=?, age_margin=? where rowid=?;", -1,
                       &updateChannelTimeStmt, NULL);
    sqlite3_prepare_v2(ppDb, "update local_messages set rx_time=?, time_basis=?, boot_id=?, age_margin=? where rowid=?;", -1,
                       &updateScratchTimeStmt, NULL);
    sqlite3_prepare_v2(ppDb, "update direct_messages set rx_time=?, time_basis=?, boot_id=?, age_margin=? where rowid=?;", -1,
                       &updateDirectTimeStmt, NULL);

    sqlite3_prepare_v2(ppDb,
                       "INSERT OR REPLACE INTO settled (root_hash, message_hash, short_id, checksum, rx_time, time_basis, "
                       "boot_id, age_margin, reason) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?);",
                       -1, &settledInsertStmt, NULL);
    sqlite3_prepare_v2(ppDb, "DELETE FROM settled WHERE root_hash=? AND short_id=? AND reason=?;", -1, &settledDeleteKeyStmt,
                       NULL);
    sqlite3_prepare_v2(ppDb, "DELETE FROM settled WHERE rowid=?;", -1, &settledDeleteRowidStmt, NULL);
    sqlite3_prepare_v2(ppDb,
                       "select rowid, root_hash, message_hash, short_id, checksum, rx_time, time_basis, boot_id, age_margin, "
                       "reason from settled;",
                       -1, &settledLoadStmt, NULL);

    initTimeState();
    restampPreviousBoot();
    backfillSetIndex();
    loadSettled();
}

void SfppStore::initTimeState()
{
    prevBootId = prevLastUptime = prevLastEpoch = 0;
    sqlite3_reset(timeStateReadStmt);
    if (sqlite3_step(timeStateReadStmt) == SQLITE_ROW) {
        prevBootId = (uint32_t)sqlite3_column_int64(timeStateReadStmt, 0);
        prevLastUptime = (uint32_t)sqlite3_column_int64(timeStateReadStmt, 1);
        prevLastEpoch = (uint32_t)sqlite3_column_int64(timeStateReadStmt, 2);
    }
    sqlite3_reset(timeStateReadStmt);

    bootId = prevBootId == UINT32_MAX ? 1 : prevBootId + 1;
    if (bootId == 0)
        bootId = 1;
    bootEpoch = getValidTime(RTCQualityNTP, true);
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
    sqlite3_step(timeStateWriteStmt);
    sqlite3_reset(timeStateWriteStmt);
}

void SfppStore::updateTimeState()
{
    const uint32_t nowUptime = sfppUptimeSecs();
    const uint32_t nowEpoch = getValidTime(RTCQualityNTP, true);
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
    const uint32_t proper = getValidTime(RTCQualityNTP, true);
    if (proper)
        return proper;
    // Mesh/device time may age an existing epoch but never stamps a new row.
    const uint32_t rough = getValidTime(RTCQualityDevice, true);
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
    RowTime t;
    const uint32_t nowEpoch = getValidTime(RTCQualityNTP, true);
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
    if (heardAgo > out.stamp)
        return false; // an age that would put the object before its own basis is not plausible
    out.stamp -= heardAgo;
    out.margin = 0;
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
    const bool continuousBoot = prevLastUptime > 0 && nowUptime >= prevLastUptime;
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
            const uint32_t extra = downKnown ? 0 : kRetentionS;
            const uint32_t widened = old.margin > UINT32_MAX - extra ? UINT32_MAX : old.margin + extra;
            next.margin = widened > kRetentionS ? kRetentionS : widened;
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
    const uint32_t nowEpoch = getValidTime(RTCQualityNTP, true);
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
    if (row.time.basis != kTimeBasisEpoch || getValidTime(RTCQualityNTP, true) == 0)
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
        if (storedAgeS(row.time) >= configuredRetentionS()) {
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

bool SfppStore::isSettledHash(const uint8_t *root_hash, size_t root_hash_len, const uint8_t *hash) const
{
    for (const auto &row : settled) {
        if ((row.reason == SettledReason::Evicted || row.reason == SettledReason::Matched) &&
            memcmp(row.root, root_hash, root_hash_len) == 0 && memcmp(row.hash, hash, SFPP_HASH_SIZE) == 0)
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

bool SfppStore::buildBucketSummary(const uint8_t *root_hash, size_t root_hash_len, uint32_t bucket, sfppsr::BucketSummary &out)
{
    out.clear();

    sqlite3_reset(bucketSummaryStmt);
    sqlite3_bind_int(bucketSummaryStmt, 1, root_hash_len);
    sqlite3_bind_blob(bucketSummaryStmt, 2, root_hash, root_hash_len, NULL);
    sqlite3_bind_int(bucketSummaryStmt, 3, (int)bucket);

    while (sqlite3_step(bucketSummaryStmt) == SQLITE_ROW) {
        out.add((pinsketch::Element)sqlite3_column_int64(bucketSummaryStmt, 0),
                (uint64_t)sqlite3_column_int64(bucketSummaryStmt, 1));
    }
    sqlite3_reset(bucketSummaryStmt);

    return out.count() > 0;
}

bool SfppStore::collectBucketIds(const uint8_t *root_hash, size_t root_hash_len, uint32_t bucket,
                                 std::vector<pinsketch::Element> &out)
{
    out.clear();
    sqlite3_reset(bucketIdsStmt);
    sqlite3_bind_int(bucketIdsStmt, 1, root_hash_len);
    sqlite3_bind_blob(bucketIdsStmt, 2, root_hash, root_hash_len, NULL);
    sqlite3_bind_int(bucketIdsStmt, 3, (int)bucket);

    while (sqlite3_step(bucketIdsStmt) == SQLITE_ROW)
        out.push_back((pinsketch::Element)sqlite3_column_int64(bucketIdsStmt, 0));
    sqlite3_reset(bucketIdsStmt);

    return !out.empty();
}

bool SfppStore::buildWindowSummary(const uint8_t *root_hash, size_t root_hash_len, uint32_t capacity, uint32_t windowS,
                                   uint32_t marginS, sfppsr::BucketSummary &out, bool includeMatched)
{
    summariseWindowRows(root_hash, root_hash_len, capacity, windowS, marginS, false, out);

    // Settled rows count as matched so a peer does not keep offering what was evicted. A quarantined
    // hole is young when it settles, so only the far edge can drop it, whatever the near edge is.
    for (const auto &row : settled) {
        if (memcmp(row.root, root_hash, root_hash_len) != 0)
            continue;
        if (row.reason == SettledReason::Matched && !includeMatched)
            continue;
        const RowAge age = rowAge(row.time);
        if (row.reason == SettledReason::Quarantined ? age.age > windowS : !rowWithinWindow(age, windowS, marginS))
            continue;
        out.add(row.id, row.checksum);
    }

    return out.count() > 0;
}

bool SfppStore::buildAdvertSummary(const uint8_t *root_hash, size_t root_hash_len, uint32_t capacity, uint32_t windowS,
                                   uint32_t marginS, sfppsr::BucketSummary &out)
{
    summariseWindowRows(root_hash, root_hash_len, capacity, windowS, marginS, true, out);
    return out.count() > 0;
}

void SfppStore::summariseWindowRows(const uint8_t *root_hash, size_t root_hash_len, uint32_t capacity, uint32_t windowS,
                                    uint32_t marginS, bool servableOnly, sfppsr::BucketSummary &out)
{
    out = sfppsr::BucketSummary(capacity);

    sqlite3_reset(windowSummaryStmt);
    sqlite3_bind_int(windowSummaryStmt, 1, root_hash_len);
    sqlite3_bind_blob(windowSummaryStmt, 2, root_hash, root_hash_len, NULL);
    while (sqlite3_step(windowSummaryStmt) == SQLITE_ROW) {
        RowTime t;
        t.stamp = (uint32_t)sqlite3_column_int64(windowSummaryStmt, 2);
        t.basis = (uint8_t)sqlite3_column_int(windowSummaryStmt, 3);
        t.boot_id = (uint32_t)sqlite3_column_int64(windowSummaryStmt, 4);
        t.margin = (uint32_t)sqlite3_column_int64(windowSummaryStmt, 5);
        if (servableOnly && sqlite3_column_int(windowSummaryStmt, 6) == AuthStateHole)
            continue;
        if (!rowWithinWindow(rowAge(t), windowS, marginS))
            continue;
        out.add((pinsketch::Element)sqlite3_column_int64(windowSummaryStmt, 0),
                (uint64_t)sqlite3_column_int64(windowSummaryStmt, 1));
    }
    sqlite3_reset(windowSummaryStmt);
}

bool SfppStore::collectWindowIds(const uint8_t *root_hash, size_t root_hash_len, uint32_t windowS, uint32_t marginS,
                                 std::vector<pinsketch::Element> &out, std::vector<uint32_t> *agesS, bool servableOnly)
{
    out.clear();
    if (agesS)
        agesS->clear();
    sqlite3_reset(windowIdsStmt);
    sqlite3_bind_int(windowIdsStmt, 1, root_hash_len);
    sqlite3_bind_blob(windowIdsStmt, 2, root_hash, root_hash_len, NULL);
    while (sqlite3_step(windowIdsStmt) == SQLITE_ROW) {
        RowTime t;
        t.stamp = (uint32_t)sqlite3_column_int64(windowIdsStmt, 1);
        t.basis = (uint8_t)sqlite3_column_int(windowIdsStmt, 2);
        t.boot_id = (uint32_t)sqlite3_column_int64(windowIdsStmt, 3);
        t.margin = (uint32_t)sqlite3_column_int64(windowIdsStmt, 4);
        if (servableOnly && sqlite3_column_int(windowIdsStmt, 5) == AuthStateHole)
            continue;
        const RowAge age = rowAge(t);
        if (!rowWithinWindow(age, windowS, marginS))
            continue;
        out.push_back((pinsketch::Element)sqlite3_column_int64(windowIdsStmt, 0));
        if (agesS)
            agesS->push_back(age.age);
    }
    sqlite3_reset(windowIdsStmt);

    return !out.empty();
}

void SfppStore::collectWindowKnownIds(const uint8_t *root_hash, size_t root_hash_len, uint32_t windowS, uint32_t marginS,
                                      std::vector<pinsketch::Element> &out)
{
    collectWindowIds(root_hash, root_hash_len, windowS, marginS, out);
    for (const auto &row : settled) {
        if (memcmp(row.root, root_hash, root_hash_len) != 0)
            continue;
        const RowAge age = rowAge(row.time);
        if (row.reason == SettledReason::Quarantined ? age.age > windowS : !rowWithinWindow(age, windowS, marginS))
            continue;
        out.push_back(row.id);
    }
}

void SfppStore::collectWindowQuarantinedIds(const uint8_t *root_hash, size_t root_hash_len, uint32_t windowS,
                                            std::vector<pinsketch::Element> &out)
{
    for (const auto &row : settled) {
        if (row.reason != SettledReason::Quarantined || memcmp(row.root, root_hash, root_hash_len) != 0)
            continue;
        // A quarantined hole is young when it settles, so only the far edge can drop it.
        if (rowAge(row.time).age > windowS)
            continue;
        out.push_back(row.id);
    }
}

uint32_t SfppStore::countCanonObjects(const uint8_t *root_hash, size_t root_hash_len)
{
    sqlite3_reset(countCanonObjectsStmt);
    sqlite3_bind_int(countCanonObjectsStmt, 1, root_hash_len);
    sqlite3_bind_blob(countCanonObjectsStmt, 2, root_hash, root_hash_len, NULL);
    uint32_t count = 0;
    if (sqlite3_step(countCanonObjectsStmt) == SQLITE_ROW)
        count = (uint32_t)sqlite3_column_int64(countCanonObjectsStmt, 0);
    sqlite3_reset(countCanonObjectsStmt);
    return count;
}

bool SfppStore::canonState(const uint8_t *hash, size_t hash_len, uint8_t &state) const
{
    if (hash_len < SFPP_SHORT_HASH_SIZE)
        return false;
    sqlite3_reset(canonStateByHashStmt);
    sqlite3_bind_int(canonStateByHashStmt, 1, (int)hash_len);
    sqlite3_bind_blob(canonStateByHashStmt, 2, hash, (int)hash_len, SQLITE_STATIC);
    bool found = false;
    if (sqlite3_step(canonStateByHashStmt) == SQLITE_ROW) {
        state = (uint8_t)sqlite3_column_int(canonStateByHashStmt, 0);
        found = true;
    }
    sqlite3_reset(canonStateByHashStmt);
    return found;
}

SfppStore::AuthStats SfppStore::authStats(const uint8_t *root_hash, size_t root_hash_len)
{
    AuthStats stats;
    sqlite3_reset(authStatsStmt);
    sqlite3_bind_int(authStatsStmt, 1, (int)root_hash_len);
    sqlite3_bind_blob(authStatsStmt, 2, root_hash, (int)root_hash_len, SQLITE_STATIC);
    while (sqlite3_step(authStatsStmt) == SQLITE_ROW) {
        const uint8_t authClass = (uint8_t)sqlite3_column_int(authStatsStmt, 0);
        const uint8_t authState = (uint8_t)sqlite3_column_int(authStatsStmt, 1);
        const uint32_t count = (uint32_t)sqlite3_column_int64(authStatsStmt, 2);
        if (authState == AuthStateHeld)
            stats.held += count;
        else if (authState == AuthStateHole)
            stats.hole += count;
        else if (authClass == AuthVerified)
            stats.verified += count;
        else if (authClass == AuthAead)
            stats.aead += count;
    }
    sqlite3_reset(authStatsStmt);
    return stats;
}

std::vector<SfppStore::ObjectRow> SfppStore::collectWindowObjectsByShortId(const uint8_t *root_hash, size_t root_hash_len,
                                                                           pinsketch::Element id, uint32_t windowS,
                                                                           uint32_t marginS)
{
    std::vector<ObjectRow> rows;
    sqlite3_reset(windowObjectByShortIdStmt);
    sqlite3_bind_int(windowObjectByShortIdStmt, 1, root_hash_len);
    sqlite3_bind_blob(windowObjectByShortIdStmt, 2, root_hash, root_hash_len, NULL);
    sqlite3_bind_int64(windowObjectByShortIdStmt, 3, (sqlite3_int64)id);

    while (sqlite3_step(windowObjectByShortIdStmt) == SQLITE_ROW) {
        RowTime t;
        t.stamp = (uint32_t)sqlite3_column_int64(windowObjectByShortIdStmt, 4);
        t.basis = (uint8_t)sqlite3_column_int(windowObjectByShortIdStmt, 5);
        t.boot_id = (uint32_t)sqlite3_column_int64(windowObjectByShortIdStmt, 6);
        t.margin = (uint32_t)sqlite3_column_int64(windowObjectByShortIdStmt, 7);
        if (!rowWithinWindow(rowAge(t), windowS, marginS))
            continue;

        ObjectRow row;
        row.to = (uint32_t)sqlite3_column_int64(windowObjectByShortIdStmt, 0);
        row.from = (uint32_t)sqlite3_column_int64(windowObjectByShortIdStmt, 1);
        row.id = (uint32_t)sqlite3_column_int64(windowObjectByShortIdStmt, 2);
        const uint8_t *enc = (const uint8_t *)sqlite3_column_blob(windowObjectByShortIdStmt, 3);
        const int encLen = sqlite3_column_bytes(windowObjectByShortIdStmt, 3);
        row.time = t;
        row.cipher.assign(enc, enc + encLen);
        row.authClass = (uint8_t)sqlite3_column_int(windowObjectByShortIdStmt, 8);
        row.authState = (uint8_t)sqlite3_column_int(windowObjectByShortIdStmt, 9);
        rows.push_back(std::move(row));
    }
    sqlite3_reset(windowObjectByShortIdStmt);
    return rows;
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
    // payload
    sqlite3_bind_text(scratch_insert_stmt, 8, lo.payload.c_str(), lo.payload.length(), NULL);
    sqlite3_bind_int64(scratch_insert_stmt, 9, (sqlite3_int64)lo.time_basis);
    sqlite3_bind_int64(scratch_insert_stmt, 10, (sqlite3_int64)lo.boot_id);
    sqlite3_bind_int64(scratch_insert_stmt, 11, (sqlite3_int64)lo.age_margin);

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

void SfppStore::fillPayloadIfEmpty(const stored_object &lo)
{
    if (lo.payload.empty() || lo.message_hash_len < SFPP_SHORT_HASH_SIZE)
        return;
    sqlite3_reset(payloadForHashStmt);
    sqlite3_bind_int(payloadForHashStmt, 1, (int)lo.message_hash_len);
    sqlite3_bind_blob(payloadForHashStmt, 2, lo.message_hash, lo.message_hash_len, SQLITE_STATIC);
    bool empty = false;
    if (sqlite3_step(payloadForHashStmt) == SQLITE_ROW) {
        const unsigned char *text = sqlite3_column_text(payloadForHashStmt, 0);
        empty = text == nullptr || sqlite3_column_bytes(payloadForHashStmt, 0) == 0;
    }
    sqlite3_reset(payloadForHashStmt);
    if (empty)
        updatePayload((uint8_t *)lo.message_hash, lo.message_hash_len, lo.payload);
}

void SfppStore::updatePayload(uint8_t *message_hash_bytes, size_t message_hash_len, std::string payload)
{
    LOG_WARN("StoreForwardpp updatePayload");
    sqlite3_bind_text(updatePayloadStmt, 1, payload.c_str(), payload.length(), NULL);
    sqlite3_bind_int(updatePayloadStmt, 2, message_hash_len);
    sqlite3_bind_blob(updatePayloadStmt, 3, message_hash_bytes, message_hash_len, NULL);
    auto res = sqlite3_step(updatePayloadStmt);
    if (res != SQLITE_OK) {
        const char *_error_mesg = sqlite3_errmsg(ppDb);
        LOG_WARN("StoreForwardpp updatePayloadStmt step error %u, %s", res, _error_mesg);
    }
    sqlite3_reset(updatePayloadStmt);
}

SfppStore::stored_object SfppStore::getFromScratch(uint8_t *message_hash_bytes, size_t hash_len)
{
    stored_object lo;

    sqlite3_bind_int(fromScratchByHashStmt, 1, hash_len);
    sqlite3_bind_blob(fromScratchByHashStmt, 2, message_hash_bytes, hash_len, NULL);
    auto res = sqlite3_step(fromScratchByHashStmt);
    if (res != SQLITE_ROW && res != SQLITE_OK) {
        const char *_error_mesg = sqlite3_errmsg(ppDb);
        LOG_WARN("StoreForwardpp fromScratchByHashStmt step error %u, %s", res, _error_mesg);
    }
    lo.to = sqlite3_column_int(fromScratchByHashStmt, 0);
    lo.from = sqlite3_column_int(fromScratchByHashStmt, 1);
    lo.id = sqlite3_column_int(fromScratchByHashStmt, 2);

    uint8_t *encrypted_bytes = (uint8_t *)sqlite3_column_blob(fromScratchByHashStmt, 3);
    lo.encrypted_len = sqlite3_column_bytes(fromScratchByHashStmt, 3);
    memcpy(lo.encrypted_bytes, encrypted_bytes, lo.encrypted_len);

    uint8_t *message_hash = (uint8_t *)sqlite3_column_blob(fromScratchByHashStmt, 4);
    lo.message_hash_len = sqlite3_column_bytes(fromScratchByHashStmt, 4);
    memcpy(lo.message_hash, message_hash, SFPP_HASH_SIZE);

    lo.rx_time = sqlite3_column_int(fromScratchByHashStmt, 5);

    uint8_t *root_hash = (uint8_t *)sqlite3_column_blob(fromScratchByHashStmt, 6);
    lo.root_hash_len = SFPP_HASH_SIZE;
    memcpy(lo.root_hash, root_hash, SFPP_HASH_SIZE);
    lo.payload =
        std::string((char *)sqlite3_column_text(fromScratchByHashStmt, 7), sqlite3_column_bytes(fromScratchByHashStmt, 7));
    lo.time_basis = (uint8_t)sqlite3_column_int(fromScratchByHashStmt, 8);
    lo.boot_id = (uint32_t)sqlite3_column_int64(fromScratchByHashStmt, 9);
    lo.age_margin = (uint32_t)sqlite3_column_int64(fromScratchByHashStmt, 10);
    sqlite3_reset(fromScratchByHashStmt);
    return lo;
}

bool SfppStore::lookUpFullRootHash(uint8_t *partial_root_hash, size_t partial_root_hash_len, uint8_t *full_root_hash)
{
    printBytes("StoreForwardpp partial_root_hash", partial_root_hash, partial_root_hash_len);
    sqlite3_bind_int(getFullRootHashStmt, 1, partial_root_hash_len);
    sqlite3_bind_blob(getFullRootHashStmt, 2, partial_root_hash, partial_root_hash_len, NULL);
    sqlite3_step(getFullRootHashStmt);
    uint8_t *tmp_root_hash = (uint8_t *)sqlite3_column_blob(getFullRootHashStmt, 0);
    if (tmp_root_hash) {
        LOG_DEBUG("StoreForwardpp Found full root hash!");
        memcpy(full_root_hash, tmp_root_hash, SFPP_HASH_SIZE);
        sqlite3_reset(getFullRootHashStmt);
        return true;
    }
    sqlite3_reset(getFullRootHashStmt);
    return false;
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
                                  const uint8_t *hash, const RowTime &time, const std::string &payload, const uint8_t *root_hash,
                                  uint32_t bucket, ChannelIndex channel, bool senderCopy, uint8_t authClass, uint8_t authState,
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
    sqlite3_bind_text(canon_insert_stmt, 8, payload.c_str(), (int)payload.size(), SQLITE_STATIC);
    sqlite3_bind_int64(canon_insert_stmt, 9, (sqlite3_int64)sfppsr::shortId(hash, SFPP_HASH_SIZE));
    sqlite3_bind_int64(canon_insert_stmt, 10, (sqlite3_int64)sfppsr::checksumContribution(hash, SFPP_HASH_SIZE));
    sqlite3_bind_int64(canon_insert_stmt, 11, (sqlite3_int64)time.basis);
    sqlite3_bind_int64(canon_insert_stmt, 12, (sqlite3_int64)time.boot_id);
    sqlite3_bind_int64(canon_insert_stmt, 13, (sqlite3_int64)time.margin);
    sqlite3_bind_int(canon_insert_stmt, 14, (int)sfppsr::contentBucket(hash, SFPP_HASH_SIZE));
    sqlite3_bind_int(canon_insert_stmt, 15, (int)authClass);
    sqlite3_bind_int(canon_insert_stmt, 16, (int)authState);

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
    if (!insertCanonObject(replay.to, replay.from, replay.id, cipher, cipherLen, hash, time, "", root_hash, bucket, channel,
                           false, authClass, authState, becameDeliverable))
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
        if (stored == nullptr)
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
