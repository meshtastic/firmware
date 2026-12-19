#include "AdminModule.h"
#include "Channels.h"
#include "CryptoEngine.h"
#include "DisplayFormatters.h"
#include "HardwareRNG.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "PositionPrecision.h"
#include "PowerFSM.h"
#include "SPILock.h"
#include "UptimeClock.h"
#include "gps/RTC.h"
#include "graphics/ScreenMirror.h"
#include "input/InputBroker.h"
#include "mesh/mesh-pb-constants.h"
#include "meshUtils.h"
#include "xmodem.h"
#include <ErriezCRC32.h>
#include <FSCommon.h>
#include <Throttle.h>
#include <ctype.h>     // for better whitespace handling
#include <pb_encode.h> // protobufsEqual() reads the stream result, which pb_encode_to_bytes() hides
#if defined(ARCH_ESP32) && !MESHTASTIC_EXCLUDE_WIFI
#include "MeshtasticOTA.h"
#endif
#include "Router.h"
#include "configuration.h"
#include "main.h"
#ifdef ARCH_NRF52
#include "main.h"
#endif
#ifdef ARCH_PORTDUINO
#include "PortduinoGlue.h"
#include "unistd.h"
#endif

#include "Default.h"
#include "MeshRadio.h"
#include "MessageStore.h"
#include "RadioInterface.h"
#include "TypeConversions.h"
#include "mesh/AdminKeys.h"
#include "mesh/RadioLibInterface.h"
#ifdef MESHTASTIC_PHONEAPI_ACCESS_CONTROL
#include "mesh/PhoneAPI.h"
#endif
#ifdef MESHTASTIC_ENCRYPTED_STORAGE
#include "security/EncryptedStorage.h"
#endif
#if !MESHTASTIC_EXCLUDE_BEACON
#include "modules/MeshBeaconModule.h"
#endif

#if !MESHTASTIC_EXCLUDE_MQTT
#include "mqtt/MQTT.h"
#endif

#if !MESHTASTIC_EXCLUDE_GPS
#include "GPS.h"
#endif

#include <RNG.h>      // CryptRNG, the seeded CSPRNG used as fallback for the session passkey
#include <Throttle.h> // rollover-safe elapsed-time checks for the session passkey

#if MESHTASTIC_EXCLUDE_GPS
#include "modules/PositionModule.h"
#endif

#if !MESHTASTIC_EXCLUDE_ACCELEROMETER
#include "motion/AccelerometerThread.h"
#endif
// Unguarded: serialConfigIsValid() is needed on every platform. The class stays guarded in the header.
#include "SerialModule.h"

AdminModule *adminModule;

#ifdef PIO_UNIT_TESTING
uint32_t disableBluetoothCallCountForTest = 0;
#endif
#ifdef ARCH_STM32
// Client detach window before the DFU jump (see the enter_dfu case).
static constexpr uint32_t STM32_DFU_DETACH_DELAY_MS = 5000;
#endif

#if !(MESHTASTIC_EXCLUDE_PKI_KEYGEN || MESHTASTIC_EXCLUDE_PKI)
static bool licensedIdentityWillMigrate()
{
    if (config.security.private_key.size != 32 || config.security.public_key.size != 32)
        return true;
    if (nodeDB->checkLowEntropyPublicKey(config.security.public_key))
        return true;
    return crc32Buffer(config.security.public_key.bytes, config.security.public_key.size) != nodeDB->getNodeNum();
}
#endif

/// A special reserved string to indicate strings we can not share with external nodes.  We will use this 'reserved' word instead.
/// Also, to make setting work correctly, if someone tries to set a string to this reserved value we assume they don't really want
/// a change.
static const char *secretReserved = "sekrit";

/// If buf is the reserved secret word, replace the buffer with currentVal
static void writeSecret(char *buf, size_t bufsz, const char *currentVal)
{
    if (strcmp(buf, secretReserved) == 0) {
        strncpy(buf, currentVal, bufsz);
    }
}

// Compare two messages by their canonical encoding. Fails toward "changed": every caller uses
// equality to *skip* a reboot or a radio reload, so a comparison we can't complete must fall
// through to doing the work rather than silently suppressing it.
//
// This encodes directly instead of calling pb_encode_to_bytes(), because that helper returns 0
// both for a failed encode and for a message whose every field is at its default - and the latter
// is a legitimate comparison here (a zeroed SecurityConfig encodes to zero bytes). Reading the
// stream result tells the two apart.
// One body for every message: the largest compared is MQTTConfig, and each caller static_asserts
// its _size against this so a grown proto cannot silently turn into "changed".
static constexpr size_t PROTOBUFS_EQUAL_MAX = meshtastic_ModuleConfig_MQTTConfig_size;
static_assert(meshtastic_Config_LoRaConfig_size <= PROTOBUFS_EQUAL_MAX, "protobufsEqual buffer too small");
static_assert(meshtastic_Config_SecurityConfig_size <= PROTOBUFS_EQUAL_MAX, "protobufsEqual buffer too small");
static_assert(meshtastic_ModuleConfig_MQTTConfig_size <= PROTOBUFS_EQUAL_MAX, "protobufsEqual buffer too small");
static_assert(meshtastic_ModuleConfig_SerialConfig_size <= PROTOBUFS_EQUAL_MAX, "protobufsEqual buffer too small");
static_assert(meshtastic_ModuleConfig_TelemetryConfig_size <= PROTOBUFS_EQUAL_MAX, "protobufsEqual buffer too small");

static NOINLINE bool protobufsEqual(const pb_msgdesc_t *fields, const void *left, const void *right)
{
    // NOINLINE limits peak stack use to this frame: two encode buffers.
    uint8_t leftBytes[PROTOBUFS_EQUAL_MAX], rightBytes[PROTOBUFS_EQUAL_MAX];
    pb_ostream_t leftStream = pb_ostream_from_buffer(leftBytes, sizeof(leftBytes));
    pb_ostream_t rightStream = pb_ostream_from_buffer(rightBytes, sizeof(rightBytes));
    if (!pb_encode(&leftStream, fields, left) || !pb_encode(&rightStream, fields, right)) {
        LOG_ERROR("Can't encode config for comparison; assuming it changed");
        return false;
    }
    return leftStream.bytes_written == rightStream.bytes_written && memcmp(leftBytes, rightBytes, leftStream.bytes_written) == 0;
}

static NOINLINE bool loraRadioConfigChanged(const meshtastic_Config_LoRaConfig &oldConfig,
                                            const meshtastic_Config_LoRaConfig &newConfig)
{
    auto oldEffective = oldConfig;
    auto newEffective = newConfig;
    if (oldEffective.use_preset && newEffective.use_preset) {
        oldEffective.bandwidth = newEffective.bandwidth = 0;
        oldEffective.spread_factor = newEffective.spread_factor = 0;
        oldEffective.coding_rate = newEffective.coding_rate = 0;
    }
    newEffective.hop_limit = oldEffective.hop_limit;
    newEffective.tx_enabled = oldEffective.tx_enabled;
    newEffective.override_duty_cycle = oldEffective.override_duty_cycle;
    // The admin setter applies this immediately through RF95_FAN_EN where supported.
    newEffective.pa_fan_disabled = oldEffective.pa_fan_disabled;
    newEffective.ignore_incoming_count = oldEffective.ignore_incoming_count;
    memcpy(newEffective.ignore_incoming, oldEffective.ignore_incoming, sizeof(newEffective.ignore_incoming));
    newEffective.ignore_mqtt = oldEffective.ignore_mqtt;
    newEffective.config_ok_to_mqtt = oldEffective.config_ok_to_mqtt;
    return !protobufsEqual(&meshtastic_Config_LoRaConfig_msg, &oldEffective, &newEffective);
}

/**
 * @brief Handle received protobuf message
 *
 * @param mp Received MeshPacket
 * @param r Decoded AdminMessage
 * @return bool
 */
