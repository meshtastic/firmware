#include "graphics/fontpack/FontPacks.h"

#if HAS_FONTPACKS

#include "FSCommon.h"
#include "SPILock.h"
#include "concurrency/LockGuard.h"
#include "concurrency/OSThread.h"
#include "graphics/fontpack/FileFontStore.h"
#include "graphics/fontpack/FlashSlots.h"
#include "graphics/fontpack/RawFlash.h"
#include "graphics/fontpack/StrokeInput.h"
#include "graphics/fontpack/fontpack.h"
#include "graphics/fontpack/strokedict.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <strings.h>
#include <utility>
#include <vector>

// A pack received as a file must leave this much of the filesystem free (settings, node database, messages)
#ifndef FONTPACK_FS_RESERVE
#define FONTPACK_FS_RESERVE (128 * 1024)
#endif
#ifndef FONTPACK_MAX_PACKS
#define FONTPACK_MAX_PACKS 4
#endif
// Glyphs kept in RAM (two ways per set, by code point): enough for a screen of text, in PSRAM when the board has it. The
// largest bitmap a cache entry holds (32 bytes: 16x16)
#ifndef FONTPACK_CACHE_SIZE
#define FONTPACK_CACHE_SIZE 64
#endif
#ifndef FONTPACK_CACHE_SIZE_PSRAM
#define FONTPACK_CACHE_SIZE_PSRAM 1024
#endif
#ifndef FONTPACK_CACHE_BITMAP
#define FONTPACK_CACHE_BITMAP 32
#endif
// A pack's metrics table (5 bytes per distinct glyph metrics) is kept in RAM up to this size; larger ones are read from
// the pack
#ifndef FONTPACK_MAX_METRICS_RAM
#define FONTPACK_MAX_METRICS_RAM 4096
#endif
// A pack's lookup index (fp_load_index: about 2 KB for a CJK pack) is kept in RAM up to this size: a lookup then reads
// the pack 2 or 3 times instead of about 20
#ifndef FONTPACK_MAX_INDEX_RAM
#define FONTPACK_MAX_INDEX_RAM 4096
#endif
// Larger glyphs are read on demand into a stack buffer this size (48x48); glyphs larger still are drawn as a box
#define FONTPACK_MAX_BITMAP 288

