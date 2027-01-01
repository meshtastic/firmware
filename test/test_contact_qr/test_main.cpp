// Tests ContactQR helpers in src/graphics/ContactQR.{h,cpp}:
//   - isAvailable() / hasValidPublicKey()
//   - base64UrlEncode()
//   - buildSharedContact() / encodeContactPayload() / formatContactUrl()
//   - encodeContactQr()
//   - computeLayout()
//
// Contract pinned:
//   - Availability requires nodeNum != 0, display height >= 48, !is_licensed,
//   and a non-zero 32-byte public key.
//   - SharedContact URLs encode node_num, user.id ("!%08x"), short_name,
//   long_name, 32-byte public_key, and
//     manually_verified = true using unpadded RFC 4648 base64url, while
//     omitting deprecated/unnecessary fields (macaddr, hw_model, role,
//     is_unmessagable, should_ignore) so iOS/Android accept the link and keep
//     QR compact.
//   - Mixed Alphanumeric+Byte QR encoding ("HTTPS://MESHTASTIC.ORG/" +
//   "v/#<b64>") preserves lowercase /v/ for
//     App/Universal Links while keeping long names up to 22 bytes in QR V6
//     (41x41), 23-24 bytes in V7 (45x45), and 39-byte legacy names in V8
//     (49x49).
//   - computeLayout() enforces a full 4-module quiet zone on all sides,
//   scales up on larger displays, and rejects symbols that cannot fit on
//   compact displays (such as V6+ on 64x48 or any contact QR on 64x32).
//
// Regressions guarded:
//   - Missing user.id or public_key breaking iOS/Android contact import.
//   - Padding '=' or standard '+'/'/' characters corrupting URL fragments.
//   - Leaving hw_model/role/macaddr populated and blowing past QR V6/V7 limits
//   on 128x64 OLEDs.
//   - Dropping names so NodeDB::addFromContact blanks an existing peer's
//   metadata.
//
// Pure-function suite: deliberately omits TestUtil.h (like test_utf8) so no
// NodeDB/RTC/portduino globals are touched.
#include "configuration.h"
#include <unity.h>

#if HAS_CONTACT_QR || (defined(PIO_UNIT_TESTING) && !MESHTASTIC_EXCLUDE_PKI)

#include "graphics/ContactQR.h"
#include <cstring>
#include <pb_decode.h>
#include <vector>

using namespace graphics::ContactQR;

namespace
{

meshtastic_User makeSampleUser(const char *shortName, const char *longName)
{
    meshtastic_User user = meshtastic_User_init_zero;
    strncpy(user.short_name, shortName, sizeof(user.short_name) - 1);
    strncpy(user.long_name, longName, sizeof(user.long_name) - 1);
    user.public_key.size = 32;
    for (uint8_t i = 0; i < 32; i++) {
        user.public_key.bytes[i] = static_cast<uint8_t>(0xA0 + i);
    }
    return user;
}

int b64UrlCharValue(char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '-')
        return 62;
    if (c == '_')
        return 63;
    return -1;
}

std::vector<uint8_t> base64UrlDecode(const char *src)
{
    std::vector<uint8_t> out;
    const size_t len = strlen(src);
    size_t i = 0;
    while (i + 1 < len) {
        const int a = b64UrlCharValue(src[i]);
        const int b = b64UrlCharValue(src[i + 1]);
        TEST_ASSERT_GREATER_OR_EQUAL_INT(0, a);
        TEST_ASSERT_GREATER_OR_EQUAL_INT(0, b);
        out.push_back(static_cast<uint8_t>((a << 2) | (b >> 4)));
        if (i + 2 < len) {
            const int c = b64UrlCharValue(src[i + 2]);
            TEST_ASSERT_GREATER_OR_EQUAL_INT(0, c);
            out.push_back(static_cast<uint8_t>(((b & 0x0F) << 4) | (c >> 2)));
            if (i + 3 < len) {
                const int d = b64UrlCharValue(src[i + 3]);
                TEST_ASSERT_GREATER_OR_EQUAL_INT(0, d);
                out.push_back(static_cast<uint8_t>(((c & 0x03) << 6) | d));
            }
        }
        i += 4;
    }
    return out;
}

