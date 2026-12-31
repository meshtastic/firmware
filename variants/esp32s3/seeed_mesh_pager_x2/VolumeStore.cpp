#include "configuration.h"

#ifdef SEEED_MESHPAGER_X2

#include "FSCommon.h"
#include "NodeDB.h"
#include "SPILock.h"

// variant.cpp; kept apart because firmware headers and AudioBoard.h both define GpioPin.
namespace
{
constexpr const char *VOLUME_FILE = "/prefs/x2volume"; // one byte, 0-100; /prefs is wiped by a factory reset
}

// Returns false (leaving volume untouched) when nothing valid is stored.
bool x2LoadVolume(int &volume)
{
    // Only BaseUI has the volume menu. A colour UI must not inherit a quiet setting it cannot change.
    if (config.display.displaymode == meshtastic_Config_DisplayConfig_DisplayMode_COLOR)
        return false;
    concurrency::LockGuard guard(spiLock);
    if (!FSCom.exists(VOLUME_FILE))
        return false;
    auto f = FSCom.open(VOLUME_FILE, FILE_O_READ);
    if (!f)
        return false;
    const int value = f.read();
    f.close();
    if (value < 0 || value > 100)
        return false;
    volume = value;
    return true;
}

bool x2SaveVolume(int volume)
{
    concurrency::LockGuard guard(spiLock);
    FSCom.mkdir("/prefs");
    auto f = FSCom.open(VOLUME_FILE, FILE_O_WRITE);
    if (!f)
        return false;
    const bool ok = f.write(static_cast<uint8_t>(volume)) == 1;
    f.close();
    return ok;
}

#endif