namespace graphics
{

/// Boards that keep their packs in a raw storage define their own fontPackFlash() (QspiRawFlash.cpp...)
__attribute__((weak)) RawFlash *fontPackFlash()
{
    return nullptr;
}

namespace FontPacks
{

namespace
{

// The filesystem's used bytes, spiLock held. ESP32's LittleFS counts an open file again each time another handle opens
// it (a directory walk while a pack is in use) until reboot, so its usedBytes() can say full on a half-empty filesystem:
// there, the files' sizes in whole blocks and a metadata pair per directory instead
size_t usedFsBytes()
{
#ifdef ARCH_ESP32
    constexpr size_t kBlock = 4096;
    bool limited = false;
    const std::vector<meshtastic_FileInfo> files = getFiles("/", 10, 128, &limited);
    if (limited)
        return fsUsedBytes();
    size_t used = 2 * kBlock; // the root directory
    std::vector<std::string> dirs;
    for (const auto &f : files) {
        used += (f.size_bytes + kBlock - 1) / kBlock * kBlock;
        std::string dir(f.file_name);
        for (size_t slash = dir.rfind('/'); slash != std::string::npos && slash > 0; slash = dir.rfind('/')) {
            dir.resize(slash);
            if (std::find(dirs.begin(), dirs.end(), dir) != dirs.end())
                break;
            dirs.push_back(dir);
            used += 2 * kBlock;
        }
    }
    return std::min(used, fsTotalBytes());
#else
    return fsUsedBytes();
#endif
}

struct Pack {
    std::unique_ptr<FontStore> store; // a file, or a flash slot
    fp_pack pack = {};
    uint8_t *metrics = nullptr; // the pack's metrics table in RAM, when small enough
    uint8_t *index = nullptr;   // the pack's lookup index in RAM, when small enough
    Pack() = default;
    Pack(const Pack &) = delete; // it owns metrics and index
    Pack &operator=(const Pack &) = delete;
    ~Pack()
    {
        free(metrics);
        free(index);
    }
};

// Plain data: the cache is allocated with calloc (a failed allocation must not abort the device)
struct CacheEntry {
    uint32_t cp;       // UINT32_MAX: empty
    uint32_t lastUsed; // the lookup that last used it: of the two entries of a set, the older one is replaced
    int8_t packIndex;  // -1: no pack has this code point
    bool bitmapCached;
    fp_glyph glyph;
    uint8_t bitmap[FONTPACK_CACHE_BITMAP];
};

void clearEntry(CacheEntry &e, uint32_t cp)
{
    memset(&e, 0, sizeof(e));
    e.cp = cp;
    e.packIndex = -1;
}

// Guards the packs and the cache: the screen thread draws while the API thread installs or removes packs. Taken before
// the SPI lock (the store reads take it)
concurrency::Lock &packLock()
{
    static concurrency::Lock lock;
    return lock;
}

std::unique_ptr<Pack> packs[FONTPACK_MAX_PACKS];
int packCount = 0;
bool loaded = false;
std::atomic<bool> reloadRequested{false};
// The flash slots couldn't all be looked at (the flash not answering yet, its power rail off, a header unreadable): the
// packs are loaded again after kSlotRetryMs, until they could
bool slotsPending = false;
uint32_t slotsLookedAt = 0;
constexpr uint32_t kSlotRetryMs = 30000;
int maxLineHeight = 0;
// Allocated only when a pack is installed: no RAM is used otherwise
CacheEntry *cache = nullptr;
int cacheSets = 0;    // two entries each
uint32_t lookups = 0; // the lookup clock (CacheEntry::lastUsed)

// Set when a store read fails: a lookup that saw one isn't cached (the glyph may well exist)
bool readFailed = false;
bool readErrorLogged = false;

bool storeRead(void *ctx, uint32_t off, void *buf, uint32_t len)
{
    if (static_cast<FontStore *>(ctx)->read(off, buf, len))
        return true;
    readFailed = true;
    if (!readErrorLogged) {
        readErrorLogged = true;
        LOG_WARN("FontPacks: read error at %u (%u bytes): glyphs drawn as boxes until it reads again", (unsigned)off,
                 (unsigned)len);
    }
    return false;
}

// A pack being checked before it's installed: its reads touch no lookup state (the check runs without the pack lock,
// while the screen may be looking glyphs up)
bool checkRead(void *ctx, uint32_t off, void *buf, uint32_t len)
{
    return static_cast<FontStore *>(ctx)->read(off, buf, len);
}

const char *resultName(fp_result r)
{
    switch (r) {
    case FP_OK:
        return "OK";
    case FP_ERR_READ:
        return "read error";
    case FP_ERR_MAGIC:
        return "not a font pack";
    case FP_ERR_VERSION:
        return "unknown format version";
    case FP_ERR_FORMAT:
        return "malformed";
    case FP_ERR_CRC:
        return "CRC mismatch";
    }
    return "?";
}

bool endsWith(const char *s, const char *suffix)
{
    const size_t n = strlen(s), m = strlen(suffix);
    return n >= m && strcasecmp(s + n - m, suffix) == 0;
}

/// The board's flash slots, when it keeps its packs in a raw storage (FONTPACK_FLASH_SLOTS)
FlashSlots *slots()
{
#if defined(FONTPACK_FLASH_SLOTS)
    RawFlash *flash = fontPackFlash();
    if (!flash || !flash->present())
        return nullptr;
    static FlashSlots s(*flash, FONTPACK_FLASH_BASE, FONTPACK_FLASH_SLOT_SIZE, FONTPACK_FLASH_SLOTS);
    return &s;
#else
    return nullptr;
#endif
}

// When the flash was last used (0: idle); FlashIdle lets it power down after 2 s
std::atomic<uint32_t> lastFlashUse{0};

class FlashIdle : public concurrency::OSThread
{
  public:
    FlashIdle() : OSThread("FontPackFlash") {}

