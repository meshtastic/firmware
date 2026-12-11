#include "NowCast.h"

#include <cmath>

namespace airquality
{

void NowCast::reset()
{
    for (uint8_t i = 0; i < kHours; i++) {
        sum[i] = 0.0f;
        count[i] = 0;
    }
    newestHour = 0;
    seeded = false;
}

void NowCast::add(uint32_t epochSec, float ugm3)
{
    if (std::isnan(ugm3) || ugm3 < 0.0f)
        return;
    const uint32_t hour = epochSec / 3600;
    if (!seeded) {
        newestHour = hour;
        seeded = true;
    } else if (hour > newestHour) {
        const uint32_t shift = hour - newestHour;
        if (shift >= kHours) {
            reset();
            newestHour = hour;
            seeded = true;
        } else {
            for (int8_t i = kHours - 1; i >= static_cast<int8_t>(shift); i--) {
                sum[i] = sum[i - shift];
                count[i] = count[i - shift];
            }
            for (uint32_t i = 0; i < shift; i++) {
                sum[i] = 0.0f;
                count[i] = 0;
            }
            newestHour = hour;
        }
    } else if (newestHour - hour >= kHours) {
        return; // older than the window
    }
    const uint32_t slot = newestHour - hour;
    sum[slot] += ugm3;
    count[slot]++;
}

float NowCast::concentration(uint32_t epochSec) const
{
    if (!seeded)
        return NAN;
    const uint32_t hour = epochSec / 3600;
    if (hour < newestHour)
        return NAN; // time went backwards; refuse rather than invent an age
    const uint32_t offset = hour - newestHour;
    if (offset >= kHours)
        return NAN; // every stored hour has aged out

    float hourly[kHours];
    uint8_t ages[kHours];
    uint8_t n = 0;
    uint8_t recent = 0; // valid hours among the three most recent
    for (uint8_t i = 0; i < kHours; i++) {
        const uint32_t age = offset + i;
        if (age >= kHours || count[i] == 0)
            continue;
        hourly[n] = sum[i] / count[i];
        ages[n] = static_cast<uint8_t>(age);
        if (age < 3)
            recent++;
        n++;
    }
    // AirNow publishes the window and the weight but no validity rule in the material checked,
    // so this gate is ours: without two of the three most recent hours, the stored hours are
    // too stale to describe air that may have changed since.
    if (n < 2 || recent < 2)
        return NAN;

    float lo = hourly[0], hi = hourly[0];
    for (uint8_t i = 1; i < n; i++) {
        if (hourly[i] < lo)
            lo = hourly[i];
        if (hourly[i] > hi)
            hi = hourly[i];
    }
    // Weight is 1 minus the scaled rate of change, floored at 0.5, which is about a 3-hour average.
    float w = hi > 0.0f ? 1.0f - (hi - lo) / hi : 1.0f;
    if (w < 0.5f)
        w = 0.5f;
    if (w > 1.0f)
        w = 1.0f;

    float num = 0.0f, den = 0.0f;
    for (uint8_t i = 0; i < n; i++) {
        const float weight = powf(w, ages[i]);
        num += hourly[i] * weight;
        den += weight;
    }
    return den > 0.0f ? num / den : NAN;
}

void NowCastSet::reset()
{
    for (uint8_t i = 0; i < kNodes; i++) {
        slots[i].node = 0;
        slots[i].lastEpoch = 0;
        slots[i].used = false;
        slots[i].history.reset();
    }
}

void NowCastSet::add(uint32_t node, uint32_t epochSec, float ugm3)
{
    if (epochSec == 0 || std::isnan(ugm3) || ugm3 < 0.0f)
        return;

    int8_t slot = -1;
    for (uint8_t i = 0; i < kNodes; i++) {
        if (slots[i].used && slots[i].node == node) {
            slot = static_cast<int8_t>(i);
            break;
        }
    }
    if (slot < 0) {
        for (uint8_t i = 0; i < kNodes; i++) {
            if (!slots[i].used) {
                slot = static_cast<int8_t>(i);
                break;
            }
        }
    }
    if (slot < 0) {
        slot = 0;
        for (uint8_t i = 1; i < kNodes; i++) {
            if (slots[i].lastEpoch < slots[slot].lastEpoch)
                slot = static_cast<int8_t>(i);
        }
    }

    if (!slots[slot].used || slots[slot].node != node) {
        slots[slot].used = true;
        slots[slot].node = node;
        slots[slot].lastEpoch = 0;
        slots[slot].history.reset();
    }
    if (epochSec > slots[slot].lastEpoch)
        slots[slot].lastEpoch = epochSec;
    slots[slot].history.add(epochSec, ugm3);
}

float NowCastSet::concentration(uint32_t node, uint32_t epochSec) const
{
    for (uint8_t i = 0; i < kNodes; i++) {
        if (slots[i].used && slots[i].node == node)
            return slots[i].history.concentration(epochSec);
    }
    return NAN;
}

} // namespace airquality
