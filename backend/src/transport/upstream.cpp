#include "matrixrouter/transport/upstream.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <limits>
#include <functional>
#include <sstream>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>

#include <openssl/ssl.h>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;
using error_code = boost::system::error_code;
using PlainWs = websocket::stream<beast::tcp_stream>;
using TlsWs = websocket::stream<asio::ssl::stream<beast::tcp_stream>>;

// Maximum wall-clock time a single blocking wait slice of an asynchronous
// upstream operation may take. The wait loops below return Timeout at this
// slice so callers can re-check cancellation and stream-level deadlines (idle,
// TTFT, request deadline) at their own cadence.
constexpr auto kIoSlice = std::chrono::milliseconds(200);

int64_t monotonicMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string lowerCopy(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool isIpLiteral(const std::string& host) {
  in_addr addr4{};
  in6_addr addr6{};
  return inet_pton(AF_INET, host.c_str(), &addr4) == 1 ||
         inet_pton(AF_INET6, host.c_str(), &addr6) == 1;
}

// Returns a deadline `timeoutMs` from now (0 or negative uses the fallback).
int64_t makeDeadline(int timeoutMs, int fallbackMs) {
  return monotonicMs() + (timeoutMs > 0 ? timeoutMs : fallbackMs);
}

} // namespace