  protected:
    int32_t runOnce() override;
};
FlashIdle *flashIdle = nullptr;

/// The flash is in use: FlashIdle (started by its first use) powers it down once it's left alone. Pack lock held
void touchFlash()
{
    if (slots()) {
        lastFlashUse = millis() | 1;
        if (!flashIdle)
            flashIdle = new FlashIdle();
    }
}

/// Adds a pack to the packs in use. Pack lock held
void addPack(std::unique_ptr<FontStore> store, const char *label)
{
    if (packCount >= FONTPACK_MAX_PACKS)
        return;
    std::unique_ptr<Pack> p(new Pack());
    p->store = std::move(store);
    // The CRC was checked at install (endReceive()); the reader checks every offset it reads
    fp_result r = fp_open(&p->pack, storeRead, p->store.get(), p->store->size());
    if (r != FP_OK) {
        LOG_WARN("FontPacks: %s not used: %s", label, resultName(r));
        return;
    }
    // Each lookup adds up the metrics of up to 63 glyphs, and searches the ranges: from RAM, not from the store, when it can
    const uint32_t metricsSize = fp_metrics_size(&p->pack);
    if (metricsSize <= FONTPACK_MAX_METRICS_RAM) {
        p->metrics = static_cast<uint8_t *>(malloc(metricsSize));
        if (p->metrics && !fp_load_metrics(&p->pack, p->metrics, metricsSize)) {
            free(p->metrics);
            p->metrics = nullptr;
        }
    }
    const uint32_t indexSize = fp_index_size(&p->pack);
    if (indexSize <= FONTPACK_MAX_INDEX_RAM) {
        p->index = static_cast<uint8_t *>(malloc(indexSize));
        if (p->index && !fp_load_index(&p->pack, p->index, indexSize)) {
            free(p->index);
            p->index = nullptr;
        }
    }
    LOG_INFO("FontPacks: %s: %u glyphs, %u px lines, metrics %s, index %s", label, (unsigned)p->pack.glyph_count,
             (unsigned)p->pack.line_height, p->metrics ? "in RAM" : "read from the pack", p->index ? "in RAM" : "not loaded");
    if (p->pack.line_height > maxLineHeight)
        maxLineHeight = p->pack.line_height;
    packs[packCount++] = std::move(p);
}

// A pack's file name as listed, kept for its path: "/fonts/" and the name fit the 64-byte paths
constexpr size_t kListedName = 56;

/// The names of the packs in kFontDir (bare, ".mfp"), up to max of them; the folder is walked to its end, its other files
/// taking no room. The count found, which can be more than max. spiLock held
int listPacks(char (*names)[kListedName + 1], int max)
{
    int found = 0;
    File dir = FSCom.open(kFontDir, FILE_O_READ);
    if (!dir)
        return 0;
    if (!dir.isDirectory()) {
        dir.close();
        return 0;
    }
    // name()[0]: the Adafruit LittleFS nrf52 glue can return an entry with an empty name at the end (see getFiles)
    for (File file = dir.openNextFile(); file && file.name()[0]; file = dir.openNextFile()) {
        // ESP32 lists full paths, the other platforms bare names
        const char *slash = strrchr(file.name(), '/');
        const char *name = slash ? slash + 1 : file.name();
        if (!file.isDirectory() && endsWith(name, ".mfp") && strlen(name) <= kListedName) {
            if (found < max)
                snprintf(names[found], kListedName + 1, "%s", name);
            found++;
        }
        file.close();
    }
    dir.close();
    return found;
}

/// Pack lock held
void loadPacks()
{
    loaded = true;
    packCount = 0;
    maxLineHeight = 0;
    free(cache);
    cache = nullptr;

    // Packs in the board's flash slots (the newest of a name)
    slotsPending = false;
    slotsLookedAt = millis();
    RawFlash *flash = fontPackFlash();
    if (flash && !slots() && !flash->settled())
        slotsPending = true;
    if (FlashSlots *s = slots()) {
        touchFlash();
        for (int i = 0; i < s->count(); i++) {
            FlashSlots::Info in;
            const FlashSlots::State state = s->state(i, &in);
            if (state == FlashSlots::State::Unreadable)
                slotsPending = true;
            if (state != FlashSlots::State::Pack)
                continue;
            // Cleared only for a newer copy read back: a header that failed to read again must not cost the only copy
            const int newest = s->find(in.name);
            FlashSlots::Info nw;
            if (newest >= 0 && newest != i && s->info(newest, nw) && nw.seq > in.seq) {
                // An older copy of that name, left by a replacement interrupted before it was cleared: its slot is freed
                LOG_INFO("FontPacks: slot %d holds an older %s, cleared", i, in.name);
                s->clear(i);
                continue;
            }
            if (!endsWith(in.name, ".mfp"))
                continue; // the stroke dictionary has a slot too
            char label[80];
            snprintf(label, sizeof(label), "slot %d (%s)", i, in.name);
            addPack(std::unique_ptr<FontStore>(new SlotFontStore(s->device(), s->packAddr(i), in.size)), label);
        }
    }

    // Packs in kFontDir
    // More names than packs: a pack that can't be opened leaves its place to the next
    constexpr int kMaxListed = FONTPACK_MAX_PACKS * 2;
    char names[kMaxListed][kListedName + 1];
    int listed;
    {
        concurrency::LockGuard g(spiLock);
        if (!FSCom.exists(kFontDir))
            FSCom.mkdir(kFontDir);
        listed = listPacks(names, kMaxListed);
    }
    if (listed > kMaxListed)
        LOG_WARN("FontPacks: %d packs in %s, the first %d looked at", listed, kFontDir, kMaxListed);
    for (int i = 0; i < listed && i < kMaxListed; i++) {
        char path[64];
        snprintf(path, sizeof(path), "%s/%s", kFontDir, names[i]);
        if (FlashSlots *s = slots()) {
            if (s->find(names[i]) >= 0) {
                LOG_INFO("FontPacks: %s not used: a slot holds that pack", path);
                continue;
            }
        }
        std::unique_ptr<FileFontStore> store(new FileFontStore());
        if (!store->open(path)) {
            LOG_WARN("FontPacks: can't open %s", path);
            continue;
        }
        addPack(std::move(store), path);
    }

    if (packCount == 0) {
        LOG_DEBUG("FontPacks: none installed");
        return;
    }
    static_assert(FONTPACK_CACHE_SIZE >= 2 && FONTPACK_CACHE_SIZE_PSRAM >= 2, "the glyph cache's sets hold two entries");
    int entries = FONTPACK_CACHE_SIZE;
#if defined(ARCH_ESP32) && defined(BOARD_HAS_PSRAM)
    // In PSRAM, a larger cache; in RAM, the usual one when PSRAM can't give it
    cache = static_cast<CacheEntry *>(ps_calloc(FONTPACK_CACHE_SIZE_PSRAM, sizeof(CacheEntry)));
    if (cache)
        entries = FONTPACK_CACHE_SIZE_PSRAM;
    else
#endif
        cache = static_cast<CacheEntry *>(calloc(entries, sizeof(CacheEntry)));
    if (!cache) {
        LOG_WARN("FontPacks: no memory for the glyph cache, packs not used");
        for (auto &p : packs)
            p.reset();
        packCount = 0;
        maxLineHeight = 0;
        return;
    }
    cacheSets = entries / 2;
    for (int i = 0; i < cacheSets * 2; i++)
        clearEntry(cache[i], UINT32_MAX);
}

/// The cache entry of a code point, looked up in the packs (in the order they were loaded) when it isn't cached
CacheEntry &lookup(uint32_t cp)
{
    CacheEntry *set = &cache[(cp % cacheSets) * 2];
    lookups++;
    for (int w = 0; w < 2; w++) {
        if (set[w].cp == cp) {
            set[w].lastUsed = lookups;
            return set[w];
        }
    }
    CacheEntry &e = (lookups - set[0].lastUsed >= lookups - set[1].lastUsed) ? set[0] : set[1];
    clearEntry(e, cp);
    e.lastUsed = lookups;
    touchFlash();
    readFailed = false;
    for (int i = 0; i < packCount; i++) {
        if (fp_find(&packs[i]->pack, cp, &e.glyph)) {
            e.packIndex = i;
            if (fp_bitmap_size(&e.glyph) <= sizeof(e.bitmap))
                e.bitmapCached = fp_read_bitmap(&packs[i]->pack, &e.glyph, e.bitmap, sizeof(e.bitmap));
            break;
        }
    }
    // A read error: use the entry for this draw (a box), but look the code point up again next time
    if (readFailed) {
        e.cp = UINT32_MAX;
        if (e.packIndex >= 0 && !e.bitmapCached)
            e.packIndex = -1;
    }
    return e;
}

int tofuWidth()
{
    return maxLineHeight > 0 ? maxLineHeight * 2 / 3 : 8;
}

/// Closes the packs (their files) and frees the cache; they are loaded again at their next use. Pack lock held
void closePacks()
{
    for (auto &p : packs)
        p.reset();
    packCount = 0;
    maxLineHeight = 0;
    free(cache);
    cache = nullptr;
    cacheSets = 0;
    loaded = false;
}

/// Loads the packs when needed. Pack lock held
bool ensureLoaded()
{
    if (reloadRequested.exchange(false) || (loaded && slotsPending && millis() - slotsLookedAt >= kSlotRetryMs))
        closePacks();
    if (!loaded)
        loadPacks();
    return packCount > 0;
}

} // namespace

bool available()
{
    concurrency::LockGuard g(&packLock());
    return ensureLoaded();
}

void reload()
{
    concurrency::LockGuard g(&packLock());
    closePacks();
}

void requestReload()
{
    reloadRequested = true;
}

bool isInstallPath(const char *path)
{
    return isPackPath(path) || (path && strcmp(path, kStrokeDictPath) == 0);
}

bool isPackPath(const char *path)
{
    const size_t n = strlen(kFontDir);
    return path && strncmp(path, kFontDir, n) == 0 && path[n] == '/' && !strchr(path + n + 1, '/') &&
           endsWith(path + n + 1, ".mfp") && strlen(path + n + 1) > 4 && strlen(path + n + 1) <= kMaxPackName;
}

bool isInFontDir(const char *path)
{
    if (!path)
        return false;
    // The first component that isn't empty or ".": "//fonts", "/./fonts/x" are the pack folder too
    const char *p = path;
    while (*p == '/' || (p[0] == '.' && (p[1] == '/' || p[1] == '\0')))
        p += *p == '/' ? 1 : 1 + (p[1] == '/');
    const char *dir = kFontDir + 1; // without its '/'
    const size_t n = strlen(dir);
    return strncmp(p, dir, n) == 0 && (p[n] == '/' || p[n] == '\0');
}

namespace
{

// The pack being received (beginReceive() to endReceive())
enum class Rx { None, File, Slot };
Rx rx = Rx::None;
char rxPackPath[80];
char rxPartPath[88];
File rxFile;
int rxSlot = -1;
uint32_t rxSize = 0;
uint32_t rxRoom = UINT32_MAX; // file packs: the bytes the pack may take (free space minus the reserve)

const char *baseName(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/// Checks the pack in a store (structure and CRC)
fp_result checkPack(FontStore &store, const char *label)
{
    fp_pack pack = {};
    const uint32_t start = millis();
    fp_result r = fp_open(&pack, checkRead, &store, store.size());
    if (r == FP_OK)
        r = fp_verify(&pack);
    LOG_INFO("FontPacks: %s checked in %u ms: %s", label, (unsigned)(millis() - start), resultName(r));
    return r;
}

/// Checks what was received: a pack (structure and CRC), or the stroke dictionary (its reader's check)
bool checkReceived(FontStore &store, const char *label)
{
#if HAS_STROKE_INPUT
    if (strcmp(rxPackPath, kStrokeDictPath) != 0)
        return checkPack(store, label) == FP_OK;
    sd_dict d;
    const uint32_t start = millis();
    sd_result r = sd_open(&d, storeRead, &store, store.size());
    if (r == SD_OK)
        r = sd_verify(&d);
    LOG_INFO("FontPacks: %s checked in %u ms: %s", label, (unsigned)(millis() - start),
             r == SD_OK ? "OK" : "not a valid stroke dictionary");
    return r == SD_OK;
#else
    return checkPack(store, label) == FP_OK;
#endif
}

/// A received file pack: checks the partial file, then puts it in place of the pack of that name
bool installFile()
{
    {
        FileFontStore store;
        if (!store.open(rxPartPath)) {
            LOG_WARN("FontPacks: can't open %s", rxPartPath);
            return false;
        }
        if (!checkReceived(store, rxPartPath)) {
            store.close();
            concurrency::LockGuard s(spiLock);
            FSCom.remove(rxPartPath);
            return false;
        }
    }
    // Close the packs (one may be the pack being replaced), then put the new one in place. LittleFS's rename replaces the
    // pack in one step; where a rename can't replace a file, the old pack is kept aside until the new one is in place
    concurrency::LockGuard g(&packLock());
    closePacks();
    bool ok;
    {
        concurrency::LockGuard s(spiLock);
        ok = FSCom.rename(rxPartPath, rxPackPath);
        if (!ok && FSCom.exists(rxPackPath)) {
            char oldPath[sizeof(rxPackPath) + 4];
            snprintf(oldPath, sizeof(oldPath), "%s.old", rxPackPath);
            FSCom.remove(oldPath);
            if (FSCom.rename(rxPackPath, oldPath)) {
                ok = FSCom.rename(rxPartPath, rxPackPath);
                if (ok)
                    FSCom.remove(oldPath);
                else
                    FSCom.rename(oldPath, rxPackPath); // the old pack back
            }
        }
        if (!ok)
            FSCom.remove(rxPartPath);
    }
    LOG_INFO("FontPacks: %s %s", rxPackPath, ok ? "installed" : "not installed (rename failed, the old pack kept)");
    return ok;
}

/// A received slot pack: checks it in the flash, then makes it valid and frees the older pack of that name
bool installSlot()
{
    FlashSlots *s = slots();
    if (!s) // the flash stopped answering (its power rail off): the slot stays without a header, free
        return false;
    concurrency::LockGuard g(&packLock());
    touchFlash();
    char label[80];
    snprintf(label, sizeof(label), "slot %d", rxSlot);
    SlotFontStore store(s->device(), s->packAddr(rxSlot), rxSize);
    if (!checkReceived(store, label))
        return false; // the slot stays without a header: free
    closePacks();
    const char *name = baseName(rxPackPath);
    const int old = s->find(name);
    if (!s->commit(rxSlot, name, rxSize)) {
        LOG_WARN("FontPacks: slot %d header not written", rxSlot);
        return false;
    }
    if (old >= 0 && old != rxSlot)
        s->clear(old);
    LOG_INFO("FontPacks: %s installed in slot %d (%u bytes)", name, rxSlot, (unsigned)rxSize);
    return true;
}

/// Whether a pack of that name would be used once installed: it replaces one, or fewer than FONTPACK_MAX_PACKS are
/// installed. Pack lock held
bool packFits(const char *name)
{
    int installed = 0;
    FlashSlots *s = slots();
    if (s) {
        touchFlash();
        for (int i = 0; i < s->count(); i++) {
            FlashSlots::Info in;
            if (s->info(i, in) && endsWith(in.name, ".mfp")) {
                if (strcmp(in.name, name) == 0)
                    return true;
                if (s->find(in.name) == i) // an older copy left by an interrupted replacement isn't counted
                    installed++;
            }
        }
    }
    constexpr int kMaxListed = FONTPACK_MAX_PACKS * 2;
    char names[kMaxListed][kListedName + 1];
    int listed;
    {
        concurrency::LockGuard g(spiLock);
        listed = listPacks(names, kMaxListed);
    }
    for (int i = 0; i < listed && i < kMaxListed; i++) {
        if (strcmp(names[i], name) == 0)
            return true;
        if (!s || s->find(names[i]) < 0) // a file a slot of its name hides isn't used
            installed++;
    }
    return installed < FONTPACK_MAX_PACKS && listed <= kMaxListed;
}

} // namespace

bool beginReceive(const char *packPath)
{
    abortReceive();
#if !HAS_STROKE_INPUT
    if (strcmp(packPath, kStrokeDictPath) == 0) {
        LOG_WARN("FontPacks: no stroke input in this build, %s refused", packPath);
        return false;
    }
#endif
#if defined(FONTPACK_FLASH_SLOTS)
    // A board with flash keeps its packs there: a file written meanwhile would be hidden by the flash's copy once it answers
    if (fontPackFlash() && !slots()) {
        LOG_WARN("FontPacks: the flash isn't answering, %s refused: try again", packPath);
        return false;
    }
#endif
    if (endsWith(packPath, ".mfp")) {
        concurrency::LockGuard g(&packLock());
        if (!packFits(baseName(packPath))) {
            LOG_WARN("FontPacks: %d packs installed, %s refused: remove one first", FONTPACK_MAX_PACKS, packPath);
            return false;
        }
    }
    snprintf(rxPackPath, sizeof(rxPackPath), "%s", packPath);
    rxSize = 0;
    if (FlashSlots *s = slots()) {
        concurrency::LockGuard g(&packLock());
        touchFlash();
        rxSlot = s->findFree();
        if (rxSlot < 0) {
            LOG_WARN("FontPacks: no free slot for %s: remove a pack first", packPath);
            return false;
        }
        if (!s->begin(rxSlot))
            return false;
        rx = Rx::Slot;
        LOG_INFO("FontPacks: receiving %s into slot %d", packPath, rxSlot);
        return true;
    }
    snprintf(rxPartPath, sizeof(rxPartPath), "%s.part", packPath);
    concurrency::LockGuard s(spiLock);
    if (!FSCom.exists(kFontDir))
        FSCom.mkdir(kFontDir);
    // A partial file left over must go: opened for writing, some platforms append to it
    if (FSCom.exists(rxPartPath) && !FSCom.remove(rxPartPath)) {
        LOG_WARN("FontPacks: can't remove the old %s", rxPartPath);
        return false;
    }
    // The pack must not fill the filesystem the device itself needs. Measured once (it walks the filesystem); 0 where the
    // platform can't tell
    rxRoom = UINT32_MAX;
    const size_t total = fsTotalBytes(), used = usedFsBytes();
    if (total > 0) {
        const size_t free = total > used ? total - used : 0;
        rxRoom = free > FONTPACK_FS_RESERVE ? free - FONTPACK_FS_RESERVE : 0;
        LOG_INFO("FontPacks: receiving %s: %u bytes free, room for a %u-byte pack", packPath, (unsigned)free, (unsigned)rxRoom);
    }
    rxFile = FSCom.open(rxPartPath, FILE_O_WRITE);
    if (!rxFile)
        return false;
    rx = Rx::File;
    return true;
}

bool receive(const uint8_t *data, uint32_t len)
{
    bool ok = false;
    if (rx == Rx::Slot) {
        concurrency::LockGuard g(&packLock());
        touchFlash();
        FlashSlots *s = slots();
        ok = s && s->write(rxSlot, rxSize, data, len);
    } else if (rx == Rx::File) {
        if (rxSize + len > rxRoom) {
            LOG_WARN("FontPacks: %s doesn't fit: remove a pack first (%u bytes kept free for the device)", rxPackPath,
                     (unsigned)FONTPACK_FS_RESERVE);
            return false;
        }
        concurrency::LockGuard s(spiLock);
        ok = rxFile.write(data, len) == len;
    }
    if (ok)
        rxSize += len;
    return ok;
}

bool endReceive()
{
    bool ok = false;
    // The dictionary in use is closed before it's replaced, and again once it is (the keyboard may have opened the old
    // one meanwhile): StrokeInput then opens the new one. Not under the pack lock, which its reads take
#if HAS_STROKE_INPUT
    const bool dictionary = rx != Rx::None && strcmp(rxPackPath, kStrokeDictPath) == 0;
    if (dictionary)
        StrokeInput::close();
#endif
    if (rx == Rx::Slot) {
        ok = installSlot();
    } else if (rx == Rx::File) {
        {
            concurrency::LockGuard s(spiLock);
            rxFile.flush();
            rxFile.close();
        }
        ok = installFile();
    }
    rx = Rx::None;
#if HAS_STROKE_INPUT
    if (dictionary)
        StrokeInput::close();
#endif
    return ok;
}

void abortReceive()
{
    if (rx == Rx::File) {
        concurrency::LockGuard s(spiLock);
        rxFile.close();
        FSCom.remove(rxPartPath);
    }
    // A slot without a header is free: nothing to undo
    if (rx != Rx::None)
        LOG_INFO("FontPacks: receiving %s abandoned", rxPackPath);
    rx = Rx::None;
}

bool remove(const char *packPath)
{
#if HAS_STROKE_INPUT
    if (strcmp(packPath, kStrokeDictPath) == 0)
        StrokeInput::close(); // not under the pack lock, which its reads take
#endif
    // Removed when a copy was found and none can be left: a copy that couldn't be removed, or looked for, fails it
    bool found = false, left = false;
    {
        concurrency::LockGuard g(&packLock());
        closePacks();
        if (FlashSlots *s = slots()) {
            touchFlash();
            for (int i = 0; i < s->count(); i++) {
                FlashSlots::Info in;
                const FlashSlots::State state = s->state(i, &in);
                if (state == FlashSlots::State::Unreadable) {
                    left = true;
                } else if (state == FlashSlots::State::Pack && strcmp(in.name, baseName(packPath)) == 0) {
                    found = true;
                    left = !s->clear(i) || left;
                }
            }
        }
#if defined(FONTPACK_FLASH_SLOTS)
        else if (fontPackFlash()) {
            left = true; // the flash isn't answering: its copy can't be looked for
        }
#endif
        {
            concurrency::LockGuard s(spiLock);
            if (FSCom.exists(packPath)) {
                found = true;
                left = !FSCom.remove(packPath) || left;
            }
        }
    } // the pack lock let go: StrokeInput::close() below waits for the keyboard, whose reads take it
    LOG_INFO("FontPacks: %s %s", packPath,
             left    ? "not removed (a copy may be left: try again)"
             : found ? "removed"
                     : "not found");
#if HAS_STROKE_INPUT
    if (strcmp(packPath, kStrokeDictPath) == 0)
        StrokeInput::close(); // again: the keyboard may have opened it meanwhile
#endif
    return found && !left;
}

int removeAll()
{
    concurrency::LockGuard g(&packLock());
    closePacks();
    int removed = 0;
    if (FlashSlots *s = slots()) {
        touchFlash();
        for (int i = 0; i < s->count(); i++) {
            FlashSlots::Info in;
            if (s->info(i, in) && endsWith(in.name, ".mfp") && s->clear(i))
                removed++; // packs only: the stroke dictionary stays
        }
    }
    {
        concurrency::LockGuard s(spiLock);
        // A few names at a time, until none is left (or none of them can be removed)
        constexpr int kBatch = 4;
        char names[kBatch][kListedName + 1];
        for (;;) {
            const int listed = listPacks(names, kBatch);
            int removedNow = 0;
            for (int i = 0; i < listed && i < kBatch; i++) {
                char path[64];
                snprintf(path, sizeof(path), "%s/%s", kFontDir, names[i]);
                if (FSCom.remove(path))
                    removedNow++;
            }
            removed += removedNow;
            if (listed <= kBatch || removedNow == 0) {
                if (listed > removedNow)
                    LOG_WARN("FontPacks: %d packs could not be removed", listed - removedNow);
                break;
            }
        }
    }
    LOG_INFO("FontPacks: %d packs removed", removed);
    return removed;
}

namespace
{
/// A store read under the pack lock, which also keeps the flash awake while it's used
class LockedStore : public FontStore
{
  public:
    LockedStore(std::unique_ptr<FontStore> inner, bool inFlash) : inner(std::move(inner)), inFlash(inFlash) {}
    uint32_t size() const override { return inner->size(); }
    bool read(uint32_t offset, void *buf, uint32_t len) override
    {
        concurrency::LockGuard g(&packLock());
        if (inFlash)
            touchFlash();
        return inner->read(offset, buf, len);
    }

