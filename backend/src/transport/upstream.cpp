#include "matrixrouter/transport/upstream.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <openssl/err.h>
#include <openssl/ssl.h>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

#if defined(_WIN32)
using socket_t = SOCKET;
const socket_t kInvalidSocket = INVALID_SOCKET;
void closeSocketFd(socket_t fd) {
  if (fd != kInvalidSocket) closesocket(fd);
}
void shutdownSocketFd(socket_t fd) {
  if (fd != kInvalidSocket) shutdown(fd, SD_BOTH);
}
#else
using socket_t = int;
const socket_t kInvalidSocket = -1;
void closeSocketFd(socket_t fd) {
  if (fd >= 0) ::close(fd);
}
void shutdownSocketFd(socket_t fd) {
  if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
}
#endif

void ensureWinsock() {
#if defined(_WIN32)
  static std::once_flag flag;
  std::call_once(flag, []() {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
  });
#endif
}

int64_t monotonicMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string lowerCopy(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string trimCopy(const std::string& s) { return trim(s); }

bool isIpLiteral(const std::string& host) {
  in_addr addr4{};
  in6_addr addr6{};
  return inet_pton(AF_INET, host.c_str(), &addr4) == 1 ||
         inet_pton(AF_INET6, host.c_str(), &addr6) == 1;
}

struct SslInit {
  SslInit() { OPENSSL_init_ssl(0, nullptr); }
};

} // namespace

bool parseHttpUrl(const std::string& url, std::string& scheme, std::string& host, int& port,
                  std::string& path, std::string& error) {
  size_t sep = url.find("://");
  if (sep == std::string::npos || sep == 0) {
    error = "invalid URL: missing scheme";
    return false;
  }
  scheme = lowerCopy(url.substr(0, sep));
  bool isTls = false;
  int defaultPort = 80;
  if (scheme == "http") {
    defaultPort = 80;
  } else if (scheme == "https") {
    isTls = true;
    defaultPort = 443;
  } else if (scheme == "ws") {
    defaultPort = 80;
  } else if (scheme == "wss") {
    isTls = true;
    defaultPort = 443;
  } else {
    error = "unsupported URL scheme: " + scheme;
    return false;
  }
  (void)isTls;
  size_t pos = sep + 3;
  size_t slash = url.find('/', pos);
  std::string authority = slash == std::string::npos ? url.substr(pos) : url.substr(pos, slash - pos);
  path = slash == std::string::npos ? "/" : url.substr(slash);
  if (authority.empty()) {
    error = "invalid URL: missing host";
    return false;
  }
  if (authority.find('@') != std::string::npos) {
    error = "invalid URL: userinfo is not supported";
    return false;
  }
  host.clear();
  std::string portStr;
  if (authority.front() == '[') {
    size_t close = authority.find(']');
    if (close == std::string::npos) {
      error = "invalid URL: malformed IPv6 host";
      return false;
    }
    host = authority.substr(1, close - 1);
    if (close + 1 < authority.size()) {
      if (authority[close + 1] != ':') {
        error = "invalid URL: malformed authority";
        return false;
      }
      portStr = authority.substr(close + 2);
    }
  } else {
    size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
      host = authority.substr(0, colon);
      portStr = authority.substr(colon + 1);
    } else {
      host = authority;
    }
  }
  if (host.empty()) {
    error = "invalid URL: missing host";
    return false;
  }
  if (portStr.empty()) {
    port = defaultPort;
  } else {
    try {
      size_t idx = 0;
      int p = std::stoi(portStr, &idx);
      if (idx != portStr.size() || p < 1 || p > 65535) {
        error = "invalid URL: invalid port";
        return false;
      }
      port = p;
    } catch (...) {
      error = "invalid URL: invalid port";
      return false;
    }
  }
  if (path.empty()) path = "/";
  return true;
}

std::string urlHostHeader(const std::string& host, int port, const std::string& scheme) {
  bool defaultPort = (scheme == "http" || scheme == "ws") ? port == 80
                                                          : (port == 443);
  bool ipv6 = host.find(':') != std::string::npos;
  std::string h = ipv6 ? "[" + host + "]" : host;
  if (!defaultPort) h += ":" + std::to_string(port);
  return h;
}

struct UpstreamConnection::Impl {
  TransportOptions options;
  std::atomic<bool> cancelled{false};
  std::mutex fdMutex;
  socket_t fd = kInvalidSocket;
  SSL_CTX* ctx = nullptr;
  SSL* ssl = nullptr;
  bool tls = false;
  bool connected = false;

  std::string scheme;
  std::string host;
  std::string path;
  int port = 0;
  int statusCode = 0;
  std::map<std::string, std::string> responseHeaders;

  // Raw unread bytes (after headers or websocket frames).
  std::string rawBuf;
  size_t rawPos = 0;

  enum class BodyMode { None, ContentLength, Chunked, UntilClose };
  BodyMode bodyMode = BodyMode::None;
  int64_t contentRemaining = 0;
  enum class ChunkState { SizeLine, Data, DataCrlf, Trailers, Done };
  ChunkState chunkState = ChunkState::SizeLine;
  int64_t chunkRemaining = 0;

  // WebSocket fragmented message assembly.
  std::string wsFragments;
  bool wsFragmentText = true;
  bool wsFragmentsActive = false;
  bool wsClosed = false;

  explicit Impl(TransportOptions opts) : options(std::move(opts)) {
    static SslInit init;
    ensureWinsock();
  }

