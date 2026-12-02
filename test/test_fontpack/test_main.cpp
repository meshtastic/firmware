// The font pack reader (graphics/fontpack/fontpack.c): a pack's glyphs are found and read, and a damaged or hostile pack
// is refused or gives missing glyphs, never a read outside the pack.

#include "TestUtil.h"
#include "configuration.h"
#include "graphics/fontpack/fontpack.h"
#include <cstring>
#include <unity.h>
#include <vector>

// A 12 px pack of 日本語中文한글 (7 glyphs, 378 bytes), made with MeshtasticFontPacks' mkfontpack.py from Fusion Pixel
// Font 12 px (OFL-1.1): mkfontpack.py --font fusion-pixel-12px-proportional-zh_hans.ttf --size 12 --text chars.txt
static const uint8_t kPack[] = {
    0x4D, 0x46, 0x50, 0x4B, 0x02, 0x00, 0x50, 0x00, 0x7A, 0x01, 0x00, 0x00, 0x05, 0x12, 0x6D, 0xE7, 0x01, 0x0D, 0x0A, 0x0C, 0x01,
    0x01, 0x02, 0x00, 0x07, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x50, 0x00, 0x00, 0x00, 0x58, 0x00, 0x00, 0x00, 0x6D, 0x00,
    0x00, 0x00, 0x71, 0x00, 0x00, 0x00, 0x7B, 0x00, 0x00, 0x00, 0x82, 0x00, 0x00, 0x00, 0x86, 0x00, 0x00, 0x00, 0x6D, 0x00, 0x00,
    0x00, 0xF3, 0x00, 0x00, 0x00, 0x87, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x2D, 0x4E, 0x00, 0x87, 0x65, 0x00, 0xE5, 0x65, 0x00, 0x2C, 0x67, 0x00, 0x9E, 0x8A, 0x00, 0x00, 0xAE,
    0x00, 0x5C, 0xD5, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0B, 0x0B, 0x00, 0x00, 0x0C, 0x09, 0x0B, 0x01, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x83, 0xFF, 0xC2, 0x18, 0x43, 0x08, 0x7F, 0xF8, 0x20, 0x04, 0x00,
    0x80, 0x10, 0x00, 0x08, 0x00, 0x83, 0xFF, 0x90, 0x42, 0x08, 0x22, 0x04, 0x40, 0x50, 0x04, 0x03, 0x63, 0x83, 0x80, 0xFF, 0xC0,
    0x60, 0x30, 0x18, 0x0F, 0xFE, 0x03, 0x01, 0x80, 0xC0, 0x7F, 0xE0, 0x04, 0x00, 0x83, 0xFF, 0x8A, 0x81, 0x50, 0x2A, 0x09, 0x21,
    0x24, 0x5F, 0x50, 0x84, 0x10, 0x00, 0x8F, 0xE8, 0x43, 0xBF, 0x02, 0x2E, 0x44, 0x3F, 0xF8, 0x00, 0x7F, 0xE8, 0x35, 0x07, 0xBF,
    0x80, 0x7F, 0xC0, 0x08, 0x01, 0x00, 0x2F, 0xFE, 0x00, 0x1F, 0xF0, 0x02, 0x7F, 0xC8, 0x01, 0xFF, 0x00, 0x10, 0x5F, 0xE8, 0xF1,
    0x21, 0x34, 0x24, 0x78, 0x80, 0x12, 0x02, 0x40, 0x08, 0x01, 0xFF, 0x00, 0x6E, 0x61, 0x6D, 0x65, 0x3D, 0x74, 0x65, 0x73, 0x74,
    0x0A, 0x66, 0x6F, 0x6E, 0x74, 0x3D, 0x66, 0x75, 0x73, 0x69, 0x6F, 0x6E, 0x2D, 0x70, 0x69, 0x78, 0x65, 0x6C, 0x2D, 0x31, 0x32,
    0x70, 0x78, 0x2D, 0x70, 0x72, 0x6F, 0x70, 0x6F, 0x72, 0x74, 0x69, 0x6F, 0x6E, 0x61, 0x6C, 0x2D, 0x7A, 0x68, 0x5F, 0x68, 0x61,
    0x6E, 0x73, 0x2E, 0x74, 0x74, 0x66, 0x0A, 0x73, 0x69, 0x7A, 0x65, 0x3D, 0x31, 0x32, 0x0A, 0x6C, 0x69, 0x63, 0x65, 0x6E, 0x73,
    0x65, 0x3D, 0x4F, 0x46, 0x4C, 0x2D, 0x31, 0x2E, 0x31, 0x0A, 0x73, 0x6F, 0x75, 0x72, 0x63, 0x65, 0x3D, 0x46, 0x75, 0x73, 0x69,
    0x6F, 0x6E, 0x20, 0x50, 0x69, 0x78, 0x65, 0x6C, 0x20, 0x46, 0x6F, 0x6E, 0x74, 0x0A, 0x63, 0x72, 0x65, 0x61, 0x74, 0x65, 0x64,
    0x3D, 0x32, 0x30, 0x32, 0x36, 0x2D, 0x31, 0x32, 0x2D, 0x30, 0x32, 0x54, 0x30, 0x36, 0x3A, 0x35, 0x33, 0x3A, 0x35, 0x33, 0x5A,
};