bool AdminModule::handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_AdminMessage *r)
{
    // if handled == false, then let others look at this message also if they want
    bool handled = false;
    assert(r);

#ifdef MESHTASTIC_ENCRYPTED_STORAGE
    // While storage is locked, drop every admin payload - both local and
    // remote (PKC, mesh-relayed). Lockdown unlock is the prerequisite for
    // any admin operation: operators must authenticate via lockdown_auth
    // first. The lockdown_auth path itself is handled synchronously in
    // PhoneAPI::handleToRadioPacket before reaching here, so the real
    // unlock flow is not affected by this gate. Without this, a remote
    // PKC-authorized peer (or a USERPREFS-baked admin_key) could drive
    // factory_reset / set_config against a locked device before the
    // operator has even unlocked it.
    // Only gate when lockdown is ACTIVE. A lockdown-capable build that hasn't
    // been provisioned (or was disabled) is not unlocked either, but must
    // still serve admin normally - so check isLockdownActive() first.
    if (EncryptedStorage::isLockdownActive() && !EncryptedStorage::isUnlocked()) {
        LOG_WARN("AdminModule: dropping admin payload - storage locked");
        return handled;
    }
#endif

    bool fromOthers = !isFromUs(&mp);
    if (mp.which_payload_variant != meshtastic_MeshPacket_decoded_tag) {
        return handled;
    }
    // from == 0 is trusted as a local client below, so require callModules() to vouch for its origin.
    if (mp.from == 0 &&
        !(currentRequest == &mp && (currentRequestSource == RX_SRC_USER || currentRequestSource == RX_SRC_LOCAL))) {
        LOG_WARN("Drop admin payload with from=0 that did not arrive from a local client");
        return handled;
    }
#ifdef ARCH_PORTDUINO
    // Simulator only: honor exit_simulator unconditionally for the local client (from==0).
    // The from==0 branch below now covers pki_encrypted local packets too, but is_managed
    // can still block it. Rather than threading simulator awareness through the auth gates,
    // intercept here before any auth logic runs. Local-origin + force_simradio only.
    // TODO: should a local client bypass admin auth at all? Fenced to the simulator for now.
    if (portduino_config.force_simradio && mp.from == 0 &&
        r->which_payload_variant == meshtastic_AdminMessage_exit_simulator_tag) {
        LOG_INFO("Exiting simulator");
        exit(0);
    }
#endif
    meshtastic_Channel *ch = &channels.getByIndex(mp.channel);
    if (messageIsResponse(r)) {
        // Only accept a response from a remote we sent the matching request to. from == 0 is a
        // local client, which PhoneAPI has already gated.
        const pb_size_t moduleConfigTag = r->which_payload_variant == meshtastic_AdminMessage_get_module_config_response_tag
                                              ? r->get_module_config_response.which_payload_variant
                                              : 0;
        if (mp.from != 0 && !responseIsSolicited(mp, r->which_payload_variant, moduleConfigTag)) {
            LOG_INFO("Ignore admin response from 0x%08x, no outstanding request", mp.from);
            return handled;
        }
        LOG_TRACE("Allow admin response message");
    } else if (mp.from == 0) {
        // Local admin from a BLE/USB/TCP client. from == 0 cannot arrive from the
        // mesh: RF, MQTT and UDP ingress drop it, and the source gate above rejects
        // any from == 0 not dispatched as RX_SRC_USER/LOCAL. Clients may set pki_encrypted
        // on self-addressed admin (the python CLI does), so don't use it to reroute
        // local packets into the remote-PKC key check.
        //
        // Under MESHTASTIC_PHONEAPI_ACCESS_CONTROL, the per-connection auth
        // gate lives in PhoneAPI::handleToRadioPacket - any local admin
        // payload other than lockdown_auth is dropped there if the
        // originating connection is unauthorized. By the time we reach
        // this branch the connection has already proven the passphrase,
        // so is_managed needs no additional gate here.
        //
        // Without that build flag the legacy is_managed semantics still
        // apply: refuse all plain local admin and require PKC instead.
#ifndef MESHTASTIC_PHONEAPI_ACCESS_CONTROL
        if (config.security.is_managed) {
            LOG_INFO("Ignore local admin payload: is_managed");
            return handled;
        }
#endif
    } else if (!mp.pki_encrypted && strcasecmp(ch->settings.name, Channels::adminChannel) == 0) {
        // Channel-encrypted only: a PKI DM decodes as channel 0, so a primary named "admin" would let any keyed node in.
        if (!config.security.admin_channel_enabled) {
            LOG_INFO("Ignore admin channel, legacy admin disabled");
            myReply = allocErrorResponse(meshtastic_Routing_Error_NOT_AUTHORIZED, &mp);
            return handled;
        }
    } else if (mp.pki_encrypted) {
        if (AdminKeys::isAuthorized(mp.public_key.bytes)) {
            LOG_INFO("PKC admin payload with authorized sender key");

            // Note: PKC admin does NOT automatically authorize the
            // originating local PhoneAPI connection for content
            // redaction purposes. PKC and the per-connection lockdown
            // auth slot are independent gates - operators using PKC
            // admin from a local app should still send lockdown_auth
            // separately to unlock the redacted FromRadio stream.
            // (The previous auto-authorize path read a shared
            // g_currentContext set during synchronous PhoneAPI
            // dispatch; by the time this Router-thread handler runs
            // that pointer is unrelated, so the path was unsafe.)

            // Automatically favorite the node that is using the admin key
            auto remoteNode = nodeDB->getMeshNode(mp.from);
            if (remoteNode && !nodeInfoLiteIsFavorite(remoteNode)) {
                if (config.device.role == meshtastic_Config_DeviceConfig_Role_CLIENT_BASE) {
                    // Special case for CLIENT_BASE: is_favorite has special meaning, and we don't want to automatically set it
                    // without the user doing so deliberately.
                    LOG_INFO("PKC admin valid, not auto-favoriting node 0x%08x: role==CLIENT_BASE", mp.from);
                } else {
                    if (nodeDB->setProtectedFlag(remoteNode, NODEINFO_BITFIELD_IS_FAVORITE_MASK, true)) {
                        LOG_INFO("PKC admin valid. Auto-favoriting node 0x%08x", mp.from);
                    } else {
                        LOG_WARN("PKC admin valid, but auto-favorite refused for node %x (protected-node cap)", mp.from);
                    }
                }
            }
        } else {
            myReply = allocErrorResponse(meshtastic_Routing_Error_ADMIN_PUBLIC_KEY_UNAUTHORIZED, &mp);
            LOG_INFO("PKC admin payload: sender public key doesn't match admin authorized key");
            return handled;
        }
    } else {
        LOG_INFO("Ignore unauthorized admin payload %i", r->which_payload_variant);
        myReply = allocErrorResponse(meshtastic_Routing_Error_NOT_AUTHORIZED, &mp);
        return handled;
    }

    LOG_INFO("Handle admin payload %i", r->which_payload_variant);

    // all of the get and set messages, including those for other modules, flow through here first.
    // any message that changes state, we want to check the passkey for
    if (mp.from != 0 && !messageIsRequest(r) && !messageIsResponse(r)) {
        if (!checkPassKey(r)) {
            LOG_WARN("Admin message without session_key");
            myReply = allocErrorResponse(meshtastic_Routing_Error_ADMIN_BAD_SESSION_KEY, &mp);
            return handled;
        }
    }
    // Before the switch, so every case below sees consistent transaction state.
    expireStaleEditTransaction();

    switch (r->which_payload_variant) {

#ifdef MESHTASTIC_ENCRYPTED_STORAGE
    // lockdown_auth is handled synchronously in
    // PhoneAPI::handleToRadioPacket - see handleLockdownAuthInline. A
    // packet should not normally reach AdminModule under that flag set,
    // but if it ever does (e.g. injected via a non-PhoneAPI path), drop
    // it silently rather than leaking a partial response.
    case meshtastic_AdminMessage_lockdown_auth_tag:
        LOG_WARN("AdminModule: lockdown_auth reached Router/AdminModule path; ignoring (PhoneAPI handles)");
        return handled;
#endif // MESHTASTIC_ENCRYPTED_STORAGE

    /**
     * Getters
     */
    case meshtastic_AdminMessage_get_owner_request_tag:
        LOG_DEBUG("Client got owner");
        handleGetOwner(mp);
        break;

    case meshtastic_AdminMessage_get_config_request_tag:
        LOG_DEBUG("Client got config");
        handleGetConfig(mp, r->get_config_request);
        break;

    case meshtastic_AdminMessage_get_module_config_request_tag:
        LOG_DEBUG("Client got module config");
        handleGetModuleConfig(mp, r->get_module_config_request);
        break;

    case meshtastic_AdminMessage_get_channel_request_tag: {
        uint32_t i = r->get_channel_request - 1;
        LOG_DEBUG("Client got channel %u", i);
        if (i >= MAX_NUM_CHANNELS)
            myReply = allocErrorResponse(meshtastic_Routing_Error_BAD_REQUEST, &mp);
        else
            handleGetChannel(mp, i);
        break;
    }

    /**
     * Setters
     */
    case meshtastic_AdminMessage_set_owner_tag:
        LOG_DEBUG("Client set owner");
        // Validate names
        if (*r->set_owner.long_name) {
            const char *start = r->set_owner.long_name;
            // Skip all whitespace (space, tab, newline, etc)
            while (*start && isspace((unsigned char)*start))
                start++;
            if (*start == '\0') {
                LOG_WARN("Rejected long_name: needs 1+ non-whitespace char");
                myReply = allocErrorResponse(meshtastic_Routing_Error_BAD_REQUEST, &mp);
                break;
            }
        }
        if (*r->set_owner.short_name) {
            const char *start = r->set_owner.short_name;
            while (*start && isspace((unsigned char)*start))
                start++;
            if (*start == '\0') {
                LOG_WARN("Rejected short_name: needs 1+ non-whitespace char");
                myReply = allocErrorResponse(meshtastic_Routing_Error_BAD_REQUEST, &mp);
                break;
            }
        }
        handleSetOwner(r->set_owner);
        break;

    case meshtastic_AdminMessage_set_config_tag: {
        LOG_DEBUG("Client set config");

        // Non-LoRa configs need no further validation.
        if (r->set_config.which_payload_variant != meshtastic_Config_lora_tag) {
            LOG_DEBUG("Non-LoRa config, applying directly");
            handleSetConfig(r->set_config, fromOthers);
            break;
        }

        // Only LORA_24 requires hardware capability validation.
        if (r->set_config.payload_variant.lora.region != meshtastic_Config_LoRaConfig_RegionCode_LORA_24) {
            LOG_DEBUG("LoRa config, region is not LORA_24, applying directly");
            handleSetConfig(r->set_config, fromOthers);
            break;
        }

        // Hardware supports 2.4 GHz - apply the config. Ask the active interface, which is not always a RadioLib
        // chip (meshtasticd's transparent radio is another node's). Fail closed: no interface is incapable.
        if (router && router->getRadioIface() && router->getRadioIface()->wideLora()) {
            LOG_DEBUG("LORA_24 requested, radio hardware supports 2.4 GHz, applying");
            handleSetConfig(r->set_config, fromOthers);
            break;
        }

        LOG_WARN("No 2.4 GHz radio support; rejecting LORA_24 region");
        myReply = allocErrorResponse(meshtastic_Routing_Error_BAD_REQUEST, &mp);
        break;
    }

    case meshtastic_AdminMessage_set_module_config_tag:
        LOG_DEBUG("Client set module config");
        if (!handleSetModuleConfig(r->set_module_config)) {
            myReply = allocErrorResponse(meshtastic_Routing_Error_BAD_REQUEST, &mp);
        }
        break;

    case meshtastic_AdminMessage_set_channel_tag:
        LOG_DEBUG("Client set channel %d", r->set_channel.index);
        if (r->set_channel.index < 0 || r->set_channel.index >= (int)MAX_NUM_CHANNELS)
            myReply = allocErrorResponse(meshtastic_Routing_Error_BAD_REQUEST, &mp);
        else
            handleSetChannel(r->set_channel);
        break;
    case meshtastic_AdminMessage_set_ham_mode_tag:
        LOG_DEBUG("Client set ham mode");
        // Without this a rejected request falls through to the generic Routing_Error_NONE ack below,
        // so a client would report ham mode as enabled on a node that changed nothing.
        if (!handleSetHamMode(r->set_ham_mode))
            myReply = allocErrorResponse(meshtastic_Routing_Error_BAD_REQUEST, &mp);
        break;
    case meshtastic_AdminMessage_get_ui_config_request_tag: {
        LOG_DEBUG("Client is getting device-ui config");
        handleGetDeviceUIConfig(mp);
        handled = true;
        break;
    }

    /**
     * Other
     */
    case meshtastic_AdminMessage_reboot_seconds_tag: {
        reboot(r->reboot_seconds);
        break;
    }
    case meshtastic_AdminMessage_ota_request_tag: {
#if defined(ARCH_ESP32) && !MESHTASTIC_EXCLUDE_WIFI
        LOG_INFO("OTA Requested");

        if (r->ota_request.ota_hash.size != 32) {
            suppressRebootBanner = true;
            sendWarningAndLog(meshtastic_ClientNotification_NotificationType_OTA_INVALID_HASH,
                              "Cannot start OTA: Invalid `ota_hash` provided.");
            break;
        }

        meshtastic_OTAMode mode = r->ota_request.reboot_ota_mode;
        const char *mode_name = (mode == METHOD_OTA_BLE ? "BLE" : "WiFi");

        // Check that we have an OTA partition
        const esp_partition_t *part = MeshtasticOTA::getAppPartition();
        if (part == NULL) {
            suppressRebootBanner = true;
            sendWarningAndLog(meshtastic_ClientNotification_NotificationType_OTA_LOADER_PARTITION_MISSING,
                              "Cannot start OTA: Cannot find OTA Loader partition.");
            break;
        }

        static esp_app_desc_t app_desc;
        if (!MeshtasticOTA::getAppDesc(part, &app_desc)) {
            suppressRebootBanner = true;
            sendWarningAndLog(meshtastic_ClientNotification_NotificationType_OTA_LOADER_INVALID,
                              "Cannot start OTA: Device does have a valid OTA Loader.");
            break;
        }

        if (!MeshtasticOTA::checkOTACapability(&app_desc, mode)) {
            suppressRebootBanner = true;
            sendWarningAndLog(meshtastic_ClientNotification_NotificationType_OTA_MODE_UNSUPPORTED,
                              "OTA Loader does not support %s", mode_name);
            break;
        }

        if (MeshtasticOTA::trySwitchToOTA()) {
            suppressRebootBanner = true;
            if (screen) {
                powerFSM.trigger(EVENT_PRESS);
                screen->startFirmwareUpdateScreen();
            }
            MeshtasticOTA::saveConfig(&config.network, mode, r->ota_request.ota_hash.bytes);
            sendWarningAndLog(meshtastic_ClientNotification_NotificationType_OTA_REBOOTING, "Rebooting to %s OTA", mode_name);
        } else {
            sendWarningAndLog(meshtastic_ClientNotification_NotificationType_OTA_PARTITION_SWITCH_FAILED,
                              "Unable to switch to the OTA partition.");
        }
#endif
        // requestReboot() rather than this->reboot(): the OTA handoff has already raised its own
        // firmware-update screen and set suppressRebootBanner, so it must not get the banner too.
        requestReboot(1); // 1 second, hard coded
        break;
    }
    case meshtastic_AdminMessage_shutdown_seconds_tag: {
        int32_t s = r->shutdown_seconds;
        LOG_INFO("Shutdown in %d seconds", s);
        shutdownAtMsec = (s < 0) ? 0 : Time::timerEndsAtMillis(s * 1000);
        break;
    }
    case meshtastic_AdminMessage_get_device_metadata_request_tag: {
        LOG_INFO("Client got device metadata");
        handleGetDeviceMetadata(mp);
        break;
    }
    case meshtastic_AdminMessage_factory_reset_config_tag: {
        LOG_INFO("Initiate factory config reset");
        // Keep BLE active while reset cleanup performs nRF flash operations.
        nodeDB->factoryReset();
        LOG_INFO("Factory config reset finished, rebooting soon");
        disableBluetooth();
        reboot(DEFAULT_REBOOT_SECONDS);
        break;
    }
    case meshtastic_AdminMessage_factory_reset_device_tag: {
        LOG_INFO("Initiate full factory reset");
        nodeDB->factoryReset(true);
        disableBluetooth();
        reboot(DEFAULT_REBOOT_SECONDS);
        break;
    }
    case meshtastic_AdminMessage_nodedb_reset_tag: {
        LOG_INFO("Initiate node-db reset");
        //  CLIENT_BASE, ROUTER and ROUTER_LATE are able to preserve the remaining hop count when relaying a packet via a
        //  favorited node, so ensure that their favorites are kept on reset
        bool rolePreference =
            isOneOf(config.device.role, meshtastic_Config_DeviceConfig_Role_CLIENT_BASE,
                    meshtastic_Config_DeviceConfig_Role_ROUTER, meshtastic_Config_DeviceConfig_Role_ROUTER_LATE);
        nodeDB->resetNodes(rolePreference ? rolePreference : r->nodedb_reset);
        disableBluetooth();
        reboot(DEFAULT_REBOOT_SECONDS);
        break;
    }
    case meshtastic_AdminMessage_store_ui_config_tag: {
        LOG_INFO("Storing device-ui config");
        handleStoreDeviceUIConfig(r->store_ui_config);
        handled = true;
        break;
    }
    case meshtastic_AdminMessage_begin_edit_settings_tag: {
        LOG_INFO("Begin settings edit transaction");
        if (!hasOpenEditTransaction) {
            deferredEditSegments = 0;
            deferredShouldReboot = false;
            deferredRadioAffected = false;
        }
        hasOpenEditTransaction = true;
        editTransactionActivityMs = millis();
        enabled = true;
        setIntervalFromNow(EDIT_TRANSACTION_IDLE_MS);
        break;
    }
    case meshtastic_AdminMessage_commit_edit_settings_tag: {
        // No unconditional disableBluetooth() here: this branch narrows it to the commits that
        // actually reboot, a few lines below. Keeping develop's eager call as well would disable
        // the radio on every commit and double-count it.
        LOG_INFO("Commit settings edit transaction");
        hasOpenEditTransaction = false;
        deferredEditSegments = 0;
        // Consume the accumulated decisions, then clear them: a stray second commit, or one with no
        // matching begin, must not inherit the previous transaction's answer.
        const bool commitReboot = deferredShouldReboot, commitRadio = deferredRadioAffected;
        deferredShouldReboot = false;
        deferredRadioAffected = false;
        disable();
        if (commitReboot)
            disableBluetooth();
        saveChanges(SEGMENT_CONFIG | SEGMENT_MODULECONFIG | SEGMENT_DEVICESTATE | SEGMENT_CHANNELS | SEGMENT_NODEDATABASE,
                    commitReboot, commitRadio);
        flushChannelWarnings(); // one coalesced message for everything edited in this transaction
        break;
    }
    case meshtastic_AdminMessage_get_device_connection_status_request_tag: {
        LOG_INFO("Client got device connection status");
        handleGetDeviceConnectionStatus(mp);
        break;
    }
    case meshtastic_AdminMessage_get_module_config_response_tag: {
        LOG_INFO("Client got get_module_config response");
        // which_payload_variant is the ModuleConfig oneof tag, so compare against that tag, not the
        // AdminMessage ModuleConfigType enum (whose REMOTEHARDWARE value is a different number).
        if (fromOthers && r->get_module_config_response.which_payload_variant == meshtastic_ModuleConfig_remote_hardware_tag) {
            handleGetModuleConfigResponse(mp, r);
        }
        break;
    }
    case meshtastic_AdminMessage_remove_by_nodenum_tag: {
        LOG_INFO("Client got remove_nodenum");
        nodeDB->removeNodeByNum(r->remove_by_nodenum);
        break;
    }
    case meshtastic_AdminMessage_add_contact_tag: {
        LOG_INFO("Client got add_contact");
        nodeDB->addFromContact(r->add_contact);
        break;
    }
    case meshtastic_AdminMessage_set_favorite_node_tag: {
        LOG_INFO("Client got set_favorite_node");
        meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(r->set_favorite_node);
        if (node != NULL) {
            if (nodeDB->setProtectedFlag(node, NODEINFO_BITFIELD_IS_FAVORITE_MASK, true)) {
                saveChanges(SEGMENT_NODEDATABASE, false, /*radioAffected=*/false);
                if (screen)
                    screen->setFrames(graphics::Screen::FOCUS_PRESERVE); // <-- Rebuild screens
            } else if (mp.from == 0) { // local request from the phone - tell the user why it didn't take
                sendWarning(meshtastic_ClientNotification_NotificationType_PROTECTED_NODE_LIMIT_REACHED,
                            NodeDB::PROTECTED_CAP_WARN_FMT, "favorite", r->set_favorite_node, MAX_NUM_NODES - 2);
            } else {
                LOG_WARN("Remote set_favorite_node for 0x%08x refused: protected-node cap", r->set_favorite_node);
            }
        }
        break;
    }
    case meshtastic_AdminMessage_remove_favorite_node_tag: {
        LOG_INFO("Client got remove_favorite_node");
        meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(r->remove_favorite_node);
        if (node != NULL) {
            nodeInfoLiteSetBit(node, NODEINFO_BITFIELD_IS_FAVORITE_MASK, false);
            saveChanges(SEGMENT_NODEDATABASE, false, /*radioAffected=*/false);
            if (screen)
                screen->setFrames(graphics::Screen::FOCUS_PRESERVE); // <-- Rebuild screens
        }
        break;
    }
    case meshtastic_AdminMessage_set_ignored_node_tag: {
        LOG_INFO("Client got set_ignored_node");
        // Unlike the sibling node-targeted admin commands, create the entry if
        // it's absent so the block sticks for a node we've not heard from yet
        // (e.g. one a remote admin asks us to block) with no NodeInfo or key.
        meshtastic_NodeInfoLite *node = nodeDB->getOrCreateMeshNode(r->set_ignored_node);
        if (node != NULL) {
            if (nodeDB->setProtectedFlag(node, NODEINFO_BITFIELD_IS_IGNORED_MASK, true)) {
                nodeDB->eraseNodeSatellites(node->num);
#if HAS_SCREEN || defined(MESHTASTIC_INCLUDE_NICHE_GRAPHICS)
                messageStore.deleteAllMessagesFromNode(node->num);
#endif
                saveChanges(SEGMENT_NODEDATABASE, false, /*radioAffected=*/false);
#if HAS_SCREEN
                if (screen)
                    screen->setFrames(graphics::Screen::FOCUS_PRESERVE);
#endif
            } else if (mp.from == 0) { // local request from the phone - tell the user why it didn't take
                sendWarning(meshtastic_ClientNotification_NotificationType_PROTECTED_NODE_LIMIT_REACHED,
                            NodeDB::PROTECTED_CAP_WARN_FMT, "ignore", r->set_ignored_node, MAX_NUM_NODES - 2);
            } else {
                LOG_WARN("Remote set_ignored_node for 0x%08x refused: protected-node cap", r->set_ignored_node);
            }
        }
        break;
    }
    case meshtastic_AdminMessage_remove_ignored_node_tag: {
        LOG_INFO("Client got remove_ignored_node");
        meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(r->remove_ignored_node);
        if (node != NULL) {
            nodeInfoLiteSetBit(node, NODEINFO_BITFIELD_IS_IGNORED_MASK, false);
            saveChanges(SEGMENT_NODEDATABASE, false, /*radioAffected=*/false);
        }
        break;
    }
    case meshtastic_AdminMessage_toggle_muted_node_tag: {
        LOG_INFO("Client got toggle_muted_node");
        meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(r->toggle_muted_node);
        if (node != NULL) {
            nodeInfoLiteSetBit(node, NODEINFO_BITFIELD_IS_MUTED_MASK, !nodeInfoLiteIsMuted(node));
            saveChanges(SEGMENT_NODEDATABASE, false, /*radioAffected=*/false);
        }
        break;
    }

    case meshtastic_AdminMessage_set_fixed_position_tag: {
        LOG_INFO("Client got set_fixed_position");
        const meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(nodeDB->getNodeNum());
        // Route the fixed position through updatePosition so it lands in the
        // satellite map (or, on builds with PositionDB excluded, just sets
        // localPosition for the local broadcast path).
        nodeDB->updatePosition(node->num, r->set_fixed_position, RX_SRC_LOCAL);
        nodeDB->setLocalPosition(r->set_fixed_position);
        config.position.fixed_position = true;
        saveChanges(SEGMENT_NODEDATABASE | SEGMENT_CONFIG, false, /*radioAffected=*/false);
#if !MESHTASTIC_EXCLUDE_GPS
        if (gps != nullptr)
            gps->enable();
        // Send our new fixed position to the mesh for good measure
        positionModule->sendOurPosition();
#endif
        break;
    }
    case meshtastic_AdminMessage_remove_fixed_position_tag: {
        LOG_INFO("Client got remove_fixed_position");
        nodeDB->clearLocalPosition();
        config.position.fixed_position = false;
        saveChanges(SEGMENT_NODEDATABASE | SEGMENT_CONFIG, false, /*radioAffected=*/false);
        break;
    }
    case meshtastic_AdminMessage_set_time_only_tag: {
        LOG_INFO("Client got set_time_only");
        struct timeval tv;
        tv.tv_sec = r->set_time_only;
        tv.tv_usec = 0;

        perhapsSetRTC(RTCQualityNTP, &tv, false);
        break;
    }
    case meshtastic_AdminMessage_enter_dfu_mode_request_tag: {
        LOG_INFO("Client requests DFU mode");
#if HAS_SCREEN
        IF_SCREEN(screen->showSimpleBanner("Device is rebooting\ninto DFU mode.", 0));
#endif
#if defined(ARCH_STM32)
        // Delay the jump so this ACK reaches the client and it releases the port before the
        // STM32WL ROM bootloader takes the UART and autobauds off the next byte it sees.
        LOG_INFO("Entering DFU in %us - disconnect now", (STM32_DFU_DETACH_DELAY_MS + 999) / 1000);
        // timerEndsAtMillis() dodges 0, the sentinel powerCommandsCheck() reads as unarmed.
        enterDfuAtMsec = Time::timerEndsAtMillis(STM32_DFU_DETACH_DELAY_MS);
#elif defined(ARCH_NRF52) || defined(ARCH_RP2040)
        enterDfuMode();
#endif
        break;
    }
    case meshtastic_AdminMessage_delete_file_request_tag: {
        LOG_DEBUG("Client requests delete file: %s", r->delete_file_request);

#ifdef FSCom
        // Same guard as XModem: on meshtasticd FSCom is the host filesystem, and ".." would leave the node's storage.
        if (!XModemAdapter::isValidFilename(r->delete_file_request)) {
            LOG_WARN("Refusing to delete unsafe path");
            myReply = allocErrorResponse(meshtastic_Routing_Error_BAD_REQUEST, &mp);
            break;
        }
        spiLock->lock();
        if (FSCom.remove(r->delete_file_request)) {
            LOG_DEBUG("Deleted file");
        } else {
            LOG_DEBUG("File delete failed");
        }
        spiLock->unlock();
#endif
        break;
    }
    case meshtastic_AdminMessage_backup_preferences_tag: {
        LOG_INFO("Client requests preferences backup");
        if (nodeDB->backupPreferences(r->backup_preferences)) {
            myReply = allocErrorResponse(meshtastic_Routing_Error_NONE, &mp);
        } else {
            myReply = allocErrorResponse(meshtastic_Routing_Error_BAD_REQUEST, &mp);
        }
        break;
    }
    case meshtastic_AdminMessage_restore_preferences_tag: {
        LOG_INFO("Client requests preferences restore");
        if (nodeDB->restorePreferences(r->backup_preferences,
                                       SEGMENT_DEVICESTATE | SEGMENT_CONFIG | SEGMENT_MODULECONFIG | SEGMENT_CHANNELS)) {
            myReply = allocErrorResponse(meshtastic_Routing_Error_NONE, &mp);
            LOG_DEBUG("Rebooting after preferences restore");
            disableBluetooth();
            reboot(DEFAULT_REBOOT_SECONDS);
        } else {
            myReply = allocErrorResponse(meshtastic_Routing_Error_BAD_REQUEST, &mp);
        }
        break;
    }
    case meshtastic_AdminMessage_remove_backup_preferences_tag: {
        LOG_INFO("Client requests preferences backup removal");
#ifdef FSCom
        if (r->remove_backup_preferences == meshtastic_AdminMessage_BackupLocation_FLASH) {
            spiLock->lock();
            FSCom.remove(backupFileName);
            spiLock->unlock();
        } else if (r->remove_backup_preferences == meshtastic_AdminMessage_BackupLocation_SD) {
            // TODO: After more mainline SD card support
            LOG_ERROR("SD backup removal not implemented yet");
        }
#endif
        break;
    }
    case meshtastic_AdminMessage_send_input_event_tag: {
        LOG_INFO("Client requests send input event");
        handleSendInputEvent(r->send_input_event);
        break;
    }
    // Local connections handle these in PhoneAPI; frames never cross the mesh, so a remote request is refused.
    case meshtastic_AdminMessage_get_display_frame_request_tag:
    case meshtastic_AdminMessage_set_display_mirror_tag:
        myReply = allocErrorResponse(meshtastic_Routing_Error_NOT_AUTHORIZED, &mp);
        break;
#ifdef ARCH_PORTDUINO
    case meshtastic_AdminMessage_exit_simulator_tag:
        LOG_INFO("Exiting simulator");
        exit(0);
        break;
#endif

    default:
        handleViaModuleApi(mp, r);
        break;
    }

    // Allow any observers (e.g. the UI) to handle/respond
    handleViaObservers(r);

    // If asked for a response and it is not yet set, generate an 'ACK' response
    if (mp.decoded.want_response && !myReply) {
        myReply = allocErrorResponse(meshtastic_Routing_Error_NONE, &mp);
    }
    // A ROUTING reply is never PKC-wrapped, so perhapsEncode fails one marked pki_encrypted and the sender gets no answer
    if (mp.pki_encrypted && myReply && myReply->decoded.portnum != meshtastic_PortNum_ROUTING_APP) {
        myReply->pki_encrypted = true;
    }
    return handled;
}

