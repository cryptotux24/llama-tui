// Minimal HTTP/1.1 client over POSIX sockets (http:// only, no TLS).
// Supports: normal request/response (incl. chunked) and SSE streaming.
#pragma once

#include <string>
#include <vector>
#include <functional>

struct HttpHeader {
    std::string name;
    std::string value;
};
using HttpHeaderList = std::vector<HttpHeader>;

struct HttpResult {
    long status = 0;
    std::string body;
    std::string error;
    bool ok() const { return error.empty() && status >= 200 && status < 300; }
};

// Synchronous request. timeout_sec applies to connect and each recv.
HttpResult http_request(const std::string& url, const std::string& method,
                        const std::string& body,
                        const HttpHeaderList& extra_headers = {},
                        long timeout_sec = 60);

// SSE streaming (POST). on_event is called for every "data:" payload.
// aborted() is polled regularly; if it returns true, streaming stops.
// Returns true when the stream ended ([DONE] or connection closed),
// false on error/abort (err set, status may be set if headers were received).
bool http_sse(const std::string& url, const std::string& body,
              const HttpHeaderList& extra_headers,
              const std::function<bool()>& aborted,
              const std::function<void(const std::string&)>& on_event,
              std::string& err, long& status);