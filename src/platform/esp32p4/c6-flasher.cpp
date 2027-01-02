#include "c6-flasher.h"

#include "configuration.h"
#include <Arduino.h>

#if defined(CONFIG_IDF_TARGET_ESP32P4) && defined(AUTO_P4_C6_UPGRADE)
#include <Preferences.h>
#include <esp_app_desc.h>
#include <esp_app_format.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <esp_task_wdt.h>

#ifndef C6_TARGET_FW
#error "C6_TARGET_FW must be defined by the build system (bin/c6-flash-image.py)"
#endif
#define C6_STR_(x) #x
#define C6_STR(x) C6_STR_(x)
#define C6_TARGET_FW_VERSION C6_STR(C6_TARGET_FW)

#define C6_CHUNK_SIZE 1500
#define C6_MAX_ATTEMPTS 3
#define C6_PARTITION_LABEL "c6fw"
#define C6_NVS_NS "meshtastic"
#define C6_NVS_KEY_DONE "c6UpgradeDone"
#define C6_NVS_KEY_ATTEMPTS "c6UpgAttempts" // NVS keys are limited to 15 characters

static const char *TAG = "[C6]";

extern const char *firmware_version;

static char c6StatusText[48];
static bool c6Pending = false;
static uint32_t c6SlaveMajor, c6SlaveMinor, c6SlavePatch;
static const esp_partition_t *c6Partition = nullptr;
static size_t c6ImageSize = 0;

static uint32_t targetMajor, targetMinor, targetPatch;

static void parseTargetVersion()
{
    const char *p = C6_TARGET_FW_VERSION;
    while (*p != '\0' && (*p < '0' || *p > '9'))
        p++;
    sscanf(p, "%u.%u.%u", &targetMajor, &targetMinor, &targetPatch);
}

static bool versionNewerThanTarget(uint32_t major, uint32_t minor, uint32_t patch)
{
    if (major != targetMajor)
        return major > targetMajor;
    if (minor != targetMinor)
        return minor > targetMinor;
    return patch > targetPatch;
}

static bool versionMatchesTarget(uint32_t major, uint32_t minor, uint32_t patch)
{
    return major == targetMajor && minor == targetMinor && patch == targetPatch;
}

static size_t computeImageSizeFromPartition(const esp_partition_t *part)
{
    esp_image_header_t imgHdr;
    if (esp_partition_read(part, 0, &imgHdr, sizeof(imgHdr)) != ESP_OK)
        return 0;

    if (imgHdr.magic != ESP_IMAGE_HEADER_MAGIC) {
        LOG_ERROR("Bad image magic: 0x%02x", imgHdr.magic);
        return 0;
    }

    size_t totalSize = sizeof(esp_image_header_t);
    size_t offset = sizeof(esp_image_header_t);

    for (int i = 0; i < imgHdr.segment_count; i++) {
        esp_image_segment_header_t segHdr;
        if (esp_partition_read(part, offset, &segHdr, sizeof(segHdr)) != ESP_OK)
            return 0;
        totalSize += sizeof(esp_image_segment_header_t) + segHdr.data_len;
        offset += sizeof(esp_image_segment_header_t) + segHdr.data_len;
    }

    // The checksum byte is the last byte of the 16-byte aligned block (esptool append_checksum)
    totalSize = (totalSize + 1 + 15) & ~static_cast<size_t>(15);
    if (imgHdr.hash_appended == 1)
        totalSize += 32;

    return totalSize;
}

static void incrementAttempts()
{
    Preferences prefs;
    prefs.begin(C6_NVS_NS, false);
    uint32_t attempts = prefs.getUInt(C6_NVS_KEY_ATTEMPTS, 0);
    if (prefs.putUInt(C6_NVS_KEY_ATTEMPTS, attempts + 1) == 0)
        LOG_ERROR("Failed to persist C6 upgrade attempt counter");
    prefs.end();
}

static void setDoneFlag(const char *hostVer)
{
    Preferences prefs;
    prefs.begin(C6_NVS_NS, false);
    prefs.putString(C6_NVS_KEY_DONE, hostVer);
    prefs.end();
}

static String getDoneFlag()
{
    Preferences prefs;
    prefs.begin(C6_NVS_NS, true);
    String val = prefs.getString(C6_NVS_KEY_DONE, "");
    prefs.end();
    return val;
}

static uint32_t getAttempts()
{
    Preferences prefs;
    prefs.begin(C6_NVS_NS, true);
    uint32_t val = prefs.getUInt(C6_NVS_KEY_ATTEMPTS, 0);
    prefs.end();
    return val;
}

