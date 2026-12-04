// Font packs in a board's raw flash (graphics/fontpack/FlashSlots): one pack per slot, its header written last, so an
// interrupted or refused install leaves the slot free and the pack it was replacing in place. The flash here is RAM
// that behaves like NOR flash: erasing sets bytes to 0xFF, and writing to bytes that aren't erased fails the test.

#include "TestUtil.h"
#include "configuration.h"
#include <unity.h>

#include "graphics/fontpack/FontPacks.h"

#if HAS_FONTPACKS

#include "graphics/fontpack/FlashSlots.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

using graphics::FlashSlots;
using graphics::RawFlash;
using graphics::SlotFontStore;

class RamFlash : public RawFlash
{
  public:
    explicit RamFlash(uint32_t size) : mem(size, 0x00) {} // not erased: whatever a new chip holds

    uint32_t size() const override { return mem.size(); }
    uint32_t eraseSize() const override { return 4096; }

    bool read(uint32_t addr, void *buf, uint32_t len) override
    {
        if (addr > mem.size() || len > mem.size() - addr)
            return false;
        if (addr < failTo && addr + len > failFrom) // a read error there (a chip not answering, a bad line)
            return false;
        memcpy(buf, mem.data() + addr, len);
        return true;
    }

    bool write(uint32_t addr, const void *buf, uint32_t len) override
    {
        if (addr > mem.size() || len > mem.size() - addr)
            return false;
        const uint8_t *b = static_cast<const uint8_t *>(buf);
        for (uint32_t i = 0; i < len; i++) {
            if (mem[addr + i] != 0xFF)
                writesToUnerased++;
            mem[addr + i] &= b[i];
        }
        return true;
    }

    bool erase(uint32_t addr, uint32_t len) override
    {
        if (addr % eraseSize() || len % eraseSize() || addr > mem.size() || len > mem.size() - addr)
            return false;
        memset(mem.data() + addr, 0xFF, len);
        return true;
    }

    std::vector<uint8_t> mem;
    int writesToUnerased = 0;
    uint32_t failFrom = 0, failTo = 0; // reads overlapping [failFrom, failTo) fail
};

static constexpr uint32_t kSlotSize = 64 * 1024;
static constexpr int kSlots = 3;

static std::vector<uint8_t> packBytes(uint32_t size, uint8_t seed)
{
    std::vector<uint8_t> b(size);
    for (uint32_t i = 0; i < size; i++)
        b[i] = (uint8_t)(i * 31 + seed);
    return b;
}

// Installs as FontPacks does: begin, writes in transfer-sized pieces, commit
static bool install(FlashSlots &s, int slot, const char *name, const std::vector<uint8_t> &bytes, uint32_t piece = 128)
{
    if (!s.begin(slot))
        return false;
    for (uint32_t off = 0; off < bytes.size(); off += piece) {
        const uint32_t n = std::min<uint32_t>(piece, bytes.size() - off);
        if (!s.write(slot, off, bytes.data() + off, n))
            return false;
    }
    return s.commit(slot, name, bytes.size());
}

static bool storedEquals(FlashSlots &s, int slot, const std::vector<uint8_t> &bytes)
{
    FlashSlots::Info in;
    if (!s.info(slot, in) || in.size != bytes.size())
        return false;
    SlotFontStore store(s.device(), s.packAddr(slot), in.size);
    std::vector<uint8_t> back(in.size);
    return store.read(0, back.data(), in.size) && back == bytes;
}

void setUp(void) {}
void tearDown(void) {}

void test_new_flash_has_free_slots(void)
{
    RamFlash flash(kSlotSize * kSlots);
    FlashSlots s(flash, 0, kSlotSize, kSlots);
    FlashSlots::Info in;
    for (int i = 0; i < kSlots; i++)
        TEST_ASSERT_FALSE(s.info(i, in));
    TEST_ASSERT_EQUAL(0, s.findFree());
    TEST_ASSERT_EQUAL(-1, s.find("cjk16.mfp"));
}