  private:
    std::unique_ptr<FontStore> inner;
    bool inFlash;
};
} // namespace

std::unique_ptr<FontStore> openInstalled(const char *path)
{
    concurrency::LockGuard g(&packLock());
    if (FlashSlots *s = slots()) {
        touchFlash();
        const int i = s->find(baseName(path));
        FlashSlots::Info in;
        if (i >= 0 && s->info(i, in))
            return std::unique_ptr<FontStore>(
                new LockedStore(std::unique_ptr<FontStore>(new SlotFontStore(s->device(), s->packAddr(i), in.size)), true));
    }
    std::unique_ptr<FileFontStore> file(new FileFontStore());
    if (!file->open(path))
        return nullptr;
    return std::unique_ptr<FontStore>(new LockedStore(std::move(file), false));
}

namespace
{
int32_t FlashIdle::runOnce()
{
    // Under the pack lock, which every use of the flash takes: none comes between the check and the power-down. An upload
    // that stalls (or whose sender left) lets it power down too: its next write wakes it
    concurrency::LockGuard g(&packLock());
    const uint32_t used = lastFlashUse;
    // Signed: touchFlash() stores millis() | 1, which can be a tick ahead of the millis() read here
    if (used && (int32_t)(millis() - used) > 2000) {
        if (RawFlash *flash = fontPackFlash())
            flash->idle();
        lastFlashUse = 0;
    }
    return 1000;
}
} // namespace

// The characters the locale's built-in font draws: those Screen.h's customFontTableLookup maps, no more (the others it
// drops, and a pack may hold them)
bool builtinCovers(uint32_t cp)
{
    if (cp < 0x100) // ASCII and Latin-1: every built-in font
        return true;
#if defined(OLED_RU) || defined(OLED_UA)
    // А-я, Ё ё Є є І і Ї ї Ґ ґ
    if ((cp >= 0x410 && cp <= 0x44F) || cp == 0x401 || cp == 0x451 || cp == 0x404 || cp == 0x454 || cp == 0x406 || cp == 0x456 ||
        cp == 0x407 || cp == 0x457 || cp == 0x490 || cp == 0x491)
        return true;
#endif
#if defined(OLED_GR)
    // ; ΄ ΅ Ά · Έ Ή Ί Ό Ύ-ώ (U+03A2 unassigned)
    if (cp == 0x37E || (cp >= 0x384 && cp <= 0x38A) || cp == 0x38C || (cp >= 0x38E && cp <= 0x3CE && cp != 0x3A2))
        return true;
#endif
#if defined(OLED_PL)
    if (cp >= 0x100 && cp <= 0x17F)
        return true;
#endif
#if defined(OLED_CS)
    // Č č Ď ď Ě ě Ĺ ĺ Ľ ľ Ň ň Ŕ ŕ Ř ř Š š Ť ť Ů ů Ž ž
    static const uint16_t cs[] = {0x10C, 0x10D, 0x10E, 0x10F, 0x11A, 0x11B, 0x139, 0x13A, 0x13D, 0x13E, 0x147, 0x148,
                                  0x154, 0x155, 0x158, 0x159, 0x160, 0x161, 0x164, 0x165, 0x16E, 0x16F, 0x17D, 0x17E};
    for (uint16_t c : cs)
        if (cp == c)
            return true;
#endif
    return false;
}

bool hasGlyph(uint32_t cp)
{
    concurrency::LockGuard g(&packLock());
    return ensureLoaded() && lookup(cp).packIndex >= 0;
}

int advance(uint32_t cp)
{
    concurrency::LockGuard g(&packLock());
    if (!ensureLoaded())
        return 0;
    const CacheEntry &e = lookup(cp);
    return e.packIndex >= 0 ? e.glyph.advance : tofuWidth();
}

int lineHeight()
{
    concurrency::LockGuard g(&packLock());
    return ensureLoaded() ? maxLineHeight : 0;
}

int draw(OLEDDisplay *display, int x, int y, int fontHeight, uint32_t cp)
{
    concurrency::LockGuard g(&packLock());
    if (!ensureLoaded())
        return 0;
    const CacheEntry &e = lookup(cp);
    // The pack's line box, centred on the built-in font's line
    const int lh = e.packIndex >= 0 ? packs[e.packIndex]->pack.line_height : maxLineHeight;
    const int top = y + (fontHeight - lh) / 2;

    const uint8_t *bits = nullptr;
    uint8_t buf[FONTPACK_MAX_BITMAP];
    if (e.packIndex >= 0) {
        if (e.glyph.width == 0)
            return e.glyph.advance; // blank (a space)
        if (e.bitmapCached)
            bits = e.bitmap;
        else {
            touchFlash(); // read from the pack each time: the flash's idle timer starts again
            if (fp_read_bitmap(&packs[e.packIndex]->pack, &e.glyph, buf, sizeof(buf)))
                bits = buf;
        }
    }
    if (!bits) {
        // Tofu: an empty box from a quarter of the line to the bottom of the ink
        const int w = tofuWidth();
        const int boxTop = top + lh / 4, boxH = lh - lh / 4 - 2;
        display->drawRect(x + 1, boxTop, w - 2, boxH);
        return e.packIndex >= 0 ? e.glyph.advance : w;
    }

    const int gx = x + e.glyph.x_offset, gy = top + e.glyph.y_offset;
    for (int row = 0; row < e.glyph.height; row++)
        for (int col = 0; col < e.glyph.width; col++)
            if (fp_pixel(bits, e.glyph.width, col, row))
                display->setPixel(gx + col, gy + row);
    return e.glyph.advance;
}

uint32_t decodeUtf8(const char *s, size_t len, size_t &charLen)
{
    const char *p = s;
    const uint32_t cp = fp_utf8_next(&p, s + len);
    charLen = p - s;
    return cp;
}

} // namespace FontPacks
} // namespace graphics

#endif
