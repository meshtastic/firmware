#if __has_include("sqlite3.h")

#include "SfppStore.h"

#include <cstring>
#include <utility>
#include <vector>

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
        if (row.reason == SettledReason::Quarantined ? age.age > windowS : !withinWindow(age, windowS, marginS))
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
        if (!withinWindow(rowAge(t), windowS, marginS))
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
        if (!withinWindow(age, windowS, marginS))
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
        if (row.reason == SettledReason::Quarantined ? age.age > windowS : !withinWindow(age, windowS, marginS))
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
        if (!withinWindow(rowAge(t), windowS, marginS))
            continue;

        ObjectRow row;
        row.to = (uint32_t)sqlite3_column_int64(windowObjectByShortIdStmt, 0);
        row.from = (uint32_t)sqlite3_column_int64(windowObjectByShortIdStmt, 1);
        row.id = (uint32_t)sqlite3_column_int64(windowObjectByShortIdStmt, 2);
        const uint8_t *enc = (const uint8_t *)sqlite3_column_blob(windowObjectByShortIdStmt, 3);
        const int encLen = sqlite3_column_bytes(windowObjectByShortIdStmt, 3);
        row.time = t;
        if (enc != nullptr && encLen > 0) // a verified hole keeps a zero-length blob, which reads as null
            row.cipher.assign(enc, enc + encLen);
        row.authClass = (uint8_t)sqlite3_column_int(windowObjectByShortIdStmt, 8);
        row.authState = (uint8_t)sqlite3_column_int(windowObjectByShortIdStmt, 9);
        rows.push_back(std::move(row));
    }
    sqlite3_reset(windowObjectByShortIdStmt);
    return rows;
}

#endif