void test_install_and_read_back(void)
{
    RamFlash flash(kSlotSize * kSlots);
    FlashSlots s(flash, 0, kSlotSize, kSlots);
    // Pieces that straddle the erase units, up to a pack that fills the slot
    const std::vector<uint8_t> pack = packBytes(s.maxPackSize(), 7);
    TEST_ASSERT_TRUE(install(s, 0, "cjk16.mfp", pack, 133));
    TEST_ASSERT_EQUAL(0, flash.writesToUnerased);
    TEST_ASSERT_TRUE(storedEquals(s, 0, pack));
    FlashSlots::Info in;
    TEST_ASSERT_TRUE(s.info(0, in));
    TEST_ASSERT_EQUAL_STRING("cjk16.mfp", in.name);
    TEST_ASSERT_EQUAL(0, s.find("cjk16.mfp"));
    TEST_ASSERT_EQUAL(1, s.findFree());
}

void test_reinstalled_pack_is_the_newest(void)
{
    RamFlash flash(kSlotSize * kSlots);
    FlashSlots s(flash, 0, kSlotSize, kSlots);
    const std::vector<uint8_t> v1 = packBytes(5000, 1), v2 = packBytes(7000, 2);
    TEST_ASSERT_TRUE(install(s, 0, "ja16.mfp", v1));
    TEST_ASSERT_TRUE(install(s, 1, "ja16.mfp", v2));
    TEST_ASSERT_EQUAL(1, s.find("ja16.mfp")); // the higher install counter
    TEST_ASSERT_TRUE(s.clear(0));             // as FontPacks frees the older one
    TEST_ASSERT_EQUAL(1, s.find("ja16.mfp"));
    TEST_ASSERT_EQUAL(0, s.findFree());
    // Installed again into the freed slot: newer still
    TEST_ASSERT_TRUE(install(s, 0, "ja16.mfp", v1));
    TEST_ASSERT_EQUAL(0, s.find("ja16.mfp"));
    TEST_ASSERT_EQUAL(0, flash.writesToUnerased);
}

void test_interrupted_install_leaves_the_slot_free(void)
{
    RamFlash flash(kSlotSize * kSlots);
    FlashSlots s(flash, 0, kSlotSize, kSlots);
    const std::vector<uint8_t> old = packBytes(9000, 3), next = packBytes(20000, 4);
    TEST_ASSERT_TRUE(install(s, 0, "cjk16.mfp", old));
    // The new copy goes to a free slot; the transfer stops before the commit
    const int slot = s.findFree();
    TEST_ASSERT_EQUAL(1, slot);
    TEST_ASSERT_TRUE(s.begin(slot));
    TEST_ASSERT_TRUE(s.write(slot, 0, next.data(), 10000));
    FlashSlots::Info in;
    TEST_ASSERT_FALSE(s.info(slot, in));
    TEST_ASSERT_EQUAL(slot, s.findFree());
    TEST_ASSERT_EQUAL(0, s.find("cjk16.mfp"));
    TEST_ASSERT_TRUE(storedEquals(s, 0, old));
    // The next install into that slot starts from scratch
    TEST_ASSERT_TRUE(install(s, slot, "cjk16.mfp", next));
    TEST_ASSERT_TRUE(storedEquals(s, slot, next));
    TEST_ASSERT_EQUAL(0, flash.writesToUnerased);
}

void test_clear_frees_a_slot(void)
{
    RamFlash flash(kSlotSize * kSlots);
    FlashSlots s(flash, 0, kSlotSize, kSlots);
    TEST_ASSERT_TRUE(install(s, 0, "a.mfp", packBytes(100, 5)));
    TEST_ASSERT_TRUE(install(s, 1, "b.mfp", packBytes(100, 6)));
    TEST_ASSERT_TRUE(s.clear(0));
    TEST_ASSERT_EQUAL(-1, s.find("a.mfp"));
    TEST_ASSERT_EQUAL(1, s.find("b.mfp"));
    TEST_ASSERT_EQUAL(0, s.findFree());
}

void test_refuses_what_doesnt_fit(void)
{
    RamFlash flash(kSlotSize * kSlots);
    FlashSlots s(flash, 0, kSlotSize, kSlots);
    uint8_t b[16] = {};
    TEST_ASSERT_TRUE(s.begin(0));
    TEST_ASSERT_FALSE(s.write(0, s.maxPackSize() - 8, b, sizeof(b))); // past the slot
    TEST_ASSERT_FALSE(s.write(kSlots, 0, b, sizeof(b)));              // no such slot
    TEST_ASSERT_FALSE(s.begin(-1));
    TEST_ASSERT_FALSE(s.commit(0, "big.mfp", s.maxPackSize() + 1));
    TEST_ASSERT_FALSE(s.commit(0, "empty.mfp", 0));
}

