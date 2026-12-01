#pragma once

#if __has_include("sqlite3.h")

#include "Channels.h"
#include "SfppLedgerStore.h"
#include "SfppRowTime.h"
#include "sfpp/SfppFrame.h"
#include "sfpp/SfppHash.h"
#include "sfpp/SketchIndex.h"
#include "sqlite3.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#define SFPP_SHORT_HASH_SIZE 8

class SfppClock;

// Owns the archive database: its handle, prepared statements and row operations.
class SfppStore : public sfppledger::LedgerStore
{
  public:
    struct stored_object {
        uint32_t to;
        uint32_t from;
        uint32_t id;
        uint32_t rx_time = 0;
        uint8_t time_basis = 0;  // 0 epoch, 1 uptime seconds, 2 age at the restart that stamped it
        uint32_t boot_id = 0;    // the boot a basis-1 stamp belongs to
        uint32_t age_margin = 0; // extra uncertainty in seconds
        ChannelHash channel_hash;
        uint8_t encrypted_bytes[256] = {0};
        size_t encrypted_len;
        uint8_t message_hash[SFPP_HASH_SIZE] = {0};
        size_t message_hash_len = 0;
        uint8_t root_hash[SFPP_HASH_SIZE] = {0};
        size_t root_hash_len = 0;
        bool validObject = true; // set this false when an object calculation fails, etc.
    };

    // Time model; the value types and pure age helpers live in SfppRowTime.h.
    using RowTime = sfpptime::RowTime;
    using RowAge = sfpptime::RowAge;

    // How the original was authenticated when it entered the store. The wire carries no class; each
    // row's is the local evidence at capture or recovery.
    enum AuthClass : uint8_t {
        AuthVerified = 0,
        AuthAead = 1,
        AuthUnsigned = 2,
        AuthTooLong = 3,
        AuthUnverifiable = 4,
    };

    // What the row may be used for after recovery. An active row is deliverable and servable; a held
    // row keeps its content but is never delivered and is withheld from a signed-only requester; a
    // hole keeps only its hash and counts as matched.
    enum AuthState : uint8_t {
        AuthStateActive = 0,
        AuthStateHeld = 1,
        AuthStateHole = 2,
    };

    struct AuthStats {
        uint32_t verified = 0;
        uint32_t aead = 0;
        uint32_t held = 0;
        uint32_t hole = 0;
    };

    // One object per (root, from, id, to); the canonical copy is the lower hash of one message.
    struct IdentityHit {
        uint8_t hash[SFPP_HASH_SIZE];
        bool canon;
        uint8_t state = AuthStateActive;
        uint8_t authClass = AuthUnsigned;
        RowTime time;
    };

    // One canonical object read back for serving, keyed by its bucket short ID.
    struct ObjectRow {
        uint32_t to;
        uint32_t from;
        uint32_t id;
        RowTime time;
        std::vector<uint8_t> cipher;
        uint8_t authClass = AuthUnsigned;
        uint8_t authState = AuthStateActive;
    };

    // A scratch row whose short ID a peer also holds.
    struct ScratchRow {
        uint32_t to;
        uint32_t from;
        uint32_t id;
        RowTime time;
        std::vector<uint8_t> cipher;
        uint8_t hash[SFPP_HASH_SIZE];
    };

    // Why a hash is settled: deliberately gone, a hole no source can serve, or another ciphertext
    // of a message this archive already holds (matched, so a summary treats both as present).
    enum class SettledReason : uint8_t { Evicted, Quarantined, Matched };
    struct SettledRef {
        uint8_t root[SFPP_HASH_SIZE];
        pinsketch::Element id;
    };

    // Stamped into PRAGMA user_version. A store with any other value is moved aside, never migrated.
    static constexpr int kSchemaVersion = 10;

    explicit SfppStore(const SfppClock &clock) : clock_(clock) {}
    ~SfppStore();

    // False when the database cannot be opened or built; the store is then closed and unusable.
    bool openStore(const uint8_t *derivedRoot, bool haveDerived);
    bool usable() const { return usable_; }

    // The hole ledger's persistence seam; rows are written only while the archive has good time.
    bool loadHoles(std::vector<sfppledger::LedgerHoleRecord> &out) override;
    void saveHole(const sfppledger::LedgerHoleRecord &record) override;
    void dropHole(const uint8_t *root, pinsketch::Element id) override;

