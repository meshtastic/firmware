// Event mode turned on by the factory profile in a stock image, instead of a USERPREFS_EVENT_MODE build.
//
// What is under test: eventMode::active(), eventMode::hopLimit(), eventMode::relayHopLimit() and
// eventMode::firmwareEdition() in src/mesh/EventMode.cpp, which decide event mode once per boot from the
// build and from the image's factory profile (factoryProfileEventMode() in src/mesh/FactoryProfile.cpp);
// the consumers that used to be #if USERPREFS_EVENT_MODE and now ask at runtime:
// Default::getConfiguredOrDefaultHopLimit() and Default::congestionScalingCoefficient() (src/mesh/Default.h),
// RoutingModule::getHopLimitForResponse() (src/modules/RoutingModule.cpp); and NodeDB::loadFromDisk()'s
// event storage (src/mesh/NodeDB.cpp): selectRadioProfileStorage(), seeding /prefs/event-config.proto from
// the normal config, the router-role clamp, myNodeInfo.firmware_edition, deleting the event files when
// the image has no event profile, and notifyEventStorageFull(). The image's slot is pointed at a test buffer with
// factoryProfileUseSlotForTest(), and each "boot" forgets the decision with eventMode::resetForTest().
//
// Why: an event edition is now a stock release plus a profile. It must behave exactly like that event's
// dedicated build: event mode on from the next boot after a plain OTA (no factory reset), the radio's own
// config and channels left untouched in their normal files, and flashing an image without the profile
// handing them back. Event mode exists to moderate a crowded mesh, so it belongs to the image: nothing the
// event goer changes at runtime (config, hop limit, role) can turn it off or loosen its limits.
//
// Regressions guarded:
// - a stock image, a profile without event_mode, or a rejected profile turning event mode on
// - the profile's hop limit or edition being ignored, or a relay cap that isn't one below the hop limit
// - event mode being re-decided after boot, so a later config change or slot read could switch it off
// - the hop-limit clamp, the busier-mesh throttling or the response hop cap not following event mode
// - an event profile writing into /prefs/config.proto or /prefs/channels.proto, or not taking the event's
//   LoRa settings and channels on a plain reboot
// - a ROUTER role carried over from the normal config, or set later, surviving an event boot
// - an admin ROUTER role request in event mode installing router defaults before it is set to CLIENT
// - the event files surviving a boot without the profile, or the normal config not coming back
// - the first event boot giving a device that keeps its own role the owner defaults of the profile's role: a
//   TRACKER profile left an existing CLIENT unmessagable, and saved that into the devicestate a stock image reads
// - event mode on a nearly full filesystem dropping every config and channel save with only the log saying so, or
//   the app being warned when nothing is dropped

#include "MeshTypes.h" // Include BEFORE TestUtil.h
#include "TestUtil.h"
#include <unity.h>

#if defined(ARCH_PORTDUINO)
#define EMP_TEST_ENTRY extern "C"
#else
#define EMP_TEST_ENTRY
#endif

#include "FSCommon.h" // defines FSCom; must precede the feature guard below

// An event build already has event mode compiled in, so there is nothing for a profile to turn on.
#if defined(FSCom) && !USERPREFS_EVENT_MODE

#include "configuration.h"
#include "mesh/Default.h"
#include "mesh/EventMode.h"
#include "mesh/FactoryProfile.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "modules/RoutingModule.h"
#include "support/AdminModuleTestShim.h"
#include <ErriezCRC32.h>
#include <pb_encode.h>
#include <string.h>
#include <vector>

// Friend seam declared in NodeDB.h. The space check reads the host's disk, which a test can't fill, so set its answer.
class NodeDBTestShim : public NodeDB
{
  public:
    static void setEventStorageUnavailable(NodeDB *db, bool unavailable) { db->eventProfileStorageUnavailable = unavailable; }
};

