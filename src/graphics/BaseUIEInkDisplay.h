/*

OLEDDisplay adapter that routes BaseUI pixel output to a NicheGraphics::Drivers::EInk driver.

One adapter serves all E-Ink variants: the panel driver and orientation are injected at construction,
and FULL/FAST selection is made by the shared DisplayHealth model (same as InkHUD).

Replaces the per-board branching in EInkDisplay2 / EInkDynamicDisplay / EInkParallelDisplay.

*/

#pragma once

#ifdef MESHTASTIC_INCLUDE_NICHE_GRAPHICS

#include "configuration.h"

#include "concurrency/OSThread.h"
#include "graphics/eink/Drivers/EInk.h"

#include <OLEDDisplay.h>

namespace NicheGraphics
{

class BaseUIEInkDisplay : public OLEDDisplay, private concurrency::OSThread
{
  public:
    // Flags Screen.cpp sets via EINK_ADD_FRAMEFLAG before triggering a draw.
    // Bits are combined; decided at render time.
    enum frameFlagTypes : uint8_t {
        BACKGROUND = (1 << 0),     // Regular OLEDDisplayUi tick - no urgency, UNSPECIFIED
        RESPONSIVE = (1 << 1),     // User-driven refresh - prefer FAST
        COSMETIC = (1 << 2),       // Clean splash / wake-from-sleep - force FULL
        DEMAND_FAST = (1 << 3),    // Menu interaction - force FAST
        BLOCKING = (1 << 4),       // Wait for update to finish before returning
        UNLIMITED_FAST = (1 << 5), // Suppress health-driven FULL promotion (typing modes)
    };

    BaseUIEInkDisplay(Drivers::EInk *driver, uint8_t rotation);
    ~BaseUIEInkDisplay() override;

    // OLEDDisplay overrides
    bool connect() override;
    void display() override;
    void sendCommand(uint8_t com) override { (void)com; }
    int getBufferOffset(void) override { return 0; }

    // BaseUI public API (same shape as the old EInkDynamicDisplay)
    bool forceDisplay(uint32_t msecLimit = 1000);
    void addFrameFlag(frameFlagTypes flag);
    void joinAsyncRefresh();
    void enableUnlimitedFastMode() { addFrameFlag(UNLIMITED_FAST); }
    void disableUnlimitedFastMode() { frameFlags = (frameFlagTypes)(frameFlags & ~UNLIMITED_FAST); }

    // Tuning, called once per panel profile: how many FAST refreshes before a BACKGROUND frame is drawn FULL
    void setDisplayResilience(uint8_t fastPerFull);

    // Exposed so Screen.cpp / variants can read the rotation passed in at construction
    uint8_t getRotation() const { return rotation; }

  private:
    // Perform an update now, unconditionally. Returns true if a frame was pushed to the driver.
    // countsFast: a FAST refresh counts towards the next FULL (not for UNLIMITED_FAST frames).
    bool commit(Drivers::EInk::UpdateTypes type, bool blocking, bool countsFast);

    // Convert OLEDDisplay's column-major buffer into the panel's row-major MSB-left buffer, applying rotation.
    // Only while the driver is idle: it reads panelBuffer again when an update finishes.
    void repack();
    uint8_t panelRotation() const; // rotation, plus 180° for flip_screen
    uint32_t frameHash() const;    // of the OLEDDisplay buffer and panelRotation(), for frame-skip comparison

    // Decide FULL vs FAST from the frame flags and the FAST refreshes since the last FULL.
    Drivers::EInk::UpdateTypes decide() const;

    // Pushes the frame held back while the panel was busy, once it is free
    int32_t runOnce() override;

    Drivers::EInk *driver = nullptr;
    uint8_t rotation = 0; // 0=0°, 1=90°CW, 2=180°, 3=270°CW
    uint8_t *panelBuffer = nullptr;
    uint32_t panelBufferSize = 0;
    uint16_t panelRowBytes = 0;

    frameFlagTypes frameFlags = BACKGROUND;
    bool framePending = false; // A frame arrived mid-refresh; runOnce() draws the buffer as it is then
    Drivers::EInk::UpdateTypes pendingType = Drivers::EInk::UpdateTypes::UNSPECIFIED; // FULL if any held frame was
    bool pendingCountsFast = true; // commit()'s countsFast, for the newest held frame
    uint32_t lastDrawMsec = 0;
    static constexpr uint32_t FLUSH_POLL_MS = 20;
    uint32_t lastHash = 0;

    // Resends since a refresh last succeeded. Past the limit an unchanged frame isn't retried, in case the panel is dead.
    static constexpr uint8_t MAX_FAILED_RETRIES = 3;
    uint8_t failedRetries = 0;
    bool lastBlocking = false; // Was the last refresh sent as blocking?

    // Counted FAST refreshes sent since the last FULL
    uint16_t fastSinceFull = 0;
    uint8_t fastPerFull = 7;
};

} // namespace NicheGraphics

// Compat macros used throughout Screen.cpp - route straight to the adapter.
#define EINK_ADD_FRAMEFLAG(display, flag)                                                                                        \
    static_cast<NicheGraphics::BaseUIEInkDisplay *>(display)->addFrameFlag(NicheGraphics::BaseUIEInkDisplay::flag)
#define EINK_JOIN_ASYNCREFRESH(display) static_cast<NicheGraphics::BaseUIEInkDisplay *>(display)->joinAsyncRefresh()

#else // !MESHTASTIC_INCLUDE_NICHE_GRAPHICS
#define EINK_ADD_FRAMEFLAG(display, flag)
#define EINK_JOIN_ASYNCREFRESH(display)
#endif
