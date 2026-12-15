#pragma once
void registerHandlers(HTTPServer *insecureServer, HTTPSServer *secureServer);

// Declare some handler functions for the various URLs on the server
void handleAPIv1FromRadio(HTTPRequest *req, HTTPResponse *res);
void handleAPIv1ToRadio(HTTPRequest *req, HTTPResponse *res);
void handleStatic(HTTPRequest *req, HTTPResponse *res);
void handleRestart(HTTPRequest *req, HTTPResponse *res);
void handleFormUpload(HTTPRequest *req, HTTPResponse *res);
void handleScanNetworks(HTTPRequest *req, HTTPResponse *res);
void handleFsBrowseStatic(HTTPRequest *req, HTTPResponse *res);
void handleFsDeleteStatic(HTTPRequest *req, HTTPResponse *res);
void handleReport(HTTPRequest *req, HTTPResponse *res);
void handleNodes(HTTPRequest *req, HTTPResponse *res);
void handleAdmin(HTTPRequest *req, HTTPResponse *res);
void handleJsonConfigGet(HTTPRequest *req, HTTPResponse *res);
void handleJsonConfigPost(HTTPRequest *req, HTTPResponse *res);
void handleJsonFactoryReset(HTTPRequest *req, HTTPResponse *res);
void handleJsonMqttTest(HTTPRequest *req, HTTPResponse *res);
void handleJsonApApply(HTTPRequest *req, HTTPResponse *res);
void handleJsonSend(HTTPRequest *req, HTTPResponse *res);
void handleJsonMessages(HTTPRequest *req, HTTPResponse *res);
void handleJsonModbusGet(HTTPRequest *req, HTTPResponse *res);   // GET  /json/serial
void handleJsonModbusPost(HTTPRequest *req, HTTPResponse *res);  // POST /json/serial
void handleJsonSetPos(HTTPRequest *req, HTTPResponse *res);      // POST /json/setpos

// Interface to the PhoneAPI to access the protobufs with messages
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