void AdminModule::handleViaModuleApi(const meshtastic_MeshPacket &mp, meshtastic_AdminMessage *r)
{
    meshtastic_AdminMessage res = meshtastic_AdminMessage_init_default;
    AdminMessageHandleResult handleResult = MeshModule::handleAdminMessageForAllModules(mp, r, &res);

    if (handleResult == AdminMessageHandleResult::HANDLED_WITH_RESPONSE) {
        setPassKey(&res);
        myReply = allocDataProtobuf(res);
    } else if (mp.decoded.want_response) {
        LOG_DEBUG("Module API didn't respond to admin msg. req.variant=%d", r->which_payload_variant);
    } else if (handleResult != AdminMessageHandleResult::HANDLED) {
        // Probably a message sent by us or sent to our local node.  FIXME, we should avoid scanning these messages
        LOG_DEBUG("Module API didn't handle admin msg %d", r->which_payload_variant);
    }
}

void AdminModule::handleViaObservers(const meshtastic_AdminMessage *r)
{
    AdminMessageHandleResult observerResult = AdminMessageHandleResult::NOT_HANDLED;
    meshtastic_AdminMessage observerResponse = meshtastic_AdminMessage_init_default;
    AdminModule_ObserverData observerData = {
        .request = r,
        .response = &observerResponse,
        .result = &observerResult,
    };

    notifyObservers(&observerData);

    if (observerResult == AdminMessageHandleResult::HANDLED_WITH_RESPONSE) {
        setPassKey(&observerResponse);
        myReply = allocDataProtobuf(observerResponse);
        LOG_DEBUG("Observer responded to admin message");
    } else if (observerResult == AdminMessageHandleResult::HANDLED) {
        LOG_DEBUG("Observer handled admin message");
    }
}

void AdminModule::handleGetModuleConfigResponse(const meshtastic_MeshPacket &mp, meshtastic_AdminMessage *r)
{
    // Skip if it's disabled or no pins are exposed
    if (!r->get_module_config_response.payload_variant.remote_hardware.enabled ||
        r->get_module_config_response.payload_variant.remote_hardware.available_pins_count == 0) {
        LOG_DEBUG("Remote hardware module disabled or no available_pins. Skip");
        return;
    }
    for (uint8_t i = 0; i < devicestate.node_remote_hardware_pins_count; i++) {
        if (devicestate.node_remote_hardware_pins[i].node_num == 0 || !devicestate.node_remote_hardware_pins[i].has_pin) {
            continue;
        }
        for (uint8_t j = 0; j < r->get_module_config_response.payload_variant.remote_hardware.available_pins_count; j++) {
            auto availablePin = r->get_module_config_response.payload_variant.remote_hardware.available_pins[j];
            if (i < devicestate.node_remote_hardware_pins_count) {
                devicestate.node_remote_hardware_pins[i].node_num = mp.from;
                devicestate.node_remote_hardware_pins[i].pin = availablePin;
            }
            i++;
        }
    }
}

/**
 * Setter methods
 */

void AdminModule::handleSetOwner(const meshtastic_User &o)
{
    int changed = 0;
    bool identityUpdated = false;
    bool channelsSanitized = false;

    if (*o.long_name) {
        // Apps built against the older 39-byte limit may send longer names; clamp
        // before the changed-compare so re-sending the same long name is a no-op.
        char longName[sizeof(o.long_name)];
        strncpy(longName, o.long_name, sizeof(longName));
        longName[sizeof(longName) - 1] = '\0';
        clampLongName(longName, sizeof(longName));
        changed |= strcmp(owner.long_name, longName);
        strncpy(owner.long_name, longName, sizeof(owner.long_name));
        owner.long_name[sizeof(owner.long_name) - 1] = '\0';
    }
    if (*o.short_name) {
        changed |= strcmp(owner.short_name, o.short_name);
        strncpy(owner.short_name, o.short_name, sizeof(owner.short_name));
        owner.short_name[sizeof(owner.short_name) - 1] = '\0';
        sanitizeUtf8(owner.short_name, sizeof(owner.short_name));
    }
    if (owner.is_licensed != o.is_licensed) {
        changed = 1;
#if !(MESHTASTIC_EXCLUDE_PKI_KEYGEN || MESHTASTIC_EXCLUDE_PKI)
        const bool identityWillMigrate =
            o.is_licensed && config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_UNSET && licensedIdentityWillMigrate();
        if (identityWillMigrate)
            sendWarning(meshtastic_ClientNotification_NotificationType_LICENSED_IDENTITY_WILL_CHANGE,
                        licensedIdentityMigrationMessage);
#endif
        owner.is_licensed = o.is_licensed;
        if (channels.ensureLicensedOperation()) {
            warnLicensedMode();
            channelsSanitized = true;
        }
#if !(MESHTASTIC_EXCLUDE_PKI_KEYGEN || MESHTASTIC_EXCLUDE_PKI)
        if (owner.is_licensed && config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
            identityUpdated = nodeDB->generateCryptoKeyPair();
            if (identityWillMigrate)
                nodeDB->licensedIdentityMigrationPending = false;
        }
#endif
    }
    snprintf(owner.id, sizeof(owner.id), "!%08x", nodeDB->getNodeNum());
    if (owner.has_is_unmessagable != o.has_is_unmessagable ||
        (o.has_is_unmessagable && owner.is_unmessagable != o.is_unmessagable)) {
        changed = 1;
        owner.has_is_unmessagable = owner.has_is_unmessagable || o.has_is_unmessagable;
        owner.is_unmessagable = o.is_unmessagable;
    }

    if (changed) { // If nothing really changed, don't broadcast on the network or write to flash
        service->reloadOwner(!hasOpenEditTransaction);
        // shouldReboot=true is pre-existing behaviour for a name/licence change and is left alone
        // here; radioAffected is false because none of the owner record feeds the modem.
        saveChanges(SEGMENT_DEVICESTATE | SEGMENT_NODEDATABASE | (identityUpdated ? SEGMENT_CONFIG : 0) |
                        (channelsSanitized ? SEGMENT_CHANNELS : 0),
                    /*shouldReboot=*/true, /*radioAffected=*/false);
    }
}

#if !defined(ARCH_PORTDUINO) && !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR && !MESHTASTIC_EXCLUDE_ACCELEROMETER
// Shared by double-tap-as-button (device) and wake-on-motion (display). Start on either flag's
// off->on edge; stop on the on->off edge once neither needs it (disable() clears `enabled` so a
// later re-enable restarts). Skip the stop if the sensor also drives the compass, else the heading
// freezes until reboot. wasOn/nowOn = old/new of the changed flag; otherFeatureOn = the other flag.
static void reconcileAccelerometerThread(bool wasOn, bool nowOn, bool otherFeatureOn)
{
    if (!accelerometerThread) // null unless a sensor was detected at boot
        return;

#ifdef MESHTASTIC_INCLUDE_INKHUD
    if (!wasOn && nowOn)
        accelerometerThread->setMotionPolling(true);
    else if (wasOn && !nowOn && !otherFeatureOn && !accelerometerThread->providesHeading() && !HAS_SCREEN_AUTO_ROTATE)
        accelerometerThread->setMotionPolling(false);
#else
    if (!wasOn && nowOn && accelerometerThread->enabled == false) {
        accelerometerThread->enabled = true;
        accelerometerThread->start();
    } else if (wasOn && !nowOn && !otherFeatureOn && accelerometerThread->enabled == true &&
               !accelerometerThread->providesHeading() && !HAS_SCREEN_AUTO_ROTATE) { // the screen follows its turns
        accelerometerThread->disable();
    }
#endif
}
#endif

// Only ENABLED <-> DISABLED can be applied live: the GPS object is built once at boot, and only
// when gps_mode is not NOT_PRESENT (main.cpp), so NOT_PRESENT transitions need the reboot.
static bool isLiveGpsModeToggle(meshtastic_Config_PositionConfig_GpsMode from, meshtastic_Config_PositionConfig_GpsMode to)
{
    auto runnable = [](meshtastic_Config_PositionConfig_GpsMode m) {
        return m == meshtastic_Config_PositionConfig_GpsMode_ENABLED || m == meshtastic_Config_PositionConfig_GpsMode_DISABLED;
    };
    return from != to && runnable(from) && runnable(to);
}

// A "regenerate keys" client sends a blank SecurityConfig holding only the new private key, rather than the
// config it read from us. Detect that shape - new private key, every other field at its proto default - so it
// isn't mistaken for "and clear everything else".
static bool isBareKeypairRotation(const meshtastic_Config_SecurityConfig &incoming,
                                  const meshtastic_Config_SecurityConfig &current)
{
    if (incoming.private_key.size != 32)
        return false;
    if (current.private_key.size == 32 && memcmp(incoming.private_key.bytes, current.private_key.bytes, 32) == 0)
        return false;

    return incoming.admin_key_count == 0 && !incoming.is_managed && !incoming.serial_enabled && !incoming.debug_log_api_enabled &&
           !incoming.admin_channel_enabled &&
           incoming.packet_signature_policy ==
               meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE;
}

