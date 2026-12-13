// Covers SqliteDb::open()/migrate() in src/modules/Native/SqliteDb.cpp and the schema bring-up in
// MeshMapModule's constructor (src/modules/Native/MeshMapModule.cpp).
//
// Why: meshmap.db outlives the binary that created it. An upgraded daemon must carry an existing
// database forward through PRAGMA user_version without re-running earlier migrations; an older
// build must refuse a database newer than it understands rather than write rows of the wrong shape;
// a migration that fails part way must leave the previous version whole; and any database failure
// must leave the module inert instead of stopping meshtasticd (the closed #9041 called exit()).
//
// Regressions guarded: v1's CREATE TABLEs re-run on every boot, which fails with "table already
// exists" and disables the map from the first restart on; a half-applied migration that bumps or
// keeps tables without its version; an older build quietly opening a newer schema; WAL not engaged,
// which puts a rollback journal and an fsync per transaction on a Pi's SD card.
//
// rx_corrupt and rx_frame are read by a separate analysis tool built against an agreed DDL, so their columns are
// pinned by name, type, NOT NULL and order; the reader times each frame on rx_frame.airtime_ms and its own header's
// coding rate rx_frame.cr rather than on our session's. Guarded: a column renamed, retyped, reordered, dropped or
// made NOT NULL, which the reader would fail on or misread, and the time index a retention prune depends on.
//
// noise is read by the same tool, pinned the same way with the time index its prune uses.
//
// position and nodedb's position columns are read by the same tool, so they are pinned the same way, along with
// position's (nodenum, packet_id) WITHOUT ROWID key, which is what makes INSERT OR IGNORE store one row per packet
// rather than per copy. Guarded: a column the reader expects missing or reshaped, the key dropped (every copy of a
// flood becomes a row), and position_time not indexing rx_time_ms. The link table, link_dst and node.mobility /
// node.mobility_conf were reserved and never written; guarded: any of them coming back, which a reader would take
// for data that is simply absent.
#include "TestUtil.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unity.h>

#include "modules/Native/MeshMapModule.h"

#if ARCH_PORTDUINO && HAS_SQLITE3

static std::string dbPath;

static bool tableExists(sqlite3 *db, const char *name)
{
    sqlite3_stmt *stmt = nullptr;
    sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?;", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
    bool found = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return found;
}

static void removeDbFiles()
{
    for (const char *suffix : {"", "-wal", "-shm", "-journal"})
        std::remove((dbPath + suffix).c_str());
}

void setUp(void)
{
    const char *home = getenv("HOME");
    dbPath = SqliteDb::pathIn(home ? home : ".", "test_meshmap_schema.db");
    removeDbFiles();
}

void tearDown(void)
{
    removeDbFiles();
}

void test_fresh_database_reaches_current_schema(void)
{
    MeshMapModule map(dbPath);

    TEST_ASSERT_TRUE(map.isReady());
    // One v1 until MeshMap ships: a file from a pre-release build reports v2 or v3 and must be refused, not migrated.
    TEST_ASSERT_EQUAL_INT(1, MeshMapModule::schemaVersion());
    TEST_ASSERT_EQUAL_INT(MeshMapModule::schemaVersion(), map.database().userVersion());
    for (const char *table :
         {"rx_frame", "node", "remote_report", "position", "route_hop", "session", "nodedb", "rx_corrupt", "noise"})
        TEST_ASSERT_TRUE_MESSAGE(tableExists(map.database().handle(), table), table);
}

// The second construction is the boot after an upgrade with nothing new to apply: it must not
// re-run v1, and the rows from the previous run must still be there.
void test_reopen_keeps_schema_and_rows(void)
{
    {
        MeshMapModule first(dbPath);
        TEST_ASSERT_TRUE(first.isReady());
        TEST_ASSERT_TRUE(first.database().exec("INSERT INTO node(nodenum, first_heard, last_heard) VALUES(4294967295, 1, 2);"));
    }

    MeshMapModule second(dbPath);
    TEST_ASSERT_TRUE(second.isReady());
    TEST_ASSERT_EQUAL_INT(MeshMapModule::schemaVersion(), second.database().userVersion());

    sqlite3_stmt *stmt = nullptr;
    sqlite3_prepare_v2(second.database().handle(), "SELECT nodenum FROM node;", -1, &stmt, nullptr);
    TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(stmt));
    // 0xffffffff must come back unsigned: INTEGER holds it as int64, not a wrapped int32.
    TEST_ASSERT_EQUAL_INT64(4294967295LL, sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
}

void test_newer_schema_is_refused_and_left_untouched(void)
{
    const int future = MeshMapModule::schemaVersion() + 1;
    {
        SqliteDb raw;
        TEST_ASSERT_TRUE(raw.open(dbPath));
        TEST_ASSERT_TRUE(raw.exec(("PRAGMA user_version=" + std::to_string(future) + ";").c_str()));
    }

    MeshMapModule map(dbPath);
    TEST_ASSERT_FALSE(map.isReady());

    SqliteDb raw;
    TEST_ASSERT_TRUE(raw.open(dbPath));
    TEST_ASSERT_EQUAL_INT(future, raw.userVersion());
    TEST_ASSERT_FALSE(tableExists(raw.handle(), "rx_frame"));
}