  ~Impl() { cleanup(); }

  void cleanup() {
    if (ssl) {
      SSL_free(ssl);
      ssl = nullptr;
    }
    if (ctx) {
      SSL_CTX_free(ctx);
      ctx = nullptr;
    }
    socket_t fdCopy = kInvalidSocket;
    {
      std::lock_guard<std::mutex> lock(fdMutex);
      fdCopy = fd;
      fd = kInvalidSocket;
    }
    closeSocketFd(fdCopy);
    connected = false;
  }

  void cancel() {
    cancelled.store(true);
    std::lock_guard<std::mutex> lock(fdMutex);
    shutdownSocketFd(fd);
  }

  size_t availableRaw() const { return rawBuf.size() - rawPos; }

  void compactRaw() {
    if (rawPos == 0) return;
    if (rawPos >= rawBuf.size()) {
      rawBuf.clear();
      rawPos = 0;
    } else if (rawPos > 8192) {
      rawBuf.erase(0, rawPos);
      rawPos = 0;
    }
  }

  void consumeRaw(size_t n, std::string* dst = nullptr) {
    size_t take = std::min(n, availableRaw());
    if (dst) dst->append(rawBuf, rawPos, take);
    rawPos += take;
    compactRaw();
  }

  int waitFd(bool forWrite, int64_t deadline) {
    while (true) {
      if (cancelled.load()) return -2;
      int64_t remaining = deadline - monotonicMs();
      if (remaining <= 0) return 0;
      int slice = static_cast<int>(std::min<int64_t>(remaining, 200));
      fd_set set;
      FD_ZERO(&set);
      FD_SET(fd, &set);
      timeval tv;
      tv.tv_sec = slice / 1000;
      tv.tv_usec = (slice % 1000) * 1000;
      int rc = select(static_cast<int>(fd) + 1, forWrite ? nullptr : &set, forWrite ? &set : nullptr,
                      nullptr, &tv);
      if (rc > 0) return 1;
      if (rc == 0) continue;
#if defined(_WIN32)
      int err = WSAGetLastError();
      if (err == WSAEINTR) continue;
#else
      if (errno == EINTR) continue;
#endif
      return -1;
    }
  }

  bool socketWriteAll(const char* data, size_t len, int timeoutMs, std::string& err) {
    size_t offset = 0;
    int effTimeout = timeoutMs > 0 ? timeoutMs : options.idleTimeoutMs;
    int64_t deadline = monotonicMs() + effTimeout;
    while (offset < len) {
      if (cancelled.load()) {
        err = "cancelled";
        return false;
      }
      int w = waitFd(true, deadline);
      if (w == 0) {
        err = "socket write timeout";
        return false;
      }
      if (w < 0) {
        err = cancelled.load() ? "cancelled" : "socket select failed";
        return false;
      }
      int n = 0;
      if (ssl) {
        n = SSL_write(ssl, data + offset, static_cast<int>(std::min<size_t>(len - offset, 1 << 20)));
        if (n <= 0) {
          int sslErr = SSL_get_error(ssl, n);
          if (sslErr == SSL_ERROR_WANT_READ || sslErr == SSL_ERROR_WANT_WRITE) continue;
          err = cancelled.load() ? "cancelled" : "TLS write failed";
          return false;
        }
      } else {
        n = static_cast<int>(send(fd, data + offset, static_cast<int>(std::min<size_t>(len - offset, 1 << 20)), 0));
        if (n <= 0) {
#if defined(_WIN32)
          int e = WSAGetLastError();
          if (e == WSAEWOULDBLOCK) continue;
#else
          int e = errno;
          if (e == EAGAIN || e == EWOULDBLOCK) continue;
          if (e == EINTR) continue;
#endif
          err = cancelled.load() ? "cancelled" : "socket write failed";
          return false;
        }
      }
      offset += static_cast<size_t>(n);
    }
    return true;
  }