namespace
{

class CapturingMeshService : public MeshService
{
  public:
    void sendClientNotification(meshtastic_ClientNotification *n) override
    {
        notifications.push_back(*n);
        releaseClientNotificationToPool(n);
    }
    std::vector<meshtastic_ClientNotification> notifications;
};

uint8_t slot[FACTORY_PROFILE_SLOT_SIZE];

void putLe16(uint8_t *p, uint16_t v)
{
    p[0] = v & 0xff;
    p[1] = v >> 8;
}

void putLe32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (v >> (8 * i)) & 0xff;
}

void buildSlot(const meshtastic_FactoryProfile &p)
{
    memset(slot, 0, sizeof(slot));
    pb_ostream_t os = pb_ostream_from_buffer(slot + FACTORY_PROFILE_HEADER_SIZE, FACTORY_PROFILE_PAYLOAD_MAX);
    TEST_ASSERT_TRUE(pb_encode(&os, &meshtastic_FactoryProfile_msg, &p));
    memcpy(slot, "MeshFactoryProf", 16);
    putLe16(slot + 16, FACTORY_PROFILE_HEADER_VERSION);
    putLe16(slot + 18, FACTORY_PROFILE_HEADER_SIZE);
    putLe32(slot + 20, os.bytes_written);
    putLe32(slot + 24, crc32Buffer(slot + FACTORY_PROFILE_HEADER_SIZE, os.bytes_written));
}

meshtastic_FactoryProfile usProfile()
{
    meshtastic_FactoryProfile p = meshtastic_FactoryProfile_init_zero;
    p.version = FACTORY_PROFILE_FORMAT_VERSION;
    strcpy(p.name, "Hamvention");
    p.has_config = true;
    p.config.has_lora = true;
    p.config.lora.has_region = true;
    p.config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    p.config.lora.has_modem_preset = true;
    p.config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    p.config.lora.has_hop_limit = true;
    p.config.lora.hop_limit = 3;
    return p;
}

meshtastic_FactoryProfile eventProfile()
{
    auto p = usProfile();
    p.channels_count = 1;
    strcpy(p.channels[0].name, "Hamvention");
    p.channels[0].psk.size = 32;
    memset(p.channels[0].psk.bytes, 0x38, 32);
    p.has_event_mode = true;
    p.event_mode.edition = meshtastic_FirmwareEdition_HAMVENTION;
    return p;
}

// Point the image at `p` (nullptr: the stock empty slot) and forget this boot's decision.
void bootImage(const meshtastic_FactoryProfile *p)
{
    if (p) {
        buildSlot(*p);
        factoryProfileUseSlotForTest(slot);
    } else {
        factoryProfileUseSlotForTest(nullptr);
    }
    eventMode::resetForTest();
}

void rebootNodeDB(const meshtastic_FactoryProfile *p)
{
    bootImage(p);
    nodeDatabase.version = 0;
    nodeDatabase.nodes.clear();
    NodeDB *rebooted = new NodeDB();
    delete nodeDB;
    nodeDB = rebooted;
}

bool readFileBytes(const char *path, std::vector<uint8_t> &out)
{
    out.clear();
    File f = FSCom.open(path, FILE_O_READ);
    if (!f)
        return false;
    uint8_t buf[512];
    size_t n;
    while ((n = f.read(buf, sizeof(buf))) > 0)
        out.insert(out.end(), buf, buf + n);
    f.close();
    return true;
}