void AdminModule::handleSetConfig(const meshtastic_Config &c, bool fromOthers)
{
    auto changes = SEGMENT_CONFIG;
    auto existingRole = config.device.role;
    bool isRegionUnset = (config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET);
    bool requiresReboot = true;
    // Config is a monolithic segment: only the lora sub-message actually affects the radio, so only
    // that case sets radioAffected. Every other sub-message still persists SEGMENT_CONFIG but must not
    // trigger the live SX126x reconfigure (see MeshService::reloadConfig).
    bool radioAffected = false;
    bool loraPresetWarnPending = false;
    meshtastic_Config_LoRaConfig pendingOldLora = {}, pendingNewLora = {};

    switch (c.which_payload_variant) {
    case meshtastic_Config_device_tag: {
        LOG_INFO("Set config: Device");
        config.has_device = true;
#if !defined(ARCH_PORTDUINO) && !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR && !MESHTASTIC_EXCLUDE_ACCELEROMETER
        reconcileAccelerometerThread(config.device.double_tap_as_button_press,
                                     c.payload_variant.device.double_tap_as_button_press, config.display.wake_on_tap_or_motion);
#endif
        if (config.device.button_gpio == c.payload_variant.device.button_gpio &&
            config.device.buzzer_gpio == c.payload_variant.device.buzzer_gpio &&
            config.device.role == c.payload_variant.device.role &&
            config.device.rebroadcast_mode == c.payload_variant.device.rebroadcast_mode) {
            requiresReboot = false;
        }
        config.device = c.payload_variant.device;
        if (config.device.rebroadcast_mode == meshtastic_Config_DeviceConfig_RebroadcastMode_NONE &&
            (config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER ||
             config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER_LATE)) {
            config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
            const char *warning = "Rebroadcast mode can't be set to NONE for a router role";
            LOG_WARN(warning);
            sendWarning(meshtastic_ClientNotification_NotificationType_ROUTER_REBROADCAST_NONE_REJECTED, warning);
        }
        // If we're setting router role for the first time, install its intervals
        if (existingRole != c.payload_variant.device.role) {
            nodeDB->installRoleDefaults(c.payload_variant.device.role);
            changes |= SEGMENT_NODEDATABASE | SEGMENT_DEVICESTATE; // Some role defaults affect owner
        }
        if (config.device.node_info_broadcast_secs < min_node_info_broadcast_secs) {
            LOG_DEBUG("node_info_broadcast_secs too low, set to %d", min_node_info_broadcast_secs);
            config.device.node_info_broadcast_secs = min_node_info_broadcast_secs;
        }
        // Router Client and Repeater deprecated; Set it to client
        if (IS_ONE_OF(c.payload_variant.device.role, meshtastic_Config_DeviceConfig_Role_ROUTER_CLIENT,
                      meshtastic_Config_DeviceConfig_Role_REPEATER)) {
            config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
            if (moduleConfig.store_forward.enabled && !moduleConfig.store_forward.is_server) {
                moduleConfig.store_forward.is_server = true;
                changes |= SEGMENT_MODULECONFIG;
                requiresReboot = true;
            }
        }
#if USERPREFS_EVENT_MODE
        // If we're in event mode, nobody is a Router or Router Late
        if (config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER ||
            config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER_LATE) {
            config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
        }
#endif
        break;
    } // case meshtastic_Config_device_tag
    case meshtastic_Config_position_tag: {
        LOG_INFO("Set config: Position");
        config.has_position = true;
        // Reboot only when a field that can't be applied live changed. PositionModule reads these fields
        // directly from config every send/schedule cycle (verified in PositionModule.cpp), so changing
        // only them takes effect with no restart; gps_mode joins them when the driver call below applies
        // it. Everything else - GPS timing and GPIO pin assignments - stays on the reboot path.
        // Fails safe: neutralize the known-live fields in a copy,
        // then reboot if any *other* byte differs, so a newly-added PositionConfig field reboots until it
        // is explicitly cleared as live here.
        const bool gpsToggledLive = isLiveGpsModeToggle(config.position.gps_mode, c.payload_variant.position.gps_mode);
        {
            meshtastic_Config_PositionConfig live = config.position, incoming = c.payload_variant.position;
            incoming.position_broadcast_secs = live.position_broadcast_secs;
            incoming.position_broadcast_smart_enabled = live.position_broadcast_smart_enabled;
            incoming.broadcast_smart_minimum_distance = live.broadcast_smart_minimum_distance;
            incoming.position_flags = live.position_flags;
            incoming.fixed_position = live.fixed_position;
            if (gpsToggledLive)
                incoming.gps_mode = live.gps_mode;
            requiresReboot = (memcmp(&live, &incoming, sizeof(live)) != 0);
        }
        // If we have turned off the GPS (disabled or not present) and we're not using fixed position,
        // clear the stored position since it may not get updated
        if (config.position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_ENABLED &&
            c.payload_variant.position.gps_mode != meshtastic_Config_PositionConfig_GpsMode_ENABLED &&
            config.position.fixed_position == false && c.payload_variant.position.fixed_position == false) {
            nodeDB->clearLocalPosition();
            // SEGMENT_CONFIG is deliberately omitted here: config.position hasn't been updated to the
            // incoming value yet, so saving it now would persist stale data. The final saveChanges()
            // below re-saves SEGMENT_CONFIG once config.position is current.
            saveChanges(SEGMENT_NODEDATABASE, false, /*radioAffected=*/false);
        }
        config.position = c.payload_variant.position;
#if !MESHTASTIC_EXCLUDE_GPS
        // Driving the driver is what earns the suppressed reboot: writing gps_mode alone leaves the
        // receiver in its old state until next boot. As MenuHandler::GPSToggleMenu(), minus the beep.
        if (gpsToggledLive && gps) {
            if (config.position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_ENABLED)
                gps->enable();
            else
                gps->disable();
        }
#endif
        break;
    } // case meshtastic_Config_position_tag
    case meshtastic_Config_power_tag:
        LOG_INFO("Set config: Power");
        config.has_power = true;
        // Really just the adc override is the only thing that can change without a reboot
        if (config.power.device_battery_ina_address == c.payload_variant.power.device_battery_ina_address &&
            config.power.is_power_saving == c.payload_variant.power.is_power_saving &&
            config.power.ls_secs == c.payload_variant.power.ls_secs &&
            config.power.min_wake_secs == c.payload_variant.power.min_wake_secs &&
            config.power.on_battery_shutdown_after_secs == c.payload_variant.power.on_battery_shutdown_after_secs &&
            config.power.sds_secs == c.payload_variant.power.sds_secs &&
            config.power.wait_bluetooth_secs == c.payload_variant.power.wait_bluetooth_secs) {
            requiresReboot = false;
        }
        config.power = c.payload_variant.power;
        if (c.payload_variant.power.on_battery_shutdown_after_secs > 0 &&
            c.payload_variant.power.on_battery_shutdown_after_secs < 30) {
            LOG_WARN("on_battery_shutdown_after_secs too low, set to min 30 sec");
            config.power.on_battery_shutdown_after_secs = 30;
        }
        break;
    case meshtastic_Config_network_tag: {
        LOG_INFO("Set config: WiFi");
        config.has_network = true;
        auto incoming = c.payload_variant.network;
        writeSecret(incoming.wifi_psk, sizeof(incoming.wifi_psk), config.network.wifi_psk);
        // No-op set must not reboot; any real change still restarts the network stack. memcmp fails safe.
        if (memcmp(&config.network, &incoming, sizeof(config.network)) == 0)
            requiresReboot = false;
        config.network = incoming;
        break;
    }
    case meshtastic_Config_display_tag:
        LOG_INFO("Set config: Display");
        config.has_display = true;
        if (config.display.screen_on_secs == c.payload_variant.display.screen_on_secs &&
            config.display.flip_screen == c.payload_variant.display.flip_screen &&
            config.display.oled == c.payload_variant.display.oled &&
            config.display.displaymode == c.payload_variant.display.displaymode) {
            requiresReboot = false;
        } else if (config.display.displaymode != meshtastic_Config_DisplayConfig_DisplayMode_COLOR &&
                   c.payload_variant.display.displaymode == meshtastic_Config_DisplayConfig_DisplayMode_COLOR) {
            config.bluetooth.enabled = false;
        }
#if !defined(ARCH_PORTDUINO) && !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR && !MESHTASTIC_EXCLUDE_ACCELEROMETER
        reconcileAccelerometerThread(config.display.wake_on_tap_or_motion, c.payload_variant.display.wake_on_tap_or_motion,
                                     config.device.double_tap_as_button_press);
#endif
        config.display = c.payload_variant.display;
        break;

    case meshtastic_Config_lora_tag: {
        // Wrap the entire case in a block to scope variables and avoid crossing initialization
        auto oldLoraConfig = config.lora;
        auto validatedLora = c.payload_variant.lora;

        LOG_INFO("Set config: LoRa");
        config.has_lora = true;

        if (validatedLora.coding_rate != clampCodingRate(validatedLora.coding_rate)) {
            LOG_WARN("Invalid coding_rate %d, set to %d", validatedLora.coding_rate, LORA_CR_DEFAULT);
            validatedLora.coding_rate = LORA_CR_DEFAULT;
        }

        if (validatedLora.spread_factor != clampSpreadFactor(validatedLora.spread_factor)) {
            LOG_WARN("Invalid spread_factor %d, set to %d", validatedLora.spread_factor, LORA_SF_DEFAULT);
            validatedLora.spread_factor = LORA_SF_DEFAULT;
        }

        // A custom (non-preset) config that leaves bandwidth at its proto zero-value otherwise slips
        // through validateConfigLora() and persists as 0, while the radio silently falls back to the
        // default (config.lora.bandwidth then reads back 0 even though the radio runs at 250kHz).
        // Coerce it here like coding_rate/spread_factor so the stored config matches the radio. In
        // preset mode bandwidth 0 is expected (the preset supplies it), so leave it untouched.
        const uint16_t clampedBandwidth = clampBandwidthCode(validatedLora.bandwidth);
        if (!validatedLora.use_preset && validatedLora.bandwidth != clampedBandwidth) {
            LOG_WARN("Invalid bandwidth %d, set to %d", validatedLora.bandwidth, clampedBandwidth);
            validatedLora.bandwidth = clampedBandwidth;
        }

        // If we're setting a new region, check the region is valid and then init the region or discard the change
        if (validatedLora.region != myRegion->code) {
            //  Region has changed so check whether it is valid for e.g. licensing conditions and if the lora config is valid
            if (RadioInterface::validateConfigRegion(validatedLora) && RadioInterface::validateConfigLora(validatedLora)) {
                // If we're setting region for the first time, init the region and regenerate the keys
                if (isRegionUnset && validatedLora.region > meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
#if !(MESHTASTIC_EXCLUDE_PKI_KEYGEN || MESHTASTIC_EXCLUDE_PKI)
                    // Minting the key moves our node num with it (my_node_num == crc32(public_key)), so
                    // persist devicestate + the node DB too - exactly as the licensed branch below does.
                    if (!owner.is_licensed && nodeDB->ensurePkiIdentity()) {
                        changes |= SEGMENT_DEVICESTATE | SEGMENT_NODEDATABASE;
                    }
#endif
                    // new region is valid and we're coming from an unset region, so enable tx
                    validatedLora.tx_enabled = true;
                }
                // If we're unsetting the region for some reason, disable tx
                if (!isRegionUnset && validatedLora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
                    validatedLora.tx_enabled = false;
                }
                // Ensure initRegion() uses the newly validated region
                config.lora.region = validatedLora.region;
#if !(MESHTASTIC_EXCLUDE_PKI_KEYGEN || MESHTASTIC_EXCLUDE_PKI)
                if (owner.is_licensed && isRegionUnset && validatedLora.region > meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
                    const bool identityWillMigrate = licensedIdentityWillMigrate();
                    if (identityWillMigrate)
                        sendWarning(meshtastic_ClientNotification_NotificationType_LICENSED_IDENTITY_WILL_CHANGE,
                                    licensedIdentityMigrationMessage);
                    nodeDB->generateCryptoKeyPair();
                    changes |= SEGMENT_DEVICESTATE | SEGMENT_NODEDATABASE;
                    if (identityWillMigrate)
                        nodeDB->licensedIdentityMigrationPending = false;
                }
#endif
                initRegion();
                if (getEffectiveDutyCycle() < 100) {
                    validatedLora.ignore_mqtt = true; // Ignore MQTT by default if region has a duty cycle limit
                }
#if !MESHTASTIC_EXCLUDE_MQTT
                if (MQTT::applyRegionRootTopic(myRegion->name))
                    changes |= SEGMENT_MODULECONFIG;
#endif
                changes |= SEGMENT_CONFIG;
            } else {
                //  Region validation has failed, so just copy all of the old config over the new config
                validatedLora = oldLoraConfig;
            }
        } // end of new region handling

        if (!RadioInterface::validateConfigLora(validatedLora)) {
            if (fromOthers) {
                // A preset locked to a sibling EU region still swaps the region for remote admin;
                // any other invalid config is rejected outright.
                const RegionInfo *swapRegion =
                    validatedLora.use_preset
                        ? RadioInterface::regionSwapForPreset(validatedLora.region, validatedLora.modem_preset)
                        : NULL;
                if (swapRegion) {
                    validatedLora.region = swapRegion->code;
                }
                if (!swapRegion || !RadioInterface::validateConfigLora(validatedLora)) {
                    LOG_WARN("Invalid LoRa config from another node, rejecting changes");
                    // Rejecting means rejecting everything: a partial restore of region/preset
                    // could still apply other fields the validation already deemed invalid.
                    validatedLora = oldLoraConfig;
                }
            } else {
                LOG_WARN("Invalid LoRa config from client, using corrected values");
                RadioInterface::clampConfigLora(validatedLora);
            }
            // A preset locked to a sibling EU region swaps the region during the clamp;
            // apply the same housekeeping as an explicit region change.
            if (validatedLora.region != oldLoraConfig.region) {
                config.lora.region = validatedLora.region;
                initRegion();
                if (getEffectiveDutyCycle() < 100) {
                    validatedLora.ignore_mqtt = true; // Ignore MQTT by default if region has a duty cycle limit
                }
#if !MESHTASTIC_EXCLUDE_MQTT
                if (MQTT::applyRegionRootTopic(myRegion->name))
                    changes |= SEGMENT_MODULECONFIG;
#endif
                changes |= SEGMENT_CONFIG;
            }
            //  use_preset and bandwidth are coerced into valid values by the check.
        }

        // All LoRa radio changes apply live via configChanged observer → reconfigure().
        // reconfigure() puts the radio in standby, reprograms all modem parameters, and restarts receive.
        requiresReboot = false;

#if defined(ARCH_PORTDUINO)
        // If running on portduino and using SimRadio, do not require reboot
        if (SimRadio::instance) {
            requiresReboot = false;
        }
#endif

#ifdef RF95_FAN_EN
        // Turn PA off if disabled by config
        if (c.payload_variant.lora.pa_fan_disabled) {
            digitalWrite(RF95_FAN_EN, LOW ^ 0);
        } else {
            digitalWrite(RF95_FAN_EN, HIGH ^ 0);
        }
#endif

#if HAS_LORA_FEM
        // Apply FEM LNA mode from config (only meaningful on hardware that supports it)
        // Note that a rejected lora config will revert this as well.
        if (loraFEMInterface.isLnaCanControl()) {
            loraFEMInterface.setLnaMode(validatedLora.fem_lna_mode);
        } else if (validatedLora.fem_lna_mode != meshtastic_Config_LoRaConfig_FEM_LNA_Mode_NOT_PRESENT) {
            // Hardware FEM does not support LNA control; normalize stored config to match actual capability
            LOG_WARN("FEM LNA mode set but FEM lacks LNA control; normalizing to NOT_PRESENT");
            validatedLora.fem_lna_mode = meshtastic_Config_LoRaConfig_FEM_LNA_Mode_NOT_PRESENT;
        }
#endif

#if !MESHTASTIC_EXCLUDE_GPS
        // Enable gps if it was previously disabled due to region not being set. Only then: a probe that
        // gave up also leaves it disabled, and re-enabling on every LoRa save re-runs the blocking probe.
        if (!requiresReboot && oldLoraConfig.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET &&
            config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_UNSET && gps != nullptr && !gps->isEnabled() &&
            config.position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_ENABLED) {
            gps->enable();
        }
#endif

        radioAffected = loraRadioConfigChanged(oldLoraConfig, validatedLora);
        config.lora = validatedLora; // Finally, return the validated config back to the main config
        if (validatedLora.modem_preset != oldLoraConfig.modem_preset) {
            pendingOldLora = oldLoraConfig;
            pendingNewLora = validatedLora;
            loraPresetWarnPending = true;
        }

        break;
    }
    case meshtastic_Config_bluetooth_tag:
        LOG_INFO("Set config: Bluetooth");
        config.has_bluetooth = true;
        // No-op set must not reboot the very BLE link the phone is using; any real change still reboots.
        if (memcmp(&config.bluetooth, &c.payload_variant.bluetooth, sizeof(config.bluetooth)) == 0)
            requiresReboot = false;
        config.bluetooth = c.payload_variant.bluetooth;
        break;
    case meshtastic_Config_security_tag: {
        LOG_INFO("Set config: Security");
        const auto oldSecurity = config.security;
        meshtastic_Config_SecurityConfig incoming = c.payload_variant.security;
        // Preserve our keypair when a SET omits the private key but we already hold one: regenerating would
        // change our NodeNum (== crc32(public_key)) and orphan us on the mesh. A SET without the key is a
        // partial/legacy client, not an identity reset (that goes through factory_reset). Done outside the
        // PKI guard so non-PKI builds keep their key bytes too.
        if (incoming.private_key.size != 32 && config.security.private_key.size == 32) {
            LOG_WARN("Security set omitted private key; keeping identity keypair");
            incoming.private_key = config.security.private_key;
            incoming.public_key = config.security.public_key;
        }
        // Rotating the keypair must not drop the admin keys - that locks the owner out of remote admin with no
        // recourse but a physical connection. Clearing admin keys still works via a SET that leaves the private
        // key alone and sends an empty list.
        if (isBareKeypairRotation(incoming, config.security)) {
            LOG_INFO("Security set is bare keypair rotation; keeping other security config");
            meshtastic_Config_SecurityConfig rotated = config.security;
            rotated.public_key = incoming.public_key; // usually empty; derived from the private key below
            rotated.private_key = incoming.private_key;
            incoming = rotated;
        }
#if MESHTASTIC_EXCLUDE_PKI || MESHTASTIC_EXCLUDE_XEDDSA
        if (incoming.packet_signature_policy !=
            meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE) {
            incoming.packet_signature_policy =
                meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE;
            const char *warning = "Packet authenticity policy is unavailable on this firmware build";
            LOG_WARN(warning);
            sendWarning(meshtastic_ClientNotification_NotificationType_PACKET_SIGNATURE_POLICY_UNAVAILABLE, warning);
        }
#endif
        config.security = incoming;
        // A remote admin does not get to drop the host's own admin keys.
        AdminKeys::applyHostKeys();
#if !(MESHTASTIC_EXCLUDE_PKI_KEYGEN) && !(MESHTASTIC_EXCLUDE_PKI)
        // First provisioning (no key) generates one; a private key supplied without its public key derives it.
        // A supplied public key that is itself blacklisted is re-derived too, so a restore carrying a whole
        // low-entropy pair cannot skip the check just by populating both fields.
        if (config.security.private_key.size != 32) {
            nodeDB->generateCryptoKeyPair();
        } else if (config.security.public_key.size == 0 || nodeDB->checkLowEntropyPublicKey(config.security.public_key)) {
            // Warn at set time, not after the next reboot, and only when the key really was replaced: a
            // blacklisted public key whose private key derives a clean one is re-derived, and that stuck.
            uint8_t priorPrivateKey[32];
            memcpy(priorPrivateKey, config.security.private_key.bytes, 32);
            const bool keygenSucceeded = nodeDB->generateCryptoKeyPair(priorPrivateKey);
            const bool keyWasReplaced = memcmp(priorPrivateKey, config.security.private_key.bytes, 32) != 0;
            if (keygenSucceeded && keyWasReplaced && nodeDB->keyIsLowEntropy) {
                sendWarning(meshtastic_ClientNotification_NotificationType_LOW_ENTROPY_KEY_RESTORE_REJECTED,
                            LOW_ENTROPY_RESTORE_WARNING);
            }
        }
#endif
        if (config.security.is_managed && !AdminKeys::any()) {
            config.security.is_managed = false;
            const char *warning = "You must provide at least one admin public key to enable managed mode";
            LOG_WARN(warning);
            sendWarning(meshtastic_ClientNotification_NotificationType_MANAGED_MODE_REQUIRES_ADMIN_KEY, warning);
        }
        requiresReboot = !protobufsEqual(&meshtastic_Config_SecurityConfig_msg, &oldSecurity, &config.security);

        changes = SEGMENT_CONFIG | SEGMENT_DEVICESTATE | SEGMENT_NODEDATABASE;

        break;
    }
    case meshtastic_Config_device_ui_tag:
        // NOOP! This is handled by handleStoreDeviceUIConfig
        break;
    }
    if (requiresReboot && !hasOpenEditTransaction) {
        disableBluetooth();
    } // end of switch case which_payload_variant

    saveChanges(changes, requiresReboot, radioAffected);
    if (loraPresetWarnPending)
        warnOnLoraPresetChange(pendingOldLora, pendingNewLora);
    // Inside an edit transaction the queued warnings are flushed once at commit; otherwise emit now.
    if (!hasOpenEditTransaction)
        flushChannelWarnings();
} // end of handleSetConfig

