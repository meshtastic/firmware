// Regression: a successfully decoded backup may omit optional requested sections.
// Run on the native Portduino test sandbox; no hardware access.
#include "MeshTypes.h"
#include "TestUtil.h"
#include <unity.h>
#include "FSCommon.h"

#if defined(ARCH_PORTDUINO) && defined(FSCom)
#include "mesh/NodeDB.h"
#include <vector>

namespace
{
constexpr auto flashBackup = meshtastic_AdminMessage_BackupLocation_FLASH;

bool readBytes(const char *path, std::vector<uint8_t> &out)
{
    out.clear();
    File file = FSCom.open(path, FILE_O_READ);
    if (!file)
        return false;
    uint8_t buffer[128];
    size_t count;
    while ((count = file.read(buffer, sizeof(buffer))) > 0)
        out.insert(out.end(), buffer, buffer + count);
    file.close();
    return true;
}

void writeBytes(const char *path, const std::vector<uint8_t> &bytes)
{
    FSCom.remove(path);
    File file = FSCom.open(path, FILE_O_WRITE);
    TEST_ASSERT_TRUE(file);
    TEST_ASSERT_EQUAL_size_t(bytes.size(), file.write(bytes.data(), bytes.size()));
    file.close();
}

struct Baseline {
    meshtastic_LocalConfig cfg;
    meshtastic_LocalModuleConfig modules;
    std::vector<uint8_t> configBytes, moduleBytes;
};

Baseline capture()
{
    Baseline before{config, moduleConfig, {}, {}};
    TEST_ASSERT_TRUE(readBytes(configFileName, before.configBytes));
    TEST_ASSERT_TRUE(readBytes(moduleConfigFileName, before.moduleBytes));
    return before;
}

void restoreBaseline(const Baseline &before)
{
    config = before.cfg;
    moduleConfig = before.modules;
    nodeDB->refreshCommittedLoraSlot();
    writeBytes(configFileName, before.configBytes);
    writeBytes(moduleConfigFileName, before.moduleBytes);
}

void writeConfigOnlyBackup()
{
    // Ensure the native sandbox backup directory exists; then create a legal partial protobuf.
    TEST_ASSERT_TRUE(nodeDB->backupPreferences(flashBackup));
    meshtastic_BackupPreferences backup = meshtastic_BackupPreferences_init_zero;
    backup.version = DEVICESTATE_CUR_VER;
    backup.has_config = true;
    backup.config = config;
    backup.config.display.screen_on_secs = config.display.screen_on_secs + 1;
    TEST_ASSERT_TRUE(nodeDB->saveProto(backupFileName, meshtastic_BackupPreferences_size,
                                    &meshtastic_BackupPreferences_msg, &backup));
}

void assertRejectedWithoutChanges(int mask)
{
    auto before = capture();
    writeConfigOnlyBackup();
    const bool restored = nodeDB->restorePreferences(flashBackup, mask);
    std::vector<uint8_t> configAfter, moduleAfter;
    const bool read = readBytes(configFileName, configAfter) && readBytes(moduleConfigFileName, moduleAfter);
    const bool ramUnchanged = config.display.screen_on_secs == before.cfg.display.screen_on_secs &&
                              moduleConfig.version == before.modules.version &&
                              moduleConfig.telemetry.device_update_interval == before.modules.telemetry.device_update_interval;
    const bool diskUnchanged = read && configAfter == before.configBytes && moduleAfter == before.moduleBytes;
    // Restore baseline even when executing against unpatched source, before test assertions.
    restoreBaseline(before);
    TEST_ASSERT_FALSE(restored);
    TEST_ASSERT_TRUE(ramUnchanged);
    TEST_ASSERT_TRUE(diskUnchanged);
}

void missingModuleRejected()
{
    assertRejectedWithoutChanges(SEGMENT_MODULECONFIG);
}

void mixedRequestRejectedBeforeMutation()
{
    assertRejectedWithoutChanges(SEGMENT_CONFIG | SEGMENT_MODULECONFIG);
}

void unrequestedMissingSectionAllowed()
{
    auto before = capture();
    writeConfigOnlyBackup();
    const bool restored = nodeDB->restorePreferences(flashBackup, SEGMENT_CONFIG);
    std::vector<uint8_t> configAfter, moduleAfter;
    const bool read = readBytes(configFileName, configAfter) && readBytes(moduleConfigFileName, moduleAfter);
    const bool configChanged = config.display.screen_on_secs == before.cfg.display.screen_on_secs + 1 &&
                               read && configAfter != before.configBytes;
    const bool moduleUnchanged = moduleAfter == before.moduleBytes &&
                                 moduleConfig.version == before.modules.version;
    restoreBaseline(before);
    TEST_ASSERT_TRUE(restored);
    TEST_ASSERT_TRUE(configChanged);
    TEST_ASSERT_TRUE(moduleUnchanged);
}
} // namespace

void setUp() {}
void tearDown() {}

extern "C" void setup()
{
    initializeTestEnvironment();
    nodeDB = new NodeDB();
    UNITY_BEGIN();
    RUN_TEST(missingModuleRejected);
    RUN_TEST(mixedRequestRejectedBeforeMutation);
    RUN_TEST(unrequestedMissingSectionAllowed);
    exit(UNITY_END());
}
extern "C" void loop() {}
#else
void setUp() {}
void tearDown() {}
#if defined(ARCH_PORTDUINO)
extern "C"
#endif
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    exit(UNITY_END());
}
#if defined(ARCH_PORTDUINO)
extern "C"
#endif
void loop() {}
#endif
