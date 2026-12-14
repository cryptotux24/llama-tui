// Minimal HTTP/1.1 client over POSIX sockets (http:// only).
#include "http.hpp"

#include <sys/socket.h>
#include <sys/types.h>
#include <netdb.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <algorithm>
#include <atomic>

// Configurable timeouts (set via http_set_* below, e.g. from environment
// variables in main() or the /set command). Atomic because /set may update
// them while requests are in flight. Defaults match the previous hardcoded
// values.
static std::atomic<long> g_connect_timeout_sec{30};
static std::atomic<long> g_sse_deadline_sec{1800};

void http_set_connect_timeout(long sec) { if (sec > 0) g_connect_timeout_sec = sec; }
void http_set_sse_deadline(long sec) { if (sec > 0) g_sse_deadline_sec = sec; }
long http_connect_timeout() { return g_connect_timeout_sec; }
long http_sse_deadline() { return g_sse_deadline_sec; }

namespace {

    using Clock = std::chrono::steady_clock;

    constexpr int    kSliceMs           = 200;                // poll slice: abort/deadline check interval
    constexpr size_t kMaxHeaderBytes    = 1024 * 1024;
    constexpr size_t kMaxBodyBytes      = 256u * 1024 * 1024;

    // RAII socket closer
    struct Fd {
        int fd;
        explicit Fd(int f) : fd(f) {}
        ~Fd() { if (fd >= 0) close(fd); }
        Fd(const Fd&) = delete;
        Fd& operator=(const Fd&) = delete;
    };

    struct Url {
        std::string host; // without brackets for IPv6 literals
        std::string port;
        std::string path;
        bool ipv6 = false;
    };

    bool parse_url(const std::string& url, Url& u) {
        for (unsigned char c : url) {
            if (c <= 0x20 || c == 0x7f) return false; // no whitespace/control chars (header injection)
        }
        const std::string prefix = "http://";
        if (url.size() < prefix.size() || url.compare(0, prefix.size(), prefix) != 0) return false;
        std::string rest = url.substr(prefix.size());
        size_t hash = rest.find('#');
        if (hash != std::string::npos) rest.erase(hash);
        size_t end = rest.find_first_of("/?");
        std::string hostport = rest.substr(0, end);
        u.path = (end == std::string::npos) ? "/" : rest.substr(end);
        if (u.path[0] == '?') u.path = "/" + u.path;
        if (hostport.find('@') != std::string::npos) return false; // userinfo not supported

        u.port = "80";
        u.ipv6 = false;
        if (!hostport.empty() && hostport[0] == '[') { // IPv6 literal: [::1]:8080
            size_t rb = hostport.find(']');
            if (rb == std::string::npos) return false;
            u.host = hostport.substr(1, rb - 1);
            u.ipv6 = true;
            std::string after = hostport.substr(rb + 1);
            if (!after.empty()) {
                if (after[0] != ':') return false;
                u.port = after.substr(1);
            }
        } else {
            size_t colon = hostport.find(':');
            if (colon == std::string::npos) {
                u.host = hostport;
            } else {
                u.host = hostport.substr(0, colon);
                u.port = hostport.substr(colon + 1);
            }
        }
        if (u.host.empty()) return false;
        if (u.port.empty() || u.port.size() > 5) return false;
        for (char c : u.port) {
            if (!std::isdigit((unsigned char)c)) return false;
        }
        long p = std::strtol(u.port.c_str(), nullptr, 10);
        return p >= 1 && p <= 65535;
    }

    std::string host_header(const Url& u) {
        std::string h = u.ipv6 ? "[" + u.host + "]" : u.host;
        if (u.port != "80") h += ":" + u.port;
        return h;
    }

    int slice_for(Clock::time_point deadline) {
        auto now = Clock::now();
        if (now >= deadline) return 0;
        long remain = (long)std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        return (int)std::max(1L, std::min<long>(remain, kSliceMs));
    }

