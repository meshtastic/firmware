#pragma once

#include "ScanI2C.h"

// The AHT10/AHT20 answers an I2C read with its status byte; the NCP5623 is write-only.
constexpr ScanI2C::DeviceType classifyAht10Ncp5623Probe(bool supportsNcp5623, bool statusByteRead)
{
    if (statusByteRead)
        return ScanI2C::AHT10;
    return supportsNcp5623 ? ScanI2C::NCP5623 : ScanI2C::AHT10;
}