// Step two fails after creating a table, so both its DDL and its version bump must roll back.
void test_failed_migration_rolls_back_to_previous_version(void)
{
    static const char *const steps[] = {
        "CREATE TABLE a(x);",
        "CREATE TABLE b(x); THIS IS NOT SQL;",
    };

    SqliteDb db;
    TEST_ASSERT_TRUE(db.open(dbPath));
    TEST_ASSERT_FALSE(db.migrate(steps, 2));

    TEST_ASSERT_EQUAL_INT(1, db.userVersion());
    TEST_ASSERT_TRUE(tableExists(db.handle(), "a"));
    TEST_ASSERT_FALSE(tableExists(db.handle(), "b"));
}

void test_unopenable_path_leaves_module_inert(void)
{
    MeshMapModule map(SqliteDb::pathIn(dbPath + ".missing-dir", "meshmap.db"));

    TEST_ASSERT_FALSE(map.isReady());
    TEST_ASSERT_FALSE(map.database().exec("SELECT 1;"));
    TEST_ASSERT_EQUAL_INT(-1, map.database().userVersion());
}

void test_database_is_in_wal_mode(void)
{
    MeshMapModule map(dbPath);
    TEST_ASSERT_TRUE(map.isReady());

    sqlite3_stmt *stmt = nullptr;
    sqlite3_prepare_v2(map.database().handle(), "PRAGMA journal_mode;", -1, &stmt, nullptr);
    TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(stmt));
    TEST_ASSERT_EQUAL_STRING("wal", reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)));
    sqlite3_finalize(stmt);
}

// "name TYPE notnull" for each column, in order.
static std::string columns(sqlite3 *db, const char *table)
{
    sqlite3_stmt *stmt = nullptr;
    const std::string sql = std::string("PRAGMA table_info(") + table + ");";
    sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr);
    std::string out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (!out.empty())
            out += ",";
        out += std::string(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1))) + " " +
               reinterpret_cast<const char *>(sqlite3_column_text(stmt, 2)) + " " + std::to_string(sqlite3_column_int(stmt, 3));
    }
    sqlite3_finalize(stmt);
    return out;
}

void test_raw_frame_columns_match_the_reader_contract(void)
{
    MeshMapModule map(dbPath);
    TEST_ASSERT_TRUE(map.isReady());
    sqlite3 *db = map.database().handle();

    TEST_ASSERT_EQUAL_STRING("rx_time_ms INTEGER 1,size INTEGER 1,snr REAL 0,rssi INTEGER 0,airtime_ms INTEGER 0,"
                             "error INTEGER 1,header_valid INTEGER 0,raw BLOB 0,fei_hz REAL 0,"
                             "rssi_n INTEGER 0,rssi_min INTEGER 0,rssi_max INTEGER 0,rssi_mean REAL 0",
                             columns(db, "rx_corrupt").c_str());
    TEST_ASSERT_EQUAL_STRING(
        "rx_time_ms INTEGER 1,sender INTEGER 1,destination INTEGER 1,packet_id INTEGER 1,"
        "channel_hash INTEGER 0,hop_start INTEGER 0,hop_limit INTEGER 0,relay_byte INTEGER 0,"
        "next_hop_byte INTEGER 0,want_ack INTEGER 1,via_mqtt INTEGER 1,transport INTEGER 1,snr REAL 0,"
        "rssi INTEGER 0,size INTEGER 1,airtime_ms INTEGER 0,cr INTEGER 0,portnum INTEGER 0,"
        "our_action INTEGER 1,decoded INTEGER 1,payload BLOB 0,fei_hz REAL 0,rssi_n INTEGER 0,rssi_min INTEGER 0,"
        "rssi_max INTEGER 0,rssi_mean REAL 0",
        columns(db, "rx_frame").c_str());

    sqlite3_stmt *stmt = nullptr;
    sqlite3_prepare_v2(db, "SELECT name FROM pragma_index_info('rx_corrupt_time');", -1, &stmt, nullptr);
    TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(stmt));
    TEST_ASSERT_EQUAL_STRING("rx_time_ms", reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)));
    sqlite3_finalize(stmt);
}

// The comma-joined names of an index's columns, in order.
static std::string indexColumns(sqlite3 *db, const char *index)
{
    sqlite3_stmt *stmt = nullptr;
    const std::string sql = std::string("SELECT name FROM pragma_index_info('") + index + "') ORDER BY seqno;";
    sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr);
    std::string out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (!out.empty())
            out += ",";
        out += reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
    }
    sqlite3_finalize(stmt);
    return out;
}

