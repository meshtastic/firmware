// Not for InkHUD: its own EInk class would clash with graphics/eink's
#if defined(MESHTASTIC_INCLUDE_NICHE_GRAPHICS) && !defined(MESHTASTIC_INCLUDE_INKHUD)

#include "./BaseUIEInkDisplay.h"
#include "UptimeClock.h"

#include "configuration.h"
#include "main.h"

#include <algorithm>

using namespace NicheGraphics;

BaseUIEInkDisplay::BaseUIEInkDisplay(Drivers::EInk *driver, uint8_t rotation)
    : concurrency::OSThread("BaseUIEInk"), driver(driver), rotation(rotation & 0x3)
{
    OSThread::disable();

    this->geometry = GEOMETRY_RAWMODE;

    // BaseUI draws in UI orientation. Physical panel dimensions are swapped for 90°/270°.
    const bool swap = (this->rotation == 1) || (this->rotation == 3);
    this->displayWidth = swap ? driver->height : driver->width;
    this->displayHeight = swap ? driver->width : driver->height;

    // OLEDDisplay indexes buffer[x + (y/8) * displayWidth]
    this->displayBufferSize = displayWidth * ((displayHeight + 7) / 8);

    // Panel-native row-major buffer
    panelRowBytes = ((driver->width - 1) / 8) + 1;
    panelBufferSize = panelRowBytes * driver->height;
    panelBuffer = new uint8_t[panelBufferSize];
    memset(panelBuffer, 0xFF, panelBufferSize); // All white
}

BaseUIEInkDisplay::~BaseUIEInkDisplay()
{
    delete[] panelBuffer;
}

bool BaseUIEInkDisplay::connect()
{
    LOG_INFO("Init BaseUI E-Ink (%u x %u, rot %u)", driver->width, driver->height, rotation);
    return true;
}

void BaseUIEInkDisplay::addFrameFlag(frameFlagTypes flag)
{
    frameFlags = (frameFlagTypes)(frameFlags | flag);
}

void BaseUIEInkDisplay::setDisplayResilience(uint8_t fastPerFull)
{
    this->fastPerFull = (fastPerFull == 0) ? 1 : fastPerFull;
}

void BaseUIEInkDisplay::joinAsyncRefresh()
{
    if (driver->busy())
        driver->await();
    if (framePending) {
        framePending = false;
        OSThread::disable();
        if (commit(pendingType, true, pendingCountsFast))
            lastDrawMsec = Time::stampMillis();
    }
}

// OLEDDisplayUi tick path. Honours rate-limit unless flags demand otherwise.
void BaseUIEInkDisplay::display()
{
    // Skip OLEDDisplay::init()'s cleared buffer: the boot logo would wait behind its refresh until setup() returns
    if (lastDrawMsec == 0 && std::all_of(buffer, buffer + displayBufferSize, [](uint8_t b) { return b == 0; }))
        return;

    const bool demandFast = frameFlags & DEMAND_FAST;
    const bool cosmetic = frameFlags & COSMETIC;
    const bool unlimitedFast = frameFlags & UNLIMITED_FAST;

    if (!demandFast && !cosmetic && !unlimitedFast) {
        if (!forceDisplay(lastDrawMsec == 0 ? 0 : 1000))
            return;
        return;
    }

    forceDisplay(0);
}

