// Minimal HTTP/1.1 client over POSIX sockets (http:// only, no TLS).
// Supports: normal request/response (incl. chunked) and SSE streaming.
//
// Every blocking wait (connect, send, recv) is sliced into short polls that
// check the optional `aborted` callback, so a caller can cancel promptly.
// (Only DNS resolution via getaddrinfo() cannot be interrupted.)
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

using HttpAbortFn = std::function<bool()>;

// Sensible cap for the small JSON responses the status endpoints (/props,
// /slots, /metrics, /tools, ...) return. Pass it as http_request's
// max_body_bytes so a hostile or buggy server cannot make us buffer hundreds
// of MB (which the JSON parser would then amplify by >100x).
inline constexpr size_t kHttpJsonBodyCap = 4u * 1024 * 1024; // 4 MB

// Overrides for the internal timeouts (from the environment at startup, and
// changeable at runtime via the /set command). Values <= 0 are ignored.
// Defaults: connect 30 s, SSE stream deadline 1800 s (30 min).
void http_set_connect_timeout(long sec);
void http_set_sse_deadline(long sec);
long http_connect_timeout();
long http_sse_deadline();

// Synchronous request. timeout_sec applies to connect and to every wait for
// data (idle timeout). If `aborted` returns true the request is cancelled
// (error = "aborted").
//
// max_body_bytes caps how much of the response body is read; a larger body
// fails with "Response too large". 0 (the default) means the library-wide
// maximum (256 MB). Callers that only expect small JSON (status endpoints)
// should pass a small cap so a hostile or buggy server cannot make us buffer
// hundreds of MB.
HttpResult http_request(const std::string& url, const std::string& method,
                        const std::string& body,
                        const HttpHeaderList& extra_headers = {},
                        long timeout_sec = 60,
                        const HttpAbortFn& aborted = nullptr,
                        size_t max_body_bytes = 0);

// SSE streaming (POST). on_event is called for every "data:" payload.
// aborted() is polled regularly; if it returns true, streaming stops.
// There is one overall deadline (30 min) covering waiting for the response
// headers (the server may delay them while processing a long prompt) and the
// stream itself.
// Returns true when the stream ended properly: "[DONE]", the terminating
// chunk of a chunked response, or an orderly close of a close-delimited
// response. Returns false on error/abort (err set; status is set if headers
// were received) - including a connection that drops before the end of a
// chunked stream, or a response that contained no SSE data at all.
bool http_sse(const std::string& url, const std::string& body,
              const HttpHeaderList& extra_headers,
              const HttpAbortFn& aborted,
              const std::function<void(const std::string&)>& on_event,
              std::string& err, long& status);
