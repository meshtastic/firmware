// NodeDB::NodeDB() and installDefaultConfig() in src/mesh/NodeDB.cpp: USERPREFS_FIXED_GPS is a default,
// so a fresh node should persist it even on platforms without an ESP32 reboot counter. Checking only RAM
// misses a lost satellite write. Reapplying the default on every boot would undo an app edit or removal.
// Without the position store there is no way to tell a missing row from an app override after reboot.
#include "MeshTypes.h" // Before TestUtil.h
#include "TestUtil.h"
#include "mesh/NodeDB.h"
#include <unity.h>

#if defined(ARCH_PORTDUINO)
#define FG_TEST_ENTRY extern "C"
#else
#define FG_TEST_ENTRY
#endif

#if defined(USERPREFS_FIXED_GPS) && defined(USERPREFS_FIXED_GPS_LAT) && defined(USERPREFS_FIXED_GPS_LON) &&                      \
    !MESHTASTIC_EXCLUDE_POSITIONDB
#define TEST_COMPILED_POSITION 1
#else
#define TEST_COMPILED_POSITION 0
#endif

void setUp(void) {}
void tearDown(void) {}

namespace
{
void reboot_node_db()
{
    localPosition = meshtastic_Position_init_default;
    NodeDB *previous = nodeDB;
    nodeDB = nullptr;
    nodeDB = new NodeDB();
    delete previous;
}

void assertSavedFlag(bool expected)
{
    meshtastic_LocalConfig saved = meshtastic_LocalConfig_init_zero;
    TEST_ASSERT_EQUAL(LoadFileResult::LOAD_SUCCESS, nodeDB->loadProto(configFileName, meshtastic_LocalConfig_size, sizeof(saved),
                                                                      &meshtastic_LocalConfig_msg, &saved));
    TEST_ASSERT_EQUAL(expected, saved.position.fixed_position);
}

void assertNoLocalPosition()
{
    TEST_ASSERT_FALSE(nodeDB->hasLocalPositionSinceBoot());
    TEST_ASSERT_EQUAL_INT32(0, localPosition.latitude_i);
    TEST_ASSERT_EQUAL_INT32(0, localPosition.longitude_i);
}

#if TEST_COMPILED_POSITION
void test_first_boot_persists_compiled_position()
{
    constexpr int32_t lat = (int32_t)(USERPREFS_FIXED_GPS_LAT * 1e7);
    constexpr int32_t lon = (int32_t)(USERPREFS_FIXED_GPS_LON * 1e7);
    TEST_ASSERT_TRUE(config.position.fixed_position);
    TEST_ASSERT_TRUE(nodeDB->hasLocalPositionSinceBoot());
    TEST_ASSERT_EQUAL_INT32(lat, localPosition.latitude_i);
    TEST_ASSERT_EQUAL_INT32(lon, localPosition.longitude_i);
#ifdef USERPREFS_FIXED_GPS_ALT
    TEST_ASSERT_EQUAL_INT32(USERPREFS_FIXED_GPS_ALT, localPosition.altitude);
#endif
    TEST_ASSERT_EQUAL(meshtastic_Position_LocSource_LOC_MANUAL, localPosition.location_source);
    assertSavedFlag(true);

    // A second boot could just seed again. Inspect the serialized row before rebooting.
    meshtastic_NodeDatabase saved;
    TEST_ASSERT_EQUAL(LoadFileResult::LOAD_SUCCESS, nodeDB->loadProto(nodeDatabaseFileName, nodeDB->getMaxNodesAllocatedSize(),
                                                                      sizeof(saved), &meshtastic_NodeDatabase_msg, &saved));
    bool found = false;
    for (const auto &entry : saved.positions) {
        if (entry.num == nodeDB->getNodeNum() && entry.has_position) {
            found = true;
            TEST_ASSERT_EQUAL_INT32(lat, entry.position.latitude_i);
            TEST_ASSERT_EQUAL_INT32(lon, entry.position.longitude_i);
        }
    }
    TEST_ASSERT_TRUE(found);
    reboot_node_db();
    TEST_ASSERT_EQUAL_INT32(lat, localPosition.latitude_i);
    TEST_ASSERT_EQUAL_INT32(lon, localPosition.longitude_i);
}
#else
void test_first_boot_leaves_position_unset()
{
    TEST_ASSERT_FALSE(config.position.fixed_position);
    assertNoLocalPosition();
}
#endif

void test_reboot_does_not_replace_app_position()
{
    meshtastic_Position position = meshtastic_Position_init_default;
    position.has_latitude_i = position.has_longitude_i = true;
    position.latitude_i = 471234567;
    position.longitude_i = 84567890;
    position.location_source = meshtastic_Position_LocSource_LOC_MANUAL;
    nodeDB->updatePosition(nodeDB->getNodeNum(), position, RX_SRC_LOCAL);
    nodeDB->setLocalPosition(position);
    config.position.fixed_position = true;
    TEST_ASSERT_TRUE(nodeDB->saveToDisk(SEGMENT_NODEDATABASE | SEGMENT_CONFIG));
    reboot_node_db();
    TEST_ASSERT_TRUE(config.position.fixed_position);
#if MESHTASTIC_EXCLUDE_POSITIONDB
    assertNoLocalPosition();
#else
    TEST_ASSERT_EQUAL_INT32(position.latitude_i, localPosition.latitude_i);
    TEST_ASSERT_EQUAL_INT32(position.longitude_i, localPosition.longitude_i);
#endif
}

void test_app_removal_survives_reboot()
{
    nodeDB->clearLocalPosition();
    config.position.fixed_position = false;
    TEST_ASSERT_TRUE(nodeDB->saveToDisk(SEGMENT_NODEDATABASE | SEGMENT_CONFIG));
    reboot_node_db();
    TEST_ASSERT_FALSE(config.position.fixed_position);
    assertNoLocalPosition();
    assertSavedFlag(false);
}
} // namespace

FG_TEST_ENTRY void setup()
{
    initializeTestEnvironment();
    nodeDB = new NodeDB();
    UNITY_BEGIN();
#if TEST_COMPILED_POSITION
    RUN_TEST(test_first_boot_persists_compiled_position);
#else
    RUN_TEST(test_first_boot_leaves_position_unset);
#endif
    RUN_TEST(test_reboot_does_not_replace_app_position);
    RUN_TEST(test_app_removal_survives_reboot);
    exit(UNITY_END());
}

FG_TEST_ENTRY void loop() {}