struct Store {
    std::vector<uint8_t> bytes;
    int reads = 0;
};

static bool storeRead(void *ctx, uint32_t off, void *buf, uint32_t len)
{
    Store *s = static_cast<Store *>(ctx);
    s->reads++;
    if (off > s->bytes.size() || len > s->bytes.size() - off)
        return false;
    memcpy(buf, s->bytes.data() + off, len);
    return true;
}

static Store packStore()
{
    Store s;
    s.bytes.assign(kPack, kPack + sizeof(kPack));
    return s;
}

static fp_result openStore(fp_pack &pack, Store &s)
{
    return fp_open(&pack, storeRead, &s, (uint32_t)s.bytes.size());
}

void setUp(void) {}
void tearDown(void) {}

void test_open_and_verify(void)
{
    Store s = packStore();
    fp_pack pack;
    TEST_ASSERT_EQUAL(FP_OK, openStore(pack, s));
    TEST_ASSERT_EQUAL(FP_OK, fp_verify(&pack));
    TEST_ASSERT_EQUAL_UINT32(7, pack.glyph_count);
    TEST_ASSERT_EQUAL_UINT8(13, pack.line_height);
    TEST_ASSERT_EQUAL_UINT8(10, pack.baseline);
}

void test_find_glyphs(void)
{
    Store s = packStore();
    fp_pack pack;
    TEST_ASSERT_EQUAL(FP_OK, openStore(pack, s));
    const uint32_t have[] = {0x65E5, 0x672C, 0x8A9E, 0x4E2D, 0x6587, 0xD55C, 0xAE00}; // 日本語中文한글
    for (uint32_t cp : have) {
        fp_glyph g;
        TEST_ASSERT_TRUE_MESSAGE(fp_find(&pack, cp, &g), "a glyph of the pack");
        TEST_ASSERT_TRUE(g.advance > 0);
        TEST_ASSERT_TRUE(g.width > 0 && g.height > 0);
        uint8_t bits[64];
        TEST_ASSERT_TRUE(fp_bitmap_size(&g) <= sizeof(bits));
        TEST_ASSERT_TRUE(fp_read_bitmap(&pack, &g, bits, sizeof(bits)));
        int ink = 0;
        for (int y = 0; y < g.height; y++)
            for (int x = 0; x < g.width; x++)
                ink += fp_pixel(bits, g.width, x, y);
        TEST_ASSERT_TRUE(ink > 0);
    }
    fp_glyph g;
    TEST_ASSERT_FALSE(fp_find(&pack, 'A', &g));
    TEST_ASSERT_FALSE(fp_find(&pack, 0x65E6, &g)); // next to 日
    TEST_ASSERT_FALSE(fp_find(&pack, 0x10FFFF, &g));
    TEST_ASSERT_FALSE(fp_find(&pack, 0x110000, &g));
}

void test_metrics_in_ram_give_the_same_glyphs(void)
{
    Store s = packStore();
    fp_pack fromStore, inRam;
    TEST_ASSERT_EQUAL(FP_OK, openStore(fromStore, s));
    TEST_ASSERT_EQUAL(FP_OK, openStore(inRam, s));
    std::vector<uint8_t> metrics(fp_metrics_size(&inRam));
    TEST_ASSERT_TRUE(fp_load_metrics(&inRam, metrics.data(), (uint32_t)metrics.size()));
    fp_glyph a, b;
    TEST_ASSERT_TRUE(fp_find(&fromStore, 0xAE00, &a));
    TEST_ASSERT_TRUE(fp_find(&inRam, 0xAE00, &b));
    TEST_ASSERT_EQUAL_UINT32(a.bitmap_offset, b.bitmap_offset);
    TEST_ASSERT_EQUAL_UINT8(a.advance, b.advance);
    TEST_ASSERT_EQUAL_UINT8(a.width, b.width);
    TEST_ASSERT_EQUAL_UINT8(a.height, b.height);
    TEST_ASSERT_EQUAL_INT8(a.x_offset, b.x_offset);
    TEST_ASSERT_EQUAL_INT8(a.y_offset, b.y_offset);
}

