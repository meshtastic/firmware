#pragma once

#include "configuration.h"

#if HAS_CONTACT_QR || (defined(PIO_UNIT_TESTING) && !MESHTASTIC_EXCLUDE_PKI)

#include "graphics/qrcodegen.h"
#include "mesh/generated/meshtastic/admin.pb.h"
#include <stddef.h>
#include <stdint.h>

namespace graphics
{
namespace ContactQR
{

static constexpr int kMinQrVersion = 1;
static constexpr int kMaxQrVersion = 10;
static constexpr size_t kQrBufferLen = qrcodegen_BUFFER_LEN_FOR_VERSION(kMaxQrVersion);
static constexpr size_t kMaxBase64UrlLen = ((meshtastic_SharedContact_size + 2) / 3) * 4;
// Uppercase scheme/host lets QR encode the prefix in Alphanumeric mode; keep
// /v/ lowercase for App/Universal Links.
static constexpr const char kUrlAlphaPrefix[] = "HTTPS://MESHTASTIC.ORG/";
static constexpr const char kUrlBytePrefix[] = "v/#";
static constexpr size_t kMaxUrlLen = (sizeof(kUrlAlphaPrefix) - 1) + (sizeof(kUrlBytePrefix) - 1) + kMaxBase64UrlLen + 1;
static constexpr int kMinDisplayHeight = 48;

enum class TextLayout : uint8_t { None, Side, Bottom };

struct Layout {
    int16_t boxX = 0;
    int16_t boxY = 0;
    int16_t boxSize = 0;
    int16_t qrX = 0;
    int16_t qrY = 0;
    uint8_t scale = 0;
    uint8_t quietZone = 0;
    TextLayout textMode = TextLayout::None;
    int16_t textX = 0;
    int16_t textY = 0;
    int16_t textW = 0;
    int16_t textH = 0;
    bool fits = false;
};

bool hasValidPublicKeyBytes(const uint8_t *key, size_t keyLen, bool isLicensed = false);
bool hasValidPublicKey(const meshtastic_User &user);
bool isKeyAvailable(uint32_t nodeNum, const uint8_t *key, size_t keyLen, bool isLicensed, int displayHeight);
bool isAvailable(uint32_t nodeNum, const meshtastic_User &user, int displayHeight);
size_t base64UrlEncode(const uint8_t *src, size_t srcLen, char *dst, size_t dstSize);
bool buildSharedContact(uint32_t nodeNum, const meshtastic_User &user, meshtastic_SharedContact &outContact,
                        bool manuallyVerified = true);
size_t encodeContactPayload(uint32_t nodeNum, const meshtastic_User &user, char *b64Out, size_t b64OutSize,
                            bool manuallyVerified = true);
size_t formatContactUrl(uint32_t nodeNum, const meshtastic_User &user, char *urlOut, size_t urlOutSize,
                        bool manuallyVerified = true);
bool encodeContactQr(uint32_t nodeNum, const meshtastic_User &user, uint8_t *qrModulesOut, size_t qrModulesOutLen,
                     int *outQrSize = nullptr, bool manuallyVerified = true);
Layout computeLayout(int16_t screenW, int16_t screenH, int16_t qrModules, int16_t smallFontHeight);

} // namespace ContactQR
} // namespace graphics

#endif // HAS_CONTACT_QR || (defined(PIO_UNIT_TESTING) && !MESHTASTIC_EXCLUDE_PKI)
