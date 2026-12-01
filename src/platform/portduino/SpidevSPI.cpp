#ifdef PORTDUINO_LINUX_HARDWARE

#include "SpidevSPI.h"
#include "configuration.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/spi/spidev.h>
#include <sys/ioctl.h>
#include <unistd.h>

SpidevSPI::~SpidevSPI()
{
    end();
}

void SpidevSPI::begin(uint32_t freq)
{
    if (fd >= 0)
        return;
    fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0)
        LOG_ERROR("SPI: cannot open %s: %s", path.c_str(), strerror(errno));
}

void SpidevSPI::end()
{
    if (fd >= 0)
        ::close(fd);
    fd = -1;
}

void SpidevSPI::beginTransaction(SPISettings settings)
{
    if (fd < 0)
        return;
    uint8_t mode = settings.getDataMode();
    uint8_t lsbFirst = settings.getBitOrder() == LSBFIRST;
    if (ioctl(fd, SPI_IOC_WR_MODE, &mode) < 0 || ioctl(fd, SPI_IOC_WR_LSB_FIRST, &lsbFirst) < 0)
        fail("cannot set the SPI mode");
    speed = settings.getClockFreq();
    inTransaction = true;
}

void SpidevSPI::endTransaction()
{
    inTransaction = false;
    xfer(nullptr, nullptr, 0);
}

uint8_t SpidevSPI::transfer(uint8_t data)
{
    uint8_t in = 0;
    xfer(&data, &in, 1);
    return in;
}

void SpidevSPI::transfer(void *buf, size_t count)
{
    xfer(buf, buf, count);
}

void SpidevSPI::transfer(void *out, void *in, size_t count)
{
    xfer(out, in, count);
}

void SpidevSPI::xfer(const void *out, void *in, size_t count)
{
    if (fd < 0)
        return;
    struct spi_ioc_transfer t;
    memset(&t, 0, sizeof t);
    t.tx_buf = (unsigned long)out;
    t.rx_buf = (unsigned long)in;
    t.len = count;
    t.speed_hz = speed;
    t.cs_change = inTransaction;
    if (ioctl(fd, SPI_IOC_MESSAGE(1), &t) < 0)
        fail("transfer failed");
}

void SpidevSPI::fail(const char *what)
{
    if (!failed)
        LOG_ERROR("SPI %s: %s: %s", path.c_str(), what, strerror(errno));
    failed = true;
}

bool SpidevSPI::takeError()
{
    const bool was = failed;
    failed = false;
    return was;
}

#endif