void test_all_slots_full(void)
{
    RamFlash flash(kSlotSize * kSlots);
    FlashSlots s(flash, 0, kSlotSize, kSlots);
    for (int i = 0; i < kSlots; i++) {
        char name[16];
        snprintf(name, sizeof(name), "p%d.mfp", i);
        TEST_ASSERT_TRUE(install(s, i, name, packBytes(300, (uint8_t)i)));
    }
    TEST_ASSERT_EQUAL(-1, s.findFree());
}

void test_damaged_header_is_a_free_slot(void)
{
    RamFlash flash(kSlotSize * kSlots);
    FlashSlots s(flash, 0, kSlotSize, kSlots);
    TEST_ASSERT_TRUE(install(s, 0, "cjk16.mfp", packBytes(4000, 9)));
    flash.mem[20] ^= 0x01; // a byte of the name, under the header's CRC
    FlashSlots::Info in;
    TEST_ASSERT_FALSE(s.info(0, in));
    TEST_ASSERT_EQUAL(0, s.findFree());
}

void test_unreadable_header_is_not_a_free_slot(void)
{
    // A header that can't be read may hold a pack: an install must not take its slot and erase it
    RamFlash flash(kSlotSize * kSlots);
    FlashSlots s(flash, 0, kSlotSize, kSlots);
    const std::vector<uint8_t> pack = packBytes(4000, 5);
    TEST_ASSERT_TRUE(install(s, 0, "cjk16.mfp", pack));
    flash.failFrom = 0;
    flash.failTo = FlashSlots::kHeaderSize;
    TEST_ASSERT_TRUE(s.state(0) == FlashSlots::State::Unreadable);
    TEST_ASSERT_EQUAL(1, s.findFree());
    // When it reads again, the pack is still there
    flash.failTo = 0;
    TEST_ASSERT_TRUE(storedEquals(s, 0, pack));
}

void test_slots_after_a_base_address(void)
{
    // Slots from 1 MB in, as a board keeping something else at the start of the chip would have them
    RamFlash flash(0x100000 + kSlotSize * 2);
    FlashSlots s(flash, 0x100000, kSlotSize, 2);
    const std::vector<uint8_t> pack = packBytes(30000, 11);
    TEST_ASSERT_TRUE(install(s, 1, "x.mfp", pack));
    TEST_ASSERT_TRUE(storedEquals(s, 1, pack));
    for (uint32_t i = 0; i < 0x100000; i++)
        TEST_ASSERT_EQUAL_HEX8(0x00, flash.mem[i]); // untouched
}

void test_slot_store_reads_stay_inside_the_pack(void)
{
    RamFlash flash(kSlotSize * kSlots);
    FlashSlots s(flash, 0, kSlotSize, kSlots);
    TEST_ASSERT_TRUE(install(s, 0, "a.mfp", packBytes(1000, 12)));
    SlotFontStore store(s.device(), s.packAddr(0), 1000);
    uint8_t b[8];
    TEST_ASSERT_TRUE(store.read(992, b, 8));
    TEST_ASSERT_FALSE(store.read(993, b, 8));
    TEST_ASSERT_FALSE(store.read(0xFFFFFFF0u, b, 8)); // no wrap-around
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_new_flash_has_free_slots);
    RUN_TEST(test_install_and_read_back);
    RUN_TEST(test_reinstalled_pack_is_the_newest);
    RUN_TEST(test_interrupted_install_leaves_the_slot_free);
    RUN_TEST(test_clear_frees_a_slot);
    RUN_TEST(test_refuses_what_doesnt_fit);
    RUN_TEST(test_all_slots_full);
    RUN_TEST(test_damaged_header_is_a_free_slot);
    RUN_TEST(test_unreadable_header_is_not_a_free_slot);
    RUN_TEST(test_slots_after_a_base_address);
    RUN_TEST(test_slot_store_reads_stay_inside_the_pack);
    exit(UNITY_END());
}

void loop() {}

#else // !HAS_FONTPACKS

void setUp(void) {}
void tearDown(void) {}
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    exit(UNITY_END());
}
void loop() {}

#endif