void test_noise_columns_match_the_reader_contract(void)
{
    MeshMapModule map(dbPath);
    TEST_ASSERT_TRUE(map.isReady());
    sqlite3 *db = map.database().handle();
    TEST_ASSERT_EQUAL_STRING("t_ms INTEGER 1,n INTEGER 1,min INTEGER 1,mean REAL 1,max INTEGER 1", columns(db, "noise").c_str());
    TEST_ASSERT_EQUAL_STRING("t_ms", indexColumns(db, "noise_time").c_str());
}

void test_position_and_nodedb_columns_match_the_reader_contract(void)
{
    MeshMapModule map(dbPath);
    TEST_ASSERT_TRUE(map.isReady());
    sqlite3 *db = map.database().handle();

    TEST_ASSERT_EQUAL_STRING("nodenum INTEGER 1,packet_id INTEGER 1,rx_time_ms INTEGER 1,pos_time INTEGER 0,"
                             "latitude_i INTEGER 1,longitude_i INTEGER 1,altitude INTEGER 0,precision_bits INTEGER 0,"
                             "location_source INTEGER 0,ground_speed INTEGER 0",
                             columns(db, "position").c_str());
    // WITHOUT ROWID keyed on (nodenum, packet_id): the key is what makes INSERT OR IGNORE one row per packet.
    sqlite3_stmt *stmt = nullptr;
    sqlite3_prepare_v2(db, "SELECT sql LIKE '%WITHOUT ROWID%' FROM sqlite_master WHERE name = 'position';", -1, &stmt, nullptr);
    TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(stmt));
    TEST_ASSERT_EQUAL_INT64(1, sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
    TEST_ASSERT_EQUAL_STRING("nodenum,packet_id", indexColumns(db, "sqlite_autoindex_position_1").c_str());
    TEST_ASSERT_EQUAL_STRING("rx_time_ms", indexColumns(db, "position_time").c_str());

    const std::string nodedb = columns(db, "nodedb");
    const std::string tail = ",heard_rf INTEGER 1,latitude_i INTEGER 0,longitude_i INTEGER 0,altitude INTEGER 0,"
                             "position_time INTEGER 0,location_source INTEGER 0,precision_bits INTEGER 0";
    TEST_ASSERT_TRUE_MESSAGE(nodedb.size() > tail.size() && nodedb.compare(nodedb.size() - tail.size(), tail.size(), tail) == 0,
                             nodedb.c_str());
}

// link, link_dst and node.mobility/mobility_conf were reserved and never written; the analysis runs offline from rx_frame.
void test_unused_link_table_and_mobility_columns_are_gone(void)
{
    MeshMapModule map(dbPath);
    TEST_ASSERT_TRUE(map.isReady());
    sqlite3 *db = map.database().handle();

    TEST_ASSERT_FALSE(tableExists(db, "link"));
    TEST_ASSERT_EQUAL_STRING("", indexColumns(db, "link_dst").c_str());
    TEST_ASSERT_EQUAL_STRING("nodenum INTEGER 0,first_heard INTEGER 1,last_heard INTEGER 1,role INTEGER 0,hw_model INTEGER 0",
                             columns(db, "node").c_str());
}

// DBPath in config.yaml is a directory and may be written with or without its trailing slash.
void test_pathIn_joins_with_or_without_trailing_slash(void)
{
    TEST_ASSERT_EQUAL_STRING("/var/lib/meshtasticd/meshmap.db", SqliteDb::pathIn("/var/lib/meshtasticd/", "meshmap.db").c_str());
    TEST_ASSERT_EQUAL_STRING("/var/lib/meshtasticd/meshmap.db", SqliteDb::pathIn("/var/lib/meshtasticd", "meshmap.db").c_str());
    TEST_ASSERT_EQUAL_STRING("meshmap.db", SqliteDb::pathIn("", "meshmap.db").c_str());
}

#else

void setUp(void) {}
void tearDown(void) {}

#endif

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
#if ARCH_PORTDUINO && HAS_SQLITE3
    RUN_TEST(test_fresh_database_reaches_current_schema);
    RUN_TEST(test_reopen_keeps_schema_and_rows);
    RUN_TEST(test_newer_schema_is_refused_and_left_untouched);
    RUN_TEST(test_failed_migration_rolls_back_to_previous_version);
    RUN_TEST(test_unopenable_path_leaves_module_inert);
    RUN_TEST(test_database_is_in_wal_mode);
    RUN_TEST(test_raw_frame_columns_match_the_reader_contract);
    RUN_TEST(test_position_and_nodedb_columns_match_the_reader_contract);
    RUN_TEST(test_noise_columns_match_the_reader_contract);
    RUN_TEST(test_unused_link_table_and_mobility_columns_are_gone);
    RUN_TEST(test_pathIn_joins_with_or_without_trailing_slash);
#endif
    exit(UNITY_END());
}

void loop() {}
