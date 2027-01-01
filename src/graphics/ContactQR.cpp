#include "graphics/ContactQR.h"

#if HAS_CONTACT_QR || (defined(PIO_UNIT_TESTING) && !MESHTASTIC_EXCLUDE_PKI)

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <pb_encode.h>

namespace graphics
{
namespace ContactQR
{

bool hasValidPublicKeyBytes(const uint8_t *key, size_t keyLen, bool isLicensed)
{
    if (isLicensed || !key || keyLen != 32) {
        return false;
    }
    uint8_t orAll = 0;
    for (size_t i = 0; i < 32; i++) {
        orAll |= key[i];
    }
    return orAll != 0;
}

bool hasValidPublicKey(const meshtastic_User &user)
{
    return hasValidPublicKeyBytes(user.public_key.bytes, user.public_key.size, user.is_licensed);
}

bool isKeyAvailable(uint32_t nodeNum, const uint8_t *key, size_t keyLen, bool isLicensed, int displayHeight)
{
    return nodeNum != 0 && displayHeight >= kMinDisplayHeight && hasValidPublicKeyBytes(key, keyLen, isLicensed);
}

bool isAvailable(uint32_t nodeNum, const meshtastic_User &user, int displayHeight)
{
    return isKeyAvailable(nodeNum, user.public_key.bytes, user.public_key.size, user.is_licensed, displayHeight);
}

size_t base64UrlEncode(const uint8_t *src, size_t srcLen, char *dst, size_t dstSize)
{
    static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    if (!src || srcLen == 0 || !dst || dstSize == 0) {
        return 0;
    }
    const size_t fullGroups = srcLen / 3;
    const size_t rem = srcLen % 3;
    const size_t outLen = fullGroups * 4 + (rem == 1 ? 2 : (rem == 2 ? 3 : 0));
    if (outLen + 1 > dstSize) {
        return 0;
    }

    size_t i = 0;
    size_t o = 0;
    for (size_t g = 0; g < fullGroups; g++) {
        const uint32_t triple = (static_cast<uint32_t>(src[i]) << 16) | (static_cast<uint32_t>(src[i + 1]) << 8) | src[i + 2];
        dst[o++] = kAlphabet[(triple >> 18) & 0x3F];
        dst[o++] = kAlphabet[(triple >> 12) & 0x3F];
        dst[o++] = kAlphabet[(triple >> 6) & 0x3F];
        dst[o++] = kAlphabet[triple & 0x3F];
        i += 3;
    }
    if (rem == 1) {
        const uint32_t triple = static_cast<uint32_t>(src[i]) << 16;
        dst[o++] = kAlphabet[(triple >> 18) & 0x3F];
        dst[o++] = kAlphabet[(triple >> 12) & 0x3F];
    } else if (rem == 2) {
        const uint32_t triple = (static_cast<uint32_t>(src[i]) << 16) | (static_cast<uint32_t>(src[i + 1]) << 8);
        dst[o++] = kAlphabet[(triple >> 18) & 0x3F];
        dst[o++] = kAlphabet[(triple >> 12) & 0x3F];
        dst[o++] = kAlphabet[(triple >> 6) & 0x3F];
    }
    dst[o] = '\0';
    return o;
}

bool buildSharedContact(uint32_t nodeNum, const meshtastic_User &user, meshtastic_SharedContact &outContact,
                        bool manuallyVerified)
{
    outContact = meshtastic_SharedContact_init_zero;
    if (nodeNum == 0 || !hasValidPublicKey(user)) {
        return false;
    }

    outContact.node_num = nodeNum;
    outContact.has_user = true;
    snprintf(outContact.user.id, sizeof(outContact.user.id), "!%08x", nodeNum);
    strncpy(outContact.user.short_name, user.short_name, sizeof(outContact.user.short_name) - 1);
    outContact.user.short_name[sizeof(outContact.user.short_name) - 1] = '\0';
    strncpy(outContact.user.long_name, user.long_name, sizeof(outContact.user.long_name) - 1);
    outContact.user.long_name[sizeof(outContact.user.long_name) - 1] = '\0';
    outContact.user.public_key.size = 32;
    memcpy(outContact.user.public_key.bytes, user.public_key.bytes, 32);
    outContact.manually_verified = manuallyVerified;
    return true;
}

size_t encodeContactPayload(uint32_t nodeNum, const meshtastic_User &user, char *b64Out, size_t b64OutSize, bool manuallyVerified)
{
    meshtastic_SharedContact contact;
    if (!buildSharedContact(nodeNum, user, contact, manuallyVerified)) {
        return 0;
    }

    uint8_t userBuf[meshtastic_User_size];
    pb_ostream_t userStream = pb_ostream_from_buffer(userBuf, sizeof(userBuf));
    // Encode only populated fields directly: nanopb always emits FIXED_LENGTH_BYTES macaddr (8 zero bytes).
    bool ok = pb_encode_tag(&userStream, PB_WT_STRING, meshtastic_User_id_tag) &&
              pb_encode_string(&userStream, reinterpret_cast<const pb_byte_t *>(contact.user.id), strlen(contact.user.id));
    if (ok && contact.user.long_name[0] != '\0') {
        ok = pb_encode_tag(&userStream, PB_WT_STRING, meshtastic_User_long_name_tag) &&
             pb_encode_string(&userStream, reinterpret_cast<const pb_byte_t *>(contact.user.long_name),
                              strlen(contact.user.long_name));
    }
    if (ok && contact.user.short_name[0] != '\0') {
        ok = pb_encode_tag(&userStream, PB_WT_STRING, meshtastic_User_short_name_tag) &&
             pb_encode_string(&userStream, reinterpret_cast<const pb_byte_t *>(contact.user.short_name),
                              strlen(contact.user.short_name));
    }
    if (ok) {
        ok = pb_encode_tag(&userStream, PB_WT_STRING, meshtastic_User_public_key_tag) &&
             pb_encode_string(&userStream, contact.user.public_key.bytes, contact.user.public_key.size);
    }
    if (!ok || userStream.bytes_written == 0) {
        return 0;
    }

    uint8_t pbBuf[meshtastic_SharedContact_size];
    pb_ostream_t stream = pb_ostream_from_buffer(pbBuf, sizeof(pbBuf));
    ok = pb_encode_tag(&stream, PB_WT_VARINT, meshtastic_SharedContact_node_num_tag) &&
         pb_encode_varint(&stream, contact.node_num) && pb_encode_tag(&stream, PB_WT_STRING, meshtastic_SharedContact_user_tag) &&
         pb_encode_string(&stream, userBuf, userStream.bytes_written);
    if (ok && contact.manually_verified) {
        ok = pb_encode_tag(&stream, PB_WT_VARINT, meshtastic_SharedContact_manually_verified_tag) && pb_encode_varint(&stream, 1);
    }
    if (!ok || stream.bytes_written == 0) {
        return 0;
    }
    return base64UrlEncode(pbBuf, stream.bytes_written, b64Out, b64OutSize);
}

size_t formatContactUrl(uint32_t nodeNum, const meshtastic_User &user, char *urlOut, size_t urlOutSize, bool manuallyVerified)
{
    constexpr size_t kAlphaLen = sizeof(kUrlAlphaPrefix) - 1;
    constexpr size_t kBytePrefixLen = sizeof(kUrlBytePrefix) - 1;
    constexpr size_t kFullPrefixLen = kAlphaLen + kBytePrefixLen;
    if (!urlOut || urlOutSize <= kFullPrefixLen + 1) {
        return 0;
    }

    memcpy(urlOut, kUrlAlphaPrefix, kAlphaLen);
    memcpy(urlOut + kAlphaLen, kUrlBytePrefix, kBytePrefixLen);
    const size_t b64Len =
        encodeContactPayload(nodeNum, user, urlOut + kFullPrefixLen, urlOutSize - kFullPrefixLen, manuallyVerified);
    if (b64Len == 0) {
        urlOut[0] = '\0';
        return 0;
    }
    return kFullPrefixLen + b64Len;
}

bool encodeContactQr(uint32_t nodeNum, const meshtastic_User &user, uint8_t *qrModulesOut, size_t qrModulesOutLen, int *outQrSize,
                     bool manuallyVerified)
{
    if (!qrModulesOut || qrModulesOutLen < kQrBufferLen) {
        return false;
    }

    constexpr size_t kBytePrefixLen = sizeof(kUrlBytePrefix) - 1;
    uint8_t byteData[kBytePrefixLen + kMaxBase64UrlLen + 1];
    memcpy(byteData, kUrlBytePrefix, kBytePrefixLen);
    const size_t b64Len = encodeContactPayload(nodeNum, user, reinterpret_cast<char *>(byteData + kBytePrefixLen),
                                               kMaxBase64UrlLen + 1, manuallyVerified);
    if (b64Len == 0) {
        return false;
    }

    uint8_t alphaBuf[16];
    qrcodegen_Segment segs[2];
    segs[0] = qrcodegen_makeAlphanumeric(kUrlAlphaPrefix, alphaBuf);
    const size_t byteLen = kBytePrefixLen + b64Len;
    segs[1].mode = qrcodegen_Mode_BYTE;
    segs[1].numChars = static_cast<int>(byteLen);
    segs[1].data = byteData;
    segs[1].bitLength = static_cast<int>(byteLen * 8);

    uint8_t tempBuf[kQrBufferLen];
    const bool ok = qrcodegen_encodeSegmentsAdvanced(segs, 2, qrcodegen_Ecc_LOW, kMinQrVersion, kMaxQrVersion,
                                                     qrcodegen_Mask_AUTO, true, tempBuf, qrModulesOut);
    if (ok && outQrSize) {
        *outQrSize = qrcodegen_getSize(qrModulesOut);
    }
    return ok;
}

Layout computeLayout(int16_t screenW, int16_t screenH, int16_t qrModules, int16_t smallFontHeight)
{
    Layout layout;
    if (qrModules <= 0 || screenW < qrModules || screenH < qrModules) {
        return layout;
    }

    const bool preferSide = (screenW >= screenH + 48);
    const int16_t minTextW = std::max<int16_t>(64, static_cast<int16_t>(smallFontHeight * 5));
    const int16_t minTextH = static_cast<int16_t>(smallFontHeight + 2);
    const int16_t minModuleWithQuiet = static_cast<int16_t>(qrModules + 8);

    int16_t scale = 0;
    TextLayout mode = TextLayout::None;
    if (preferSide) {
        const int16_t sideAvailW = static_cast<int16_t>(screenW - minTextW - 4);
        scale = (sideAvailW > 0) ? (std::min<int16_t>(sideAvailW, screenH) / minModuleWithQuiet) : 0;
        if (scale >= 1) {
            mode = TextLayout::Side;
        } else {
            scale = std::min<int16_t>(screenW, screenH) / minModuleWithQuiet;
        }
    } else {
        const int16_t bottomAvailH = static_cast<int16_t>(screenH - minTextH - 2);
        scale = (bottomAvailH > 0) ? (std::min<int16_t>(screenW, bottomAvailH) / minModuleWithQuiet) : 0;
        if (scale >= 1) {
            mode = TextLayout::Bottom;
        } else {
            scale = std::min<int16_t>(screenW, screenH) / minModuleWithQuiet;
        }
    }

    int16_t quietZone = 0;
    if (scale == 0) {
        scale = 1;
        quietZone = static_cast<int16_t>((std::min<int16_t>(screenW, screenH) - qrModules) / 2);
        mode = TextLayout::None;
    } else {
        quietZone = std::max<int16_t>(4, static_cast<int16_t>(4 * scale));
        if (scale == 1 && mode == TextLayout::Side) {
            for (int16_t q = 6; q > quietZone; q--) {
                const int16_t candidate = static_cast<int16_t>(qrModules + 2 * q);
                if (candidate <= screenH && (screenW - candidate - 4) >= 64) {
                    quietZone = q;
                    break;
                }
            }
        }
    }

    const int16_t boxSize = static_cast<int16_t>(qrModules * scale + 2 * quietZone);
    layout.scale = static_cast<uint8_t>(scale);
    layout.quietZone = static_cast<uint8_t>(quietZone);
    layout.boxSize = boxSize;
    layout.textMode = mode;

    if (mode == TextLayout::Side) {
        layout.boxX = std::clamp<int16_t>(static_cast<int16_t>((screenW - boxSize - minTextW) / 2), 0, 4);
        layout.boxY = static_cast<int16_t>((screenH - boxSize) / 2);
        layout.textX = static_cast<int16_t>(layout.boxX + boxSize + 4);
        layout.textY = 0;
        layout.textW = static_cast<int16_t>(screenW - layout.textX - 1);
        layout.textH = screenH;
    } else if (mode == TextLayout::Bottom) {
        layout.boxX = static_cast<int16_t>((screenW - boxSize) / 2);
        const int16_t remH = static_cast<int16_t>(screenH - boxSize);
        const int16_t reserve = std::min<int16_t>(remH, static_cast<int16_t>(smallFontHeight * 4 + 6));
        layout.boxY = std::max<int16_t>(0, static_cast<int16_t>((screenH - boxSize - reserve) / 2));
        layout.textX = 0;
        layout.textY = static_cast<int16_t>(layout.boxY + boxSize + 2);
        layout.textW = screenW;
        layout.textH = static_cast<int16_t>(screenH - layout.textY);
    } else {
        layout.boxX = static_cast<int16_t>((screenW - boxSize) / 2);
        layout.boxY = static_cast<int16_t>((screenH - boxSize) / 2);
    }

    layout.qrX = static_cast<int16_t>(layout.boxX + quietZone);
    layout.qrY = static_cast<int16_t>(layout.boxY + quietZone);
    layout.fits = true;
    return layout;
}

} // namespace ContactQR
} // namespace graphics

#endif // HAS_CONTACT_QR || (defined(PIO_UNIT_TESTING) && !MESHTASTIC_EXCLUDE_PKI)