// FNV-1a content fingerprint; answers only "did this file change?". 0 == missing file.
uint64_t fileFingerprint(const char *path)
{
    std::vector<uint8_t> bytes;
    if (!readFileBytes(path, bytes))
        return 0;
    uint64_t h = 1469598103934665603ULL;
    for (uint8_t b : bytes) {
        h ^= b;
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t standardConfigPrint = 0;
uint64_t standardChannelsPrint = 0;

} // namespace

// ---- the boot decision ----

void test_stock_image_is_not_event_mode()
{
    bootImage(nullptr);
    TEST_ASSERT_FALSE(eventMode::active());
    TEST_ASSERT_EQUAL(meshtastic_FirmwareEdition_VANILLA, eventMode::firmwareEdition());
}

void test_profile_without_event_mode_is_not_event_mode()
{
    auto p = usProfile();
    bootImage(&p);
    TEST_ASSERT_FALSE(eventMode::active());
    TEST_ASSERT_EQUAL(meshtastic_FirmwareEdition_VANILLA, eventMode::firmwareEdition());
}

void test_event_profile_turns_on_event_mode()
{
    auto p = eventProfile();
    bootImage(&p);
    TEST_ASSERT_TRUE(eventMode::active());
    TEST_ASSERT_EQUAL(meshtastic_FirmwareEdition_HAMVENTION, eventMode::firmwareEdition());
    // No hop limit in the profile: the same default an event build gets without USERPREFS_EVENT_MODE_HOP_LIMIT
    TEST_ASSERT_EQUAL_UINT8(HOP_RELIABLE, eventMode::hopLimit());
    TEST_ASSERT_EQUAL_UINT8(HOP_RELIABLE - 1, eventMode::relayHopLimit());
}

void test_event_profile_hop_limit()
{
    auto p = eventProfile();
    p.event_mode.has_hop_limit = true;
    p.event_mode.hop_limit = 5;
    bootImage(&p);
    TEST_ASSERT_EQUAL_UINT8(5, eventMode::hopLimit());
    TEST_ASSERT_EQUAL_UINT8(4, eventMode::relayHopLimit());

    // An explicit 0 is a hop limit, not "absent"; the relay cap can't go below it
    p.event_mode.hop_limit = 0;
    bootImage(&p);
    TEST_ASSERT_EQUAL_UINT8(0, eventMode::hopLimit());
    TEST_ASSERT_EQUAL_UINT8(0, eventMode::relayHopLimit());
}

void test_rejected_event_profile_leaves_event_mode_off()
{
    auto p = eventProfile();
    p.event_mode.edition = meshtastic_FirmwareEdition_VANILLA;
    bootImage(&p);
    TEST_ASSERT_FALSE(eventMode::active());
    TEST_ASSERT_EQUAL(meshtastic_FirmwareEdition_VANILLA, eventMode::firmwareEdition());

    p = eventProfile();
    p.config.has_device = true; // any rejection elsewhere in the profile counts too
    p.config.device.has_role = true;
    p.config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    bootImage(&p);
    TEST_ASSERT_FALSE(eventMode::active());
}

void test_event_mode_is_fixed_for_the_boot()
{
    auto p = eventProfile();
    bootImage(&p);
    TEST_ASSERT_TRUE(eventMode::active());

    // Nothing after the first decision moves it: not the slot, not the user's config
    factoryProfileUseSlotForTest(nullptr);
    config.lora.hop_limit = HOP_MAX;
    TEST_ASSERT_TRUE(eventMode::active());
    TEST_ASSERT_EQUAL_UINT8(HOP_RELIABLE, eventMode::hopLimit());
    TEST_ASSERT_EQUAL(meshtastic_FirmwareEdition_HAMVENTION, eventMode::firmwareEdition());

    eventMode::resetForTest(); // the next boot, now without the profile
    TEST_ASSERT_FALSE(eventMode::active());
}

// ---- runtime consumers ----

void test_hop_limit_clamp_follows_event_mode()
{
    config.lora.hop_limit = HOP_MAX;
    bootImage(nullptr);
    TEST_ASSERT_EQUAL_UINT8(HOP_MAX, Default::getConfiguredOrDefaultHopLimit(config.lora.hop_limit));

    auto p = eventProfile();
    p.event_mode.has_hop_limit = true;
    p.event_mode.hop_limit = 2;
    bootImage(&p);
    TEST_ASSERT_EQUAL_UINT8(2, Default::getConfiguredOrDefaultHopLimit(config.lora.hop_limit));
}

void test_congestion_scaling_follows_event_mode()
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    config.lora.use_preset = false;
    config.lora.spread_factor = 9;
    config.lora.bandwidth = 250;

    // Worked by hand as in test_default: 10 nodes over 40 at SF9/250 kHz
    bootImage(nullptr);
    TEST_ASSERT_UINT32_WITHIN(1, 72288U, Default::getConfiguredOrDefaultMsScaled(0, 60, 50));
    auto p = eventProfile();
    bootImage(&p);
    TEST_ASSERT_UINT32_WITHIN(1, 109152U, Default::getConfiguredOrDefaultMsScaled(0, 60, 50));
}