    // Non-blocking connect with timeout per address and abort polling.
    int tcp_connect(const Url& u, long timeout_sec, const HttpAbortFn& aborted, std::string& err) {
        struct addrinfo hints;
        std::memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* res = nullptr;
        int rc = getaddrinfo(u.host.c_str(), u.port.c_str(), &hints, &res);
        if (rc != 0) {
            err = std::string("DNS error: ") + gai_strerror(rc);
            return -1;
        }
        int result = -1;
        bool was_aborted = false;
        for (struct addrinfo* p = res; p && !was_aborted; p = p->ai_next) {
            int fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (fd < 0) continue;
            int fl = fcntl(fd, F_GETFL, 0);
            if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
                close(fd);
                continue;
            }
            bool connected = false;
            if (connect(fd, p->ai_addr, p->ai_addrlen) == 0) {
                connected = true;
            } else if (errno == EINPROGRESS) {
                const auto deadline = Clock::now() + std::chrono::seconds(timeout_sec);
                for (;;) {
                    if (aborted && aborted()) { was_aborted = true; break; }
                    int slice = slice_for(deadline);
                    if (slice == 0) break; // timeout
                    struct pollfd pfd;
                    pfd.fd = fd;
                    pfd.events = POLLOUT;
                    pfd.revents = 0;
                    int pr = poll(&pfd, 1, slice);
                    if (pr < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    if (pr == 0) continue;
                    int soerr = 0;
                    socklen_t sl = sizeof(soerr);
                    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0) connected = true;
                    break;
                }
            }
            if (connected) {
                result = fd;
                break;
            }
            close(fd);
        }
        freeaddrinfo(res);
        if (result < 0) {
            if (was_aborted) err = "aborted";
            else err = "connection to " + u.host + ":" + u.port + " failed";
        }
        return result;
    }

    bool send_all(int fd, const std::string& data, Clock::time_point deadline,
                  const HttpAbortFn& aborted, std::string& err) {
        size_t sent = 0;
        while (sent < data.size()) {
            if (aborted && aborted()) { err = "aborted"; return false; }
            if (Clock::now() >= deadline) { err = "send timeout"; return false; }
            ssize_t n = send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n > 0) {
                sent += (size_t)n;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd pfd;
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                int pr = poll(&pfd, 1, kSliceMs);
                if (pr < 0 && errno != EINTR) { err = "send failed"; return false; }
                continue;
            }
            err = "send failed";
            return false;
        }
        return true;
                  }

                  enum class Recv { Data, Timeout, Closed, Error, Aborted };

                  // Waits for data until `deadline`, polling `aborted` every kSliceMs.
                  Recv recv_wait(int fd, std::string& out, Clock::time_point deadline, const HttpAbortFn& aborted) {
                      char tmp[16384];
                      for (;;) {
                          if (aborted && aborted()) return Recv::Aborted;
                          int slice = slice_for(deadline);
                          if (slice == 0) return Recv::Timeout;
                          struct pollfd pfd;
                          pfd.fd = fd;
                          pfd.events = POLLIN;
                          pfd.revents = 0;
                          int pr = poll(&pfd, 1, slice);
                          if (pr < 0) {
                              if (errno == EINTR) continue;
                              return Recv::Error;
                          }
                          if (pr == 0) continue;
                          ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
                          if (n > 0) {
                              out.append(tmp, (size_t)n);
                              return Recv::Data;
                          }
                          if (n == 0) return Recv::Closed;
                          if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                          return Recv::Error;
                      }
                  }

                  std::string recv_error(Recv r, const char* what) {
                      switch (r) {
                          case Recv::Timeout: return std::string("Timeout waiting for ") + what;
                          case Recv::Closed:  return std::string("Connection closed prematurely (") + what + ")";
                          case Recv::Aborted: return "aborted";
                          default:            return std::string("Connection error (") + what + ")";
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

                  bool has_crlf(const std::string& s) {
                      return s.find_first_of("\r\n") != std::string::npos;
                  }

                  std::string build_request(const std::string& method, const Url& u, const std::string& body,
                                            const HttpHeaderList& extra, const char* accept, bool force_json) {
                      std::string req = method + " " + u.path + " HTTP/1.1\r\n";
                      req += "Host: " + host_header(u) + "\r\n";
                      req += "User-Agent: llama-tui/1.0\r\n";
                      req += std::string("Accept: ") + accept + "\r\n";
                      req += "Connection: close\r\n";
                      if (force_json || !body.empty()) req += "Content-Type: application/json\r\n";
                      for (const auto& h : extra) {
                          if (h.name.empty() || has_crlf(h.name) || has_crlf(h.value)) continue; // never allow header injection
                          req += h.name + ": " + h.value + "\r\n";
                      }
                      req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
                      req += body;
                      return req;
                                            }

                                            struct HeadInfo {
                                                long status = 0;
                                                bool chunked = false;
                                                long content_length = -1;
                                            };

                                            enum class ChunkResult { More, Done, Bad };

                                            // Chunk state machine: decodes chunk-framed data from `raw` into `out`.
                                            // state: 0 = chunk header, 1 = chunk data, 2 = CRLF after the chunk.
                                            // Returns Done when the zero-size terminating chunk was reached, Bad for a
                                            // malformed chunk header, More if more input is needed.
                                            // Important: the CRLF after each chunk must be skipped explicitly,
                                            // otherwise it would be parsed as a size-0 chunk header on the next pass.
                                            ChunkResult chunk_decode(std::string& raw, std::string& out, size_t& chunk_left, int& state) {
                                                while (!raw.empty()) {
                                                    if (state == 0) { // chunk header
                                                        size_t pos = raw.find("\r\n");
                                                        if (pos == std::string::npos) return raw.size() > 65536 ? ChunkResult::Bad : ChunkResult::More;
                                                        std::string szline = raw.substr(0, pos);
                                                        size_t sc = szline.find(';');
                                                        if (sc != std::string::npos) szline.erase(sc);
                                                        szline = trim(szline);
                                                        if (szline.empty() || szline.size() > 16) return ChunkResult::Bad;
                                                        for (char c : szline) {
                                                            if (!std::isxdigit((unsigned char)c)) return ChunkResult::Bad;
                                                        }
                                                        size_t sz = (size_t)std::strtoull(szline.c_str(), nullptr, 16);
                                                        raw.erase(0, pos + 2);
                                                        if (sz == 0) return ChunkResult::Done;
                                                        chunk_left = sz;
                                                        state = 1;
                                                    } else if (state == 1) { // chunk data
                                                        size_t n = std::min(chunk_left, raw.size());
                                                        out.append(raw, 0, n);
                                                        raw.erase(0, n);
                                                        chunk_left -= n;
                                                        if (chunk_left == 0) state = 2;
                                                    } else { // CRLF after the chunk
                                                        if (raw.size() < 2) return ChunkResult::More;
                                                        if (raw[0] != '\r' || raw[1] != '\n') return ChunkResult::Bad;
                                                        raw.erase(0, 2);
                                                        state = 0;
                                                    }
                                                }
                                                return ChunkResult::More;
                                            }

                                            // Reads until end of headers ("\r\n\r\n"); remaining bytes stay in buf.
                                            // Interim 1xx responses are skipped.
                                            bool read_headers(int fd, HeadInfo& hi, std::string& buf, Clock::time_point deadline,
                                                              const HttpAbortFn& aborted, std::string& err) {
                                                for (;;) {
                                                    size_t pos = buf.find("\r\n\r\n");
                                                    if (pos != std::string::npos) {
                                                        std::string head = buf.substr(0, pos);
                                                        buf.erase(0, pos + 4);
                                                        hi = HeadInfo();
                                                        size_t sp1 = head.find(' ');
                                                        if (sp1 == std::string::npos) {
                                                            err = "Invalid status line";
                                                            return false;
                                                        }
                                                        hi.status = std::strtol(head.substr(sp1 + 1, 3).c_str(), nullptr, 10);
                                                        if (hi.status < 100 || hi.status > 599) {
                                                            err = "Invalid status line";
                                                            return false;
                                                        }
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
                                                                    char* endp = nullptr;
                                                                    long long v = std::strtoll(value.c_str(), &endp, 10);
                                                                    if (endp != value.c_str() && v >= 0) hi.content_length = (long)v;
                                                                }
                                                            }
                                                            start = e + 1;
                                                        }
                                                        if (hi.status >= 100 && hi.status < 200 && hi.status != 101) continue; // interim: wait for the real one
                                                        return true;
                                                    }
                                                    if (buf.size() > kMaxHeaderBytes) {
                                                        err = "Headers too large";
                                                        return false;
                                                    }
                                                    Recv r = recv_wait(fd, buf, deadline, aborted);
                                                    if (r != Recv::Data) {
                                                        err = (r == Recv::Closed) ? "Connection closed (during headers)" : recv_error(r, "headers");
                                                        return false;
                                                    }
                                                }
                                                              }

                                                              // Reads the response body (chunked / Content-Length / until close) into `body`.
                                                              // `buf` holds leftover bytes from the header phase. idle_sec is the maximum
                                                              // time to wait for more data.
                                                              bool read_body(int fd, const HeadInfo& hi, bool no_body, std::string& buf, std::string& body,
                                                                             long idle_sec, const HttpAbortFn& aborted, std::string& err, size_t max_bytes) {
                                                                  if (no_body) return true;
                                                                  auto idle = [&] { return Clock::now() + std::chrono::seconds(idle_sec); };

                                                                  if (hi.chunked) {
                                                                      size_t chunk_left = 0;
                                                                      int cstate = 0;
                                                                      for (;;) {
                                                                          ChunkResult cr = chunk_decode(buf, body, chunk_left, cstate);
                                                                          if (cr == ChunkResult::Done) return true;
                                                                          if (cr == ChunkResult::Bad) {
                                                                              err = "Invalid chunked encoding";
                                                                              return false;
                                                                          }
                                                                          if (body.size() > max_bytes) {
                                                                              err = "Response too large";
                                                                              return false;
                                                                          }
                                                                          Recv r = recv_wait(fd, buf, idle(), aborted);
                                                                          if (r != Recv::Data) {
                                                                              err = recv_error(r, "chunked body");
                                                                              return false;
                                                                          }
                                                                      }
                                                                  }

                                                                  // Non-chunked: the rest of buf (from the header phase) belongs to the body.
                                                                  // Important: adopt it even if the connection is already closed.
                                                                  body += buf;
                                                                  buf.clear();
                                                                  if (hi.content_length >= 0) {
                                                                      const size_t want = (size_t)hi.content_length;
                                                                      if (want > max_bytes) {
                                                                          err = "Response too large";
                                                                          return false;
                                                                      }
                                                                      while (body.size() < want) {
                                                                          Recv r = recv_wait(fd, buf, idle(), aborted);
                                                                          if (r != Recv::Data) {
                                                                              err = recv_error(r, "body");
                                                                              return false;
                                                                          }
                                                                          body += buf;
                                                                          buf.clear();
                                                                      }
                                                                      if (body.size() > want) body.resize(want);
                                                                      return true;
                                                                  }
                                                                  // no length given: read until the server closes the connection
                                                                  for (;;) {
                                                                      if (body.size() > max_bytes) {
                                                                          err = "Response too large";
                                                                          return false;
                                                                      }
                                                                      Recv r = recv_wait(fd, buf, idle(), aborted);
                                                                      if (r == Recv::Closed) return true;
                                                                      if (r != Recv::Data) {
                                                                          err = recv_error(r, "body");
                                                                          return false;
                                                                      }
                                                                      body += buf;
                                                                      buf.clear();
                                                                  }
                                                                             }

} // namespace