bool AdminModule::handleSetModuleConfig(const meshtastic_ModuleConfig &c)
{
    bool shouldReboot = true;

    switch (c.which_payload_variant) {
    case meshtastic_ModuleConfig_mqtt_tag:
#if MESHTASTIC_EXCLUDE_MQTT
        LOG_WARN("Set module config: MESHTASTIC_EXCLUDE_MQTT defined, skip MQTT config");
        return false;
#else
        LOG_INFO("Set module config: MQTT");
        if (!MQTT::isValidConfig(c.payload_variant.mqtt)) {
            return false;
        }
        moduleConfig.has_mqtt = true;
        {
            auto incoming = c.payload_variant.mqtt;
            writeSecret(incoming.password, sizeof(incoming.password), moduleConfig.mqtt.password);
            shouldReboot = !protobufsEqual(&meshtastic_ModuleConfig_MQTTConfig_msg, &moduleConfig.mqtt, &incoming);
            moduleConfig.mqtt = incoming;
        }
#endif
        break;
    case meshtastic_ModuleConfig_serial_tag:
        LOG_INFO("Set module config: Serial");
        // No architecture guard: the check and the store below must agree on every platform.
        if (!serialConfigIsValid(c.payload_variant.serial)) {
            LOG_ERROR("Invalid serial config");
            return false;
        }
        // No disableBluetooth() here. It is driven by shouldReboot at the end of this function, so
        // a real serial change still disables the radio while a no-op write leaves it alone -
        // calling it eagerly here would disable Bluetooth even when nothing changed.
        moduleConfig.has_serial = true;
        shouldReboot =
            !protobufsEqual(&meshtastic_ModuleConfig_SerialConfig_msg, &moduleConfig.serial, &c.payload_variant.serial);
        moduleConfig.serial = c.payload_variant.serial;
        break;
    case meshtastic_ModuleConfig_external_notification_tag:
        LOG_INFO("Set module config: External Notification");
        moduleConfig.has_external_notification = true;
        moduleConfig.external_notification = c.payload_variant.external_notification;
        break;
    case meshtastic_ModuleConfig_store_forward_tag:
        LOG_INFO("Set module config: Store & Forward");
        moduleConfig.has_store_forward = true;
        moduleConfig.store_forward = c.payload_variant.store_forward;
        break;
    case meshtastic_ModuleConfig_range_test_tag:
        LOG_INFO("Set module config: Range Test");
        moduleConfig.has_range_test = true;
        moduleConfig.range_test = c.payload_variant.range_test;
        break;
    case meshtastic_ModuleConfig_telemetry_tag:
        LOG_INFO("Set module config: Telemetry");
        shouldReboot = !moduleConfig.has_telemetry || !protobufsEqual(&meshtastic_ModuleConfig_TelemetryConfig_msg,
                                                                      &moduleConfig.telemetry, &c.payload_variant.telemetry);
        moduleConfig.has_telemetry = true;
        moduleConfig.telemetry = c.payload_variant.telemetry;
        break;
    case meshtastic_ModuleConfig_canned_message_tag:
        LOG_INFO("Set module config: Canned Message");
        moduleConfig.has_canned_message = true;
        moduleConfig.canned_message = c.payload_variant.canned_message;
        break;
    case meshtastic_ModuleConfig_audio_tag:
        LOG_INFO("Set module config: Audio");
        moduleConfig.has_audio = true;
        moduleConfig.audio = c.payload_variant.audio;
        break;
    case meshtastic_ModuleConfig_remote_hardware_tag:
        LOG_INFO("Set module config: Remote Hardware");
        moduleConfig.has_remote_hardware = true;
        moduleConfig.remote_hardware = c.payload_variant.remote_hardware;
        break;
    case meshtastic_ModuleConfig_neighbor_info_tag:
        LOG_INFO("Set module config: Neighbor Info");
        moduleConfig.has_neighbor_info = true;
        moduleConfig.neighbor_info = c.payload_variant.neighbor_info;
        if (moduleConfig.neighbor_info.update_interval < min_neighbor_info_broadcast_secs) {
            LOG_DEBUG("update_interval too low, set to %d", default_neighbor_info_broadcast_secs);
            moduleConfig.neighbor_info.update_interval = default_neighbor_info_broadcast_secs;
        }
        break;
    case meshtastic_ModuleConfig_detection_sensor_tag:
        LOG_INFO("Set module config: Detection Sensor");
        moduleConfig.has_detection_sensor = true;
        moduleConfig.detection_sensor = c.payload_variant.detection_sensor;
        break;
    case meshtastic_ModuleConfig_ambient_lighting_tag:
        LOG_INFO("Set module config: Ambient Lighting");
        moduleConfig.has_ambient_lighting = true;
        moduleConfig.ambient_lighting = c.payload_variant.ambient_lighting;
        break;
    case meshtastic_ModuleConfig_paxcounter_tag:
        LOG_INFO("Set module config: Paxcounter");
        moduleConfig.has_paxcounter = true;
        moduleConfig.paxcounter = c.payload_variant.paxcounter;
        break;
    case meshtastic_ModuleConfig_statusmessage_tag:
        LOG_INFO("Set module config: StatusMessage");
        moduleConfig.has_statusmessage = true;
        moduleConfig.statusmessage = c.payload_variant.statusmessage;
        shouldReboot = false;
        break;
    case meshtastic_ModuleConfig_traffic_management_tag:
        LOG_INFO("Set module config: Traffic Management");
        moduleConfig.has_traffic_management = true;
        moduleConfig.traffic_management = c.payload_variant.traffic_management;
        break;
    case meshtastic_ModuleConfig_tak_tag:
        LOG_INFO("Set module config: TAK");
        moduleConfig.has_tak = true;
        moduleConfig.tak = c.payload_variant.tak;
        break;
#if !MESHTASTIC_EXCLUDE_BEACON
    case meshtastic_ModuleConfig_mesh_beacon_tag: {
        LOG_INFO("Set module config: MeshBeacon");
        // Sanitize a local copy rather than const_cast-ing the const input (UB if a truly-const
        // object is ever passed); the validated copy is assigned into moduleConfig below.
        auto beaconCfg = c.payload_variant.mesh_beacon;
        MeshBeaconModule::sanitizeConfig(beaconCfg);
        moduleConfig.has_mesh_beacon = true;
        moduleConfig.mesh_beacon = beaconCfg;
        shouldReboot = false;
        // Payload content changed - invalidate the broadcaster's cache.
        if (meshBeaconBroadcastModule) {
            meshBeaconBroadcastModule->invalidateCache();
            meshBeaconBroadcastModule->reschedule();
        }
        break;
    }
#endif
    }
    if (shouldReboot && !hasOpenEditTransaction)
        disableBluetooth();
    // No module config feeds RadioInterface::reconfigure() - that reads config.lora only.
    saveChanges(SEGMENT_MODULECONFIG, shouldReboot, /*radioAffected=*/false);
    return true;
}

void AdminModule::handleSetChannel(const meshtastic_Channel &cc)
{
    const ChannelIndex oldPrimaryIndex = channels.getPrimaryIndex();
    // Snapshot the primary name before setChannel() overwrites it. getName() returns either the
    // stored name or, for an unnamed channel, a modem-preset display name ("MediumTurbo", 11 chars,
    // is the longest today), so this is sized well clear of both. Truncation here would compare
    // equal on a name change and silently skip a needed radio reload, so keep the headroom.
    char oldPrimaryName[32];
    static_assert(sizeof(meshtastic_ChannelSettings::name) <= sizeof(oldPrimaryName),
                  "oldPrimaryName must hold any stored channel name without truncating");
    snprintf(oldPrimaryName, sizeof(oldPrimaryName), "%s", channels.getName(oldPrimaryIndex));

    channels.setChannel(cc);
    if (channels.ensureLicensedOperation()) {
        warnLicensedMode();
    }
    // Refresh derived state (primaryIndex in particular) BEFORE the precision clamp below. usesPublicKey()
    // resolves a secondary channel's key against the primary, so it must see the post-update primaryIndex;
    // running the clamp first could evaluate secondaries against the previous primary and skip the clamp/warning.
    channels.onConfigChanged(); // tell the radios about this change

    // Persist the public-key precision clamp for all channels that may be affected (e.g. secondaries
    // that inherit a now-public primary key) and warn the client once if anything was coarsened.
    bool clamped = false;
    for (uint8_t i = 0; i < channels.getNumChannels(); i++) {
        meshtastic_Channel &ch = channels.getByIndex(i);
        if (ch.role == meshtastic_Channel_Role_DISABLED || !ch.settings.has_module_settings)
            continue;
        uint32_t allowed = getPositionPrecisionForChannel(i);
        if (allowed != ch.settings.module_settings.position_precision) {
            ch.settings.module_settings.position_precision = allowed;
            clamped = true;
        }
    }
    if (clamped)
        sendWarning(meshtastic_ClientNotification_NotificationType_PUBLIC_CHANNEL_POSITION_PRECISION_REDUCED,
                    publicChannelPrecisionMessage);
    const ChannelIndex newPrimaryIndex = channels.getPrimaryIndex();
    const bool usesChannelNameForFrequency = config.lora.override_frequency == 0 && RadioInterface::uses_default_frequency_slot &&
                                             getRegion(config.lora.region)->overrideSlot == OVERRIDE_SLOT_DEFAULT_CHANNEL_HASH;
    const bool radioAffected = usesChannelNameForFrequency && (oldPrimaryIndex != newPrimaryIndex ||
                                                               strcmp(oldPrimaryName, channels.getName(newPrimaryIndex)) != 0);
    saveChanges(SEGMENT_CHANNELS, false, radioAffected);
    warnOnChannelSet(channels.getByIndex(cc.index)); // passes the saved channel
    // Inside an edit transaction the queued warnings are flushed once at commit; otherwise emit now.
    if (!hasOpenEditTransaction)
        flushChannelWarnings();
}

/**
 * Getters
 */

void AdminModule::handleGetOwner(const meshtastic_MeshPacket &req)
{
    if (req.decoded.want_response) {
        // We create the reply here
        meshtastic_AdminMessage res = meshtastic_AdminMessage_init_default;
        res.get_owner_response = owner;

        res.which_payload_variant = meshtastic_AdminMessage_get_owner_response_tag;
        setPassKey(&res);
        myReply = allocDataProtobuf(res);
        if (!myReply) {
            return;
        }
        if (req.pki_encrypted) {
            myReply->pki_encrypted = true;
        }
    }
}