void test_response_hops_follow_event_mode()
{
    config.lora.hop_limit = HOP_MAX;
    meshtastic_MeshPacket request = meshtastic_MeshPacket_init_zero;
    request.hop_start = HOP_MAX;
    request.hop_limit = HOP_MAX - 4; // four hops used
    RoutingModule module;

    bootImage(nullptr);
    TEST_ASSERT_EQUAL_UINT8(6, module.getHopLimitForResponse(request));

    auto p = eventProfile();
    p.event_mode.has_hop_limit = true;
    p.event_mode.hop_limit = 2;
    bootImage(&p);
    TEST_ASSERT_EQUAL_UINT8(2, module.getHopLimitForResponse(request));
}

// ---- NodeDB boots: stock, event profile after a plain OTA, then stock again (state carries over) ----

void test_stock_boot_saves_the_users_own_radio_profile()
{
    rebootNodeDB(nullptr);
    TEST_ASSERT_FALSE(eventMode::active());
    TEST_ASSERT_EQUAL_STRING(STANDARD_CONFIG_FILE_NAME, configFileName);

    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST;
    config.display.screen_on_secs = 123;
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    strcpy(channelFile.channels[0].settings.name, "Home");
    TEST_ASSERT_TRUE(nodeDB->saveToDisk(SEGMENT_CONFIG | SEGMENT_CHANNELS));

    standardConfigPrint = fileFingerprint(STANDARD_CONFIG_FILE_NAME);
    standardChannelsPrint = fileFingerprint(STANDARD_CHANNEL_FILE_NAME);
    TEST_ASSERT_NOT_EQUAL(0, standardConfigPrint);
    TEST_ASSERT_NOT_EQUAL(0, standardChannelsPrint);
    TEST_ASSERT_FALSE(FSCom.exists(EVENT_CONFIG_FILE_NAME));
}

void test_event_profile_applies_on_a_plain_reboot()
{
    auto p = eventProfile();
    rebootNodeDB(&p);

    TEST_ASSERT_TRUE(eventMode::active());
    TEST_ASSERT_EQUAL_STRING(EVENT_CONFIG_FILE_NAME, configFileName);
    TEST_ASSERT_EQUAL(meshtastic_FirmwareEdition_HAMVENTION, myNodeInfo.firmware_edition);
    TEST_ASSERT_TRUE(FSCom.exists(EVENT_CONFIG_FILE_NAME));

    // The event's LoRa and channels, the user's other settings, and the normal files untouched
    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, config.lora.modem_preset);
    TEST_ASSERT_EQUAL_STRING("Hamvention", channelFile.channels[0].settings.name);
    TEST_ASSERT_EQUAL_UINT32(123, config.display.screen_on_secs);
    TEST_ASSERT_EQUAL_UINT64(standardConfigPrint, fileFingerprint(STANDARD_CONFIG_FILE_NAME));
    TEST_ASSERT_EQUAL_UINT64(standardChannelsPrint, fileFingerprint(STANDARD_CHANNEL_FILE_NAME));

    // The ROUTER role carried over from the normal config does not survive event mode
    TEST_ASSERT_EQUAL(meshtastic_Config_DeviceConfig_Role_CLIENT, config.device.role);
}