    void updateTimeState();
    RowTime nowTime() const;
    bool timeFromAge(uint32_t heardAgo, RowTime &out) const;
    RowAge rowAge(const RowTime &t) const;
    // True when the row's age interval sits inside [marginS, windowS]; age is a lower bound.
    static bool withinWindow(const RowAge &age, uint32_t windowS, uint32_t marginS);
    void healBootRelativeTimestamps();
    void trimCanonByRetention(uint8_t *root_hash, size_t root_hash_len);
    // Drop the oldest rows past the configured cap and remember them as settled.
    bool enforceRowCap(const uint8_t *root_hash, size_t root_hash_len);
    // One bounded slice of the maintenance sweep: retention and, when heal is set, boot-relative
    // stamps of an earlier basis, at most `budget` canonical rows, then row-cap eviction. True when
    // the whole sweep finished, so the caller may wait a full interval before the next one.
    bool maintenanceSlice(const uint8_t *root_hash, size_t root_hash_len, uint32_t budget, bool heal);

    bool buildBucketSummary(const uint8_t *root_hash, size_t root_hash_len, uint32_t bucket, sfppsr::BucketSummary &out);
    bool collectBucketIds(const uint8_t *root_hash, size_t root_hash_len, uint32_t bucket, std::vector<pinsketch::Element> &out);

    // includeMatched controls whether a settled alias of a held message is advertised. It is
    // always counted as known when comparing, but this archive no longer holds its ciphertext.
    bool buildWindowSummary(const uint8_t *root_hash, size_t root_hash_len, uint32_t capacity, uint32_t windowS, uint32_t marginS,
                            sfppsr::BucketSummary &out, bool includeMatched = true);
    // The set an advert carries and a peer's advert is compared with: rows this archive can serve,
    // never settled entries or content-less holes.
    bool buildAdvertSummary(const uint8_t *root_hash, size_t root_hash_len, uint32_t capacity, uint32_t windowS, uint32_t marginS,
                            sfppsr::BucketSummary &out);
    // agesS, when given, receives each ID's age in seconds, aligned with out; servableOnly skips holes.
    bool collectWindowIds(const uint8_t *root_hash, size_t root_hash_len, uint32_t windowS, uint32_t marginS,
                          std::vector<pinsketch::Element> &out, std::vector<uint32_t> *agesS = nullptr,
                          bool servableOnly = false);
    // Held plus settled IDs: the set a summary compares, and the set a hole is measured against.
    void collectWindowKnownIds(const uint8_t *root_hash, size_t root_hash_len, uint32_t windowS, uint32_t marginS,
                               std::vector<pinsketch::Element> &out);
    // Quarantined holes still inside the window: a peer that advertises the known set may serve them.
    void collectWindowQuarantinedIds(const uint8_t *root_hash, size_t root_hash_len, uint32_t windowS,
                                     std::vector<pinsketch::Element> &out);
    bool isSettledHash(const uint8_t *root_hash, size_t root_hash_len, const uint8_t *hash) const;
    void settleHole(const uint8_t *root_hash, size_t root_hash_len, pinsketch::Element id, uint64_t checksum,
                    SettledReason reason, const RowTime &time);
    void unsettleHole(const uint8_t *root_hash, size_t root_hash_len, pinsketch::Element id, SettledReason reason);
    bool hasSettledHole(const uint8_t *root_hash, size_t root_hash_len, pinsketch::Element id, SettledReason reason) const;
    void collectSettledQuarantined(std::vector<SettledRef> &out) const;
    uint32_t countCanonObjects(const uint8_t *root_hash, size_t root_hash_len);
    // Rows by authentication class and delivery state, for the per-channel INFO summary.
    AuthStats authStats(const uint8_t *root_hash, size_t root_hash_len);
    // The row's state for this object hash, false when it is not stored.
    bool canonState(const uint8_t *hash, size_t hash_len, uint8_t &state) const;
    std::vector<ObjectRow> collectWindowObjectsByShortId(const uint8_t *root_hash, size_t root_hash_len, pinsketch::Element id,
                                                         uint32_t windowS, uint32_t marginS);

    bool addToScratch(stored_object &, bool senderCopy = false);
    bool isInDB(const uint8_t *, size_t);
    bool isInScratch(uint8_t *, size_t);
    void removeFromScratch(const uint8_t *, size_t);
    bool lookUpFullRootHash(uint8_t *partial_root_hash, size_t partial_root_hash_len, uint8_t *full_root_hash);
    uint32_t getScratchCount(uint8_t *, size_t);
    uint32_t pruneScratchQueue();
    bool insertCanonObject(uint32_t to, uint32_t from, uint32_t packetId, const uint8_t *cipher, size_t cipherLen,
                           const uint8_t *hash, const RowTime &time, const uint8_t *root_hash, uint32_t bucket,
                           ChannelIndex channel, bool senderCopy = false, uint8_t authClass = AuthUnsigned,
                           uint8_t authState = AuthStateActive, bool *becameDeliverable = nullptr);
    // Stores a recovered object in the given state. becameDeliverable is set when a new active row
    // was written or a held/hole row was upgraded by a verified copy, so the caller can deliver it.
    bool storeRecoveredObject(const sfppframe::Replay &replay, const uint8_t *root_hash, uint32_t bucket, uint8_t authClass,
                              uint8_t authState, ChannelIndex channel, bool *becameDeliverable = nullptr);

