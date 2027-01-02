#pragma once
// Portduino webserver is built whenever the libwebsockets headers are reachable,
// not only on Linux. macOS users can `brew install libwebsockets` to enable it;
// without libwebsockets the entire body is skipped and main.cpp's matching
// __has_include guard avoids referencing the type.
#ifdef ARCH_PORTDUINO
#if __has_include(<libwebsockets.h>)
#include "PhoneAPI.h"
#include <Arduino.h>
#include <atomic>
#include <functional>
#include <string>
#include <thread>

struct lws_context;

void initWebServer();
void createSSLCert();

class HttpAPI : public PhoneAPI
{

  public:
    HttpAPI() { api_type = TYPE_HTTP; }

    /// Check the current underlying physical link to see if the client is currently connected
    virtual bool checkIsConnected() override { return true; } // FIXME, be smarter about this

  private:
    // Nothing here yet

  protected:
};

class PiWebServerThread
{
  private:
    std::string webrootpath;
    HttpAPI webAPI;
    struct lws_context *context = nullptr;
    /// Runs every libwebsockets callback; the PhoneAPI behind them stays on the main loop.
    std::thread serviceThread;
    std::atomic<bool> stopping{false};

    /// Listen on port with the server's endpoints. iface NULL is every interface.
    bool addListener(int port, const char *iface, bool tls);

  public:
    PiWebServerThread();
    ~PiWebServerThread();
    int CreateSSLCertificate();
    int CheckSSLFiles();
    uint32_t requestRestart = 0;
};

extern PiWebServerThread *piwebServerThread;

#endif
#endif