void test_event_goer_changes_cannot_turn_event_mode_off()
{
    auto p = eventProfile();
    config.lora.hop_limit = HOP_MAX;
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    TEST_ASSERT_TRUE(nodeDB->saveToDisk(SEGMENT_CONFIG));
    TEST_ASSERT_EQUAL_UINT64(standardConfigPrint, fileFingerprint(STANDARD_CONFIG_FILE_NAME));

    rebootNodeDB(&p);
    TEST_ASSERT_TRUE(eventMode::active());
    TEST_ASSERT_EQUAL(meshtastic_Config_DeviceConfig_Role_CLIENT, config.device.role);
    TEST_ASSERT_EQUAL_UINT8(HOP_RELIABLE, Default::getConfiguredOrDefaultHopLimit(config.lora.hop_limit));
}

void test_event_router_role_from_admin_installs_no_router_defaults()
{
    // Still on the event boot from the previous step. A client asking for ROUTER is set to CLIENT, and must not pick up
    // router defaults on the way (they make the owner unmessagable and cut rebroadcast to core portnums).
    TEST_ASSERT_TRUE(eventMode::active());
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
    owner.has_is_unmessagable = false;
    owner.is_unmessagable = false;

    AdminModuleTestShim admin;
    admin.deferSaves();
    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_device_tag;
    c.payload_variant.device = config.device;
    c.payload_variant.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    admin.handleSetConfig(c, false);
    admin.drainReply();

    TEST_ASSERT_EQUAL(meshtastic_Config_DeviceConfig_Role_CLIENT, config.device.role);
    TEST_ASSERT_FALSE(owner.is_unmessagable);
    TEST_ASSERT_EQUAL(meshtastic_Config_DeviceConfig_RebroadcastMode_ALL, config.device.rebroadcast_mode);
}

void test_stock_image_hands_back_the_users_radio_profile()
{
    rebootNodeDB(nullptr);

    TEST_ASSERT_FALSE(eventMode::active());
    TEST_ASSERT_EQUAL_STRING(STANDARD_CONFIG_FILE_NAME, configFileName);
    TEST_ASSERT_EQUAL(meshtastic_FirmwareEdition_VANILLA, myNodeInfo.firmware_edition);
    TEST_ASSERT_FALSE(FSCom.exists(EVENT_CONFIG_FILE_NAME));
    TEST_ASSERT_FALSE(FSCom.exists(EVENT_CHANNEL_FILE_NAME));

    TEST_ASSERT_EQUAL(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST, config.lora.modem_preset);
    TEST_ASSERT_EQUAL_STRING("Home", channelFile.channels[0].settings.name);
    TEST_ASSERT_EQUAL(meshtastic_Config_DeviceConfig_Role_ROUTER, config.device.role);
    TEST_ASSERT_EQUAL_UINT32(123, config.display.screen_on_secs);
}

void test_event_profile_role_leaves_the_owner_messagable()
{
    // Back on the stock image from the previous step (no event files), as a CLIENT nobody marked unmessagable
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    owner.has_is_unmessagable = false;
    owner.is_unmessagable = false;
    TEST_ASSERT_TRUE(nodeDB->saveToDisk(SEGMENT_CONFIG | SEGMENT_DEVICESTATE));

    // A TRACKER role would make a new device unmessagable. This one keeps its own role, so it keeps its owner too.
    auto p = eventProfile();
    p.config.has_device = true;
    p.config.device.has_role = true;
    p.config.device.role = meshtastic_Config_DeviceConfig_Role_TRACKER;
    rebootNodeDB(&p);
    TEST_ASSERT_TRUE(eventMode::active());
    TEST_ASSERT_EQUAL(meshtastic_Config_DeviceConfig_Role_CLIENT, config.device.role);
    TEST_ASSERT_FALSE(owner.is_unmessagable);

    // The event boot saved devicestate (its edition changed), so a leaked flag would outlive the event
    rebootNodeDB(nullptr);
    TEST_ASSERT_FALSE(eventMode::active());
    TEST_ASSERT_FALSE(owner.is_unmessagable);
    TEST_ASSERT_FALSE(FSCom.exists(EVENT_CONFIG_FILE_NAME));
}