meshtastic_SharedContact decodePayload(const char *b64)
{
    const std::vector<uint8_t> bytes = base64UrlDecode(b64);
    meshtastic_SharedContact decoded = meshtastic_SharedContact_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(bytes.data(), bytes.size());
    TEST_ASSERT_TRUE(pb_decode(&stream, &meshtastic_SharedContact_msg, &decoded));
    return decoded;
}

void assertFinderPatternAt(const uint8_t *qr, int ox, int oy)
{
    for (int y = 0; y < 7; y++) {
        for (int x = 0; x < 7; x++) {
            const bool border = (x == 0 || x == 6 || y == 0 || y == 6);
            const bool center = (x >= 2 && x <= 4 && y >= 2 && y <= 4);
            const bool expected = border || center;
            TEST_ASSERT_EQUAL(expected, qrcodegen_getModule(qr, ox + x, oy + y));
        }
    }
}

} // namespace

void setUp(void) {}
void tearDown(void) {}

void test_availability_gates()
{
    meshtastic_User user = makeSampleUser("de14", "Meshtastic de14");
    TEST_ASSERT_TRUE(hasValidPublicKey(user));
    TEST_ASSERT_TRUE(isAvailable(0xE664DE14u, user, 48));
    TEST_ASSERT_TRUE(isAvailable(0xE664DE14u, user, 64));

    TEST_ASSERT_FALSE(isAvailable(0xE664DE14u, user, 40));
    TEST_ASSERT_FALSE(isAvailable(0xE664DE14u, user, 32));
    TEST_ASSERT_FALSE(isAvailable(0u, user, 64));

    user.is_licensed = true;
    TEST_ASSERT_FALSE(hasValidPublicKey(user));
    TEST_ASSERT_FALSE(isAvailable(0xE664DE14u, user, 64));

    user = makeSampleUser("de14", "Meshtastic de14");
    user.public_key.size = 31;
    TEST_ASSERT_FALSE(hasValidPublicKey(user));

    user.public_key.size = 32;
    memset(user.public_key.bytes, 0, sizeof(user.public_key.bytes));
    TEST_ASSERT_FALSE(hasValidPublicKey(user));
}

