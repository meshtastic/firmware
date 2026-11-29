#pragma once
// File-scope constants and helpers shared by the StoreForwardPlusPlusModule source files.
#if __has_include("sqlite3.h")

#include "StoreForwardPlusPlus.h"
#include "UptimeClock.h"
#include "mesh/RadioInterface.h"

#include <cstdio>
#include <cstring>
#include <pb_encode.h>
#include <string>
#include <time.h>

// SF++ ages rows by seconds since the operating system booted (suspend included where a boot clock
// exists), so a daemon restart within one OS boot keeps every uptime stamp valid; a test clock wins.
static inline uint32_t sfppUptimeSecs()
{
#ifdef PIO_UNIT_TESTING
    if (Time::useTestClock.load(std::memory_order_relaxed))
        return Time::getUptimeSecs();
#endif
    struct timespec ts;
#ifdef CLOCK_BOOTTIME
    clock_gettime(CLOCK_BOOTTIME, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts); // no boot clock on this platform; suspend gaps are not counted
#endif
    return (uint32_t)ts.tv_sec;
}

// The kernel's identity for this OS boot, empty when it cannot be read: uptime stamps from another
// boot are never treated as this one's.
static inline std::string sfppOsBootId()
{
    FILE *f = fopen("/proc/sys/kernel/random/boot_id", "r");
    if (f == nullptr)
        return "";
    char id[64] = {0};
    const bool read = fgets(id, sizeof(id), f) != nullptr;
    fclose(f);
    if (!read)
        return "";
    std::string out(id);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
        out.pop_back();
    return out;
}

// Every SF++ deadline and window runs on the monotonic clock: on Linux Time::getMillis() is the wall
// clock, so an NTP step would move them all at once. A unit test's clock still wins.
static inline uint32_t sfppNowMs()
{
#ifdef PIO_UNIT_TESTING
    if (Time::useTestClock.load(std::memory_order_relaxed))
        return Time::getMillis();
#endif
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

// True once intervalMs has passed since sinceMs on the monotonic clock; wrap-safe like Throttle.
static inline bool sfppElapsed(uint32_t sinceMs, uint32_t intervalMs)
{
    return (uint32_t)(sfppNowMs() - sinceMs) >= intervalMs;
}

// One item frame per drain keeps the radio's 16-entry TX queue from overflowing on a large request.
static constexpr uint32_t kEnumDrainMinMs = 100;
static constexpr size_t kEnumTxQueueMax = 256;
static constexpr size_t kEnumMaxRequesters = 16;
static constexpr uint32_t kEnumRetryMs = 30 * 1000;
static constexpr uint32_t kAdvertRetryMs = 60 * 1000; // after the gate refused an advert
static constexpr uint32_t kEnumRequesterTtlMs = 30 * 60 * 1000;
// One-pacer budget, shared by every serving path: 30 frames in any rolling 10 min. A requester
// models it too, so a reply larger than the budget pauses rather than stalls.
static constexpr uint32_t kServeWindowMs = 10 * 60 * 1000;
static constexpr uint8_t kServeWindowFrames = 30;
// Adverts keep a reserved 10 frames of the window: replies and requests may spend only the rest,
// so a serve backlog cannot starve control traffic.
static constexpr uint8_t kAdvertLaneFrames = 10;
static constexpr uint8_t kServeReplyFrames = kServeWindowFrames - kAdvertLaneFrames;
static constexpr uint8_t kSfppLaneCaps[(size_t)SfppSendLane::Count] = {kAdvertLaneFrames, kServeReplyFrames, kServeReplyFrames};
// Per-requester fair-share records kept for the window, enough for every slot plus retries.
static constexpr size_t kRequesterSharesMax = 64;
// Frames an object of unknown size is counted as: any text Meshtastic can send needs at most two.
static constexpr uint32_t kFramesPerObject = 2;
// Airtime and relay slack on top of two pacer slots before a reply counts as stalled.
static constexpr uint32_t kFrameSlackMs = 10 * 1000;

// A proper clock is NTP or better. Without one, a row's age carries an uncertainty at the newest
// end; an unknown reboot gap widens it to the retention horizon, past which the row is already gone.
static constexpr uint32_t kTimeMarginS = 300;
static constexpr uint8_t kTimeBasisEpoch = 0;
static constexpr uint8_t kTimeBasisUptime = 1;
static constexpr uint8_t kTimeBasisAge = 2;

static inline uint32_t enumDrainIntervalMs()
{
    const uint32_t configured = portduino_config.sfpp_enum_drain_ms;
    return configured < kEnumDrainMinMs ? kEnumDrainMinMs : configured;
}

// The exact sender-side fit rule: the encoded Data with a 64-byte signature plus the MeshPacket header
// still fits a LoRa frame. Data that fails it could not have been signed by any sender.
static inline bool sfppDataFitsSignature(const meshtastic_Data &data)
{
    meshtastic_Data sized = data;
    sized.xeddsa_signature.size = XEDDSA_SIGNATURE_SIZE;
    size_t encoded = 0;
    return pb_get_encoded_size(&encoded, &meshtastic_Data_msg, &sized) &&
           encoded + MESHTASTIC_HEADER_LENGTH <= MAX_LORA_PAYLOAD_LEN;
}

// Decrypts a channel ciphertext to its plaintext Data. The caller holds cryptLock.
static inline bool sfppDecryptChannelCipher(ChannelIndex index, const std::vector<uint8_t> &cipher, uint32_t to, uint32_t from,
                                            uint32_t id, uint8_t *plain, size_t &plainLen)
{
    if (cipher.empty() || cipher.size() > MAX_BLOCKSIZE || index >= channels.getNumChannels())
        return false;
    plainLen = cipher.size();
    const CryptoKey key = channels.getKey(index);
    if (key.length <= 0)
        return false;
    if (channels.isAEADEnabled(index)) {
        if (plainLen <= MESHTASTIC_AEAD_OVERHEAD ||
            !crypto->decryptPacketCCM(key, from, to, id, cipher.size(), cipher.data(), plain))
            return false;
        plainLen -= MESHTASTIC_AEAD_OVERHEAD;
    } else {
        memcpy(plain, cipher.data(), plainLen);
        crypto->setKey(key);
        crypto->decrypt(from, id, plainLen, plain);
    }
    return true;
}

#endif // has include sqlite3
