#include "TrackballInterruptBase.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "configuration.h"
#ifdef ARCH_ESP32
#include "sleep.h"
#endif

extern bool osk_found;

TrackballInterruptBase::TrackballInterruptBase(const char *name) : concurrency::OSThread(name), _originName(name) {}

TrackballInterruptBase::PressResult TrackballInterruptBase::updatePress(bool irqLatched, uint32_t irqTimeMs, bool pinLow)
{
    if (pressDetected) {
        if (!pinLow) {
            const bool wasShort = Throttle::isWithinTimespanMs(pressStartTime, LONG_PRESS_DURATION);
            pressDetected = false;
            pressStartTime = 0;
            lastLongPressEventTime = 0;
            longPressRepeatSent = false;
            return wasShort ? PressResult::Short : PressResult::None;
        }
        // Tracked by a flag, not by lastLongPressEventTime == 0, which is a valid instant at rollover.
        if (Throttle::hasElapsed(pressStartTime, LONG_PRESS_DURATION) &&
            (!longPressRepeatSent || Throttle::hasElapsed(lastLongPressEventTime, LONG_PRESS_REPEAT_INTERVAL))) {
            lastLongPressEventTime = Time::getMillis();
            longPressRepeatSent = true;
            return PressResult::LongRepeat;
        }
        return PressResult::None;
    }

    if (!irqLatched)
        return PressResult::None;

    // Already released by the time we polled: classify from the latched interrupt time, since a
    // delayed poll can hide a long hold behind the same latch.
    if (!pinLow)
        return Throttle::isWithinTimespanMs(irqTimeMs, LONG_PRESS_DURATION) ? PressResult::Short : PressResult::None;

    pressDetected = true;
    pressStartTime = irqTimeMs;
    lastLongPressEventTime = 0;
    longPressRepeatSent = false;
    return PressResult::None;
}

TrackballInterruptBase::TrackballInterruptBaseActionType
TrackballInterruptBase::updateDirection(TrackballInterruptBaseActionType latched, uint8_t lowMask)
{
    const uint8_t DIRECTION_REPEAT_THRESHOLD = 3; // polls between repeats

    staleLowMask &= lowMask;

    // The held direction wins while it stays down, so brushing a neighbour neither fires nor repeats.
    if (heldDirection != TB_ACTION_NONE && !heldReleased && (lowMask & directionBit(heldDirection))) {
        if (latched == heldDirection) {
            // A new edge on the held pin: let go and pressed again between polls.
            directionInterval = 0;
            directionStartTime = Time::skipZero(Time::getMillis());
            return heldDirection;
        }
        if (directionInterval < DIRECTION_REPEAT_THRESHOLD)
            directionInterval++;
        if (directionInterval < DIRECTION_REPEAT_THRESHOLD || !Throttle::hasElapsed(directionStartTime, LONG_PRESS_DURATION))
            return TB_ACTION_NONE;
        directionInterval = 0;
        return heldDirection;
    }

    TrackballInterruptBaseActionType next = TB_ACTION_NONE;
    if (heldDirection != TB_ACTION_NONE && !(lowMask & directionBit(latched))) {
        // Released: a direction pressed since takes over, as when rolling a stick without centring it.
        // Only a fallback, since the latch knows which press came last.
        for (auto a : {TB_ACTION_UP, TB_ACTION_DOWN, TB_ACTION_LEFT, TB_ACTION_RIGHT}) {
            if (lowMask & ~staleLowMask & directionBit(a)) {
                next = a;
                break;
            }
        }
    }
    if (next == TB_ACTION_NONE && (lowMask & directionBit(latched)))
        next = latched;

    heldDirection = next;
    heldReleased = false;
    directionInterval = 0;
    if (next != TB_ACTION_NONE) {
        directionStartTime = Time::skipZero(Time::getMillis());
        staleLowMask = lowMask & ~directionBit(next);
    }
    return next;
}

void TrackballInterruptBase::noteDirectionRelease(uint8_t lowMask)
{
    staleLowMask &= lowMask;
    if (!(lowMask & directionBit(heldDirection)))
        heldReleased = true;
}