bool parseHttpUrl(const std::string& url, std::string& scheme, std::string& host, int& port,
                  std::string& path, std::string& error) {
  size_t sep = url.find("://");
  if (sep == std::string::npos || sep == 0) {
    error = "invalid URL: missing scheme";
    return false;
  }
  scheme = lowerCopy(url.substr(0, sep));
  int defaultPort = 80;
  if (scheme == "http") {
    defaultPort = 80;
  } else if (scheme == "https") {
    defaultPort = 443;
  } else if (scheme == "ws") {
    defaultPort = 80;
  } else if (scheme == "wss") {
    defaultPort = 443;
  } else {
    error = "unsupported URL scheme: " + scheme;
    return false;
  }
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

// Outcome of waiting for an asynchronous operation.
enum WaitStatus {
  kWaited = 1,   // operation completed (its error_code is authoritative)
  kTimedOut = 0, // the wait deadline elapsed while still in flight
  kCancelled = -2,
};

struct UpstreamConnection::Impl {
  TransportOptions options;
  std::atomic<bool> cancelled{false};

  // All upstream I/O runs through Boost.Asio/Beast on this io_context. The
  // calling worker thread pumps it in short slices, so blocking calls stay on
  // WorkerPool threads and never touch Drogon/Trantor IO threads.
  asio::io_context ioc;
  asio::ssl::context sslCtx{asio::ssl::context::tls_client};
  std::unique_ptr<beast::tcp_stream> tcp;
  std::unique_ptr<asio::ssl::stream<beast::tcp_stream>> tlsStream;
  std::unique_ptr<PlainWs> wsPlain;
  std::unique_ptr<TlsWs> wsTls;
  bool tls = false;
  bool wsOpen = false;
  bool wsClosed = false;

  std::string scheme;
  std::string host;
  std::string path;
  int port = 0;

  // HTTP response state.
  beast::flat_buffer buffer;
  http::response_parser<http::buffer_body> parser;
  bool bodyDone = false;
  int statusCode = 0;
  std::map<std::string, std::string> responseHeaders;

  explicit Impl(TransportOptions opts) : options(std::move(opts)) {
    if (options.insecureSkipTlsVerify) {
      sslCtx.set_verify_mode(asio::ssl::verify_none);
    } else {
      sslCtx.set_verify_mode(asio::ssl::verify_peer);
      if (!options.caBundlePath.empty()) {
        sslCtx.load_verify_file(options.caBundlePath);
      } else {
        sslCtx.set_default_verify_paths();
      }
    }
  }

  ~Impl() { cleanup(); }

  // Ensures tlsStream wraps the connected tcp_stream.
  void adoptTcpIntoTls() {
    if (tlsStream) return;
    tlsStream = std::make_unique<asio::ssl::stream<beast::tcp_stream>>(std::move(*tcp), sslCtx);
    tcp.reset();
  }

  void cleanup() {
    wsPlain.reset();
    wsTls.reset();
    if (tlsStream) {
      error_code ec;
      beast::get_lowest_layer(*tlsStream).socket().close(ec);
      tlsStream.reset();
    }
    if (tcp) {
      error_code ec;
      tcp->socket().close(ec);
      tcp.reset();
    }
    wsOpen = false;
  }

  void cancel() {
    cancelled.store(true);
    ioc.stop();
  }

  // Waits for an in-flight asynchronous operation until it completes, the
  // deadline passes, or cancellation is observed. Pumps the io_context on the
  // calling worker thread in short slices.
  WaitStatus awaitOp(const std::function<bool()>& done, int64_t deadline) {
    while (!done()) {
      if (cancelled.load()) return kCancelled;
      int64_t remaining = deadline - monotonicMs();
      if (remaining <= 0) return kTimedOut;
      ioc.restart();
      ioc.run_for(std::chrono::milliseconds(std::min<int64_t>(remaining, kIoSlice.count())));
    }
    return kWaited;
  }

  bool connect(int timeoutMs, std::string& category, std::string& err) {
    category.clear();
    int64_t deadline = makeDeadline(timeoutMs, options.connectTimeoutMs);
    error_code ec;
    tcp::resolver resolver(ioc);
    auto results = resolver.resolve(host, std::to_string(port), ec);
    if (ec || results.empty()) {
      category = "connect";
      err = "DNS resolution failed";
      return false;
    }
    tcp = std::make_unique<beast::tcp_stream>(ioc);
    bool done = false;
    error_code connectEc;
    tcp->async_connect(results, [&](error_code e, const tcp::endpoint&) {
      connectEc = e;
      done = true;
    });
    WaitStatus st = awaitOp([&] { return done; }, deadline);
    if (st == kTimedOut) {
      error_code ignored;
      tcp->socket().close(ignored);
      category = "connect";
      err = "connect timeout";
      return false;
    }
    if (st == kCancelled) {
      error_code ignored;
      tcp->socket().close(ignored);
      category = "cancelled";
      err = "cancelled";
      return false;
    }
    if (connectEc) {
      category = "connect";
      err = connectEc.message();
      return false;
    }
    tcp->socket().set_option(tcp::no_delay(true), ec);
    if (tls) {
      adoptTcpIntoTls();
      tlsStream->set_verify_mode(options.insecureSkipTlsVerify ? asio::ssl::verify_none
                                                              : asio::ssl::verify_peer);
      if (!options.insecureSkipTlsVerify) {
        tlsStream->set_verify_callback(asio::ssl::host_name_verification(host));
      }
      if (!isIpLiteral(host)) {
        SSL_set_tlsext_host_name(tlsStream->native_handle(), host.c_str());
      }
      int64_t tlsDeadline = makeDeadline(timeoutMs, options.connectTimeoutMs);
      done = false;
      error_code handshakeEc;
      tlsStream->async_handshake(asio::ssl::stream_base::client, [&](error_code e) {
        handshakeEc = e;
        done = true;
      });
      st = awaitOp([&] { return done; }, tlsDeadline);
      if (st == kTimedOut) {
        error_code ignored;
        beast::get_lowest_layer(*tlsStream).socket().close(ignored);
        category = "timeout";
        err = "TLS handshake timeout";
        return false;
      }
      if (st == kCancelled) {
        error_code ignored;
        beast::get_lowest_layer(*tlsStream).socket().close(ignored);
        category = "cancelled";
        err = "cancelled";
        return false;
      }
      if (handshakeEc) {
        category = "tls";
        err = "TLS handshake failed: " + handshakeEc.message();
        return false;
      }
    }
    return true;
  }

  // Writes bytes to the active stream within the deadline. Returns 1 ok,
  // 0 timeout, -2 cancelled, -1 error.
  int writeBytes(const std::string& data, int64_t deadline, std::string& err) {
    if (data.empty()) return 1;
    bool done = false;
    error_code writeEc;
    auto onDone = [&](error_code e, std::size_t) {
      writeEc = e;
      done = true;
    };
    if (tlsStream) {
      asio::async_write(*tlsStream, asio::buffer(data), onDone);
    } else {
      asio::async_write(*tcp, asio::buffer(data), onDone);
    }
    WaitStatus st = awaitOp([&] { return done; }, deadline);
    if (st == kTimedOut) {
      err = "socket write timeout";
      return 0;
    }
    if (st == kCancelled) {
      err = "cancelled";
      return -2;
    }
    if (writeEc) {
      err = writeEc.message();
      return -1;
    }
    return 1;
  }

  // Waits for the response head. Returns WaitStatus; on kWaited checks `ec`.
  WaitStatus readHead(int64_t deadline, error_code& ec) {
    parser.eager(true);
    parser.header_limit(static_cast<std::uint32_t>(
        std::min<size_t>(options.maxHeaderBytes, std::numeric_limits<std::uint32_t>::max())));
    parser.body_limit(boost::none);
    bodyDone = false;
    bool done = false;
    ec.clear();
    auto onDone = [&](error_code e, std::size_t) {
      ec = e;
      done = true;
    };
    if (tlsStream) {
      http::async_read_header(*tlsStream, buffer, parser, onDone);
    } else {
      http::async_read_header(*tcp, buffer, parser, onDone);
    }
    return awaitOp([&] { return done; }, deadline);
  }

  void captureResponseMeta() {
    statusCode = static_cast<int>(parser.get().result_int());
    responseHeaders.clear();
    for (const auto& f : parser.get()) {
      std::string key = lowerCopy(std::string(f.name_string()));
      std::string val(f.value());
      auto it = responseHeaders.find(key);
      if (it != responseHeaders.end()) it->second += ", " + val;
      else responseHeaders[key] = val;
    }
  }

  // Reads the next decoded body chunk into `out`. Returns Data, Eof, Timeout,
  // Cancelled or Error. Buffer-body semantics: the caller-provided buffer is
  // filled up to capacity; need_buffer means the destination was too small for
  // the buffered bytes, so they are returned now and parsing resumes next call.
  ReadResult readDecoded(std::string& out, size_t maxBytes, int64_t deadline,
                         std::string& err) {
    out.clear();
    if (bodyDone) return ReadResult::Eof;
    if (maxBytes == 0) maxBytes = 1;
    error_code ec;

    auto& body = parser.get().body();
    body.data = nullptr;
    body.size = 0;
    for (;;) {
      if (cancelled.load()) return ReadResult::Cancelled;
      if (parser.is_done()) {
        bodyDone = true;
        return ReadResult::Eof;
      }
      out.resize(maxBytes);
      body.data = out.data();
      body.size = out.size();
      bool done = false;
      auto cb = [&](error_code e, std::size_t) {
        ec = e;
        done = true;
      };
      if (tlsStream) {
        http::async_read_some(*tlsStream, buffer, parser, cb);
      } else {
        http::async_read_some(*tcp, buffer, parser, cb);
      }
      WaitStatus st = awaitOp([&] { return done; }, deadline);
      if (st == kTimedOut) {
        out.clear();
        return ReadResult::Timeout;
      }
      if (st == kCancelled) {
        out.clear();
        return ReadResult::Cancelled;
      }
      size_t produced = maxBytes - body.size;
      body.data = nullptr;
      body.size = 0;
      if (ec == http::error::need_buffer) {
        out.resize(produced);
        return produced > 0 ? ReadResult::Data : ReadResult::Eof;
      }
      if (ec == asio::error::eof) {
        bodyDone = true;
        out.resize(produced);
        return out.empty() ? ReadResult::Eof : ReadResult::Data;
      }
      if (ec) {
        bodyDone = true;
        out.clear();
        err = ec.message();
        return ReadResult::Error;
      }
      out.resize(produced);
      if (produced == 0 && parser.is_done()) {
        bodyDone = true;
        return ReadResult::Eof;
      }
      if (produced > 0) return ReadResult::Data;
      // Zero bytes with no error (e.g. interim data): keep reading.
    }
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
  if (!impl_->connect(impl_->options.connectTimeoutMs, errorCategory, errorMessage)) {
    if (impl_->cancelled.load()) errorCategory = "cancelled";
    return false;
  }

  http::request<http::empty_body> head;
  head.method_string(req.method);
  head.target(impl_->path);
  head.version(11);
  head.set(http::field::host, urlHostHeader(impl_->host, impl_->port, impl_->scheme));
  head.set(http::field::connection, "close");
  bool hasUserAgent = false;
  for (const auto& kv : req.headers) {
    std::string lk = lowerCopy(kv.first);
    if (lk == "host" || lk == "connection" || lk == "content-length" ||
        lk == "transfer-encoding") {
      continue;
    }
    if (lk == "user-agent") hasUserAgent = true;
    head.set(kv.first, kv.second);
  }
  if (!hasUserAgent) head.set(http::field::user_agent, "matrixrouter/0.1");
  bool bodyMethod = (req.method == "POST" || req.method == "PUT" || req.method == "PATCH");
  if (!req.body.empty() || bodyMethod) head.content_length(req.body.size());

  std::string headText;
  {
    std::ostringstream os;
    os << head;
    headText = os.str();
  }
  int64_t writeDeadline = makeDeadline(0, impl_->options.idleTimeoutMs);
  std::string writeErr;
  int wr = impl_->writeBytes(headText, writeDeadline, writeErr);
  if (wr == 1 && !req.body.empty()) {
    sentAnyBodyBytes = true;
    wr = impl_->writeBytes(req.body, writeDeadline, writeErr);
  }
  if (wr != 1) {
    if (wr == -2 || impl_->cancelled.load()) {
      errorCategory = "cancelled";
      errorMessage = "cancelled";
    } else if (wr == 0) {
      errorCategory = "timeout";
      errorMessage = writeErr.empty() ? "socket write timeout" : writeErr;
    } else {
      errorCategory = "network";
      errorMessage = writeErr.empty() ? "socket write failed" : writeErr;
    }
    return false;
  }

  int headTimeout = responseTimeoutMs > 0 ? responseTimeoutMs : impl_->options.idleTimeoutMs;
  error_code headEc;
  WaitStatus st = impl_->readHead(makeDeadline(headTimeout, impl_->options.idleTimeoutMs), headEc);
  if (st == kTimedOut) {
    errorCategory = "timeout";
    errorMessage = "timed out waiting for response headers";
    return false;
  }
  if (st == kCancelled || impl_->cancelled.load()) {
    errorCategory = "cancelled";
    errorMessage = "cancelled";
    return false;
  }
  if (headEc) {
    if (headEc == http::error::header_limit) {
      errorCategory = "invalid_response";
      errorMessage = "response headers too large";
    } else {
      errorCategory = "network";
      errorMessage = headEc.message();
    }
    return false;
  }
  impl_->captureResponseMeta();
  return true;
}

ReadResult UpstreamConnection::readBody(std::string& out, size_t maxBytes, int timeoutMs,
                                        std::string& errorMessage) {
  int64_t deadline = makeDeadline(timeoutMs, impl_->options.idleTimeoutMs);
  return impl_->readDecoded(out, maxBytes, deadline, errorMessage);
}

ReadResult UpstreamConnection::readAll(std::string& out, size_t maxTotalBytes, int timeoutMs,
                                       std::string& errorMessage) {
  out.clear();
  int64_t deadline = makeDeadline(timeoutMs, impl_->options.idleTimeoutMs);
  std::string chunk;
  while (true) {
    size_t remaining = maxTotalBytes > out.size() ? maxTotalBytes - out.size() : 0;
    if (remaining == 0) {
      errorMessage = "upstream response exceeds size limit";
      return ReadResult::Error;
    }
    size_t want = std::min<size_t>(remaining, static_cast<size_t>(impl_->options.maxChunkBytes));
    std::string err;
    ReadResult r = impl_->readDecoded(chunk, want, deadline, err);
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
  if (!impl_->connect(impl_->options.connectTimeoutMs, errorCategory, errorMessage)) {
    if (impl_->cancelled.load()) errorCategory = "cancelled";
    return false;
  }
  int hsTimeout = timeoutMs > 0 ? timeoutMs : impl_->options.connectTimeoutMs;

  // Run the WebSocket opening handshake with the same request head we built
  // for the HTTP path: host, Authorization, custom headers, plus the Upgrade
  // fields Beast requires. The decorator injects our headers into Beast's
  // own handshake request so Sec-WebSocket-Key/Accept validation stays intact.
  http::request<http::empty_body> upper;
  upper.method(http::verb::get);
  upper.target(impl_->path);
  upper.version(11);
  upper.set(http::field::host, urlHostHeader(impl_->host, impl_->port, impl_->scheme));
  upper.set(http::field::user_agent, "matrixrouter/0.1");
  for (const auto& kv : req.headers) {
    std::string lk = lowerCopy(kv.first);
    if (lk == "host" || lk == "connection" || lk == "upgrade" || lk == "sec-websocket-key" ||
        lk == "sec-websocket-version" || lk == "sec-websocket-extensions") {
      continue;
    }
    upper.set(kv.first, kv.second);
  }

  // Plain ws:// keeps the connected tcp_stream; wss:// moves the SSL stream.
  if (impl_->tls) {
    impl_->wsTls = std::make_unique<TlsWs>(std::move(*impl_->tlsStream));
    impl_->tlsStream.reset();
  } else {
    impl_->wsPlain = std::make_unique<PlainWs>(std::move(*impl_->tcp));
    impl_->tcp.reset();
  }
  auto decorate = [upper](websocket::request_type& r) {
    for (const auto& f : upper) r.set(f.name_string(), f.value());
  };
  auto checks = [&](auto& ws) {
    ws.read_message_max(impl_->options.maxWebSocketFrameBytes);
    ws.auto_fragment(true);
    ws.set_option(websocket::stream_base::decorator(decorate));
  };
  if (impl_->wsTls) checks(*impl_->wsTls);
  else checks(*impl_->wsPlain);

  bool done = false;
  error_code hsEc;
  auto start = [&](auto& ws) {
    ws.async_handshake(urlHostHeader(impl_->host, impl_->port, impl_->scheme), impl_->path,
                       [&](error_code e) {
                         hsEc = e;
                         done = true;
                       });
  };
  if (impl_->wsTls) start(*impl_->wsTls);
  else start(*impl_->wsPlain);
  WaitStatus st = impl_->awaitOp([&] { return done; }, makeDeadline(hsTimeout, hsTimeout));
  if (st == kTimedOut) {
    errorCategory = "timeout";
    errorMessage = "WebSocket handshake timeout";
    return false;
  }
  if (st == kCancelled || impl_->cancelled.load()) {
    errorCategory = "cancelled";
    errorMessage = "cancelled";
    return false;
  }
  if (hsEc) {
    errorCategory = "websocket_handshake";
    errorMessage = "WebSocket handshake failed: " + hsEc.message();
    return false;
  }
  impl_->wsOpen = true;
  return true;
}

bool UpstreamConnection::sendWebSocketFrame(const std::string& payload, bool isText,
                                            int timeoutMs, std::string& errorMessage) {
  if (!impl_->wsOpen || impl_->wsClosed || (!impl_->wsTls && !impl_->wsPlain)) {
    errorMessage = "WebSocket is closed";
    return false;
  }
  bool done = false;
  error_code writeEc;
  auto send = [&](auto& ws) {
    ws.text(isText);
    ws.async_write(asio::buffer(payload), [&](error_code e, std::size_t) {
      writeEc = e;
      done = true;
    });
  };
  if (impl_->wsTls) send(*impl_->wsTls);
  else send(*impl_->wsPlain);
  WaitStatus st = impl_->awaitOp([&] { return done; },
                                 makeDeadline(timeoutMs, impl_->options.idleTimeoutMs));
  if (st == kTimedOut) {
    errorMessage = "WebSocket write timeout";
    return false;
  }
  if (st == kCancelled) {
    errorMessage = "cancelled";
    return false;
  }
  if (writeEc) {
    errorMessage = writeEc.message();
    return false;
  }
  return true;
}

ReadResult UpstreamConnection::readWebSocketFrame(std::string& payload, bool& isText,
                                                  int timeoutMs, std::string& errorMessage) {
  payload.clear();
  isText = true;
  if (!impl_->wsOpen || (!impl_->wsTls && !impl_->wsPlain)) {
    errorMessage = "WebSocket is not connected";
    return ReadResult::Error;
  }
  if (impl_->wsClosed) return ReadResult::Eof;
  int64_t deadline = makeDeadline(timeoutMs, impl_->options.idleTimeoutMs);
  for (;;) {
    if (impl_->cancelled.load()) return ReadResult::Cancelled;
    if (impl_->wsClosed) return ReadResult::Eof;
    impl_->buffer.consume(impl_->buffer.size());
    bool done = false;
    error_code readEc;
    auto read = [&](auto& ws) {
      ws.async_read(impl_->buffer, [&](error_code e, std::size_t) {
        readEc = e;
        done = true;
      });
    };
    if (impl_->wsTls) read(*impl_->wsTls);
    else read(*impl_->wsPlain);
    WaitStatus st = impl_->awaitOp([&] { return done; }, deadline);
    if (st == kTimedOut) return ReadResult::Timeout;
    if (st == kCancelled) return ReadResult::Cancelled;
    if (readEc) {
      if (readEc == websocket::error::closed || readEc == asio::error::eof) {
        impl_->wsClosed = true;
        return ReadResult::Eof;
      }
      errorMessage = readEc.message();
      return ReadResult::Error;
    }
    bool text = impl_->wsTls ? impl_->wsTls->got_text() : impl_->wsPlain->got_text();
    isText = text;
    payload = beast::buffers_to_string(impl_->buffer.data());
    impl_->buffer.consume(impl_->buffer.size());
    return ReadResult::Data;
  }
}

void UpstreamConnection::sendWebSocketClose() {
  if ((!impl_->wsTls && !impl_->wsPlain) || impl_->wsClosed) return;
  impl_->wsClosed = true;
  bool done = false;
  auto onClose = [&](error_code) { done = true; };
  if (impl_->wsTls) {
    impl_->wsTls->async_close(websocket::close_code::normal, onClose);
  } else {
    impl_->wsPlain->async_close(websocket::close_code::normal, onClose);
  }
  impl_->awaitOp([&] { return done; }, monotonicMs() + 50);
  error_code ignored;
  if (impl_->wsTls) {
    beast::get_lowest_layer(*impl_->wsTls).socket().close(ignored);
  } else {
    beast::get_lowest_layer(*impl_->wsPlain).socket().close(ignored);
  }
}

} // namespace mr
