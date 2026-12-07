// Host stand-in for the Arduino WebServer: routes are registered as on the device and the harness
// calls request() to run a handler, capturing the response.
#pragma once
#include <functional>
#include <map>
#include "Arduino.h"
#include "LittleFS.h"
#define HTTP_GET 1
#define HTTP_POST 3
#define CONTENT_LENGTH_UNKNOWN ((size_t)-1)
struct WebServer {
  std::map<std::string, std::function<void()>> routes;
  std::function<void()> notFound;
  std::string body_, cookie_, query_; bool authOk_ = true;
  int code = 0; std::string ctype, out, headers;
  WebServer(int) {}
  void on(const char* uri, int method, std::function<void()> fn) { routes[std::string(method == HTTP_GET ? "GET " : "POST ") + uri] = fn; }
  void onNotFound(std::function<void()> fn) { notFound = fn; }
  void begin() {}
  void handleClient() {}
  void collectHeaders(const char**, size_t) {}
  String header(const char* name) { return std::string(name) == "Cookie" ? String(cookie_) : String(); }
  bool authenticate(const char*, const char*) { return authOk_; }
  void requestAuthentication() { code = 401; out = "auth"; }
  // "plain" is the raw body (JSON APIs); any other name is looked up in the query string, then in an
  // application/x-www-form-urlencoded body (no %-decoding: the harness only sends plain values).
  String arg(const char* name) {
    if (std::string(name) == "plain") return String(body_);
    for (const std::string* src : {&query_, &body_}) {
      std::string key = std::string(name) + "=";
      size_t pos = 0;
      while (pos <= src->size()) {
        size_t end = src->find('&', pos);
        if (end == std::string::npos) end = src->size();
        if (src->compare(pos, key.size(), key) == 0) return String(src->substr(pos + key.size(), end - pos - key.size()));
        pos = end + 1;
      }
    }
    return String();
  }
  bool hasArg(const char* name) { return arg(name).length() > 0; }
  void sendHeader(const char* k, const char* v) { headers += std::string(k) + ": " + v + "\n"; }
  void sendHeader(const char* k, const String& v) { sendHeader(k, v.c_str()); }
  void send(int c, const char* t, const String& b) { if (c) code = c; ctype = t; out += b.s; }
  void send(int c, const char* t, const char* b) { if (c) code = c; ctype = t; out += b; }
  void setContentLength(size_t) {}
  void sendContent(const String& b) { out += b.s; }
  void sendContent(const char* b) { out += b; }
  void sendContent(const char* b, size_t n) { out.append(b, n); }
  void streamFile(File& f, const char* t) { code = 200; ctype = t; out += f.content.empty() ? "<gz-page>" : f.content; }
  // harness side: path may carry a ?query
  void request(const char* method, const char* path, const char* body, bool auth, const std::string& cookie = "") {
    code = 0; out.clear(); headers.clear(); ctype.clear(); body_ = body; authOk_ = auth; cookie_ = cookie;
    std::string p(path);
    size_t q = p.find('?');
    query_ = q == std::string::npos ? "" : p.substr(q + 1);
    if (q != std::string::npos) p.resize(q);
    auto it = routes.find(std::string(method) + " " + p);
    if (it == routes.end()) notFound(); else it->second();
    if (!code) code = 200;
  }
};