void TrackballInterruptBase::init(uint8_t pinDown, uint8_t pinUp, uint8_t pinLeft, uint8_t pinRight, uint8_t pinPress,
                                  input_broker_event eventDown, input_broker_event eventUp, input_broker_event eventLeft,
                                  input_broker_event eventRight, input_broker_event eventPressed,
                                  input_broker_event eventPressedLong, void (*onIntDown)(), void (*onIntUp)(),
                                  void (*onIntLeft)(), void (*onIntRight)(), void (*onIntPress)())
{
    this->_pinDown = pinDown;
    this->_pinUp = pinUp;
    this->_pinLeft = pinLeft;
    this->_pinRight = pinRight;
    this->_pinPress = pinPress;
    this->_eventDown = eventDown;
    this->_eventUp = eventUp;
    this->_eventLeft = eventLeft;
    this->_eventRight = eventRight;
    this->_eventPressed = eventPressed;
    this->_eventPressedLong = eventPressedLong;
    this->_onIntDown = onIntDown;
    this->_onIntUp = onIntUp;
    this->_onIntLeft = onIntLeft;
    this->_onIntRight = onIntRight;
    this->_onIntPress = onIntPress;

    if (pinPress != 255) {
        pinMode(pinPress, INPUT_PULLUP);
    }
    if (this->_pinDown != 255) {
        pinMode(this->_pinDown, INPUT_PULLUP);
    }
    if (this->_pinUp != 255) {
        pinMode(this->_pinUp, INPUT_PULLUP);
    }
    if (this->_pinLeft != 255) {
        pinMode(this->_pinLeft, INPUT_PULLUP);
    }
    if (this->_pinRight != 255) {
        pinMode(this->_pinRight, INPUT_PULLUP);
    }

    attachTrackballInterrupts();

    LOG_DEBUG("Trackball GPIO initialized - UP:%d DOWN:%d LEFT:%d RIGHT:%d PRESS:%d", this->_pinUp, this->_pinDown,
              this->_pinLeft, this->_pinRight, pinPress);
#ifndef HAS_PHYSICAL_KEYBOARD
    osk_found = true;
#endif
#ifdef ARCH_ESP32
    lsObserver.observe(&notifyLightSleep);
    lsEndObserver.observe(&notifyLightSleepEnd);
#endif
    this->setInterval(100);
}

void TrackballInterruptBase::attachTrackballInterrupts()
{
    if (_pinPress != 255 && _onIntPress)
        attachInterrupt(_pinPress, _onIntPress, TB_DIRECTION);
    if (_pinDown != 255 && _onIntDown)
        attachInterrupt(_pinDown, _onIntDown, TB_DIRECTION);
    if (_pinUp != 255 && _onIntUp)
        attachInterrupt(_pinUp, _onIntUp, TB_DIRECTION);
    if (_pinLeft != 255 && _onIntLeft)
        attachInterrupt(_pinLeft, _onIntLeft, TB_DIRECTION);
    if (_pinRight != 255 && _onIntRight)
        attachInterrupt(_pinRight, _onIntRight, TB_DIRECTION);
}

void TrackballInterruptBase::detachTrackballInterrupts()
{
    if (_pinPress != 255)
        detachInterrupt(_pinPress);
    if (_pinDown != 255)
        detachInterrupt(_pinDown);
    if (_pinUp != 255)
        detachInterrupt(_pinUp);
    if (_pinLeft != 255)
        detachInterrupt(_pinLeft);
    if (_pinRight != 255)
        detachInterrupt(_pinRight);
}

#ifdef ARCH_ESP32
int TrackballInterruptBase::beforeLightSleep(void *)
{
    detachTrackballInterrupts();
    return 0;
}

int TrackballInterruptBase::afterLightSleep(esp_sleep_wakeup_cause_t)
{
    attachTrackballInterrupts();
    return 0;
}
#endif