// Keyframe path. Returns true if a frame was pushed (sets lastDrawMsec).
bool BaseUIEInkDisplay::forceDisplay(uint32_t msecLimit)
{
    const uint32_t now = Time::stampMillis();
    if (lastDrawMsec != 0 && (now - lastDrawMsec) < msecLimit)
        return false;

    // Skip an unchanged frame, or an idle screen would keep refreshing once the FAST limit is reached.
    // COSMETIC still redraws, a held FULL still runs, and a failed refresh is retried a few times.
    const uint32_t hash = frameHash();
    const bool heldFull = framePending && pendingType == Drivers::EInk::UpdateTypes::FULL;
    const bool lastFailed = !driver->busy() && driver->lastUpdateFailed();
    const bool retry = lastFailed && hash == lastHash && failedRetries < MAX_FAILED_RETRIES;
    if (hash == lastHash && lastDrawMsec != 0 && !(frameFlags & COSMETIC) && !heldFull && !retry) {
        // The panel shows, or is drawing, this frame already: any held frame is stale
        framePending = false;
        OSThread::disable();
        frameFlags = BACKGROUND;
        return false;
    }

    Drivers::EInk::UpdateTypes type = decide();
    // Whatever replaces a held FULL must still be FULL, and after a failure the panel's image is unknown
    if (heldFull || lastFailed)
        type = Drivers::EInk::UpdateTypes::FULL;
    // Decide on the type the panel will actually run: commit() turns FAST into FULL where FAST is unsupported
    if (type == Drivers::EInk::UpdateTypes::FAST && !driver->supports(Drivers::EInk::UpdateTypes::FAST))
        type = Drivers::EInk::UpdateTypes::FULL;
    // BLOCKING only holds for a FULL refresh (the deep-sleep screen), as it did in EInkDynamicDisplay
    // Retrying one blocks too: deep sleep may follow.
    const bool blocking = ((frameFlags & BLOCKING) || (retry && lastBlocking)) && type == Drivers::EInk::UpdateTypes::FULL;
    const bool countsFast = !(frameFlags & UNLIMITED_FAST);

    // Mid-refresh, keep only the newest frame rather than waiting: runOnce() draws it when the panel is free
    if (driver->busy() && !blocking) {
        pendingType = type;
        pendingCountsFast = countsFast;
        framePending = true;
        OSThread::setIntervalFromNow(FLUSH_POLL_MS);
        OSThread::enabled = true;
        frameFlags = BACKGROUND;
        return false;
    }
    if (driver->busy())
        driver->await();

    // This frame supersedes any queued one, and nothing is queued behind it
    framePending = false;
    OSThread::disable();
    const bool pushed = commit(type, blocking, countsFast);
    if (pushed)
        lastDrawMsec = now;

    // Reset flags for next frame
    frameFlags = BACKGROUND;
    return pushed;
}

bool BaseUIEInkDisplay::commit(Drivers::EInk::UpdateTypes type, bool blocking, bool countsFast)
{
    const uint32_t hash = frameHash();

    // A held frame can get here after the refresh it waited for failed
    const bool lastFailed = driver->lastUpdateFailed();
    if (lastFailed)
        type = Drivers::EInk::UpdateTypes::FULL;

    // Skip if frame unchanged. Exception: caller explicitly wants a refresh (COSMETIC or FULL).
    if (hash == lastHash && type != Drivers::EInk::UpdateTypes::FULL && lastDrawMsec != 0)
        return false;
    lastHash = hash;
    repack();

    // Fall back to FULL on panels that don't advertise FAST support.
    if (type == Drivers::EInk::UpdateTypes::FAST && !driver->supports(Drivers::EInk::UpdateTypes::FAST))
        type = Drivers::EInk::UpdateTypes::FULL;

    if (!lastFailed)
        failedRetries = 0;
    else if (failedRetries < MAX_FAILED_RETRIES)
        failedRetries++;
    lastBlocking = blocking;

    // Count refreshes sent, not frames requested: frames replaced while the panel was busy never reach it
    if (type == Drivers::EInk::UpdateTypes::FULL)
        fastSinceFull = 0;
    else if (countsFast && fastSinceFull < UINT16_MAX)
        fastSinceFull++;

    driver->update(panelBuffer, type);

    if (blocking)
        driver->await();
    return true;
}

int32_t BaseUIEInkDisplay::runOnce()
{
    if (!framePending)
        return disable();
    if (driver->busy())
        return FLUSH_POLL_MS;

    framePending = false;
    if (commit(pendingType, false, pendingCountsFast))
        lastDrawMsec = Time::stampMillis();
    return disable();
}