    ChannelHash getChannelHashFromRoot(uint8_t *_root_hash, size_t);
    void addRootToMappings(ChannelHash, uint8_t *);

    void deleteCanon(const uint8_t *message_hash);
    bool bucketHoldsShortId(const uint8_t *root_hash, uint32_t bucket, pinsketch::Element id);
    std::vector<ObjectRow> collectObjectsByShortId(const uint8_t *root_hash, uint32_t bucket, pinsketch::Element id);
    void collectScratchMatches(const uint8_t *root_hash, uint32_t bucket, const std::vector<pinsketch::Element> &ids,
                               std::vector<ScratchRow> &matches, std::vector<std::vector<uint8_t>> &corrupt);

  private:
    const SfppClock &clock_;

    // Evicted, quarantined and matched hashes are kept until retention ages them out, so a summary
    // still matches the set they left. They persist when the node has a proper clock.
    struct SettledRow {
        uint8_t root[SFPP_HASH_SIZE];
        uint8_t hash[SFPP_HASH_SIZE];
        bool hasHash = false;
        pinsketch::Element id;
        uint64_t checksum;
        RowTime time;
        SettledReason reason = SettledReason::Evicted;
    };
    std::vector<SettledRow> settled;
    void summariseWindowRows(const uint8_t *root_hash, size_t root_hash_len, uint32_t capacity, uint32_t windowS,
                             uint32_t marginS, bool servableOnly, sfppsr::BucketSummary &out);
    // Zero means no ceiling. Otherwise a runaway guard sized from the owner's row cap, never the
    // old fixed count.
    size_t settledCeiling() const;
    void settleRow(const uint8_t *root_hash, size_t root_hash_len, const uint8_t *hash, pinsketch::Element id, uint64_t checksum,
                   SettledReason reason, const RowTime &time);
    void settleEvicted(const uint8_t *root_hash, size_t root_hash_len, const uint8_t *hash, pinsketch::Element id,
                       uint64_t checksum, const RowTime &time);
    // One slice of the retention/heal cursor; true when it reached the end of this root's rows.
    bool maintenanceTimeSlice(const uint8_t *root_hash, size_t root_hash_len, uint32_t budget, bool heal);
    // Evicts a bounded batch from one sorted candidate list, so a large eviction spans ticks.
    bool rowCapSlice(const uint8_t *root_hash, size_t root_hash_len, uint32_t budget);
    void loadSettled();
    void pruneSettledByRetention();
    void persistSettled(const SettledRow &row);
    void forgetSettled(const uint8_t *root_hash, size_t root_hash_len, pinsketch::Element id, SettledReason reason);

    enum mapping_types {
        channel_mapping = 0,
    };

    void initTimeState();
    void writeTimeState();
    uint32_t estimateEpochNow() const;
    // The age a retention trim uses: rowAge(), or a previous boot's epoch row dated from its last epoch.
    uint32_t storedAgeS(const RowTime &t) const;
    void restampPreviousBoot();
    void backfillSetIndex();
    bool findIdentityCopy(uint32_t to, uint32_t from, uint32_t id, const uint8_t *root_hash, IdentityHit &hit);
    bool getCipherByHash(const uint8_t *hash, std::vector<uint8_t> &out);
    // True when two ciphertexts of one identity decrypt to the same text (unknown Data fields ignored).
    bool sameMessageContent(ChannelIndex channel, const uint8_t *cipherA, size_t lenA, const uint8_t *cipherB, size_t lenB,
                            uint32_t to, uint32_t from, uint32_t id);
    bool replaceIdentityCopy(const IdentityHit &hit, const uint8_t *hash, const uint8_t *cipher, size_t cipherLen,
                             uint8_t authClass = AuthUnsigned, uint8_t authState = AuthStateActive);