void AdminModule::handleGetConfig(const meshtastic_MeshPacket &req, const uint32_t configType)
{
    meshtastic_AdminMessage res = meshtastic_AdminMessage_init_default;

    if (req.decoded.want_response) {
        switch (configType) {
        case meshtastic_AdminMessage_ConfigType_DEVICE_CONFIG:
            LOG_INFO("Get config: Device");
            res.get_config_response.which_payload_variant = meshtastic_Config_device_tag;
            res.get_config_response.payload_variant.device = config.device;
            break;
        case meshtastic_AdminMessage_ConfigType_POSITION_CONFIG:
            LOG_INFO("Get config: Position");
            res.get_config_response.which_payload_variant = meshtastic_Config_position_tag;
            res.get_config_response.payload_variant.position = config.position;
            break;
        case meshtastic_AdminMessage_ConfigType_POWER_CONFIG:
            LOG_INFO("Get config: Power");
            res.get_config_response.which_payload_variant = meshtastic_Config_power_tag;
            res.get_config_response.payload_variant.power = config.power;
            break;
        case meshtastic_AdminMessage_ConfigType_NETWORK_CONFIG:
            LOG_INFO("Get config: Network");
            res.get_config_response.which_payload_variant = meshtastic_Config_network_tag;
            res.get_config_response.payload_variant.network = config.network;
            if (req.from != 0)
                strncpy(res.get_config_response.payload_variant.network.wifi_psk, secretReserved,
                        sizeof(res.get_config_response.payload_variant.network.wifi_psk));
            break;
        case meshtastic_AdminMessage_ConfigType_DISPLAY_CONFIG:
            LOG_INFO("Get config: Display");
            res.get_config_response.which_payload_variant = meshtastic_Config_display_tag;
            res.get_config_response.payload_variant.display = config.display;
            break;
        case meshtastic_AdminMessage_ConfigType_LORA_CONFIG:
            LOG_INFO("Get config: LoRa");
            res.get_config_response.which_payload_variant = meshtastic_Config_lora_tag;
            res.get_config_response.payload_variant.lora = config.lora;
            break;
        case meshtastic_AdminMessage_ConfigType_BLUETOOTH_CONFIG:
            LOG_INFO("Get config: Bluetooth");
            res.get_config_response.which_payload_variant = meshtastic_Config_bluetooth_tag;
            res.get_config_response.payload_variant.bluetooth = config.bluetooth;
            break;
        case meshtastic_AdminMessage_ConfigType_SECURITY_CONFIG:
            LOG_INFO("Get config: Security");
            res.get_config_response.which_payload_variant = meshtastic_Config_security_tag;
            res.get_config_response.payload_variant.security = config.security;
            // The device identity private key is backup material for the local owner only. A local
            // admin client sets from == 0 (BLE/USB/TCP); never return the key to a remote requester,
            // even an authorized one, since it would travel over the air. public_key/admin_key are
            // public and stay put.
            if (req.from != 0) {
                auto &sec = res.get_config_response.payload_variant.security;
                memset(sec.private_key.bytes, 0, sizeof(sec.private_key.bytes));
                sec.private_key.size = 0;
            }
            break;
        case meshtastic_AdminMessage_ConfigType_SESSIONKEY_CONFIG:
            LOG_INFO("Get config: Sessionkey");
            res.get_config_response.which_payload_variant = meshtastic_Config_sessionkey_tag;
            break;
        case meshtastic_AdminMessage_ConfigType_DEVICEUI_CONFIG:
            // NOOP! This is handled by handleGetDeviceUIConfig
            res.get_config_response.which_payload_variant = meshtastic_Config_device_ui_tag;
            break;
        }
        // NOTE: The phone app needs to know the ls_secs value so it can properly expect sleep behavior.
        // So even if we internally use 0 to represent 'use default' we still need to send the value we are
        // using to the app (so that even old phone apps work with new device loads).
        // r.get_radio_response.preferences.ls_secs = getPref_ls_secs();
        // hideSecret(r.get_radio_response.preferences.wifi_ssid); // hmm - leave public for now, because only minimally
        // private and useful for users to know current provisioning)
        // hideSecret(r.get_radio_response.preferences.wifi_password); r.get_config_response.which_payloadVariant =
        // Config_ModuleConfig_telemetry_tag;
        res.which_payload_variant = meshtastic_AdminMessage_get_config_response_tag;
        setPassKey(&res);
        myReply = allocDataProtobuf(res);
        if (!myReply) {
            return;
        }
        if (req.pki_encrypted) {
            myReply->pki_encrypted = true;
        }
    }
}

void AdminModule::handleGetModuleConfig(const meshtastic_MeshPacket &req, const uint32_t configType)
{
    meshtastic_AdminMessage res = meshtastic_AdminMessage_init_default;

    if (req.decoded.want_response) {
        const char *configName = "?";
        switch (configType) {
        case meshtastic_AdminMessage_ModuleConfigType_MQTT_CONFIG:
            configName = "MQTT";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_mqtt_tag;
            res.get_module_config_response.payload_variant.mqtt = moduleConfig.mqtt;
            if (req.from != 0)
                strncpy(res.get_module_config_response.payload_variant.mqtt.password, secretReserved,
                        sizeof(res.get_module_config_response.payload_variant.mqtt.password));
            break;
        case meshtastic_AdminMessage_ModuleConfigType_SERIAL_CONFIG:
            configName = "Serial";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_serial_tag;
            res.get_module_config_response.payload_variant.serial = moduleConfig.serial;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_EXTNOTIF_CONFIG:
            configName = "External Notification";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_external_notification_tag;
            res.get_module_config_response.payload_variant.external_notification = moduleConfig.external_notification;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_STOREFORWARD_CONFIG:
            configName = "Store & Forward";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_store_forward_tag;
            res.get_module_config_response.payload_variant.store_forward = moduleConfig.store_forward;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_RANGETEST_CONFIG:
            configName = "Range Test";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_range_test_tag;
            res.get_module_config_response.payload_variant.range_test = moduleConfig.range_test;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_TELEMETRY_CONFIG:
            configName = "Telemetry";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_telemetry_tag;
            res.get_module_config_response.payload_variant.telemetry = moduleConfig.telemetry;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_CANNEDMSG_CONFIG:
            configName = "Canned Message";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_canned_message_tag;
            res.get_module_config_response.payload_variant.canned_message = moduleConfig.canned_message;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_AUDIO_CONFIG:
            configName = "Audio";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_audio_tag;
            res.get_module_config_response.payload_variant.audio = moduleConfig.audio;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_REMOTEHARDWARE_CONFIG:
            configName = "Remote Hardware";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_remote_hardware_tag;
            res.get_module_config_response.payload_variant.remote_hardware = moduleConfig.remote_hardware;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_NEIGHBORINFO_CONFIG:
            configName = "Neighbor Info";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_neighbor_info_tag;
            res.get_module_config_response.payload_variant.neighbor_info = moduleConfig.neighbor_info;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_DETECTIONSENSOR_CONFIG:
            configName = "Detection Sensor";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_detection_sensor_tag;
            res.get_module_config_response.payload_variant.detection_sensor = moduleConfig.detection_sensor;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_AMBIENTLIGHTING_CONFIG:
            configName = "Ambient Lighting";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_ambient_lighting_tag;
            res.get_module_config_response.payload_variant.ambient_lighting = moduleConfig.ambient_lighting;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_PAXCOUNTER_CONFIG:
            configName = "Paxcounter";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_paxcounter_tag;
            res.get_module_config_response.payload_variant.paxcounter = moduleConfig.paxcounter;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_STATUSMESSAGE_CONFIG:
            configName = "StatusMessage";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_statusmessage_tag;
            res.get_module_config_response.payload_variant.statusmessage = moduleConfig.statusmessage;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_TRAFFICMANAGEMENT_CONFIG:
            configName = "Traffic Management";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_traffic_management_tag;
            res.get_module_config_response.payload_variant.traffic_management = moduleConfig.traffic_management;
            break;
        case meshtastic_AdminMessage_ModuleConfigType_TAK_CONFIG:
            configName = "TAK";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_tak_tag;
            res.get_module_config_response.payload_variant.tak = moduleConfig.tak;
            break;
#if !MESHTASTIC_EXCLUDE_BEACON
        case meshtastic_AdminMessage_ModuleConfigType_MESHBEACON_CONFIG:
            configName = "MeshBeacon";
            res.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_mesh_beacon_tag;
            res.get_module_config_response.payload_variant.mesh_beacon = moduleConfig.mesh_beacon;
            break;
#endif
        }
        LOG_INFO("Get module config: %s", configName);

        // NOTE: The phone app needs to know the ls_secsvalue so it can properly expect sleep behavior.
        // So even if we internally use 0 to represent 'use default' we still need to send the value we are
        // using to the app (so that even old phone apps work with new device loads).
        // r.get_radio_response.preferences.ls_secs = getPref_ls_secs();
        // hideSecret(r.get_radio_response.preferences.wifi_ssid); // hmm - leave public for now, because only minimally
        // private and useful for users to know current provisioning)
        // hideSecret(r.get_radio_response.preferences.wifi_password); r.get_config_response.which_payloadVariant =
        // Config_ModuleConfig_telemetry_tag;
        res.which_payload_variant = meshtastic_AdminMessage_get_module_config_response_tag;
        setPassKey(&res);
        myReply = allocDataProtobuf(res);
        if (!myReply) {
            return;
        }
        if (req.pki_encrypted) {
            myReply->pki_encrypted = true;
        }
    }
}

void AdminModule::handleGetNodeRemoteHardwarePins(const meshtastic_MeshPacket &req)
{
    meshtastic_AdminMessage r = meshtastic_AdminMessage_init_default;
    r.which_payload_variant = meshtastic_AdminMessage_get_node_remote_hardware_pins_response_tag;
    for (uint8_t i = 0; i < devicestate.node_remote_hardware_pins_count; i++) {
        if (devicestate.node_remote_hardware_pins[i].node_num == 0 || !devicestate.node_remote_hardware_pins[i].has_pin) {
            continue;
        }
        r.get_node_remote_hardware_pins_response.node_remote_hardware_pins[i] = devicestate.node_remote_hardware_pins[i];
    }
    for (uint8_t i = 0; i < moduleConfig.remote_hardware.available_pins_count; i++) {
        if (!moduleConfig.remote_hardware.available_pins[i].gpio_pin) {
            continue;
        }
        meshtastic_NodeRemoteHardwarePin nodePin = meshtastic_NodeRemoteHardwarePin_init_default;
        nodePin.node_num = nodeDB->getNodeNum();
        nodePin.pin = moduleConfig.remote_hardware.available_pins[i];
        r.get_node_remote_hardware_pins_response.node_remote_hardware_pins[i + 12] = nodePin;
    }
    setPassKey(&r);
    myReply = allocDataProtobuf(r);
    if (!myReply) {
        return;
    }
    if (req.pki_encrypted) {
        myReply->pki_encrypted = true;
    }
}

void AdminModule::handleGetDeviceMetadata(const meshtastic_MeshPacket &req)
{
#if WARM_NODE_COUNT > 0 && MESHTASTIC_NODEDB_MIGRATION_VERBOSE
    // Debug aid: dump the warm tier to the console on a local metadata request
    // (e.g. `meshtastic --info` over USB/BLE). Gated to req.from == 0 so remote
    // or admin polling can't spam the console.
    if (nodeDB && req.from == 0)
        nodeDB->warmStore.dumpToLog("admin get_metadata");
#endif
    meshtastic_AdminMessage r = meshtastic_AdminMessage_init_default;
    r.get_device_metadata_response = getDeviceMetadata();
    r.which_payload_variant = meshtastic_AdminMessage_get_device_metadata_response_tag;
    setPassKey(&r);
    myReply = allocDataProtobuf(r);
    if (!myReply) {
        return;
    }
    if (req.pki_encrypted) {
        myReply->pki_encrypted = true;
    }
}

void AdminModule::handleGetDeviceConnectionStatus(const meshtastic_MeshPacket &req)
{
    meshtastic_AdminMessage r = meshtastic_AdminMessage_init_default;

    meshtastic_DeviceConnectionStatus conn = meshtastic_DeviceConnectionStatus_init_zero;

#if HAS_WIFI
    conn.has_wifi = true;
    conn.wifi.has_status = true;
#ifdef ARCH_PORTDUINO
    conn.wifi.status.is_connected = true;
#else
    conn.wifi.status.is_connected = WiFi.status() == WL_CONNECTED;
#endif
    strncpy(conn.wifi.ssid, config.network.wifi_ssid, 33);
    if (conn.wifi.status.is_connected) {
        conn.wifi.rssi = WiFi.RSSI();
        conn.wifi.status.ip_address = WiFi.localIP();
#ifndef MESHTASTIC_EXCLUDE_MQTT
        conn.wifi.status.is_mqtt_connected = mqtt && mqtt->isConnectedDirectly();
#endif
        conn.wifi.status.is_syslog_connected = false; // FIXME wire this up
    }
#endif

#if HAS_ETHERNET && !defined(USE_WS5500) && !defined(USE_CH390D)
    conn.has_ethernet = true;
    conn.ethernet.has_status = true;
    if (Ethernet.linkStatus() == LinkON) {
        conn.ethernet.status.is_connected = true;
        conn.ethernet.status.ip_address = Ethernet.localIP();
#if !MESHTASTIC_EXCLUDE_MQTT
        conn.ethernet.status.is_mqtt_connected = mqtt && mqtt->isConnectedDirectly();
#endif
        conn.ethernet.status.is_syslog_connected = false; // FIXME wire this up
    } else {
        conn.ethernet.status.is_connected = false;
    }
#endif

#if HAS_BLUETOOTH
    conn.has_bluetooth = true;
    conn.bluetooth.pin = config.bluetooth.fixed_pin;
#ifdef ARCH_ESP32
    if (config.bluetooth.enabled && nimbleBluetooth) {
        conn.bluetooth.is_connected = nimbleBluetooth->isConnected();
        conn.bluetooth.rssi = nimbleBluetooth->getRssi();
    }
#elif defined(ARCH_NRF52)
    if (config.bluetooth.enabled && nrf52Bluetooth) {
        conn.bluetooth.is_connected = nrf52Bluetooth->isConnected();
    }
#elif defined(MESHTASTIC_LINUX_BLE)
    if (config.bluetooth.enabled && linuxBluetooth) {
        conn.bluetooth.is_connected = linuxBluetooth->isConnected();
        conn.bluetooth.rssi = linuxBluetooth->getRssi();
    }
#endif
#endif
    conn.has_serial = true; // No serial-less devices
#if !MESHTASTIC_EXCLUDE_POWER_FSM
    conn.serial.is_connected = powerFSM.getState() == &stateSERIAL;
#else
    conn.serial.is_connected = powerFSM.getState();
#endif
    conn.serial.baud = SERIAL_BAUD;

    r.get_device_connection_status_response = conn;
    r.which_payload_variant = meshtastic_AdminMessage_get_device_connection_status_response_tag;
    setPassKey(&r);
    myReply = allocDataProtobuf(r);
    if (!myReply) {
        return;
    }
    if (req.pki_encrypted) {
        myReply->pki_encrypted = true;
    }
}

void AdminModule::handleGetChannel(const meshtastic_MeshPacket &req, uint32_t channelIndex)
{
    if (req.decoded.want_response) {
        // We create the reply here
        meshtastic_AdminMessage r = meshtastic_AdminMessage_init_default;
        r.get_channel_response = channels.getByIndex(channelIndex);
        r.which_payload_variant = meshtastic_AdminMessage_get_channel_response_tag;
        setPassKey(&r);
        myReply = allocDataProtobuf(r);
        if (!myReply) {
            return;
        }
        if (req.pki_encrypted) {
            myReply->pki_encrypted = true;
        }
    }
}

void AdminModule::handleGetDeviceUIConfig(const meshtastic_MeshPacket &req)
{
    meshtastic_AdminMessage r = meshtastic_AdminMessage_init_default;
    r.which_payload_variant = meshtastic_AdminMessage_get_ui_config_response_tag;
    r.get_ui_config_response = uiconfig;
    myReply = allocDataProtobuf(r);
    if (!myReply) {
        return;
    }
    if (req.pki_encrypted) {
        myReply->pki_encrypted = true;
    }
}

void AdminModule::reboot(int32_t seconds)
{
    if (screen)
        screen->showSimpleBanner("Rebooting...", 0); // stays on screen
    requestReboot(seconds);
}

// Without this, a commit that never arrives leaves the transaction open forever and every later
// config write from any client is applied, acknowledged, and then never saved.
void AdminModule::expireStaleEditTransaction()
{
    if (!hasOpenEditTransaction || Throttle::isWithinTimespanMs(editTransactionActivityMs, EDIT_TRANSACTION_IDLE_MS))
        return;

    LOG_WARN("Edit transaction abandoned for %us; committing what it applied", EDIT_TRANSACTION_IDLE_MS / 1000);
    hasOpenEditTransaction = false;
    int segments = deferredEditSegments;
    deferredEditSegments = 0;
    // Same consume-and-clear as a real commit: an abandoned transaction must not leave its
    // decisions behind for the next one.
    const bool expiredReboot = deferredShouldReboot, expiredRadio = deferredRadioAffected;
    deferredShouldReboot = false;
    deferredRadioAffected = false;
    disable();
    // Boot-only changes must still take effect if the client disappears. Persisting without this
    // reboot would leave runtime behavior out of sync with the stored configuration.
    if (expiredReboot)
        disableBluetooth();
    if (segments)
        saveChanges(segments, expiredReboot, expiredRadio);
    flushChannelWarnings();
}