HttpResult http_request(const std::string& url, const std::string& method,
                        const std::string& body,
                        const HttpHeaderList& extra_headers,
                        long timeout_sec,
                        const HttpAbortFn& aborted,
                        size_t max_body_bytes) {
    HttpResult res;
    Url u;
    if (!parse_url(url, u)) {
        res.error = "Invalid URL (only http:// is supported): " + url;
        return res;
    }
    int fd = tcp_connect(u, timeout_sec, aborted, res.error);
    if (fd < 0) return res;
    Fd guard(fd);
    auto idle = [&] { return Clock::now() + std::chrono::seconds(timeout_sec); };

    std::string req = build_request(method, u, body, extra_headers, "*/*", false);
    if (!send_all(fd, req, idle(), aborted, res.error)) return res;

    HeadInfo hi;
    std::string buf;
    if (!read_headers(fd, hi, buf, idle(), aborted, res.error)) return res;
    res.status = hi.status;

    bool no_body = (method == "HEAD") || hi.status == 204 || hi.status == 304;
    size_t cap = (max_body_bytes > 0) ? max_body_bytes : kMaxBodyBytes;
    read_body(fd, hi, no_body, buf, res.body, timeout_sec, aborted, res.error, cap);
    return res;
                        }

                        bool http_sse(const std::string& url, const std::string& body,
                                      const HttpHeaderList& extra_headers,
                                      const HttpAbortFn& aborted,
                                      const std::function<void(const std::string&)>& on_event,
                                      std::string& err, long& status) {
                            status = 0;
                            err.clear();
                            Url u;
                            if (!parse_url(url, u)) {
                                err = "Invalid URL (only http:// is supported): " + url;
                                return false;
                            }
                            int fd = tcp_connect(u, g_connect_timeout_sec, aborted, err);
                            if (fd < 0) return false;
                            Fd guard(fd);

                            // One overall deadline for headers + stream. Waiting for headers must be
                            // allowed to take long: the server may not answer until the prompt has
                            // been processed.
                            const auto deadline = Clock::now() + std::chrono::seconds(g_sse_deadline_sec);

                            std::string req = build_request("POST", u, body, extra_headers, "text/event-stream", true);
                            if (!send_all(fd, req, deadline, aborted, err)) return false;

                            HeadInfo hi;
                            std::string buf;
                            if (!read_headers(fd, hi, buf, deadline, aborted, err)) return false;
                            status = hi.status;

                            if (hi.status < 200 || hi.status >= 300) {
                                // Error response: read the (usually small) body best-effort, including
                                // what already arrived together with the headers. Short idle timeout.
                                std::string eb, ignored;
                                read_body(fd, hi, false, buf, eb, 2, aborted, ignored, 64 * 1024);
                                if (eb.size() > 2000) eb.resize(2000);
                                err = "HTTP " + std::to_string(hi.status) + (eb.empty() ? "" : ": " + eb);
                                return false;
                            }

                            // A single SSE line (the unterminated tail of `dec`) is
                            // capped: without a limit, a server that never sends a
                            // newline would grow `dec` until the 30-minute stream
                            // deadline, and every read would rescan the whole buffer
                            // (quadratic time). 16 MB is far beyond any real event.
                            constexpr size_t kMaxSseLine = 16u * 1024 * 1024;

                            std::string dec;        // decoded bytes (after chunk decoding)
                            size_t chunk_left = 0;
                            int cstate = 0;         // chunk_decode state (0=header, 1=data, 2=CRLF)
                            bool done = false;      // "[DONE]" seen
                            bool chunk_end = false; // terminating chunk seen
                            bool bad_chunk = false;
                            bool got_data = false;  // at least one "data:" line seen
                            bool line_overflow = false; // a line exceeded kMaxSseLine
                            // How far into `dec` has already been scanned without a
                            // '\n'. The unterminated tail never changes except by
                            // appending, so the next scan resumes here instead of
                            // rescanning the whole buffer from the start.
                            size_t scanned = 0;

                            // Hands complete "data:" lines in `dec` to on_event. With final_flush an
                            // unterminated last line is processed as well.
                            auto parse_lines = [&](bool final_flush) {
                                if (final_flush && !dec.empty() && dec.back() != '\n') dec += '\n';
                                size_t start = 0;
                                while (!done) {
                                    size_t e = dec.find('\n', scanned);
                                    if (e == std::string::npos) {
                                        scanned = dec.size(); // remember: nothing left to scan
                                        break;
                                    }
                                    if (e - start > kMaxSseLine) {
                                        line_overflow = true;
                                        break;
                                    }
                                    std::string line = dec.substr(start, e - start);
                                    start = e + 1;
                                    scanned = start;
                                    if (!line.empty() && line.back() == '\r') line.pop_back();
                                    if (line.compare(0, 5, "data:") != 0) continue;
                                    got_data = true;
                                    std::string payload = line.substr(5);
                                    if (!payload.empty() && payload[0] == ' ') payload.erase(0, 1);
                                    if (payload == "[DONE]") {
                                        done = true;
                                        break;
                                    }
                                    on_event(payload);
                                }
                                dec.erase(0, start);
                                scanned = (scanned >= start) ? scanned - start : 0;
                            };

                            // chunk-decode buf (incl. leftovers from the header phase), then parse lines
                            auto pump = [&]() {
                                if (hi.chunked) {
                                    ChunkResult cr = chunk_decode(buf, dec, chunk_left, cstate);
                                    if (cr == ChunkResult::Bad) bad_chunk = true;
                                    if (cr == ChunkResult::Done) {
                                        chunk_end = true;
                                        buf.clear();
                                    }
                                } else if (!buf.empty()) {
                                    dec += buf;
                                    buf.clear();
                                }
                                parse_lines(chunk_end);
                            };

                            for (;;) {
                                pump(); // process available data first (incl. leftovers from the header phase)
                                if (bad_chunk) {
                                    err = "Invalid chunked encoding";
                                    return false;
                                }
                                if (line_overflow) {
                                    err = "SSE line too large";
                                    return false;
                                }
                                if (done) return true;
                                if (dec.size() > kMaxSseLine) {
                                    err = "SSE line too large";
                                    return false;
                                }
                                if (chunk_end) {
                                    if (!got_data) {
                                        err = "Empty response (no SSE data)";
                                        return false;
                                    }
                                    return true;
                                }
                                Recv r = recv_wait(fd, buf, deadline, aborted);
                                if (r == Recv::Data) continue;
                                if (r == Recv::Closed && !hi.chunked) {
                                    // close-delimited response: an orderly close is the end of the stream
                                    pump();
                                    parse_lines(true);
                                    if (line_overflow) {
                                        err = "SSE line too large";
                                        return false;
                                    }
                                    if (done || got_data) return true;
                                    err = "Empty response (no SSE data)";
                                    return false;
                                }
                                err = (r == Recv::Timeout) ? "Stream timeout" : recv_error(r, "stream");
                                return false;
                            }
                                      }