  bool connectTcp(int timeoutMs, std::string& category, std::string& err) {
    category.clear();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    std::string portStr = std::to_string(port);
    int gai = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res);
    if (gai != 0 || !res) {
      category = "connect";
      err = "DNS resolution failed";
      return false;
    }
    int64_t deadline = monotonicMs() + (timeoutMs > 0 ? timeoutMs : options.connectTimeoutMs);
    std::string lastErr = "connect failed";
    for (addrinfo* ai = res; ai; ai = ai->ai_next) {
      socket_t s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
      if (s == kInvalidSocket) {
        lastErr = "socket creation failed";
        continue;
      }
#if defined(_WIN32)
      u_long nonBlocking = 1;
      ioctlsocket(s, FIONBIO, &nonBlocking);
#else
      int flags = fcntl(s, F_GETFL, 0);
      fcntl(s, F_SETFL, flags | O_NONBLOCK);
#endif
      int rc = connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
      bool ok = false;
      if (rc == 0) {
        ok = true;
      } else {
#if defined(_WIN32)
        int e = WSAGetLastError();
        bool inProgress = (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEINVAL);
#else
        int e = errno;
        bool inProgress = (e == EINPROGRESS);
#endif
        if (inProgress) {
          int64_t rem = deadline - monotonicMs();
          if (rem > 0) {
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(s, &wfds);
            timeval tv;
            tv.tv_sec = static_cast<long>(rem / 1000);
            tv.tv_usec = static_cast<long>((rem % 1000) * 1000);
            int sel = select(static_cast<int>(s) + 1, nullptr, &wfds, nullptr, &tv);
            if (sel > 0) {
              int soErr = 0;
#if defined(_WIN32)
              int len = sizeof(soErr);
#else
              socklen_t len = sizeof(soErr);
#endif
              getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &len);
              if (soErr == 0) ok = true;
              else lastErr = "connect error";
            } else if (sel == 0) {
              lastErr = "connect timeout";
            }
          } else {
            lastErr = "connect timeout";
          }
        } else {
          lastErr = "connect failed";
        }
      }
      if (!ok) {
        closeSocketFd(s);
        continue;
      }
#if defined(_WIN32)
      u_long blocking = 0;
      ioctlsocket(s, FIONBIO, &blocking);
#else
      flags = fcntl(s, F_GETFL, 0);
      fcntl(s, F_SETFL, flags & ~O_NONBLOCK);
#endif
      int yes = 1;
      setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&yes), sizeof(yes));
      {
        std::lock_guard<std::mutex> lock(fdMutex);
        fd = s;
      }
      freeaddrinfo(res);
      return true;
    }
    freeaddrinfo(res);
    category = "connect";
    err = lastErr;
    return false;
  }

  bool connectTls(std::string& category, std::string& err) {
    ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) {
      category = "tls";
      err = "TLS context init failed";
      return false;
    }
    if (options.insecureSkipTlsVerify) {
      SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
    } else {
      SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
      if (!options.caBundlePath.empty()) {
        if (SSL_CTX_load_verify_locations(ctx, options.caBundlePath.c_str(), nullptr) != 1) {
          category = "tls";
          err = "failed to load CA bundle";
          return false;
        }
      } else {
        SSL_CTX_set_default_verify_paths(ctx);
      }
    }
    ssl = SSL_new(ctx);
    if (!ssl) {
      category = "tls";
      err = "TLS init failed";
      return false;
    }
    SSL_set_fd(ssl, static_cast<int>(fd));
    if (!isIpLiteral(host)) {
      SSL_set_tlsext_host_name(ssl, host.c_str());
    }
    if (!options.insecureSkipTlsVerify) {
      SSL_set1_host(ssl, host.c_str());
    }
    SSL_set_connect_state(ssl);
    tls = true;
    int64_t deadline = monotonicMs() + options.connectTimeoutMs;
    while (true) {
      if (cancelled.load()) {
        category = "cancelled";
        err = "cancelled";
        return false;
      }
      int rc = SSL_connect(ssl);
      if (rc == 1) return true;
      int sslErr = SSL_get_error(ssl, rc);
      if (sslErr == SSL_ERROR_WANT_READ || sslErr == SSL_ERROR_WANT_WRITE) {
        int w = waitFd(sslErr == SSL_ERROR_WANT_WRITE, deadline);
        if (w == 0) {
          category = "timeout";
          err = "TLS handshake timeout";
          return false;
        }
        if (w == -2) {
          category = "cancelled";
          err = "cancelled";
          return false;
        }
        if (w < 0) {
          category = "tls";
          err = "TLS handshake select failed";
          return false;
        }
        continue;
      }
      category = "tls";
      err = "TLS handshake failed";
      return false;
    }
  }

  // Reads HTTP response headers from the socket; puts any trailing bytes into rawBuf.
  bool readResponseHead(int timeoutMs, std::string& category, std::string& err) {
    std::string head;
    head.reserve(4096);
    int64_t deadline = monotonicMs() + (timeoutMs > 0 ? timeoutMs : options.idleTimeoutMs);
    size_t headerEnd = std::string::npos;
    while (headerEnd == std::string::npos) {
      if (head.size() > options.maxHeaderBytes) {
        category = "invalid_response";
        err = "response headers too large";
        return false;
      }
      int64_t rem64 = deadline - monotonicMs();
      if (rem64 <= 0) {
        category = "timeout";
        err = "timed out waiting for response headers";
        return false;
      }
      char tmp[4096];
      std::string readErr;
      size_t got = 0;
      int r = readSomeCount(tmp, sizeof(tmp), static_cast<int>(rem64), got, readErr);
      if (r != 1) {
        if (r == 0) {
          category = "network";
          err = "connection closed before response headers";
        } else if (r == -1) {
          category = "timeout";
          err = "timed out waiting for response headers";
        } else if (r == -2) {
          category = "cancelled";
          err = "cancelled";
        } else {
          category = "network";
          err = readErr.empty() ? "read failed" : readErr;
        }
        return false;
      }
      head.append(tmp, got);
      headerEnd = head.find("\r\n\r\n");
    }
    std::string headerPart = head.substr(0, headerEnd);
    std::string leftover = head.substr(headerEnd + 4);
    rawBuf.clear();
    rawPos = 0;
    rawBuf = leftover;

    // Parse status line and headers.
    size_t lineEnd = headerPart.find("\r\n");
    std::string statusLine = lineEnd == std::string::npos ? headerPart : headerPart.substr(0, lineEnd);
    if (!startsWith(statusLine, "HTTP/")) {
      category = "invalid_response";
      err = "malformed HTTP status line";
      return false;
    }
    size_t sp1 = statusLine.find(' ');
    if (sp1 == std::string::npos) {
      category = "invalid_response";
      err = "malformed HTTP status line";
      return false;
    }
    try {
      statusCode = std::stoi(statusLine.substr(sp1 + 1));
    } catch (...) {
      category = "invalid_response";
      err = "malformed HTTP status code";
      return false;
    }
    responseHeaders.clear();
    size_t pos = lineEnd == std::string::npos ? headerPart.size() : lineEnd + 2;
    while (pos < headerPart.size()) {
      size_t next = headerPart.find("\r\n", pos);
      std::string line = next == std::string::npos ? headerPart.substr(pos)
                                                   : headerPart.substr(pos, next - pos);
      size_t colon = line.find(':');
      if (colon != std::string::npos) {
        std::string key = lowerCopy(trimCopy(line.substr(0, colon)));
        std::string val = trimCopy(line.substr(colon + 1));
        if (!key.empty()) {
          auto it = responseHeaders.find(key);
          if (it != responseHeaders.end()) it->second += ", " + val;
          else responseHeaders[key] = val;
        }
      }
      if (next == std::string::npos) break;
      pos = next + 2;
    }
    return true;
  }

  // Length-returning socket read used by header/WebSocket framing reads.
  int readSomeCount(char* dst, size_t cap, int timeoutMs, size_t& got, std::string& err) {
    got = 0;
    if (cancelled.load()) return -2;
    if (cap == 0) return 1;
    int effTimeout = timeoutMs > 0 ? timeoutMs : options.idleTimeoutMs;
    int64_t deadline = monotonicMs() + effTimeout;
    while (true) {
      if (cancelled.load()) return -2;
      if (ssl && SSL_pending(ssl) > 0) {
        int n = SSL_read(ssl, dst, static_cast<int>(std::min<size_t>(cap, 1 << 20)));
        if (n > 0) {
          got = static_cast<size_t>(n);
          return 1;
        }
        int sslErr = SSL_get_error(ssl, n);
        if (sslErr == SSL_ERROR_ZERO_RETURN) return 0;
        if (sslErr != SSL_ERROR_WANT_READ && sslErr != SSL_ERROR_WANT_WRITE) {
          if (cancelled.load()) return -2;
          err = "TLS read failed";
          return -3;
        }
      }
      int w = waitFd(false, deadline);
      if (w == 0) return -1;
      if (w == -2) return -2;
      if (w < 0) {
        if (cancelled.load()) return -2;
        err = "socket select failed";
        return -3;
      }
      if (ssl) {
        int n = SSL_read(ssl, dst, static_cast<int>(std::min<size_t>(cap, 1 << 20)));
        if (n > 0) {
          got = static_cast<size_t>(n);
          return 1;
        }
        int sslErr = SSL_get_error(ssl, n);
        if (sslErr == SSL_ERROR_ZERO_RETURN) return 0;
        if (sslErr == SSL_ERROR_WANT_READ || sslErr == SSL_ERROR_WANT_WRITE) continue;
        if (cancelled.load()) return -2;
        err = "TLS read failed";
        return -3;
      }
      int n = static_cast<int>(recv(fd, dst, static_cast<int>(cap), 0));
      if (n > 0) {
        got = static_cast<size_t>(n);
        return 1;
      }
      if (n == 0) return 0;
#if defined(_WIN32)
      int e = WSAGetLastError();
      if (e == WSAEWOULDBLOCK || e == WSAETIMEDOUT) return -1;
#else
      int e = errno;
      if (e == EAGAIN || e == EWOULDBLOCK) return -1;
      if (e == EINTR) continue;
#endif
      if (cancelled.load()) return -2;
      err = "socket read failed";
      return -3;
    }
  }

  // Appends more raw bytes from the socket into rawBuf. Returns 1 data added,
  // 0 eof, -1 timeout, -2 cancelled, -3 error.
  int fillRaw(int timeoutMs, std::string& err) {
    if (availableRaw() > 0 && rawPos > 0) compactRaw();
    char tmp[16384];
    size_t got = 0;
    int r = readSomeCount(tmp, sizeof(tmp), timeoutMs, got, err);
    if (r == 1) {
      if (rawPos > 0) {
        rawBuf.erase(0, rawPos);
        rawPos = 0;
      }
      rawBuf.append(tmp, got);
    }
    return r;
  }

  bool sendHeadersAndBody(const std::string& method, const std::string& pathPart,
                          const std::map<std::string, std::string>& headers,
                          const std::string& body, int timeoutMs, bool& sentBody,
                          std::string& err) {
    std::string head;
    head.reserve(512);
    head += method + " " + pathPart + " HTTP/1.1\r\n";
    head += "Host: " + urlHostHeader(host, port, scheme) + "\r\n";
    head += "Connection: close\r\n";
    bool hasUserAgent = false;
    for (const auto& kv : headers) {
      std::string lk = lowerCopy(kv.first);
      if (lk == "host" || lk == "connection" || lk == "content-length" ||
          lk == "transfer-encoding") {
        continue;
      }
      if (lk == "user-agent") hasUserAgent = true;
      head += kv.first + ": " + kv.second + "\r\n";
    }
    if (!hasUserAgent) head += "User-Agent: matrixrouter/0.1\r\n";
    bool bodyMethod = (method == "POST" || method == "PUT" || method == "PATCH");
    if (!body.empty() || bodyMethod) {
      head += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    head += "\r\n";
    if (!socketWriteAll(head.data(), head.size(), timeoutMs, err)) return false;
    if (!body.empty()) {
      sentBody = true;
      if (!socketWriteAll(body.data(), body.size(), timeoutMs, err)) return false;
    }
    return true;
  }

  // Decoded body reading -----------------------------------------------------

  int ensureRaw(int timeoutMs, std::string& err) {
    if (availableRaw() > 0) return 1;
    return fillRaw(timeoutMs, err);
  }

  bool readChunkedLine(int timeoutMs, std::string& line, std::string& err, int& status) {
    status = 1;
    while (true) {
      size_t pos = std::string::npos;
      for (size_t i = rawPos; i + 1 < rawBuf.size(); ++i) {
        if (rawBuf[i] == '\r' && rawBuf[i + 1] == '\n') {
          pos = i;
          break;
        }
      }
      if (pos != std::string::npos) {
        size_t len = pos - rawPos;
        line.assign(rawBuf, rawPos, len);
        rawPos = pos + 2;
        compactRaw();
        return true;
      }
      if (availableRaw() > 1024) {
        err = "chunk size line too long";
        status = -3;
        return false;
      }
      int r = ensureRaw(timeoutMs, err);
      if (r != 1) {
        status = r;
        return false;
      }
    }
  }

  ReadResult decodeBody(std::string& out, size_t maxBytes, int timeoutMs, std::string& err) {
    out.clear();
    err.clear();
    if (maxBytes == 0) maxBytes = 1;
    if (bodyMode == BodyMode::None) return ReadResult::Eof;
    if (bodyMode == BodyMode::ContentLength) {
      if (contentRemaining <= 0) return ReadResult::Eof;
      while (out.size() < maxBytes && contentRemaining > 0) {
        if (availableRaw() == 0) {
          int r = ensureRaw(timeoutMs, err);
          if (r == 0) {
            err = "upstream connection closed before content-length completed";
            return out.empty() ? ReadResult::Error : ReadResult::Data;
          }
          if (r == -1) return out.empty() ? ReadResult::Timeout : ReadResult::Data;
          if (r == -2) return out.empty() ? ReadResult::Cancelled : ReadResult::Data;
          if (r < 0) return out.empty() ? ReadResult::Error : ReadResult::Data;
        }
        size_t take = std::min<size_t>({availableRaw(), static_cast<size_t>(contentRemaining),
                                        maxBytes - out.size()});
        consumeRaw(take, &out);
        contentRemaining -= static_cast<int64_t>(take);
      }
      if (!out.empty()) return ReadResult::Data;
      return contentRemaining <= 0 ? ReadResult::Eof : ReadResult::Timeout;
    }
    if (bodyMode == BodyMode::UntilClose) {
      while (out.size() < maxBytes) {
        if (availableRaw() == 0) {
          int r = ensureRaw(timeoutMs, err);
          if (r == 0) return out.empty() ? ReadResult::Eof : ReadResult::Data;
          if (r == -1) return out.empty() ? ReadResult::Timeout : ReadResult::Data;
          if (r == -2) return out.empty() ? ReadResult::Cancelled : ReadResult::Data;
          if (r < 0) return out.empty() ? ReadResult::Error : ReadResult::Data;
        }
        size_t take = std::min(availableRaw(), maxBytes - out.size());
        consumeRaw(take, &out);
      }
      return ReadResult::Data;
    }
    // Chunked
    while (out.size() < maxBytes) {
      if (chunkState == ChunkState::SizeLine) {
        std::string line;
        int st = 1;
        if (!readChunkedLine(timeoutMs, line, err, st)) {
          if (st == 0) return out.empty() ? ReadResult::Error : ReadResult::Data;
          if (st == -1) return out.empty() ? ReadResult::Timeout : ReadResult::Data;
          if (st == -2) return out.empty() ? ReadResult::Cancelled : ReadResult::Data;
          return out.empty() ? ReadResult::Error : ReadResult::Data;
        }
        line = trimCopy(line);
        if (line.empty()) continue;
        size_t semi = line.find(';');
        if (semi != std::string::npos) line = trimCopy(line.substr(0, semi));
        if (line.empty()) {
          err = "invalid chunk size";
          return out.empty() ? ReadResult::Error : ReadResult::Data;
        }
        unsigned long long size = 0;
        try {
          size = std::stoull(line, nullptr, 16);
        } catch (...) {
          err = "invalid chunk size";
          return out.empty() ? ReadResult::Error : ReadResult::Data;
        }
        if (size == 0) {
          chunkState = ChunkState::Trailers;
          continue;
        }
        chunkRemaining = static_cast<int64_t>(size);
        chunkState = ChunkState::Data;
      } else if (chunkState == ChunkState::Trailers) {
        std::string line;
        int st = 1;
        if (!readChunkedLine(timeoutMs, line, err, st)) {
          if (st == 0) {
            chunkState = ChunkState::Done;
            return out.empty() ? ReadResult::Eof : ReadResult::Data;
          }
          if (st == -1) return out.empty() ? ReadResult::Timeout : ReadResult::Data;
          if (st == -2) return out.empty() ? ReadResult::Cancelled : ReadResult::Data;
          return out.empty() ? ReadResult::Error : ReadResult::Data;
        }
        if (line.empty()) {
          chunkState = ChunkState::Done;
        }
        continue;
      } else if (chunkState == ChunkState::Done) {
        return out.empty() ? ReadResult::Eof : ReadResult::Data;
      } else if (chunkState == ChunkState::DataCrlf) {
        while (availableRaw() < 2) {
          int r = ensureRaw(timeoutMs, err);
          if (r == 0) {
            err = "connection closed in chunk terminator";
            return out.empty() ? ReadResult::Error : ReadResult::Data;
          }
          if (r == -1) return out.empty() ? ReadResult::Timeout : ReadResult::Data;
          if (r == -2) return out.empty() ? ReadResult::Cancelled : ReadResult::Data;
          if (r < 0) return out.empty() ? ReadResult::Error : ReadResult::Data;
        }
        if (rawBuf[rawPos] != '\r' || rawBuf[rawPos + 1] != '\n') {
          err = "invalid chunk terminator";
          return out.empty() ? ReadResult::Error : ReadResult::Data;
        }
        rawPos += 2;
        compactRaw();
        chunkState = ChunkState::SizeLine;
      } else if (chunkState == ChunkState::Data) {
        if (chunkRemaining <= 0) {
          chunkState = ChunkState::DataCrlf;
          continue;
        }
        if (availableRaw() == 0) {
          int r = ensureRaw(timeoutMs, err);
          if (r == 0) {
            err = "connection closed mid-chunk";
            return out.empty() ? ReadResult::Error : ReadResult::Data;
          }
          if (r == -1) return out.empty() ? ReadResult::Timeout : ReadResult::Data;
          if (r == -2) return out.empty() ? ReadResult::Cancelled : ReadResult::Data;
          if (r < 0) return out.empty() ? ReadResult::Error : ReadResult::Data;
        }
        size_t take = std::min<size_t>({availableRaw(), static_cast<size_t>(chunkRemaining),
                                        maxBytes - out.size()});
        consumeRaw(take, &out);
        chunkRemaining -= static_cast<int64_t>(take);
        if (chunkRemaining == 0) chunkState = ChunkState::DataCrlf;
      }
    }
    return ReadResult::Data;
  }

  // WebSocket helpers --------------------------------------------------------

  bool readExactFromRaw(size_t n, int timeoutMs, std::string& out, std::string& err, int& status) {
    status = 1;
    out.clear();
    while (out.size() < n) {
      if (availableRaw() == 0) {
        int r = ensureRaw(timeoutMs, err);
        if (r != 1) {
          status = r;
          return false;
        }
      }
      size_t take = std::min(n - out.size(), availableRaw());
      consumeRaw(take, &out);
    }
    return true;
  }

  bool wsReadFrame(std::string& payload, int& opcode, bool& fin, int timeoutMs,
                   std::string& err, int& statusOut) {
    statusOut = 1;
    std::string hdr;
    int st = 1;
    if (!readExactFromRaw(2, timeoutMs, hdr, err, st)) {
      statusOut = st;
      return false;
    }
    unsigned char b0 = static_cast<unsigned char>(hdr[0]);
    unsigned char b1 = static_cast<unsigned char>(hdr[1]);
    fin = (b0 & 0x80) != 0;
    opcode = b0 & 0x0F;
    bool masked = (b1 & 0x80) != 0;
    uint64_t len = b1 & 0x7F;
    if (len == 126) {
      if (!readExactFromRaw(2, timeoutMs, hdr, err, st)) {
        statusOut = st;
        return false;
      }
      len = (static_cast<uint64_t>(static_cast<unsigned char>(hdr[0])) << 8) |
            static_cast<unsigned char>(hdr[1]);
    } else if (len == 127) {
      if (!readExactFromRaw(8, timeoutMs, hdr, err, st)) {
        statusOut = st;
        return false;
      }
      len = 0;
      for (int i = 0; i < 8; ++i) {
        len = (len << 8) | static_cast<unsigned char>(hdr[static_cast<size_t>(i)]);
      }
    }
    if (len > options.maxWebSocketFrameBytes) {
      err = "WebSocket frame exceeds limit";
      statusOut = -3;
      return false;
    }
    std::string maskKey;
    if (masked) {
      if (!readExactFromRaw(4, timeoutMs, maskKey, err, st)) {
        statusOut = st;
        return false;
      }
    }
    payload.clear();
    payload.reserve(static_cast<size_t>(len));
    while (payload.size() < len) {
      if (availableRaw() == 0) {
        int r = ensureRaw(timeoutMs, err);
        if (r != 1) {
          statusOut = r;
          return false;
        }
      }
      size_t take = static_cast<size_t>(std::min<uint64_t>(len - payload.size(), availableRaw()));
      consumeRaw(take, &payload);
    }
    if (masked) {
      for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>(payload[i] ^ maskKey[i % 4]);
      }
    }
    return true;
  }

  // Sends a single masked client WebSocket frame with the given opcode.
  bool sendWsFrameRaw(uint8_t opcode, const std::string& payload, int timeoutMs,
                      std::string& errorMessage) {
    std::string frame;
    frame.reserve(payload.size() + 14);
    frame.push_back(static_cast<char>(0x80 | (opcode & 0x0F)));
    size_t len = payload.size();
    if (len <= 125) {
      frame.push_back(static_cast<char>(0x80 | len));
    } else if (len <= 65535) {
      frame.push_back(static_cast<char>(0x80 | 126));
      frame.push_back(static_cast<char>((len >> 8) & 0xFF));
      frame.push_back(static_cast<char>(len & 0xFF));
    } else {
      frame.push_back(static_cast<char>(0x80 | 127));
      for (int i = 7; i >= 0; --i) {
        frame.push_back(static_cast<char>((static_cast<uint64_t>(len) >> (i * 8)) & 0xFF));
      }
    }
    unsigned char mask[4];
    std::string rnd = randomHex(4);
    for (int i = 0; i < 4; ++i) {
      mask[i] = static_cast<unsigned char>(
          std::stoul(rnd.substr(static_cast<size_t>(i) * 2, 2), nullptr, 16));
      frame.push_back(static_cast<char>(mask[i]));
    }
    for (size_t i = 0; i < payload.size(); ++i) {
      frame.push_back(static_cast<char>(payload[i] ^ static_cast<char>(mask[i % 4])));
    }
    return socketWriteAll(frame.data(), frame.size(),
                          timeoutMs > 0 ? timeoutMs : options.idleTimeoutMs, errorMessage);
  }
};