Drivers::EInk::UpdateTypes BaseUIEInkDisplay::decide() const
{
    typedef Drivers::EInk::UpdateTypes UT;

    // Explicit flag wins outright
    if (frameFlags & COSMETIC)
        return UT::FULL;

    // A requested FAST is never refused
    if (frameFlags & (DEMAND_FAST | RESPONSIVE | UNLIMITED_FAST))
        return UT::FAST;

    // BACKGROUND: FULL once enough FAST refreshes have built up
    return (fastSinceFull >= fastPerFull) ? UT::FULL : UT::FAST;
}

uint8_t BaseUIEInkDisplay::panelRotation() const
{
    // flipScreenVertically() is a no-op here (sendCommand() discards commands), so honour flip_screen as a further 180°
    return (rotation + (config.display.flip_screen ? 2 : 0)) & 0x3;
}

void BaseUIEInkDisplay::repack()
{
    const uint16_t pw = driver->width;
    const uint16_t ph = driver->height;
    const uint8_t rot = panelRotation();

    // Unrotated, byte-aligned: convert 8x8 blocks, one OLED page of 8 columns into 8 panel row bytes
    if (rot == 0 && displayWidth == pw && displayHeight == ph && pw % 8 == 0 && ph % 8 == 0) {
        for (uint16_t page = 0; page < ph / 8; page++) {
            const uint8_t *col = &buffer[page * displayWidth];
            uint8_t *row = &panelBuffer[page * 8 * panelRowBytes];
            for (uint16_t xb = 0; xb < pw / 8; xb++, col += 8) {
                for (uint8_t bit = 0; bit < 8; bit++) {
                    uint8_t out = 0;
                    for (uint8_t i = 0; i < 8; i++)
                        out |= ((col[i] >> bit) & 1) << (7 - i);
                    row[bit * panelRowBytes + xb] = ~out; // OLED 1 = black, panel 1 = white
                }
            }
        }
        return;
    }

    memset(panelBuffer, 0xFF, panelBufferSize); // start all-white

    // OLEDDisplay buffer: byte = buffer[x + (y/8) * displayWidth]; bit = 1 << (y & 7); 1 = black
    // Niche buffer:       byte = (y * panelRowBytes) + (x/8);      bit = 1 << (7 - x%8); 1 = white
    for (uint16_t oy = 0; oy < displayHeight; oy++) {
        for (uint16_t ox = 0; ox < displayWidth; ox++) {
            const uint8_t b = buffer[ox + (oy / 8) * displayWidth];
            const bool isBlack = b & (1 << (oy & 7));

            uint16_t px, py;
            switch (rot) {
            case 1: // 90° CW: OLED (ox,oy) → panel (pw-1-oy, ox)
                px = pw - 1 - oy;
                py = ox;
                break;
            case 2: // 180°
                px = pw - 1 - ox;
                py = ph - 1 - oy;
                break;
            case 3: // 270° CW
                px = oy;
                py = ph - 1 - ox;
                break;
            case 0:
            default:
                px = ox;
                py = oy;
                break;
            }

            if (px >= pw || py >= ph)
                continue;

            const uint32_t byteNum = (py * panelRowBytes) + (px / 8);
            const uint8_t bitNum = 7 - (px % 8);
            if (isBlack)
                panelBuffer[byteNum] &= ~(1 << bitNum);
            else
                panelBuffer[byteNum] |= (1 << bitNum);
        }
    }
}

uint32_t BaseUIEInkDisplay::frameHash() const
{
    // FNV-1a
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < displayBufferSize; i++) {
        h ^= buffer[i];
        h *= 16777619u;
    }
    h ^= panelRotation(); // A flip_screen change redraws an otherwise identical frame
    h *= 16777619u;
    return h;
}

#endif // MESHTASTIC_INCLUDE_NICHE_GRAPHICS && !MESHTASTIC_INCLUDE_INKHUD