void test_refuses_damaged_packs(void)
{
    fp_pack pack;
    {
        Store s = packStore();
        s.bytes[0] = 'X';
        TEST_ASSERT_EQUAL(FP_ERR_MAGIC, openStore(pack, s));
    }
    {
        Store s = packStore();
        s.bytes[4] = 3; // version
        TEST_ASSERT_EQUAL(FP_ERR_VERSION, openStore(pack, s));
    }
    {
        Store s = packStore();
        s.bytes[s.bytes.size() - 1] ^= 0x01; // a byte under the CRC
        TEST_ASSERT_EQUAL(FP_OK, openStore(pack, s));
        TEST_ASSERT_EQUAL(FP_ERR_CRC, fp_verify(&pack));
    }
    {
        Store s = packStore();
        s.bytes.resize(s.bytes.size() - 10); // truncated
        TEST_ASSERT_NOT_EQUAL(FP_OK, openStore(pack, s));
    }
    {
        Store s = packStore();
        s.bytes.resize(40); // shorter than the header
        TEST_ASSERT_NOT_EQUAL(FP_OK, openStore(pack, s));
    }
}

// Every single-byte change of the header and tables: the pack is refused, or its lookups stay inside it (the store
// refuses reads past its end, and a read outside would fail the lookup, not crash)
void test_damaged_bytes_never_read_outside(void)
{
    const uint32_t cps[] = {0x65E5, 0xAE00, 'A', 0x10000};
    for (size_t i = 0; i < sizeof(kPack); i++) {
        for (uint8_t v : {(uint8_t)0x00, (uint8_t)0xFF, (uint8_t)(kPack[i] ^ 0x80)}) {
            Store s = packStore();
            s.bytes[i] = v;
            fp_pack pack;
            if (openStore(pack, s) != FP_OK)
                continue;
            for (uint32_t cp : cps) {
                fp_glyph g;
                if (!fp_find(&pack, cp, &g))
                    continue;
                uint8_t bits[288];
                if (fp_bitmap_size(&g) <= sizeof(bits))
                    fp_read_bitmap(&pack, &g, bits, sizeof(bits));
            }
        }
    }
    TEST_PASS();
}

static uint32_t next(const char *s, size_t len, size_t &used)
{
    const char *p = s;
    const uint32_t cp = fp_utf8_next(&p, s + len);
    used = p - s;
    return cp;
}

void test_utf8_decoding(void)
{
    size_t used;
    TEST_ASSERT_EQUAL_HEX32('a', next("a", 1, used));
    TEST_ASSERT_EQUAL(1, used);
    TEST_ASSERT_EQUAL_HEX32(0x65E5, next("\xE6\x97\xA5", 3, used)); // 日
    TEST_ASSERT_EQUAL(3, used);
    TEST_ASSERT_EQUAL_HEX32(0x20021, next("\xF0\xA0\x80\xA1", 4, used)); // 𠀡
    TEST_ASSERT_EQUAL(4, used);
    // Invalid: U+FFFD, one byte at a time
    TEST_ASSERT_EQUAL_HEX32(0xFFFD, next("\xE6\x97", 2, used)); // truncated
    TEST_ASSERT_EQUAL(1, used);
    TEST_ASSERT_EQUAL_HEX32(0xFFFD, next("\xC0\xAF", 2, used)); // overlong
    TEST_ASSERT_EQUAL(1, used);
    TEST_ASSERT_EQUAL_HEX32(0xFFFD, next("\xED\xA0\x80", 3, used)); // a surrogate
    TEST_ASSERT_EQUAL(1, used);
    TEST_ASSERT_EQUAL_HEX32(0xFFFD, next("\xF4\x90\x80\x80", 4, used)); // above U+10FFFF
    TEST_ASSERT_EQUAL(1, used);
    TEST_ASSERT_EQUAL_HEX32(0xFFFD, next("\x80", 1, used)); // a lone continuation byte
    TEST_ASSERT_EQUAL(1, used);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_open_and_verify);
    RUN_TEST(test_find_glyphs);
    RUN_TEST(test_metrics_in_ram_give_the_same_glyphs);
    RUN_TEST(test_refuses_damaged_packs);
    RUN_TEST(test_damaged_bytes_never_read_outside);
    RUN_TEST(test_utf8_decoding);
    exit(UNITY_END());
}

void loop() {}
