#pragma once

#include "InputBroker.h"
#include "mesh/NodeDB.h"

#ifndef TB_DIRECTION
#if ARCH_PORTDUINO
#include "PortduinoGlue.h"
#define TB_DIRECTION (PinStatus) portduino_config.lora_usb_vid
#else
#define TB_DIRECTION RISING
#endif
#endif

#ifndef TB_THRESHOLD
#define TB_THRESHOLD 0
#endif

/// A direction key's presses counted from its edges (TB_COUNT_PRESSES): a press is the pin going low after being stable
/// at least stableMs, as the bounces of a press or a release come within it. Fed by the interrupt, read by the poll
struct DirectionPressCounter {
    volatile uint8_t count = 0;
    volatile uint32_t lastEdgeTime = 0;
    volatile bool low = false;

    void edge(bool pinLow, uint32_t nowMs, uint32_t stableMs)
    {
        if (pinLow && !low && nowMs - lastEdgeTime >= stableMs && count < 255)
            count = count + 1;
        low = pinLow;
        lastEdgeTime = nowMs;
    }
};

class TrackballInterruptBase : public Observable<const InputEvent *>, public concurrency::OSThread
{
  public:
    explicit TrackballInterruptBase(const char *name);
    void init(uint8_t pinDown, uint8_t pinUp, uint8_t pinLeft, uint8_t pinRight, uint8_t pinPress, input_broker_event eventDown,
              input_broker_event eventUp, input_broker_event eventLeft, input_broker_event eventRight,
              input_broker_event eventPressed, input_broker_event eventPressedLong, void (*onIntDown)(), void (*onIntUp)(),
              void (*onIntLeft)(), void (*onIntRight)(), void (*onIntPress)());
    void intPressHandler();
    void intDownHandler();
    void intUpHandler();
    void intLeftHandler();
    void intRightHandler();
    virtual int32_t runOnce() override;

  protected:
    enum TrackballInterruptBaseActionType {
        TB_ACTION_NONE,
        TB_ACTION_PRESSED,
        TB_ACTION_PRESSED_LONG,
        TB_ACTION_UP,
        TB_ACTION_DOWN,
        TB_ACTION_LEFT,
        TB_ACTION_RIGHT
    };
    uint8_t _pinDown = 0;
    uint8_t _pinUp = 0;
    uint8_t _pinLeft = 0;
    uint8_t _pinRight = 0;
    uint8_t _pinPress = 0;

    volatile TrackballInterruptBaseActionType action = TB_ACTION_NONE;

    enum class PressResult : uint8_t { None, Short, LongRepeat };

    /// Press state machine, hardware-free so it can be unit tested. irqLatched/irqTimeMs come from
    /// intPressHandler(), pinLow is the debounced pin state now (pull-up: pressed reads low).
    PressResult updatePress(bool irqLatched, uint32_t irqTimeMs, bool pinLow);

    /// A direction key whose interrupt fired since the last poll: true when it counts as a press, held now, or its edge
    /// (edgeTimeMs) more than DIRECTION_BOUNCE_MS after the last release seen (lastReleaseMs, 0: none). Earlier edges
    /// are that release's bounce. Hardware-free, for the unit tests
    static bool directionTapCounts(bool held, uint32_t edgeTimeMs, uint32_t lastReleaseMs);

    // Long press detection for press button
    uint32_t pressStartTime = 0;
    uint32_t directionStartTime = 0;
    uint8_t directionInterval = 0;
    bool pressDetected = false;
    bool directionDetected = false;
    uint32_t lastLongPressEventTime = 0;
    uint32_t lastDirectionPressEventTime = 0;
    static const uint32_t LONG_PRESS_DURATION = 500;        // ms
    static const uint32_t LONG_PRESS_REPEAT_INTERVAL = 300; // ms - interval between repeated long press events
    static const uint32_t DIRECTION_BOUNCE_MS = 40;         // ms - edges this soon after a release are its bounce

  private:
    input_broker_event _eventDown = INPUT_BROKER_NONE;
    input_broker_event _eventUp = INPUT_BROKER_NONE;
    input_broker_event _eventLeft = INPUT_BROKER_NONE;
    input_broker_event _eventRight = INPUT_BROKER_NONE;
    input_broker_event _eventPressed = INPUT_BROKER_NONE;
    input_broker_event _eventPressedLong = INPUT_BROKER_NONE;
    const char *_originName;
    TrackballInterruptBaseActionType lastEvent = TB_ACTION_NONE;
    volatile uint32_t lastInterruptTime = 0;
    // Own debounce clock so a tilt cannot swallow the click. A sequence rather than a flag, so an
    // interrupt landing mid-poll is seen next poll instead of being cleared unread.
    volatile uint32_t pressIrqSeq = 0;
    volatile uint32_t pressIrqTime = 0;
    volatile uint32_t lastPressInterruptTime = 0;
    uint32_t pressIrqSeen = 0;
    bool longPressRepeatSent = false;
    // When a direction key was last seen released (0: not yet): an edge soon after it is the release's bounce
    uint32_t lastDirectionRelease = 0;

#if defined(TB_COUNT_PRESSES) && !TB_THRESHOLD
    // TB_COUNT_PRESSES (a board's choice): the direction keys interrupt on both edges, and the interrupt counts the
    // presses, so every tap reaches the poll however late it runs (a busy e-ink board polls a second apart). A press is
    // the pin going low after being stable for PRESS_STABLE_MS: the bounces of a press or a release come within it.
    // Index: up, down, left, right
    DirectionPressCounter counters[4];
    uint32_t lastRepeatTime = 0;
    static const uint32_t PRESS_STABLE_MS = 20;
    static const uint32_t DIRECTION_REPEAT_MS = 150;
    void countEdge(int index, uint8_t pin);
#endif

#if TB_THRESHOLD
    volatile uint8_t left_counter = 0;
    volatile uint8_t right_counter = 0;
    volatile uint8_t up_counter = 0;
    volatile uint8_t down_counter = 0;
#endif
};
