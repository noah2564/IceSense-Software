// Host stand-in for the Arduino-ESP32 HTTPClient plus a scripted data server: every request is recorded in g_http.log
// and answered by g_http.reply (set by the harness; default: the ingest/ping success reply).
#pragma once
#include <functional>
#include <map>
#include <string>
#include <vector>
#include "Arduino.h"
#include "WiFi.h"
#define HTTPC_ERROR_CONNECTION_REFUSED  (-1)
#define HTTPC_ERROR_SEND_HEADER_FAILED  (-2)
#define HTTPC_ERROR_SEND_PAYLOAD_FAILED (-3)
#define HTTPC_ERROR_NOT_CONNECTED       (-4)
#define HTTPC_ERROR_CONNECTION_LOST     (-5)
#define HTTPC_ERROR_READ_TIMEOUT        (-11)
struct HttpReq {
  uint32_t ms; std::string method, url, body; std::map<std::string, std::string> headers; int code; std::string reply;
  bool newConn;                                  // opened a new connection (else reused: keep-alive)
};
struct HttpReply { int code; std::string body; std::string ctype; };
struct HttpStub {
  std::vector<HttpReq> log;
  std::function<HttpReply(const HttpReq&)> reply;
  const uint8_t* tlsBundle = nullptr; bool tlsInsecure = false; unsigned long tlsHandshakeS = 0, tlsTimeoutS = 0;
};
inline HttpStub g_http;
class HTTPClient {
  WiFiClient* client_ = nullptr;
  std::string url_;
  std::map<std::string, std::string> hdr_;
  HttpReply last_{0, "", ""};
  int send(const char* method, const std::string& body) {
    HttpReq r{g_millis, method, url_, body, hdr_, 0, "", !client_->open};
    client_->open = true;
    last_ = g_http.reply ? g_http.reply(r) : HttpReply{200, "{\"ok\":true}", "application/json"};
    r.code = last_.code; r.reply = last_.body;
    g_http.log.push_back(r);
    if (last_.code <= 0) client_->stop();
    return last_.code;
  }
 public:
  ~HTTPClient() { if (client_) client_->stop(); }
  bool begin(WiFiClient& c, const String& url) { client_ = &c; url_ = url.s; hdr_.clear(); return true; }
  void setReuse(bool) {}
  void setConnectTimeout(int32_t) {}
  void setTimeout(uint16_t) {}
  void collectHeaders(const char**, size_t) {}
  void addHeader(const String& k, const String& v) { hdr_[k.s] = v.s; }
  int POST(uint8_t* p, size_t n) { return send("POST", std::string((const char*)p, n)); }
  int GET() { return send("GET", ""); }
  String header(const char* name) { return std::string(name) == "Content-Type" ? String(last_.ctype) : String(); }
  int getSize() { return (int)last_.body.size(); }
  String getString() { return String(last_.body); }
  void end() { hdr_.clear(); }
  static String errorToString(int e) {
    switch (e) {
      case HTTPC_ERROR_CONNECTION_REFUSED: return String("connection refused");
      case HTTPC_ERROR_READ_TIMEOUT: return String("read Timeout");
      default: return String("connection lost");
    }
  }
};