    void closeStore();
    bool failOpen(const char *why);
    bool usable_ = false;
    sqlite3 *ppDb = nullptr;
    sqlite3_stmt *canon_insert_stmt = nullptr;
    sqlite3_stmt *scratch_insert_stmt = nullptr;
    sqlite3_stmt *identityCanonStmt = nullptr;
    sqlite3_stmt *identityScratchStmt = nullptr;
    sqlite3_stmt *replaceCanonCopyStmt = nullptr;
    sqlite3_stmt *replaceScratchCopyStmt = nullptr;
    sqlite3_stmt *checkDupMessageHash = nullptr;
    sqlite3_stmt *checkScratch = nullptr;
    sqlite3_stmt *removeScratch = nullptr;
    sqlite3_stmt *fromScratchStmt = nullptr;
    sqlite3_stmt *getHashFromRootStmt = nullptr;
    sqlite3_stmt *addRootToMappingsStmt = nullptr;
    sqlite3_stmt *getFullRootHashStmt = nullptr;
    sqlite3_stmt *getScratchCountStmt = nullptr;
    sqlite3_stmt *bucketSummaryStmt = nullptr;
    sqlite3_stmt *bucketIdsStmt = nullptr;
    sqlite3_stmt *windowSummaryStmt = nullptr;
    sqlite3_stmt *windowIdsStmt = nullptr;
    sqlite3_stmt *countCanonObjectsStmt = nullptr;
    sqlite3_stmt *windowObjectByShortIdStmt = nullptr;
    sqlite3_stmt *getObjectByShortIdStmt = nullptr;
    sqlite3_stmt *deleteCanonStmt = nullptr;
    sqlite3_stmt *unindexedObjectsStmt = nullptr;
    sqlite3_stmt *setObjectIndexStmt = nullptr;
    sqlite3_stmt *timeStateReadStmt = nullptr;
    sqlite3_stmt *timeStateWriteStmt = nullptr;
    sqlite3_stmt *restampChannelStmt = nullptr;
    sqlite3_stmt *restampScratchStmt = nullptr;
    sqlite3_stmt *restampDirectStmt = nullptr;
    sqlite3_stmt *updateChannelTimeStmt = nullptr;
    sqlite3_stmt *updateScratchTimeStmt = nullptr;
    sqlite3_stmt *updateDirectTimeStmt = nullptr;
    sqlite3_stmt *canonTimeRowsStmt = nullptr;
    sqlite3_stmt *maintenanceTimeRowsStmt = nullptr;
    sqlite3_stmt *canonObjectRowsStmt = nullptr;
    sqlite3_stmt *canonStateByHashStmt = nullptr;
    sqlite3_stmt *cipherForHashStmt = nullptr;
    sqlite3_stmt *authStatsStmt = nullptr;
    sqlite3_stmt *scratchTimeRowsStmt = nullptr;
    sqlite3_stmt *deleteCanonRowidStmt = nullptr;
    sqlite3_stmt *deleteScratchRowidStmt = nullptr;
    sqlite3_stmt *settledInsertStmt = nullptr;
    sqlite3_stmt *settledDeleteKeyStmt = nullptr;
    sqlite3_stmt *settledDeleteRowidStmt = nullptr;
    sqlite3_stmt *settledLoadStmt = nullptr;
    sqlite3_stmt *holesInsertStmt = nullptr;
    sqlite3_stmt *holesDeleteStmt = nullptr;
    sqlite3_stmt *holesDeleteRowidStmt = nullptr;
    sqlite3_stmt *holesLoadStmt = nullptr;
    sqlite3_stmt *holeSourcesDeleteStmt = nullptr;
    sqlite3_stmt *holeSourceInsertStmt = nullptr;
    sqlite3_stmt *holeSourcesLoadStmt = nullptr;

    uint32_t bootId = 0;
    uint32_t bootEpoch = 0;
    uint32_t prevBootId = 0;
    uint32_t prevLastUptime = 0;
    uint32_t prevLastEpoch = 0;
    uint32_t lastSeenUptime = 0;
    uint32_t lastSeenEpoch = 0;
    std::string osBoot;     // this OS boot's kernel boot id
    std::string prevOsBoot; // the one time_state last recorded

    enum class MaintenancePhase { Idle, Time, Cap };
    MaintenancePhase maintenancePhase_ = MaintenancePhase::Idle;
    sqlite3_int64 maintenanceCursor_ = 0;
    // The cap sweep sorts one candidate list, then deletes a bounded batch per tick from its cursor.
    struct CapCandidate {
        sqlite3_int64 rowid;
        uint8_t hash[SFPP_HASH_SIZE];
        pinsketch::Element id;
        uint64_t checksum;
        RowTime time;
        uint32_t age;
        bool dateless;
    };
    std::vector<CapCandidate> capCandidates_;
    size_t capCursor_ = 0;
    size_t capExcess_ = 0;
};

#endif
