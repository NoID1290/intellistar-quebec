#pragma once
// Thread-safe libcurl HTTP/HTTPS client for Weather, GeoMet WMS, ArcGIS, TTS, and local /api/* endpoints.

#include "json.hpp"
#include <cstdint>
#include <string>
#include <vector>

struct HttpResponse {
    long status = 0;
    std::vector<uint8_t> body;
    std::string error;

    bool ok() const { return status >= 200 && status < 300; }
    std::string text() const { return std::string(body.begin(), body.end()); }
};

class HttpClient {
public:
    static void globalInit();
    static void globalCleanup();

    static HttpResponse get(const std::string& url, long timeoutMs = 8000);
    static HttpResponse postJson(const std::string& url, const std::string& jsonBody, long timeoutMs = 5000);
    static json::Value getJson(const std::string& url, long timeoutMs = 8000, long* outStatus = nullptr);
    static std::string urlEncode(const std::string& s);
};
