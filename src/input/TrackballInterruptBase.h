#pragma once

#include "InputBroker.h"
#include "Observer.h"
#include "mesh/NodeDB.h"

#ifdef ARCH_ESP32
#include <esp_sleep.h>
#endif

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

    /// Direction state machine, hardware-free so it can be unit tested. latched is the last direction
    /// interrupt (or TB_ACTION_NONE), lowMask the directionBit()s of the pins reading low now.
    TrackballInterruptBaseActionType updateDirection(TrackballInterruptBaseActionType latched, uint8_t lowMask);
    /// For a poll whose event is already claimed by a press: record a release without emitting, so the
    /// next updateDirection() sees a re-press as new.
    void noteDirectionRelease(uint8_t lowMask);
    static constexpr uint8_t directionBit(TrackballInterruptBaseActionType a)
    {
        return (a >= TB_ACTION_UP && a <= TB_ACTION_RIGHT) ? 1u << (a - TB_ACTION_UP) : 0;
    }

    // Long press detection for press button
    uint32_t pressStartTime = 0;
    uint32_t directionStartTime = 0;
    uint8_t directionInterval = 0;
    bool pressDetected = false;
    TrackballInterruptBaseActionType heldDirection = TB_ACTION_NONE;
    bool heldReleased = false; // heldDirection let go on a poll that couldn't emit
    uint8_t staleLowMask = 0;  // pins low since before heldDirection was pressed: not new presses
    uint32_t lastLongPressEventTime = 0;
    uint32_t lastDirectionPressEventTime = 0;
    static const uint32_t LONG_PRESS_DURATION = 500;        // ms
    static const uint32_t LONG_PRESS_REPEAT_INTERVAL = 300; // ms - interval between repeated long press events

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

    void (*_onIntDown)() = nullptr;
    void (*_onIntUp)() = nullptr;
    void (*_onIntLeft)() = nullptr;
    void (*_onIntRight)() = nullptr;
    void (*_onIntPress)() = nullptr;

    void attachTrackballInterrupts();
    void detachTrackballInterrupts();

#ifdef ARCH_ESP32
    int beforeLightSleep(void *);
    int afterLightSleep(esp_sleep_wakeup_cause_t);
    CallbackObserver<TrackballInterruptBase, void *> lsObserver =
        CallbackObserver<TrackballInterruptBase, void *>(this, &TrackballInterruptBase::beforeLightSleep);
    CallbackObserver<TrackballInterruptBase, esp_sleep_wakeup_cause_t> lsEndObserver =
        CallbackObserver<TrackballInterruptBase, esp_sleep_wakeup_cause_t>(this, &TrackballInterruptBase::afterLightSleep);
#endif

#if TB_THRESHOLD
    volatile uint8_t left_counter = 0;
    volatile uint8_t right_counter = 0;
    volatile uint8_t up_counter = 0;
    volatile uint8_t down_counter = 0;
#endif
};
