#include "configuration.h"

#if defined(ARCH_ESP32) && defined(WISBLOCK_SPI_PORT)

#include "SPILock.h"
#include "concurrency/LockGuard.h"

SPIClass WisBlockSPI(WISBLOCK_SPI_PORT);

void initWisBlockSPI()
{
    concurrency::LockGuard g(spiLock);
    WisBlockSPI.begin(WISBLOCK_SPI_SCK, WISBLOCK_SPI_MISO, WISBLOCK_SPI_MOSI);
}

#endif