int32_t AdminModule::runOnce()
{
    expireStaleEditTransaction();
    if (!hasOpenEditTransaction)
        return disable();

    // Sleep out whatever is left of the idle window. Subtraction-first, so this is exact across the
    // millis() wrap; Throttle has no "time remaining" helper, only the boolean predicates, and the
    // remainder is what OSThread wants back.
    //
    // The 1ms fallback is not dead: expireStaleEditTransaction() above read millis() a moment
    // earlier, so the window can tip over between its read and this one, leaving the transaction
    // open with elapsed >= the window. Without the guard that subtraction underflows to ~49.7 days.
    // Rescheduling 1ms out lets the next tick see it as expired and close it.
    const uint32_t elapsed = millis() - editTransactionActivityMs;
    return elapsed < EDIT_TRANSACTION_IDLE_MS ? EDIT_TRANSACTION_IDLE_MS - elapsed : 1;
}

// radioAffected is mandatory here - see the note on the declaration in AdminModule.h for why it
// must not be allowed to default now that the deferred transaction flags accumulate it.
void AdminModule::saveChanges(int saveWhat, bool shouldReboot, bool radioAffected)
{
#ifdef PIO_UNIT_TESTING
    lastSaveWhatForTest = saveWhat;
#endif
    // The one thing menus have no concept of: while a remote-admin edit transaction is open the
    // write is deferred to the commit, so a multi-field set doesn't hit flash once per field.
    // Remember what the deferred sets asked for, so the commit can honour it rather than falling
    // back to the parameter defaults and rebooting for e.g. a display-only batch.
    if (hasOpenEditTransaction) {
        deferredShouldReboot |= shouldReboot;
        deferredRadioAffected |= radioAffected;
        LOG_INFO("Delay save of changes to disk until the open transaction is committed");
        editTransactionActivityMs = millis(); // still in use, so not the abandoned kind we time out
        enabled = true;
        setIntervalFromNow(EDIT_TRANSACTION_IDLE_MS);
        deferredEditSegments |= saveWhat;
        return;
    }
    LOG_INFO("Save changes to disk");
    // reboot() rather than the CONFIG_APPLY_REBOOT flag: AdminModule also raises its own
    // "Rebooting..." banner, which applyConfigChange() deliberately knows nothing about.
    service->applyConfigChange(saveWhat, radioAffected ? CONFIG_APPLY_RADIO : CONFIG_APPLY_NONE);
    if (shouldReboot) {
        reboot(DEFAULT_REBOOT_SECONDS);
    }
}

void AdminModule::handleStoreDeviceUIConfig(const meshtastic_DeviceUIConfig &uicfg)
{
#if HAS_SCREEN
    nodeDB->saveProto("/prefs/uiconfig.proto", meshtastic_DeviceUIConfig_size, &meshtastic_DeviceUIConfig_msg, &uicfg);
#endif
}

// Unset, or set to nothing but whitespace - the two ways a client can leave a name field empty.
static bool isBlankName(const char *start)
{
    while (*start && isspace((unsigned char)*start))
        start++;
    return *start == '\0';
}

bool AdminModule::handleSetHamMode(const meshtastic_HamParameters &p)
{
    // Validate ham parameters before setting since this would bypass validation in the owner struct.

    // The call sign is the station ID the whole licensed mode is built around, so it is required;
    // without it we would license a node that never identifies itself on the air.
    if (isBlankName(p.call_sign)) {
        LOG_WARN("Rejected ham call_sign: needs 1+ non-whitespace char");
        return false;
    }

    // Set call sign and override lora limitations for licensed use. An optional long_name rides
    // behind the call sign with the "//" separator hams already use on the air.
    // e.g. call_sign "N0CALL" plus long_name "Attic Heltec" becomes "N0CALL//Attic Heltec".
    if (!isBlankName(p.long_name))
        snprintf(owner.long_name, sizeof(owner.long_name), "%s//%s", p.call_sign, p.long_name);
    else
        strncpy(owner.long_name, p.call_sign, sizeof(owner.long_name));
    owner.long_name[sizeof(owner.long_name) - 1] = '\0';
    clampLongName(owner.long_name, sizeof(owner.long_name));
    // short_name is optional per the schema, so a blank one keeps the name the node already had
    if (!isBlankName(p.short_name)) {
        strncpy(owner.short_name, p.short_name, sizeof(owner.short_name));
        owner.short_name[sizeof(owner.short_name) - 1] = '\0';
        sanitizeUtf8(owner.short_name, sizeof(owner.short_name));
    }
    owner.is_licensed = true;
    config.lora.override_duty_cycle = true;
    config.lora.tx_power = p.tx_power;
    config.lora.override_frequency = p.frequency;
    // Set node info broadcast interval to 10 minutes
    // For FCC minimum call-sign announcement
    config.device.node_info_broadcast_secs = 600;

    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_LOCAL_ONLY;
    // Remove PSK of primary channel for plaintext amateur usage

#if !(MESHTASTIC_EXCLUDE_PKI_KEYGEN || MESHTASTIC_EXCLUDE_PKI)
    if (config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
        const bool identityWillMigrate = licensedIdentityWillMigrate();
        if (identityWillMigrate)
            sendWarning(meshtastic_ClientNotification_NotificationType_LICENSED_IDENTITY_WILL_CHANGE,
                        licensedIdentityMigrationMessage);
        nodeDB->generateCryptoKeyPair();
        if (identityWillMigrate)
            nodeDB->licensedIdentityMigrationPending = false;
    }
#endif

    if (channels.ensureLicensedOperation()) {
        warnLicensedMode();
    }
    channels.onConfigChanged();

    if (strcmp(p.call_sign, "N0CALL") == 0) {
        config.lora.tx_enabled = false;
    }

    service->reloadOwner(false);
    // HAM mode rewrites config.lora.tx_enabled and strips channel PSKs - genuinely a radio change.
    saveChanges(SEGMENT_CONFIG | SEGMENT_NODEDATABASE | SEGMENT_DEVICESTATE | SEGMENT_CHANNELS, /*shouldReboot=*/true,
                /*radioAffected=*/true);
    return true;
}

AdminModule::AdminModule()
    : ProtobufModule("Admin", meshtastic_PortNum_ADMIN_APP, &meshtastic_AdminMessage_msg), concurrency::OSThread("AdminTimeout")
{
    disable();
    // restrict to the admin channel for rx
    // boundChannel = Channels::adminChannel;
}

void AdminModule::setPassKey(meshtastic_AdminMessage *res)
{
    // Regenerate once there is no session yet or the current key is older than 150s. session_time
    // holds millis(); the Throttle check is rollover-safe, unlike the previous seconds comparison.
    if (!sessionPasskeyValid || !Throttle::isWithinTimespanMs(session_time, 150 * 1000UL)) {
        // Session passkey authenticates admin replies, so it must be unpredictable: prefer the
        // hardware RNG, falling back to the seeded CSPRNG only when no hardware source exists.
        // Hold cryptLock like the signing path does: this runs on the admin receive path, which on
        // nRF52 is the BLE task, and the fill toggles the CC310 that packet crypto also uses while
        // the CryptRNG state is shared with signing.
        {
            concurrency::LockGuard g(cryptLock);
            if (!HardwareRNG::fill(session_passkey, sizeof(session_passkey)))
                CryptRNG.rand(session_passkey, sizeof(session_passkey));
        }
        session_time = millis();
        sessionPasskeyValid = true;
    }
    memcpy(res->session_passkey.bytes, session_passkey, 8);
    res->session_passkey.size = 8;
    LOG_TRACE("Set session passkey %02x%02x%02x%02x%02x%02x%02x%02x", session_passkey[0], session_passkey[1], session_passkey[2],
              session_passkey[3], session_passkey[4], session_passkey[5], session_passkey[6], session_passkey[7]);
    // if halfway to session_expire, regenerate session_passkey, reset the timeout
    // set the key in the packet
}

bool AdminModule::checkPassKey(meshtastic_AdminMessage *res)
{ // check that the key in the packet is still valid
    [[maybe_unused]] const uint8_t *in = res->session_passkey.bytes;
    LOG_TRACE("Session passkey in %02x%02x%02x%02x%02x%02x%02x%02x, expected %02x%02x%02x%02x%02x%02x%02x%02x", in[0], in[1],
              in[2], in[3], in[4], in[5], in[6], in[7], session_passkey[0], session_passkey[1], session_passkey[2],
              session_passkey[3], session_passkey[4], session_passkey[5], session_passkey[6], session_passkey[7]);
    // Key is valid for 300s from issue; sessionPasskeyValid guards an unissued session.
    return (sessionPasskeyValid && Throttle::isWithinTimespanMs(session_time, 300 * 1000UL) && res->session_passkey.size == 8 &&
            memcmp(res->session_passkey.bytes, session_passkey, 8) == 0);
}

bool AdminModule::messageIsResponse(const meshtastic_AdminMessage *r)
{
    if (r->which_payload_variant == meshtastic_AdminMessage_get_channel_response_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_owner_response_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_config_response_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_module_config_response_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_canned_message_module_messages_response_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_device_metadata_response_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_ringtone_response_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_device_connection_status_response_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_node_remote_hardware_pins_response_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_ui_config_response_tag)
        return true;
    else
        return false;
}

// The response variant that answers a getter request, or 0 if the request has none.
static pb_size_t adminResponseForRequest(pb_size_t requestVariant)
{
    switch (requestVariant) {
    case meshtastic_AdminMessage_get_channel_request_tag:
        return meshtastic_AdminMessage_get_channel_response_tag;
    case meshtastic_AdminMessage_get_owner_request_tag:
        return meshtastic_AdminMessage_get_owner_response_tag;
    case meshtastic_AdminMessage_get_config_request_tag:
        return meshtastic_AdminMessage_get_config_response_tag;
    case meshtastic_AdminMessage_get_module_config_request_tag:
        return meshtastic_AdminMessage_get_module_config_response_tag;
    case meshtastic_AdminMessage_get_canned_message_module_messages_request_tag:
        return meshtastic_AdminMessage_get_canned_message_module_messages_response_tag;
    case meshtastic_AdminMessage_get_device_metadata_request_tag:
        return meshtastic_AdminMessage_get_device_metadata_response_tag;
    case meshtastic_AdminMessage_get_ringtone_request_tag:
        return meshtastic_AdminMessage_get_ringtone_response_tag;
    case meshtastic_AdminMessage_get_device_connection_status_request_tag:
        return meshtastic_AdminMessage_get_device_connection_status_response_tag;
    case meshtastic_AdminMessage_get_node_remote_hardware_pins_request_tag:
        return meshtastic_AdminMessage_get_node_remote_hardware_pins_response_tag;
    case meshtastic_AdminMessage_get_ui_config_request_tag:
        return meshtastic_AdminMessage_get_ui_config_response_tag;
    default:
        return 0;
    }
}

void AdminModule::noteOutgoingAdminRequest(const meshtastic_MeshPacket &p)
{
    if (p.which_payload_variant != meshtastic_MeshPacket_decoded_tag || p.decoded.portnum != meshtastic_PortNum_ADMIN_APP)
        return;
    // Local admin is answered in-process, and a broadcast is never a request to one remote.
    if (p.to == 0 || isBroadcast(p.to) || p.to == nodeDB->getNodeNum())
        return;

    meshtastic_AdminMessage admin = meshtastic_AdminMessage_init_zero;
    if (!pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_AdminMessage_msg, &admin))
        return;
    const pb_size_t responseVariant = adminResponseForRequest(admin.which_payload_variant);
    if (!responseVariant)
        return; // not a getter whose response we can pair

    // Pin the key perhapsEncode will actually encrypt to, resolved the same way it resolves it.
    // p.public_key is NOT it: nothing populates that field on the outgoing path (only perhapsDecode
    // sets it, on RX), so reading it here pinned nothing and left `from` as the sole check.
    bool keyValid = false;
    meshtastic_NodeInfoLite_public_key_t destKey = {0, {0}};
#if !(MESHTASTIC_EXCLUDE_PKI)
    const bool haveDestKey = nodeDB->copyPublicKey(p.to, destKey);
    keyValid = haveDestKey && wouldEncryptWithPKC(&p, p.channel, haveDestKey);
#endif

    // One entry per request (a client sends N indexed get_channel requests, each answered once, so
    // entries must not merge). Free slot, else evict the oldest by rollover-safe elapsed time.
    OutstandingAdminRequest *slot = nullptr;
    for (auto &o : outstandingAdminRequests)
        if (o.to == 0) {
            slot = &o;
            break;
        }
    if (!slot) {
        const uint32_t now = millis();
        slot = &outstandingAdminRequests[0];
        for (auto &o : outstandingAdminRequests)
            if ((uint32_t)(now - o.sentAtMs) > (uint32_t)(now - slot->sentAtMs))
                slot = &o;
    }

    slot->to = p.to;
    slot->requestId = p.id;
    slot->sentAtMs = millis();
    slot->expectedResponse = responseVariant;
    slot->moduleConfigType = admin.which_payload_variant == meshtastic_AdminMessage_get_module_config_request_tag
                                 ? (uint8_t)admin.get_module_config_request
                                 : 0;
    slot->keyValid = keyValid;
    if (keyValid)
        memcpy(slot->key, destKey.bytes, 32);
    else
        memset(slot->key, 0, 32);
    LOG_DEBUG("Admin request sent to 0x%08x, expect response", p.to);
}

bool AdminModule::responseIsSolicited(const meshtastic_MeshPacket &mp, pb_size_t responseVariant, pb_size_t moduleConfigTag)
{
    // Scan every entry: several requests for the same variant may differ only in pinning, and an
    // unpinned one still authorizes the response even if a pinned one does not.
    for (auto &o : outstandingAdminRequests) {
        if (o.to != mp.from || o.expectedResponse != responseVariant)
            continue;
        // mp.from is unauthenticated, so also require the response to echo our request's packet id
        // (setReplyTo puts it in decoded.request_id). A blind injector must now guess it. Id 0 is
        // no token at all - an omitted request_id decodes to 0 - so such a slot never matches.
        if (o.requestId == 0 || mp.decoded.request_id != o.requestId)
            continue;
        if (!Throttle::isWithinTimespanMs(o.sentAtMs, kOutstandingAdminRequestMs)) {
            o.to = 0; // lapsed; free the slot and keep looking for another live match
            continue;
        }
        // A request pinned to a PKC key must be answered over PKC by that same key.
        if (o.keyValid && (!mp.pki_encrypted || mp.public_key.size != 32 || memcmp(mp.public_key.bytes, o.key, 32) != 0))
            continue;
        // remote_hardware is the only module config that mutates state (the pin table), so require
        // it to answer a request for that exact subtype, not just any get_module_config_request.
        if (moduleConfigTag == meshtastic_ModuleConfig_remote_hardware_tag &&
            o.moduleConfigType != meshtastic_AdminMessage_ModuleConfigType_REMOTEHARDWARE_CONFIG)
            continue;
        o.to = 0; // consume: one request authorizes one response, no replay within the window
        return true;
    }
    return false;
}

bool AdminModule::messageIsRequest(const meshtastic_AdminMessage *r)
{
    if (r->which_payload_variant == meshtastic_AdminMessage_get_channel_request_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_owner_request_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_config_request_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_module_config_request_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_canned_message_module_messages_request_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_device_metadata_request_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_ringtone_request_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_device_connection_status_request_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_node_remote_hardware_pins_request_tag ||
        r->which_payload_variant == meshtastic_AdminMessage_get_ui_config_request_tag)
        return true;
    else
        return false;
}

