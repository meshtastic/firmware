#pragma once

#if defined(ARCH_ESP32) && defined(WISBLOCK_SPI_PORT)

#include <SPI.h>

extern SPIClass WisBlockSPI;

void initWisBlockSPI();

#endif