void test_base64url_vectors_and_no_padding()
{
    char out[32];

    const uint8_t empty[] = {0};
    TEST_ASSERT_EQUAL_UINT32(0, base64UrlEncode(empty, 0, out, sizeof(out)));

    const uint8_t v1[] = {'f'};
    TEST_ASSERT_EQUAL_UINT32(2, base64UrlEncode(v1, 1, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Zg", out);

    const uint8_t v2[] = {'f', 'o'};
    TEST_ASSERT_EQUAL_UINT32(3, base64UrlEncode(v2, 2, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Zm8", out);

    const uint8_t v3[] = {'f', 'o', 'o'};
    TEST_ASSERT_EQUAL_UINT32(4, base64UrlEncode(v3, 3, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Zm9v", out);

    const uint8_t v4[] = {'f', 'o', 'o', 'b'};
    TEST_ASSERT_EQUAL_UINT32(6, base64UrlEncode(v4, 4, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Zm9vYg", out);

    // Bytes that yield '-' and '_' in RFC 4648 URL-safe base64 (not '+' and '/').
    const uint8_t urlSafe[] = {0xFB, 0xEF, 0xFF};
    TEST_ASSERT_EQUAL_UINT32(4, base64UrlEncode(urlSafe, sizeof(urlSafe), out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("--__", out);
    TEST_ASSERT_NULL(strchr(out, '+'));
    TEST_ASSERT_NULL(strchr(out, '/'));
    TEST_ASSERT_NULL(strchr(out, '='));

    // Insufficient buffer must fail cleanly.
    TEST_ASSERT_EQUAL_UINT32(0, base64UrlEncode(v3, 3, out, 4));
}

void test_shared_contact_proto_roundtrip()
{
    meshtastic_User owner = makeSampleUser("de14", "Meshtastic de14");
    memset(owner.macaddr, 0x5A, sizeof(owner.macaddr));
    owner.hw_model = meshtastic_HardwareModel_SEEED_WIO_TRACKER_L1_PRO_1W;
    owner.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    owner.has_is_unmessagable = true;
    owner.is_unmessagable = true;

    char b64[kMaxBase64UrlLen + 1];
    const size_t b64Len = encodeContactPayload(0xE664DE14u, owner, b64, sizeof(b64));
    TEST_ASSERT_GREATER_THAN_UINT32(0, b64Len);

    const meshtastic_SharedContact decoded = decodePayload(b64);
    TEST_ASSERT_EQUAL_HEX32(0xE664DE14u, decoded.node_num);
    TEST_ASSERT_TRUE(decoded.has_user);
    TEST_ASSERT_EQUAL_STRING("!e664de14", decoded.user.id);
    TEST_ASSERT_EQUAL_STRING("de14", decoded.user.short_name);
    TEST_ASSERT_EQUAL_STRING("Meshtastic de14", decoded.user.long_name);
    TEST_ASSERT_EQUAL_UINT16(32, decoded.user.public_key.size);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(owner.public_key.bytes, decoded.user.public_key.bytes, 32);
    TEST_ASSERT_TRUE(decoded.manually_verified);
    TEST_ASSERT_FALSE(decoded.should_ignore);
    TEST_ASSERT_EQUAL_INT(meshtastic_HardwareModel_UNSET, decoded.user.hw_model);
    TEST_ASSERT_EQUAL_INT(meshtastic_Config_DeviceConfig_Role_CLIENT, decoded.user.role);
    TEST_ASSERT_FALSE(decoded.user.has_is_unmessagable);
    static const uint8_t zeroMac[6] = {0};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(zeroMac, decoded.user.macaddr, sizeof(zeroMac));
}

void test_url_format_and_roundtrip()
{
    const meshtastic_User owner = makeSampleUser("de14", "Meshtastic de14");
    char url[kMaxUrlLen];
    const size_t urlLen = formatContactUrl(0xE664DE14u, owner, url, sizeof(url));
    TEST_ASSERT_GREATER_THAN_UINT32(0, urlLen);

    static constexpr const char kExpectedPrefix[] = "HTTPS://MESHTASTIC.ORG/v/#";
    const size_t prefixLen = sizeof(kExpectedPrefix) - 1;
    TEST_ASSERT_EQUAL_INT(0, strncmp(url, kExpectedPrefix, prefixLen));

    const char *fragment = url + prefixLen;
    TEST_ASSERT_NULL(strchr(fragment, '+'));
    TEST_ASSERT_NULL(strchr(fragment, '/'));
    TEST_ASSERT_NULL(strchr(fragment, '='));

    const meshtastic_SharedContact decoded = decodePayload(fragment);
    TEST_ASSERT_EQUAL_HEX32(0xE664DE14u, decoded.node_num);
    TEST_ASSERT_EQUAL_STRING("!e664de14", decoded.user.id);
    TEST_ASSERT_EQUAL_STRING("de14", decoded.user.short_name);
    TEST_ASSERT_EQUAL_STRING("Meshtastic de14", decoded.user.long_name);
    TEST_ASSERT_TRUE(decoded.manually_verified);
}

void test_qr_version_fit_across_name_lengths()
{
    struct Case {
        const char *longName;
        int expectedSize;
    };
    const Case cases[] = {
        {"Node", 41},                                    // 4 B  -> QR V6 (67 B proto)
        {"Meshtastic de14", 41},                         // 15 B -> QR V6 (78 B proto)
        {"1234567890123456789012", 41},                  // 22 B -> QR V6 (85 B proto, 114 b64 chars, exact limit)
        {"12345678901234567890123", 45},                 // 23 B -> QR V7 (86 B proto, 115 b64 chars)
        {"123456789012345678901234", 45},                // 24 B -> QR V7
        {"123456789012345678901234567890123456789", 49}, // 39 B legacy -> QR V8
    };

    uint8_t qr[kQrBufferLen];
    for (const Case &tc : cases) {
        const meshtastic_User owner = makeSampleUser("de14", tc.longName);
        int qrSize = 0;
        TEST_ASSERT_TRUE(encodeContactQr(0xE664DE14u, owner, qr, sizeof(qr), &qrSize));
        TEST_ASSERT_EQUAL_INT(tc.expectedSize, qrSize);
        assertFinderPatternAt(qr, 0, 0);
        assertFinderPatternAt(qr, qrSize - 7, 0);
        assertFinderPatternAt(qr, 0, qrSize - 7);
    }
}

void test_layout_across_display_geometries()
{
    const int16_t fontH = 13;

    // 128x64 OLED across V6, V7, V8.
    for (int16_t qrModules : {41, 45, 49}) {
        const Layout l = computeLayout(128, 64, qrModules, fontH);
        TEST_ASSERT_TRUE(l.fits);
        TEST_ASSERT_EQUAL_UINT8(1, l.scale);
        TEST_ASSERT_GREATER_OR_EQUAL_UINT8(4, l.quietZone);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(TextLayout::Side), static_cast<int>(l.textMode));
        TEST_ASSERT_GREATER_OR_EQUAL_INT16(0, l.boxX);
        TEST_ASSERT_GREATER_OR_EQUAL_INT16(0, l.boxY);
        TEST_ASSERT_LESS_OR_EQUAL_INT16(128, l.boxX + l.boxSize);
        TEST_ASSERT_LESS_OR_EQUAL_INT16(64, l.boxY + l.boxSize);
        TEST_ASSERT_LESS_OR_EQUAL_INT16(128, l.textX + l.textW);
        TEST_ASSERT_GREATER_THAN_INT16(0, l.textW);
    }

    // 128x128 OLED (SH1107).
    for (int16_t qrModules : {41, 45}) {
        const Layout l = computeLayout(128, 128, qrModules, fontH);
        TEST_ASSERT_TRUE(l.fits);
        TEST_ASSERT_EQUAL_UINT8(2, l.scale);
        TEST_ASSERT_GREATER_OR_EQUAL_UINT8(8, l.quietZone);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(TextLayout::Bottom), static_cast<int>(l.textMode));
        TEST_ASSERT_LESS_OR_EQUAL_INT16(128, l.boxY + l.boxSize);
    }

    // 250x122 E-Ink.
    for (int16_t qrModules : {41, 45, 49}) {
        const Layout l = computeLayout(250, 122, qrModules, fontH);
        TEST_ASSERT_TRUE(l.fits);
        TEST_ASSERT_EQUAL_UINT8(2, l.scale);
        TEST_ASSERT_GREATER_OR_EQUAL_UINT8(8, l.quietZone);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(TextLayout::Side), static_cast<int>(l.textMode));
    }

    // 320x240 TFT.
    {
        const Layout l = computeLayout(320, 240, 41, fontH);
        TEST_ASSERT_TRUE(l.fits);
        TEST_ASSERT_GREATER_OR_EQUAL_UINT8(3, l.scale);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(TextLayout::Side), static_cast<int>(l.textMode));
    }

    // 64x48 compact panel: fits V5 (37 + 8 = 45) without text, rejects V6-V8.
    {
        const Layout l = computeLayout(64, 48, 37, fontH);
        TEST_ASSERT_TRUE(l.fits);
        TEST_ASSERT_EQUAL_UINT8(1, l.scale);
        TEST_ASSERT_EQUAL_UINT8(4, l.quietZone);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(TextLayout::None), static_cast<int>(l.textMode));
        TEST_ASSERT_LESS_OR_EQUAL_INT16(48, l.boxSize);
    }
    for (int16_t qrModules : {41, 45, 49}) {
        const Layout l = computeLayout(64, 48, qrModules, fontH);
        TEST_ASSERT_FALSE(l.fits);
    }

    // 64x49 panel: exact fit for V6 (41 + 8 = 49) with full 4-module quiet zone.
    {
        const Layout l = computeLayout(64, 49, 41, fontH);
        TEST_ASSERT_TRUE(l.fits);
        TEST_ASSERT_EQUAL_UINT8(1, l.scale);
        TEST_ASSERT_EQUAL_UINT8(4, l.quietZone);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(TextLayout::None), static_cast<int>(l.textMode));
    }

    // 64x32 tiny panel: too small for V6.
    {
        const Layout l = computeLayout(64, 32, 41, fontH);
        TEST_ASSERT_FALSE(l.fits);
    }

    // Tall portrait displays stack QR above a 4-line text area.
    {
        const Layout l = computeLayout(64, 128, 41, fontH);
        TEST_ASSERT_TRUE(l.fits);
        TEST_ASSERT_EQUAL_UINT8(1, l.scale);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(TextLayout::Bottom), static_cast<int>(l.textMode));
        TEST_ASSERT_GREATER_OR_EQUAL_INT16(fontH * 3, l.textH);
    }
    {
        const Layout l = computeLayout(170, 320, 41, fontH);
        TEST_ASSERT_TRUE(l.fits);
        TEST_ASSERT_GREATER_OR_EQUAL_UINT8(3, l.scale);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(TextLayout::Bottom), static_cast<int>(l.textMode));
        TEST_ASSERT_GREATER_OR_EQUAL_INT16(fontH * 3, l.textH);
    }
    {
        const Layout l = computeLayout(240, 320, 41, fontH);
        TEST_ASSERT_TRUE(l.fits);
        TEST_ASSERT_GREATER_OR_EQUAL_UINT8(4, l.scale);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(TextLayout::Bottom), static_cast<int>(l.textMode));
        TEST_ASSERT_GREATER_OR_EQUAL_INT16(fontH * 3, l.textH);
    }
}

void test_remote_peer_manually_verified_flag()
{
    const meshtastic_User peer = makeSampleUser("peer", "Remote Peer");

    TEST_ASSERT_TRUE(isKeyAvailable(0x12345678u, peer.public_key.bytes, peer.public_key.size, false, 64));
    TEST_ASSERT_FALSE(isKeyAvailable(0x12345678u, peer.public_key.bytes, peer.public_key.size, true, 64));
    TEST_ASSERT_FALSE(isKeyAvailable(0x12345678u, nullptr, 32, false, 64));
    TEST_ASSERT_FALSE(isKeyAvailable(0x12345678u, peer.public_key.bytes, 31, false, 64));
    TEST_ASSERT_FALSE(isKeyAvailable(0u, peer.public_key.bytes, 32, false, 64));
    TEST_ASSERT_FALSE(isKeyAvailable(0x12345678u, peer.public_key.bytes, 32, false, 40));

    char verifiedB64[kMaxBase64UrlLen + 1];
    char unverifiedB64[kMaxBase64UrlLen + 1];
    const size_t verifiedLen = encodeContactPayload(0x12345678u, peer, verifiedB64, sizeof(verifiedB64), true);
    const size_t unverifiedLen = encodeContactPayload(0x12345678u, peer, unverifiedB64, sizeof(unverifiedB64), false);
    TEST_ASSERT_GREATER_THAN_UINT32(0, verifiedLen);
    TEST_ASSERT_GREATER_THAN_UINT32(0, unverifiedLen);
    // Omitting manually_verified=false saves 2 protobuf bytes on the wire.
    TEST_ASSERT_LESS_THAN_UINT32(verifiedLen, unverifiedLen);

    const meshtastic_SharedContact verified = decodePayload(verifiedB64);
    TEST_ASSERT_TRUE(verified.manually_verified);
    TEST_ASSERT_EQUAL_HEX32(0x12345678u, verified.node_num);
    TEST_ASSERT_EQUAL_STRING("!12345678", verified.user.id);

    const meshtastic_SharedContact unverified = decodePayload(unverifiedB64);
    TEST_ASSERT_FALSE(unverified.manually_verified);
    TEST_ASSERT_EQUAL_HEX32(0x12345678u, unverified.node_num);
    TEST_ASSERT_EQUAL_STRING("!12345678", unverified.user.id);
}

void setup()
{
    UNITY_BEGIN();
    RUN_TEST(test_availability_gates);
    RUN_TEST(test_base64url_vectors_and_no_padding);
    RUN_TEST(test_shared_contact_proto_roundtrip);
    RUN_TEST(test_url_format_and_roundtrip);
    RUN_TEST(test_qr_version_fit_across_name_lengths);
    RUN_TEST(test_layout_across_display_geometries);
    RUN_TEST(test_remote_peer_manually_verified_flag);
    exit(UNITY_END());
}

void loop() {}

#else // !(HAS_CONTACT_QR || (defined(PIO_UNIT_TESTING) && !MESHTASTIC_EXCLUDE_PKI))

void setUp(void) {}
void tearDown(void) {}

void setup()
{
    UNITY_BEGIN();
    exit(UNITY_END());
}

void loop() {}

#endif
