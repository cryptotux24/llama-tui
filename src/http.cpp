// Minimal HTTP/1.1 client over POSIX sockets (http:// only).
#include "http.hpp"

#include <sys/socket.h>
#include <sys/types.h>
#include <netdb.h>
#include <unistd.h>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <algorithm>

namespace {

bool parse_url(const std::string& url, std::string& host, std::string& port, std::string& path) {
    const std::string prefix = "http://";
    if (url.size() < prefix.size() || url.compare(0, prefix.size(), prefix) != 0) return false;
    std::string rest = url.substr(prefix.size());
    size_t slash = rest.find('/');
    std::string hostport = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    path = (slash == std::string::npos) ? "/" : rest.substr(slash);
    size_t colon = hostport.find(':');
    if (colon == std::string::npos) {
        host = hostport;
        port = "80";
    } else {
        host = hostport.substr(0, colon);
        port = hostport.substr(colon + 1);
    }
    return !host.empty();
}

int tcp_connect(const std::string& host, std::string& port_, long timeout_sec, std::string& err) {
    struct addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    int rc = getaddrinfo(host.c_str(), port_.c_str(), &hints, &res);
    if (rc != 0) {
        err = std::string("DNS error: ") + gai_strerror(rc);
        return -1;
    }
    int fd = -1;
    for (struct addrinfo* p = res; p; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv;
        tv.tv_sec = timeout_sec;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(fd, p->ai_addr, p->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) err = "connection to " + host + ":" + port_ + " failed";
    return fd;
}

bool send_all(int fd, const std::string& data, std::string& err) {
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            err = "send failed";
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

// recv into buf. Returns: 1 = data, 0 = timeout, -1 = error/close.
int recv_some(int fd, std::string& out) {
    char tmp[16384];
    for (;;) {
        ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
        if (n > 0) {
            out.append(tmp, tmp + n);
            return 1;
        }
        if (n == 0) return -1;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return -1;
    }
}

std::string to_lower(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t");
    return s.substr(b, e - b + 1);
}

struct HeadInfo {
    long status = 0;
    bool chunked = false;
    long content_length = -1;
};

// Chunk state machine: decodes chunk-framed data from `raw` into `out`.
// state: 0 = chunk header, 1 = chunk data, 2 = CRLF after the chunk.
// Returns: true when a zero-size chunk (end of stream) was reached.
// Important: the CRLF after each chunk must be skipped explicitly,
// otherwise it would be parsed as a size-0 chunk header on the next pass.
bool chunk_decode(std::string& raw, std::string& out, size_t& chunk_left, int& state) {
    while (!raw.empty()) {
        if (state == 0) { // chunk header
            size_t pos = raw.find("\r\n");
            if (pos == std::string::npos) return false;
            std::string szline = raw.substr(0, pos);
            size_t sc = szline.find(';');
            if (sc != std::string::npos) szline = szline.substr(0, sc);
            size_t sz = strtoul(szline.c_str(), nullptr, 16);
            raw.erase(0, pos + 2);
            if (sz == 0) return true; // Ende
            chunk_left = sz;
            state = 1;
        } else if (state == 1) { // Chunk-Daten
            size_t n = std::min(chunk_left, raw.size());
            out.append(raw, 0, n);
            raw.erase(0, n);
            chunk_left -= n;
            if (chunk_left == 0) state = 2;
        } else { // CRLF after the chunk
            if (raw.size() < 2) return false; // auf mehr Daten warten
            raw.erase(0, 2);
            state = 0;
        }
    }
    return false;
}

// Reads until end of headers ("\r\n\r\n"); remaining bytes stay in buf.
bool read_headers(int fd, HeadInfo& hi, std::string& buf, std::string& err) {
    for (;;) {
        size_t pos = buf.find("\r\n\r\n");
        if (pos != std::string::npos) {
            std::string head = buf.substr(0, pos);
            buf.erase(0, pos + 4);
            size_t sp1 = head.find(' ');
            if (sp1 == std::string::npos) {
                err = "Invalid status line";
                return false;
            }
            hi.status = strtol(head.substr(sp1 + 1, 3).c_str(), nullptr, 10);
            size_t nl = head.find('\n');
            size_t start = (nl == std::string::npos) ? head.size() : nl + 1;
            while (start < head.size()) {
                size_t e = head.find('\n', start);
                if (e == std::string::npos) e = head.size();
                std::string line = head.substr(start, e - start);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                size_t cp = line.find(':');
                if (cp != std::string::npos) {
                    std::string name = to_lower(trim(line.substr(0, cp)));
                    std::string value = trim(line.substr(cp + 1));
                    if (name == "transfer-encoding" && to_lower(value).find("chunked") != std::string::npos) {
                        hi.chunked = true;
                    }
                    if (name == "content-length") {
                        hi.content_length = strtol(value.c_str(), nullptr, 10);
                    }
                }
                start = e + 1;
            }
            return true;
        }
        if (buf.size() > 4 * 1024 * 1024) {
            err = "Headers too large";
            return false;
        }
        int r = recv_some(fd, buf);
        if (r < 0) {
            err = "Connection closed (during headers)";
            return false;
        }
        if (r == 0) {
            err = "Timeout waiting for headers";
            return false;
        }
    }
}

} // namespace

HttpResult http_request(const std::string& url, const std::string& method,
                        const std::string& body,
                        const HttpHeaderList& extra_headers,
                        long timeout_sec) {
    HttpResult res;
    std::string host, port, path;
    if (!parse_url(url, host, port, path)) {
        res.error = "Invalid URL (only http:// is supported): " + url;
        return res;
    }
    int fd = tcp_connect(host, port, timeout_sec, res.error);
    if (fd < 0) return res;

    std::string req = method + " " + path + " HTTP/1.1\r\n"
                    + "Host: " + host + ":" + port + "\r\n"
                    + "User-Agent: llama-tui/1.0\r\n"
                    + "Accept: */*\r\n"
                    + "Connection: close\r\n";
    for (const auto& h : extra_headers) {
        req += h.name + ": " + h.value + "\r\n";
    }
    if (!body.empty()) {
        req += "Content-Type: application/json\r\n";
    }
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    req += body;

    if (!send_all(fd, req, res.error)) {
        close(fd);
        return res;
    }

    HeadInfo hi;
    std::string buf;
    if (!read_headers(fd, hi, buf, res.error)) {
        close(fd);
        return res;
    }
    res.status = hi.status;

    if (hi.chunked) {
        size_t chunk_left = 0;
        int cstate = 0;
        for (;;) {
            if (chunk_decode(buf, res.body, chunk_left, cstate)) break;
            int r = recv_some(fd, buf);
            if (r < 0) break;
            if (r == 0) { res.error = "Timeout (chunked)"; close(fd); return res; }
        }
    } else {
        // Non-chunked: the rest of buf (from the header phase) belongs to the body.
        // Important: adopt it even if the connection is already closed.
        res.body += buf;
        buf.clear();
        if (hi.content_length >= 0) {
            while ((long)res.body.size() < hi.content_length) {
                int r = recv_some(fd, buf);
                if (r < 0) {
                    if ((long)res.body.size() < hi.content_length) {
                        res.error = "Connection closed prematurely";
                    }
                    break;
                }
                if (r == 0) { res.error = "Timeout reading body"; close(fd); return res; }
                res.body += buf;
                buf.clear();
            }
            if ((long)res.body.size() > hi.content_length) {
                res.body.resize((size_t)hi.content_length);
            }
        } else {
            // read until connection end
            for (;;) {
                int r = recv_some(fd, buf);
                if (r < 0) break;
                if (r == 0) { res.error = "Timeout"; close(fd); return res; }
                res.body += buf;
                buf.clear();
            }
        }
    }


    close(fd);
    return res;
}

bool http_sse(const std::string& url, const std::string& body,
              const HttpHeaderList& extra_headers,
              const std::function<bool()>& aborted,
              const std::function<void(const std::string&)>& on_event,
              std::string& err, long& status) {
    status = 0;
    err.clear();
    std::string host, port, path;
    if (!parse_url(url, host, port, path)) {
        err = "Invalid URL (only http:// is supported): " + url;
        return false;
    }
    int fd = tcp_connect(host, port, 30, err);
    if (fd < 0) return false;

    std::string req = "POST " + path + " HTTP/1.1\r\n"
                    + "Host: " + host + ":" + port + "\r\n"
                    + "User-Agent: llama-tui/1.0\r\n"
                    + "Accept: text/event-stream\r\n"
                    + "Content-Type: application/json\r\n";
    for (const auto& h : extra_headers) {
        req += h.name + ": " + h.value + "\r\n";
    }
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    req += body;

    if (!send_all(fd, req, err)) {
        close(fd);
        return false;
    }

    HeadInfo hi;
    std::string buf;
    if (!read_headers(fd, hi, buf, err)) {
        close(fd);
        return false;
    }
    status = hi.status;
    if (hi.status < 200 || hi.status >= 300) {
        // read error body on a best-effort basis. Short timeout: otherwise the
        // 30s connect timeout would apply to every recv of the error body.
        struct timeval tv;
        tv.tv_sec = 2;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        std::string body_buf;
        for (int i = 0; i < 64; i++) {
            int r = recv_some(fd, buf);
            if (r < 0) break;
            if (r == 0) break;
            body_buf += buf;
            buf.clear();
        }
        err = "HTTP " + std::to_string(hi.status) + (body_buf.empty() ? "" : ": " + body_buf);
        close(fd);
        return false;
    }

    // shorter recv timeout so abort/deadline is checked regularly
    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1800);
    std::string dec;          // decoded bytes (after chunk decoding)
    size_t chunk_left = 0;
    int cstate = 0;           // chunk_decode state (0=header, 1=data, 2=CRLF)
    bool chunked = hi.chunked;
    bool stream_done = false;

    // chunk-decode buf (possibly leftover data from the header phase) and
    // pass complete "data:" lines to on_event
    auto flush_pending = [&](bool& done) {
        if (chunked) {
            if (chunk_decode(buf, dec, chunk_left, cstate)) {
                chunked = false;
                buf.clear();
                done = true;
            }
        } else if (!buf.empty()) {
            dec += buf;
            buf.clear();
        }
        size_t start = 0;
        while (true) {
            size_t e = dec.find('\n', start);
            if (e == std::string::npos) break;
            std::string line = dec.substr(start, e - start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            start = e + 1;
            if (line.compare(0, 5, "data:") == 0) {
                std::string payload = line.substr(5);
                if (!payload.empty() && payload[0] == ' ') payload.erase(0, 1);
                if (payload == "[DONE]") {
                    done = true;
                    break;
                }
                on_event(payload);
            }
        }
        dec.erase(0, start);
    };

    while (!stream_done) {
        if (aborted && aborted()) {
            err = "aborted";
            close(fd);
            return false;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            err = "Stream timeout";
            close(fd);
            return false;
        }

        // process available data first (incl. leftovers from the header phase)
        flush_pending(stream_done);
        if (stream_done) break;

        int r = recv_some(fd, buf);
        if (r < 0) {
            flush_pending(stream_done);
            if (stream_done) break;
            err = "Connection closed";
            close(fd);
            return false;
        }
        if (r == 0) {
            continue; // timeout: deadline/abort checked above, then continue
        }
    }

    close(fd);
    return true;
}