int32_t TrackballInterruptBase::runOnce()
{
    InputEvent e = {};
    e.inputEvent = INPUT_BROKER_NONE;
#if TB_THRESHOLD
    if (lastInterruptTime && !Throttle::isWithinTimespanMs(lastInterruptTime, 1000)) {
        left_counter = 0;
        right_counter = 0;
        up_counter = 0;
        down_counter = 0;
        lastInterruptTime = 0;
    }
    if (left_counter > 0 || right_counter > 0 || up_counter > 0 || down_counter > 0) {
        LOG_INPUT("L %u R %u U %u D %u, time %u", left_counter, right_counter, up_counter, down_counter, millis());
    }
#endif

    bool pressLatched = false;
    if (_pinPress != 255) {
        const uint32_t irqSeq = pressIrqSeq;
        const uint32_t irqTimeMs = pressIrqTime;
        pressLatched = irqSeq != pressIrqSeen;
        pressIrqSeen = irqSeq;
        switch (updatePress(pressLatched, irqTimeMs, !digitalRead(_pinPress))) {
        case PressResult::Short:
            e.inputEvent = this->_eventPressed;
            break;
        case PressResult::LongRepeat:
            e.inputEvent = this->_eventPressedLong;
            break;
        case PressResult::None:
            break;
        }
    }

#if TB_THRESHOLD
    // A starting press suppresses direction events as it always has, and a press event already
    // emitted this poll (a release classified on a later poll) must not be overwritten either.
    if (!pressLatched && e.inputEvent == INPUT_BROKER_NONE) {
        if (up_counter >= TB_THRESHOLD) {
            LOG_INPUT("Trackball event UP %u", millis());
            e.inputEvent = this->_eventUp;
        } else if (down_counter >= TB_THRESHOLD) {
            LOG_INPUT("Trackball event DOWN %u", millis());
            e.inputEvent = this->_eventDown;
        } else if (left_counter >= TB_THRESHOLD) {
            LOG_INPUT("Trackball event LEFT %u", millis());
            e.inputEvent = this->_eventLeft;
        } else if (right_counter >= TB_THRESHOLD) {
            LOG_INPUT("Trackball event RIGHT %u", millis());
            e.inputEvent = this->_eventRight;
        }
    }
#else
    auto lowBit = [](uint8_t pin, TrackballInterruptBaseActionType a) -> uint8_t {
        return (pin != 255 && !digitalRead(pin)) ? directionBit(a) : 0;
    };
    const uint8_t lowMask = lowBit(_pinUp, TB_ACTION_UP) | lowBit(_pinDown, TB_ACTION_DOWN) | lowBit(_pinLeft, TB_ACTION_LEFT) |
                            lowBit(_pinRight, TB_ACTION_RIGHT);
    if (e.inputEvent != INPUT_BROKER_NONE) {
        // A press event already claimed this poll: a direction must not overwrite the tap.
        noteDirectionRelease(lowMask);
    } else {
        // Consume the latch: a click in progress keeps action alive across polls, which would re-emit.
        const TrackballInterruptBaseActionType latched = this->action;
        if (directionBit(latched))
            this->action = TB_ACTION_NONE;
        switch (updateDirection(latched, lowMask)) {
        case TB_ACTION_UP:
            e.inputEvent = this->_eventUp;
            break;
        case TB_ACTION_DOWN:
            e.inputEvent = this->_eventDown;
            break;
        case TB_ACTION_LEFT:
            e.inputEvent = this->_eventLeft;
            break;
        case TB_ACTION_RIGHT:
            e.inputEvent = this->_eventRight;
            break;
        default:
            break;
        }
    }
#endif

    if (e.inputEvent != INPUT_BROKER_NONE) {
        e.source = this->_originName;
        e.kbchar = 0x00;
        this->notifyObservers(&e);
#if TB_THRESHOLD
        left_counter = 0;
        right_counter = 0;
        up_counter = 0;
        down_counter = 0;
#endif
    }

    // Only update lastEvent for non-press actions or completed press actions
    if (this->action != TB_ACTION_PRESSED || !pressDetected) {
        lastEvent = action;
        // A direction still latched here hasn't been consumed (a press claimed this poll, or the edge just
        // arrived): leave it for the next poll, which drops it if the pin has gone high.
        if (!pressDetected && !directionBit(this->action)) {
            this->action = TB_ACTION_NONE;
        }
    }

    return 50; // Check more frequently for better long press detection
}

void TrackballInterruptBase::intPressHandler()
{
    // pressIrqSeq == 0 means nothing recorded yet, so a press at clock 0 is not read as a cooldown.
    if (pressIrqSeq != 0 && Throttle::isWithinTimespanMs(lastPressInterruptTime, 10))
        return;
    lastPressInterruptTime = Time::getMillis();
    pressIrqTime = lastPressInterruptTime;
    pressIrqSeq = pressIrqSeq + 1;
    this->action = TB_ACTION_PRESSED;
}

void TrackballInterruptBase::intDownHandler()
{
    if (TB_THRESHOLD || !Throttle::isWithinTimespanMs(lastInterruptTime, 10))
        this->action = TB_ACTION_DOWN;
    lastInterruptTime = Time::skipZero(Time::getMillis());

#if TB_THRESHOLD
    down_counter = down_counter + 1;
#endif
}

void TrackballInterruptBase::intUpHandler()
{
    if (TB_THRESHOLD || !Throttle::isWithinTimespanMs(lastInterruptTime, 10))
        this->action = TB_ACTION_UP;
    lastInterruptTime = Time::skipZero(Time::getMillis());

#if TB_THRESHOLD
    up_counter = up_counter + 1;
#endif
}

void TrackballInterruptBase::intLeftHandler()
{
    if (TB_THRESHOLD || !Throttle::isWithinTimespanMs(lastInterruptTime, 10))
        this->action = TB_ACTION_LEFT;
    lastInterruptTime = Time::skipZero(Time::getMillis());
#if TB_THRESHOLD
    left_counter = left_counter + 1;
#endif
}

void TrackballInterruptBase::intRightHandler()
{
    if (TB_THRESHOLD || !Throttle::isWithinTimespanMs(lastInterruptTime, 10))
        this->action = TB_ACTION_RIGHT;
    lastInterruptTime = Time::skipZero(Time::getMillis());
#if TB_THRESHOLD
    right_counter = right_counter + 1;
#endif
}