UpstreamConnection::UpstreamConnection(TransportOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

UpstreamConnection::~UpstreamConnection() = default;

void UpstreamConnection::cancel() { impl_->cancel(); }
bool UpstreamConnection::cancelled() const { return impl_->cancelled.load(); }

int UpstreamConnection::statusCode() const { return impl_->statusCode; }

const std::map<std::string, std::string>& UpstreamConnection::responseHeaders() const {
  return impl_->responseHeaders;
}

std::string UpstreamConnection::responseHeader(const std::string& lowerName) const {
  auto it = impl_->responseHeaders.find(lowerCopy(lowerName));
  return it == impl_->responseHeaders.end() ? std::string() : it->second;
}

bool UpstreamConnection::openHttp(const UpstreamRequest& req, std::string& errorCategory,
                                  std::string& errorMessage, bool& sentAnyBodyBytes,
                                  int responseTimeoutMs) {
  sentAnyBodyBytes = false;
  std::string parseErr;
  if (!parseHttpUrl(req.url, impl_->scheme, impl_->host, impl_->port, impl_->path, parseErr)) {
    errorCategory = "invalid_url";
    errorMessage = parseErr;
    return false;
  }
  impl_->tls = impl_->scheme == "https" || impl_->scheme == "wss";
  if (!impl_->connectTcp(impl_->options.connectTimeoutMs, errorCategory, errorMessage)) {
    return false;
  }
  if (impl_->tls) {
    if (!impl_->connectTls(errorCategory, errorMessage)) return false;
  }
  impl_->connected = true;
  std::string writeErr;
  if (!impl_->sendHeadersAndBody(req.method, impl_->path, req.headers, req.body,
                                 impl_->options.idleTimeoutMs, sentAnyBodyBytes, writeErr)) {
    errorCategory = cancelled() ? "cancelled" : "network";
    errorMessage = writeErr;
    return false;
  }
  if (!impl_->readResponseHead(responseTimeoutMs > 0 ? responseTimeoutMs
                                                     : impl_->options.idleTimeoutMs,
                               errorCategory, errorMessage)) {
    if (impl_->cancelled.load()) errorCategory = "cancelled";
    return false;
  }
  // Determine body framing.
  std::string te = lowerCopy(responseHeader("transfer-encoding"));
  bool noBody = req.method == "HEAD" || impl_->statusCode == 204 || impl_->statusCode == 304 ||
                (impl_->statusCode >= 100 && impl_->statusCode < 200);
  if (noBody) {
    impl_->bodyMode = Impl::BodyMode::ContentLength;
    impl_->contentRemaining = 0;
  } else if (te.find("chunked") != std::string::npos) {
    impl_->bodyMode = Impl::BodyMode::Chunked;
    impl_->chunkState = Impl::ChunkState::SizeLine;
  } else {
    std::string cl = responseHeader("content-length");
    if (!cl.empty()) {
      try {
        long long n = std::stoll(trim(cl));
        if (n < 0) throw std::invalid_argument("negative");
        impl_->bodyMode = Impl::BodyMode::ContentLength;
        impl_->contentRemaining = n;
      } catch (...) {
        errorCategory = "invalid_response";
        errorMessage = "invalid Content-Length header";
        return false;
      }
    } else {
      impl_->bodyMode = Impl::BodyMode::UntilClose;
    }
  }
  return true;
}

ReadResult UpstreamConnection::readBody(std::string& out, size_t maxBytes, int timeoutMs,
                                        std::string& errorMessage) {
  return impl_->decodeBody(out, maxBytes, timeoutMs, errorMessage);
}

ReadResult UpstreamConnection::readAll(std::string& out, size_t maxTotalBytes, int timeoutMs,
                                       std::string& errorMessage) {
  out.clear();
  std::string chunk;
  while (true) {
    size_t remaining = maxTotalBytes > out.size() ? maxTotalBytes - out.size() : 0;
    if (remaining == 0) {
      errorMessage = "upstream response exceeds size limit";
      return ReadResult::Error;
    }
    size_t want = std::min<size_t>(remaining, static_cast<size_t>(impl_->options.maxChunkBytes));
    std::string err;
    ReadResult r = impl_->decodeBody(chunk, want, timeoutMs, err);
    if (r == ReadResult::Data) {
      out += chunk;
      continue;
    }
    if (r == ReadResult::Eof) return ReadResult::Eof;
    errorMessage = err;
    return r;
  }
}

bool UpstreamConnection::upgradeWebSocket(const UpstreamRequest& req, std::string& errorCategory,
                                          std::string& errorMessage, int timeoutMs) {
  std::string parseErr;
  if (!parseHttpUrl(req.url, impl_->scheme, impl_->host, impl_->port, impl_->path, parseErr)) {
    errorCategory = "invalid_url";
    errorMessage = parseErr;
    return false;
  }
  if (impl_->scheme != "ws" && impl_->scheme != "wss") {
    errorCategory = "invalid_url";
    errorMessage = "WebSocket upgrade requires ws:// or wss:// URL";
    return false;
  }
  impl_->tls = impl_->scheme == "wss";
  if (!impl_->connectTcp(impl_->options.connectTimeoutMs, errorCategory, errorMessage)) {
    return false;
  }
  if (impl_->tls) {
    if (!impl_->connectTls(errorCategory, errorMessage)) return false;
  }
  impl_->connected = true;

  std::string key;
  {
    unsigned char raw[16];
    std::string rnd = randomHex(16);
    for (int i = 0; i < 16; ++i) {
      raw[i] = static_cast<unsigned char>(std::stoul(rnd.substr(static_cast<size_t>(i) * 2, 2), nullptr, 16));
    }
    key = base64Encode(raw, sizeof(raw));
  }
  std::string head;
  head += "GET " + impl_->path + " HTTP/1.1\r\n";
  head += "Host: " + urlHostHeader(impl_->host, impl_->port, impl_->scheme) + "\r\n";
  head += "Upgrade: websocket\r\n";
  head += "Connection: Upgrade\r\n";
  head += "Sec-WebSocket-Key: " + key + "\r\n";
  head += "Sec-WebSocket-Version: 13\r\n";
  for (const auto& kv : req.headers) {
    std::string lk = lowerCopy(kv.first);
    if (lk == "host" || lk == "connection" || lk == "upgrade" || lk == "sec-websocket-key" ||
        lk == "sec-websocket-version") {
      continue;
    }
    head += kv.first + ": " + kv.second + "\r\n";
  }
  head += "\r\n";
  std::string err;
  if (!impl_->socketWriteAll(head.data(), head.size(), impl_->options.connectTimeoutMs, err)) {
    errorCategory = cancelled() ? "cancelled" : "network";
    errorMessage = err;
    return false;
  }
  if (!impl_->readResponseHead(timeoutMs > 0 ? timeoutMs : impl_->options.connectTimeoutMs,
                               errorCategory, errorMessage)) {
    return false;
  }
  if (impl_->statusCode != 101) {
    errorCategory = "websocket_handshake";
    errorMessage = "WebSocket upgrade rejected with status " + std::to_string(impl_->statusCode);
    return false;
  }
  std::string accept = responseHeader("sec-websocket-accept");
  std::string expected = sha1Base64(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
  if (!constantTimeEquals(accept, expected)) {
    errorCategory = "websocket_handshake";
    errorMessage = "WebSocket Sec-WebSocket-Accept mismatch";
    return false;
  }
  impl_->bodyMode = Impl::BodyMode::None;
  return true;
}

bool UpstreamConnection::sendWebSocketFrame(const std::string& payload, bool isText,
                                            int timeoutMs, std::string& errorMessage) {
  return impl_->sendWsFrameRaw(isText ? 0x1 : 0x2, payload, timeoutMs, errorMessage);
}

ReadResult UpstreamConnection::readWebSocketFrame(std::string& payload, bool& isText,
                                                  int timeoutMs, std::string& errorMessage) {
  payload.clear();
  isText = true;
  while (true) {
    if (impl_->cancelled.load()) return ReadResult::Cancelled;
    if (impl_->wsClosed) return ReadResult::Eof;
    std::string framePayload;
    int opcode = 0;
    bool fin = true;
    std::string err;
    int st = 1;
    if (!impl_->wsReadFrame(framePayload, opcode, fin, timeoutMs, err, st)) {
      if (impl_->cancelled.load() || st == -2) return ReadResult::Cancelled;
      if (st == -1) return ReadResult::Timeout;
      if (st == 0) return ReadResult::Eof;
      errorMessage = err.empty() ? "WebSocket read failed" : err;
      return ReadResult::Error;
    }
    if (opcode == 0x9) { // ping -> pong
      std::string pongErr;
      impl_->sendWsFrameRaw(0xA, framePayload, timeoutMs, pongErr);
      continue;
    }
    if (opcode == 0xA) continue; // pong
    if (opcode == 0x8) { // close
      impl_->wsClosed = true;
      std::string closeErr;
      impl_->sendWsFrameRaw(0x8, framePayload, 500, closeErr);
      return ReadResult::Eof;
    }
    if (opcode == 0x1 || opcode == 0x2) {
      impl_->wsFragments = framePayload;
      impl_->wsFragmentText = opcode == 0x1;
      impl_->wsFragmentsActive = !fin;
      if (fin) {
        payload = std::move(impl_->wsFragments);
        impl_->wsFragments.clear();
        isText = impl_->wsFragmentText;
        return ReadResult::Data;
      }
      continue;
    }
    if (opcode == 0x0 && impl_->wsFragmentsActive) {
      if (impl_->wsFragments.size() + framePayload.size() > impl_->options.maxWebSocketFrameBytes) {
        errorMessage = "WebSocket fragmented message exceeds limit";
        return ReadResult::Error;
      }
      impl_->wsFragments += framePayload;
      if (fin) {
        payload = std::move(impl_->wsFragments);
        impl_->wsFragments.clear();
        impl_->wsFragmentsActive = false;
        isText = impl_->wsFragmentText;
        return ReadResult::Data;
      }
      continue;
    }
    errorMessage = "unexpected WebSocket opcode";
    return ReadResult::Error;
  }
}

void UpstreamConnection::sendWebSocketClose() {
  std::string err;
  impl_->sendWsFrameRaw(0x8, "", 1000, err);
  impl_->wsClosed = true;
}

} // namespace mr
