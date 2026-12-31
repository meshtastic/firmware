#include "WiFiEnterpriseCa.h"

#if HAS_WIFI && defined(ARCH_ESP32) && defined(CONFIG_ESP_WIFI_ENTERPRISE_SUPPORT) && CONFIG_ESP_WIFI_ENTERPRISE_SUPPORT
#include "FSCommon.h"
#include "SPILock.h"
#include "concurrency/LockGuard.h"
#include <mbedtls/x509_crt.h>

namespace wifiEnterprise
{
static constexpr const char *CA_FILE = "/prefs/wifi-ca.pem";
static constexpr size_t MAX_CA_BYTES = 8192;

static std::unique_ptr<char[]> readCa(fs::FS &fs, const char *path)
{
    size_t size;
    std::unique_ptr<char[]> pem;
    {
        concurrency::LockGuard guard(spiLock);
        auto file = fs.open(path, FILE_O_READ);
        if (!file || !(size = file.size()) || size > MAX_CA_BYTES)
            return nullptr;
        pem.reset(new (std::nothrow) char[size + 1]);
        if (!pem || file.read(reinterpret_cast<uint8_t *>(pem.get()), size) != size)
            return nullptr;
    }
    pem[size] = 0;
    if (memchr(pem.get(), 0, size) || !strstr(pem.get(), "-----BEGIN CERTIFICATE-----") || strstr(pem.get(), "PRIVATE KEY"))
        return nullptr;
    mbedtls_x509_crt cert;
    mbedtls_x509_crt_init(&cert);
    const bool parsed = mbedtls_x509_crt_parse(&cert, reinterpret_cast<const unsigned char *>(pem.get()), size + 1) == 0;
    mbedtls_x509_crt_free(&cert);
    return parsed ? std::move(pem) : nullptr;
}

std::unique_ptr<char[]> loadCa()
{
    return readCa(FSCom, CA_FILE);
}

} // namespace wifiEnterprise
#endif