void AdminModule::handleSendInputEvent(const meshtastic_AdminMessage_InputEvent &inputEvent)
{
    LOG_TRACE("Processing input event: event_code=%u, kb_char=%u, touch_x=%u, touch_y=%u", inputEvent.event_code,
              inputEvent.kb_char, inputEvent.touch_x, inputEvent.touch_y);

    // Create InputEvent for injection.
    //
    // `.source` MUST be a non-null C string: the LOG_INFO below formats it
    // with %s, and passing NULL to the esp-log formatter crashes with
    // Guru Meditation LoadProhibited at strlen(NULL). Other InputBroker
    // sources (buttons, rotary) always set this; the admin path was the
    // only one leaving it default-null.
    InputEvent event = {.source = "admin",
                        .inputEvent = (input_broker_event)inputEvent.event_code,
                        .kbchar = (unsigned char)inputEvent.kb_char,
                        .touchX = inputEvent.touch_x,
                        .touchY = inputEvent.touch_y};

    // Log the event being injected
    LOG_INFO("Injecting input event from admin: source=%s, event=%u, char=%c(%u), touch=(%u,%u)", event.source, event.inputEvent,
             (event.kbchar >= 32 && event.kbchar <= 126) ? event.kbchar : '?', event.kbchar, event.touchX, event.touchY);

    // Wake the device if asleep
    powerFSM.trigger(EVENT_INPUT);

#if HAS_MUI_MIRROR
    // MUI builds never construct an InputBroker (Modules.cpp skips it when
    // displaymode is COLOR), so remote input reaches the LVGL UI directly.
    if (graphics::muiInjectInputEvent(inputEvent.event_code, inputEvent.kb_char, inputEvent.touch_x, inputEvent.touch_y))
        return;
#endif

#if !defined(MESHTASTIC_EXCLUDE_INPUTBROKER)
    // Inject the event through InputBroker
    if (inputBroker) {
        inputBroker->injectInputEvent(&event);
    } else {
        LOG_ERROR("No InputBroker for event injection");
    }
#endif
}

void AdminModule::sendWarning(meshtastic_ClientNotification_NotificationType type, const char *format, ...)
{
    meshtastic_ClientNotification *cn = clientNotificationPool.allocZeroed();
    if (!cn)
        return;

    cn->level = meshtastic_LogRecord_Level_WARNING;
    cn->type = type;
    cn->time = getValidTime(RTCQualityFromNet);

    va_list args;
    va_start(args, format);
    // Format the arguments directly into the notification object
    vsnprintf(cn->message, sizeof(cn->message), format, args);
    va_end(args);

    service->sendClientNotification(cn);
}

void AdminModule::sendWarningAndLog(meshtastic_ClientNotification_NotificationType type, const char *format, ...)
{
    // We need a temporary buffer to hold the formatted text so we can log it
    // Using 250 bytes as a safe upper limit for typical text notifications
    char buf[250];

    va_list args;
    va_start(args, format);
    vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);

    // SECURITY NOTE: Both LOG_WARN and sendWarning are printf-style, so we pass
    // "%s", buf rather than 'buf' directly. If 'buf' contained a % symbol (e.g. a
    // user-supplied channel name like "50%"), passing it as the format string would
    // read bogus varargs and could crash. "%s" treats it purely as text.
    LOG_WARN("%s", buf);
    sendWarning(type, "%s", buf);
}

// Strip spaces and fold to lowercase for loose preset-name comparison.
static void normalizePresetName(const char *src, char *dst, size_t dstLen)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dstLen; i++) {
        if (src[i] != ' ')
            dst[j++] = (char)tolower((unsigned char)src[i]);
    }
    dst[j] = '\0';
}

// Record one channel-configuration warning. The first message is kept verbatim in case it
// turns out to be the only one; nameIssue/pskIssue and the channel bitmask feed the catch-all
// wording if more than one channel ends up flagged. flushChannelWarnings() emits the result.
void AdminModule::queueChannelWarning(uint8_t channelIndex, bool nameIssue, bool pskIssue,
                                      meshtastic_ClientNotification_NotificationType type, const char *format, ...)
{
    if (pendingWarningCount == 0) {
        pendingWarningType = type;
        va_list args;
        va_start(args, format);
        vsnprintf(pendingWarningText, sizeof(pendingWarningText), format, args);
        va_end(args);
    }
    if (channelIndex < MAX_NUM_CHANNELS)
        pendingWarningChannels |= (1u << channelIndex);
    pendingWarningNameIssue |= nameIssue;
    pendingWarningPskIssue |= pskIssue;
    pendingWarningCount++;
}

// Queue the fixed "licensed mode activated" notice, deferring it to commit during an edit
// transaction so repeated triggers collapse to a single message.
void AdminModule::warnLicensedMode()
{
    if (hasOpenEditTransaction)
        pendingLicenseWarning = true;
    else
        sendWarning(meshtastic_ClientNotification_NotificationType_LICENSED_MODE_ACTIVATED, licensedModeMessage);
}

// Emit the coalesced channel warning(s): nothing if none queued, the lone message verbatim if
// exactly one, otherwise a single catch-all naming every flagged channel. The licensed-mode
// notice, if queued, is emitted once alongside. Always resets state.
void AdminModule::flushChannelWarnings()
{
    if (pendingLicenseWarning)
        sendWarning(meshtastic_ClientNotification_NotificationType_LICENSED_MODE_ACTIVATED, licensedModeMessage);

    if (pendingWarningCount == 1) {
        sendWarningAndLog(pendingWarningType, "%s", pendingWarningText);
    } else if (pendingWarningCount > 1) {
        char list[48] = {};
        for (uint8_t i = 0; i < MAX_NUM_CHANNELS; i++) {
            if (!(pendingWarningChannels & (1u << i)))
                continue;
            char num[8];
            snprintf(num, sizeof(num), "%s%u", *list ? ", " : "", i);
            strncat(list, num, sizeof(list) - strlen(list) - 1);
        }
        if (pendingWarningNameIssue && pendingWarningPskIssue)
            sendWarningAndLog(meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_AND_PSK_ISSUES,
                              "There may be name and PSK issues on channels %s", list); // max 60 bytes
        else if (pendingWarningNameIssue)
            sendWarningAndLog(meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_ISSUES,
                              "There may be name issues on channels %s", list); // max 52 bytes
        else
            sendWarningAndLog(meshtastic_ClientNotification_NotificationType_CHANNEL_PSK_ISSUES,
                              "There may be PSK issues on channels %s", list); // max 51 bytes
    }
    pendingWarningText[0] = '\0';
    pendingWarningType = meshtastic_ClientNotification_NotificationType_UNSET;
    pendingWarningChannels = 0;
    pendingWarningCount = 0;
    pendingWarningNameIssue = false;
    pendingWarningPskIssue = false;
    pendingLicenseWarning = false;
}

/**
 * @brief Emit client warnings for common misconfigurations on a newly committed channel.
 *
 * Called from handleSetChannel() after the channel has been saved. The following checks
 * are performed:
 *
 * - Blank PSK (size == 0) on a non-licensed device: the channel has no encryption.
 * - Blank name with a non-default key (not the default key, 0x01): the name will auto-resolve to
 *   the current modem preset name, but the key mismatch means other preset nodes cannot
 *   decode traffic on this channel.
 * - Named channel whose name is a case/space variant of the current modem preset: the
 *   explicit name prevents auto-resolution; client should clear it.
 * - Same variant match but PSK is not the default key: looks like the preset channel but
 *   is incompatible with nodes using the preset's default key.
 *
 * @param cc  The channel that was written.
 */
void AdminModule::warnOnChannelSet(const meshtastic_Channel &cc)
{
    if (cc.role == meshtastic_Channel_Role_DISABLED || !cc.has_settings) // don't check unused channels
        return;

    bool blankPsk = (cc.settings.psk.size == 0 && !owner.is_licensed);

    if (!config.lora.use_preset) { // custom or unset preset can mistype things too
        const char *mistypePreset = nullptr;
        if (*cc.settings.name) {
            char normChan[32];
            normalizePresetName(cc.settings.name, normChan, sizeof(normChan));
            for (auto preset = _meshtastic_Config_LoRaConfig_ModemPreset_MIN;
                 preset <= _meshtastic_Config_LoRaConfig_ModemPreset_MAX;
                 preset = (meshtastic_Config_LoRaConfig_ModemPreset)(preset + 1)) {
                const char *name = DisplayFormatters::getModemPresetDisplayName(preset, false, true);
                if (strcmp(name, "Invalid") == 0)
                    continue; // skip preset slots without a real display name
                if (strcmp(cc.settings.name, name) == 0)
                    break; // exact match - not a mistype, no warning
                char normPreset[32];
                normalizePresetName(name, normPreset, sizeof(normPreset));
                if (strcmp(normChan, normPreset) == 0) {
                    mistypePreset = name;
                    break;
                }
            }
        }
        // At most one warning: collapse blank-PSK + mistype into a single catch-all.
        if (blankPsk && mistypePreset)
            queueChannelWarning(cc.index, true, true, meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_AND_PSK_ISSUES,
                                "There may be name and PSK issues on channel %d", cc.index);
        else if (mistypePreset)
            queueChannelWarning(cc.index, true, false, meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_PRESET_MISTYPE,
                                "Channel %d name '%s' looks like a mistype of '%s' - "
                                "make sure to type it exactly!", // max 90 bytes
                                cc.index, cc.settings.name, mistypePreset);
        else if (blankPsk)
            queueChannelWarning(cc.index, false, true, meshtastic_ClientNotification_NotificationType_CHANNEL_BLANK_PSK,
                                "Channel %d '%s' has a blank PSK (no encryption) instead of default key", // max 100 bytes
                                cc.index, cc.settings.name);
        return;
    }

    const char *presetName = DisplayFormatters::getModemPresetDisplayName(config.lora.modem_preset, false, true);
    bool isDefaultKey = (cc.settings.psk.size == 1 && cc.settings.psk.bytes[0] == 0x01);
    char normPreset[32], normChan[32]; // max size is 11 plus nul, but allow for future expansion
    normalizePresetName(presetName, normPreset, sizeof(normPreset));
    normalizePresetName(cc.settings.name, normChan, sizeof(normChan));

    if (!*cc.settings.name) {
        // Blank name resolves to the preset name - A and B are mutually exclusive (psk.size can't be both 0 and >0)
        if (blankPsk)
            queueChannelWarning(cc.index, false, true, meshtastic_ClientNotification_NotificationType_CHANNEL_BLANK_PSK,
                                "Channel %d '%s' has a blank PSK (no encryption) instead of default key", // max 100 bytes
                                cc.index, cc.settings.name);
        else if (!isDefaultKey && cc.settings.psk.size > 0)
            queueChannelWarning(cc.index, false, true,
                                meshtastic_ClientNotification_NotificationType_CHANNEL_PRESET_NON_DEFAULT_KEY,
                                "Channel %d will resolve to preset '%s' but uses a non-default key - "
                                "default-key nodes can't decode it.", // max 102 bytes
                                cc.index, presetName);
        return;
    }

    if (strcmp(normChan, normPreset) != 0) { // name unrelated to preset
        if (blankPsk)
            queueChannelWarning(cc.index, false, true, meshtastic_ClientNotification_NotificationType_CHANNEL_BLANK_PSK,
                                "Channel %d '%s' has a blank PSK (no encryption) instead of default key", // max 100 bytes
                                cc.index, cc.settings.name);
        return;
    }

    bool variantName = (strcmp(cc.settings.name, presetName) != 0);
    bool keyMismatch = (!isDefaultKey && cc.settings.psk.size > 0);
    int issues = (int)blankPsk + (int)variantName + (int)keyMismatch;

    if (issues > 1) {
        bool hasNameIssue = variantName;
        bool hasPskIssue = blankPsk || keyMismatch;
        if (hasNameIssue && hasPskIssue)
            queueChannelWarning(cc.index, true, true, meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_AND_PSK_ISSUES,
                                "There may be name and PSK issues on channel %d", cc.index);
        else if (hasNameIssue)
            queueChannelWarning(cc.index, true, false, meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_ISSUES,
                                "There may be name issues on channel %d", cc.index);
        else
            queueChannelWarning(cc.index, false, true, meshtastic_ClientNotification_NotificationType_CHANNEL_PSK_ISSUES,
                                "There may be PSK issues on channel %d", cc.index);
        return;
    }

    if (blankPsk)
        queueChannelWarning(cc.index, false, true, meshtastic_ClientNotification_NotificationType_CHANNEL_BLANK_PSK,
                            "Channel %d '%s' has a blank PSK (no encryption) instead of default key", // max 100 bytes
                            cc.index, cc.settings.name);
    if (variantName)
        queueChannelWarning(cc.index, true, false,
                            meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_PRESET_MISTYPE_CLEAR_NAME,
                            "Channel %d name '%s' looks like a mistype of '%s' - "
                            "clear the name to use the preset name automatically.", // max 113 bytes
                            cc.index, cc.settings.name, presetName);
    if (keyMismatch)
        queueChannelWarning(cc.index, false, true, meshtastic_ClientNotification_NotificationType_CHANNEL_PRESET_NON_DEFAULT_KEY,
                            "Channel %d '%s' matches preset '%s' but uses a non-default key - "
                            "default-key nodes can't decode it.", // max 108 bytes
                            cc.index, cc.settings.name, presetName);
} // warnOnChannelSet

/**
 * @brief Scan all channels for preset-name conflicts after a modem preset change is committed.
 *
 * Called from handleSetConfig() after the LoRa config has been saved, and only when
 * modem_preset actually changed (rejected configs are never passed here). For every
 * named, non-disabled channel two checks are performed:
 *
 * - Name matches the *old* preset (case-insensitive, spaces stripped): the channel
 *   was likely tracking the previous preset; the user should rename it if it should
 *   follow the new one.
 * - Name matches the *new* preset: the channel name collides with the auto-generated
 *   preset name but won't resolve automatically because the name is set explicitly.
 *
 * No-ops if the new config does not use a preset.
 *
 * @param oldLora  LoRa config before the update.
 * @param newLora  LoRa config after the update.
 */
void AdminModule::warnOnLoraPresetChange(const meshtastic_Config_LoRaConfig &oldLora, const meshtastic_Config_LoRaConfig &newLora)
{
    if (!newLora.use_preset || newLora.modem_preset == oldLora.modem_preset)
        return;

    char normOld[32] = {}, normNew[32];
    if (oldLora.use_preset) {
        const char *oldName = DisplayFormatters::getModemPresetDisplayName(oldLora.modem_preset, false, true);
        normalizePresetName(oldName, normOld, sizeof(normOld));
    }
    const char *newName = DisplayFormatters::getModemPresetDisplayName(newLora.modem_preset, false, true);
    normalizePresetName(newName, normNew, sizeof(normNew));

    // Queue one (name) warning per affected channel; flushChannelWarnings() collapses them
    // into a single message - either the lone warning verbatim or a catch-all listing indices.
    for (int i = 0; i < channels.getNumChannels(); i++) {
        const meshtastic_Channel &ch = channels.getByIndex(i);
        if (ch.role == meshtastic_Channel_Role_DISABLED || !ch.has_settings || !*ch.settings.name)
            continue;
        char normChan[32];
        normalizePresetName(ch.settings.name, normChan, sizeof(normChan));
        if (*normOld && strcmp(normChan, normOld) == 0)
            queueChannelWarning(i, true, false, meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_MATCHES_OLD_PRESET,
                                "Channel %d name '%s' matches the old preset. "
                                "Rename it manually if it should track the new preset.", // max 98 bytes
                                i, ch.settings.name);
        else if (strcmp(normChan, normNew) == 0)
            queueChannelWarning(i, true, false, meshtastic_ClientNotification_NotificationType_CHANNEL_NAME_WONT_AUTO_RESOLVE,
                                "Channel %d '%s' looks like preset '%s' but won't auto-resolve - "
                                "clear the name to fix it.", // max 98 bytes
                                i, ch.settings.name, newName);
    }
} // warnOnLoraPresetChange

void disableBluetooth()
{
#ifdef PIO_UNIT_TESTING
    disableBluetoothCallCountForTest++;
#endif
#if HAS_BLUETOOTH
#ifdef ARCH_ESP32
    if (nimbleBluetooth)
        nimbleBluetooth->deinit();
    esp32ReleaseBluetoothMemoryIfUnused();
#elif defined(ARCH_NRF52)
    if (nrf52Bluetooth)
        nrf52Bluetooth->shutdown();
#elif defined(MESHTASTIC_LINUX_BLE)
    if (linuxBluetooth)
        linuxBluetooth->deinit();
#endif
#endif
}