void test_full_event_storage_warns_the_app()
{
    auto p = eventProfile();
    rebootNodeDB(&p);
    CapturingMeshService app;
    service = &app;

    TEST_ASSERT_FALSE(nodeDB->notifyEventStorageFull()); // this boot had room
    TEST_ASSERT_EQUAL_size_t(0, app.notifications.size());

    NodeDBTestShim::setEventStorageUnavailable(nodeDB, true);
    TEST_ASSERT_TRUE(nodeDB->notifyEventStorageFull());
    TEST_ASSERT_EQUAL_size_t(1, app.notifications.size());
    TEST_ASSERT_EQUAL(meshtastic_LogRecord_Level_WARNING, app.notifications[0].level);
    TEST_ASSERT_NOT_NULL(strstr(app.notifications[0].message, "lost at the next reboot"));

    // What it says is true: the save reports success, but neither event file changes
    const uint64_t eventConfigPrint = fileFingerprint(EVENT_CONFIG_FILE_NAME);
    const uint64_t eventChannelsPrint = fileFingerprint(EVENT_CHANNEL_FILE_NAME);
    TEST_ASSERT_NOT_EQUAL(0, eventConfigPrint);
    TEST_ASSERT_NOT_EQUAL(0, eventChannelsPrint);
    config.display.screen_on_secs = 77;
    strcpy(channelFile.channels[0].settings.name, "Changed");
    TEST_ASSERT_TRUE(nodeDB->saveToDisk(SEGMENT_CONFIG | SEGMENT_CHANNELS));
    TEST_ASSERT_EQUAL_UINT64(eventConfigPrint, fileFingerprint(EVENT_CONFIG_FILE_NAME));
    TEST_ASSERT_EQUAL_UINT64(eventChannelsPrint, fileFingerprint(EVENT_CHANNEL_FILE_NAME));

    // A stock image saves its own files whatever the event check said
    rebootNodeDB(nullptr);
    NodeDBTestShim::setEventStorageUnavailable(nodeDB, true);
    TEST_ASSERT_FALSE(nodeDB->notifyEventStorageFull());
    TEST_ASSERT_EQUAL_size_t(1, app.notifications.size());
}

void setUp(void) {}

void tearDown(void)
{
    service = nullptr;
}

EMP_TEST_ENTRY void setup()
{
    initializeTestEnvironment();
    bootImage(nullptr);
    nodeDB = new NodeDB(); // first boot on the pristine per-suite sandbox

    UNITY_BEGIN();
    RUN_TEST(test_stock_image_is_not_event_mode);
    RUN_TEST(test_profile_without_event_mode_is_not_event_mode);
    RUN_TEST(test_event_profile_turns_on_event_mode);
    RUN_TEST(test_event_profile_hop_limit);
    RUN_TEST(test_rejected_event_profile_leaves_event_mode_off);
    RUN_TEST(test_event_mode_is_fixed_for_the_boot);
    RUN_TEST(test_hop_limit_clamp_follows_event_mode);
    RUN_TEST(test_congestion_scaling_follows_event_mode);
    RUN_TEST(test_response_hops_follow_event_mode);
    // A ladder: each boot reads what the previous one left on disk
    RUN_TEST(test_stock_boot_saves_the_users_own_radio_profile);
    RUN_TEST(test_event_profile_applies_on_a_plain_reboot);
    RUN_TEST(test_event_goer_changes_cannot_turn_event_mode_off);
    RUN_TEST(test_event_router_role_from_admin_installs_no_router_defaults);
    RUN_TEST(test_stock_image_hands_back_the_users_radio_profile);
    RUN_TEST(test_event_profile_role_leaves_the_owner_messagable);
    RUN_TEST(test_full_event_storage_warns_the_app);
    exit(UNITY_END());
}

EMP_TEST_ENTRY void loop() {}

#else

void setUp(void) {}
void tearDown(void) {}

EMP_TEST_ENTRY void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    exit(UNITY_END());
}

EMP_TEST_ENTRY void loop() {}

#endif