void c6UpgradeIfNeeded()
{
    parseTargetVersion();

    uint32_t hMajor, hMinor, hPatch;
    hostedGetHostVersion(&hMajor, &hMinor, &hPatch);
    char hostVerStr[24];
    snprintf(hostVerStr, sizeof(hostVerStr), "%u.%u.%u", hMajor, hMinor, hPatch);

    String doneFlag = getDoneFlag();
    if (doneFlag == hostVerStr) {
        return;
    }

    uint32_t attempts = getAttempts();
    if (attempts >= C6_MAX_ATTEMPTS) {
        LOG_WARN("Max attempts (%d) reached, skipping upgrade", C6_MAX_ATTEMPTS);
        return;
    }

    LOG_INFO("Initializing hosted transport for C6 check (attempt %u/%d)...", attempts + 1, C6_MAX_ATTEMPTS);

    if (!hostedInitWiFi()) {
        LOG_ERROR("hostedInitWiFi failed");
        incrementAttempts();
        esp_restart();
        return;
    }

    hostedGetSlaveVersion(&c6SlaveMajor, &c6SlaveMinor, &c6SlavePatch);
    LOG_INFO("Slave version: %u.%u.%u (target %s)", c6SlaveMajor, c6SlaveMinor, c6SlavePatch, C6_TARGET_FW_VERSION);

    if (versionMatchesTarget(c6SlaveMajor, c6SlaveMinor, c6SlavePatch)) {
        LOG_INFO("Already at target, leaving transport up");
        setDoneFlag(hostVerStr);
        return;
    }

    if (versionNewerThanTarget(c6SlaveMajor, c6SlaveMinor, c6SlavePatch)) {
        LOG_INFO("Slave newer than bundled image, skipping");
        setDoneFlag(hostVerStr);
        return;
    }

    c6Partition =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, static_cast<esp_partition_subtype_t>(0x40), C6_PARTITION_LABEL);
    if (!c6Partition) {
        LOG_WARN("c6fw partition not found (old partition table?), setting done flag");
        setDoneFlag(hostVerStr);
        return;
    }

    c6ImageSize = computeImageSizeFromPartition(c6Partition);
    if (c6ImageSize == 0) {
        LOG_ERROR("Cannot parse image from c6fw partition");
        setDoneFlag(hostVerStr);
        return;
    }

    if (c6ImageSize > c6Partition->size) {
        LOG_ERROR("Image size %u exceeds partition size %u", (unsigned)c6ImageSize, (unsigned)c6Partition->size);
        setDoneFlag(hostVerStr);
        return;
    }

    snprintf(c6StatusText, sizeof(c6StatusText), "C6 update %u.%u.%u->%s", c6SlaveMajor, c6SlaveMinor, c6SlavePatch,
             C6_TARGET_FW_VERSION);
    firmware_version = c6StatusText;
    c6Pending = true;

    LOG_INFO("Upgrade pending: %s (%u bytes)", c6StatusText, (unsigned)c6ImageSize);
}

void c6UpgradeTransferIfPending()
{
    if (!c6Pending)
        return;

    LOG_INFO("Starting OTA transfer...");

    if (!hostedBeginUpdate()) {
        LOG_ERROR("hostedBeginUpdate failed");
        incrementAttempts();
        esp_restart();
        return;
    }

    uint8_t chunk[C6_CHUNK_SIZE];
    size_t transferred = 0;

    while (transferred < c6ImageSize) {
        size_t toRead = c6ImageSize - transferred;
        if (toRead > C6_CHUNK_SIZE)
            toRead = C6_CHUNK_SIZE;

        esp_err_t err = esp_partition_read(c6Partition, transferred, chunk, toRead);
        if (err != ESP_OK) {
            LOG_ERROR("Partition read failed at offset %u: %s", (unsigned)transferred, esp_err_to_name(err));
            incrementAttempts();
            esp_restart();
            return;
        }

        if (!hostedWriteUpdate(chunk, toRead)) {
            LOG_ERROR("hostedWriteUpdate failed at offset %u", (unsigned)transferred);
            incrementAttempts();
            esp_restart();
            return;
        }

        transferred += toRead;
        esp_task_wdt_reset();
    }

    if (!hostedEndUpdate()) {
        LOG_ERROR("hostedEndUpdate failed");
        incrementAttempts();
        esp_restart();
        return;
    }

    LOG_INFO("Transfer complete (%u bytes), activating...", (unsigned)transferred);

    if (!hostedActivateUpdate()) {
        LOG_ERROR("hostedActivateUpdate failed");
        incrementAttempts();
        esp_restart();
        return;
    }

    uint32_t hMajor, hMinor, hPatch;
    hostedGetHostVersion(&hMajor, &hMinor, &hPatch);
    char hostVerStr[24];
    snprintf(hostVerStr, sizeof(hostVerStr), "%u.%u.%u", hMajor, hMinor, hPatch);
    setDoneFlag(hostVerStr);

    LOG_INFO("Upgrade to %s complete, rebooting", C6_TARGET_FW_VERSION);
    esp_restart();
}

#else

void c6UpgradeIfNeeded() {}
void c6UpgradeTransferIfPending() {}

#endif
