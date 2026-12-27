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
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <wincrypt.h>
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
#include <openssl/x509.h>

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

static bool isHttpToken(const std::string& s) {
  if (s.empty()) return false;
  for (unsigned char c : s) {
    if (c <= 0x20 || c >= 0x7f) return false;
    switch (c) {
      case '(': case ')': case '<': case '>': case '@': case ',': case ';': case ':':
      case '\\': case '"': case '/': case '[': case ']': case '?': case '=': case '{':
      case '}':
        return false;
      default:
        break;
    }
  }
  return true;
}

bool isValidHeaderField(const std::string& name, const std::string& value) {
  if (!isHttpToken(name)) return false;
  for (unsigned char c : value) {
    if (c == '\r' || c == '\n' || c == '\0') return false;
  }
  return true;
}

bool isValidHttpToken(const std::string& s) { return isHttpToken(s); }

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

// Shared state of one in-flight composed operation. It lives on the heap so
// an asio handler that outlives a wait (timeout, cancellation) only ever
// touches this state, never a caller stack frame or a caller-owned buffer.
struct PendingOp {
  bool done = false;
  error_code ec;
  std::unique_ptr<std::string> buffer;

  void finish(error_code e) {
    ec = e;
    done = true;
  }
  void finish(error_code e, std::size_t) { finish(e); }
};

#if defined(_WIN32)
// Loads the Windows system root and intermediate CA stores into the SSL
// context's X509 trust store. OpenSSL's set_default_verify_paths() does not
// consult the Windows certificate store, so HTTPS to public CAs fails on
// Windows unless a ca_bundle_path is configured. Adding the system roots here
// makes default TLS verification work out of the box.
void loadWindowsSystemRoots(SSL_CTX* ctx) {
  if (!ctx) return;
  X509_STORE* store = SSL_CTX_get_cert_store(ctx);
  if (!store) return;
  const wchar_t* storeNames[] = {L"ROOT", L"CA"};
  std::vector<unsigned char> der; // reused to avoid per-cert heap churn
  for (const wchar_t* name : storeNames) {
    HCERTSTORE h = CertOpenSystemStoreW(0, name);
    if (!h) continue;
    PCCERT_CONTEXT cert = nullptr;
    while ((cert = CertEnumCertificatesInStore(h, cert)) != nullptr) {
      // CertEnumCertificatesInStore hands back a pointer valid until the next
      // call, so copy before creating the X509.
      const unsigned char* p = cert->pbCertEncoded;
      der.assign(p, p + cert->cbCertEncoded);
      const unsigned char* q = der.data();
      X509* x = d2i_X509(nullptr, &q, static_cast<long>(der.size()));
      if (x) X509_STORE_add_cert(store, x); // safe to call on duplicates
      if (x) X509_free(x);
    }
    CertCloseStore(h, 0);
  }
}
#endif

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
  std::shared_ptr<tcp::resolver> resolver;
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

  std::string tlsInitError;

  explicit Impl(TransportOptions opts) : options(std::move(opts)) {
    if (options.insecureSkipTlsVerify) {
      sslCtx.set_verify_mode(asio::ssl::verify_none);
    } else {
      sslCtx.set_verify_mode(asio::ssl::verify_peer);
      try {
        if (!options.caBundlePath.empty()) {
          sslCtx.load_verify_file(options.caBundlePath);
        } else {
          sslCtx.set_default_verify_paths();
#if defined(_WIN32)
          // set_default_verify_paths() can find no CA file on Windows; layer in
          // the OS trust store so default HTTPS verification works.
          loadWindowsSystemRoots(sslCtx.native_handle());
#endif
        }
      } catch (const std::exception& e) {
        tlsInitError = e.what();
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
    // Before destroying any stream/parser/buffer, finish every pending handler
    // so no composed operation can outlive the objects it references.
    drainAll();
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

  // May be called from any thread. Only touches atomics and io_context::stop
  // (thread-safe); the owning worker thread closes the socket as soon as the
  // current wait slice observes the flag. An in-flight read keeps its op in
  // pendingRead/pendingWsRead until the worker resumes and aborts it.
  void cancel() {
    cancelled.store(true);
    ioc.stop();
  }

  std::shared_ptr<PendingOp> active;

  // Every submitted async operation is registered here as a weak reference.
  // drainAll() waits until each op is completed (done) or destroyed; weak_ptr
  // avoids touching an op after its last shared_ptr (in the handler) is gone.
  // Registration happens right after the async_* call on the owning thread,
  // so no handler can run before registration.
  std::vector<std::weak_ptr<PendingOp>> inFlight;

  void track(const std::shared_ptr<PendingOp>& op) {
    // Keep the vector bounded on long streams: every completed op stays a
    // dead weak_ptr entry until the next drain, so sweep occasionally (only
    // when the vector has grown well past the number of concurrently live
    // ops, which is at most 1).
    if (inFlight.size() >= 64) untrackDone();
    inFlight.emplace_back(op);
  }

  void untrackDone() {
    inFlight.erase(std::remove_if(inFlight.begin(), inFlight.end(),
                                  [](const std::weak_ptr<PendingOp>& w) {
                                    auto p = w.lock();
                                    return !p || p->done;
                                  }),
                   inFlight.end());
  }

  // Cancels the in-flight socket operation (if any) so its handler runs with
  // an error and the heap state is released. Used for every wait that ends
  // before completion (timeout, cancellation, shutdown).
  void abortActive() {
    if (!active) return;
    error_code ignored;
    if (tlsStream) beast::get_lowest_layer(*tlsStream).socket().close(ignored);
    if (tcp) tcp->socket().close(ignored);
    if (wsTls) beast::get_lowest_layer(*wsTls).socket().close(ignored);
    if (wsPlain) beast::get_lowest_layer(*wsPlain).socket().close(ignored);
    if (resolver) resolver->cancel();
  }

  // Aborts everything and pumps the io_context until every registered pending
  // operation has completed. The loop exits on op state (all PendingOp::done),
  // not on a timing heuristic: closing the sockets and cancelling the resolver
  // makes each handler complete with an error, and run_for wakes up as soon as
  // its completion is delivered.
  void drainAll() {
    error_code ignored;
    if (tlsStream) beast::get_lowest_layer(*tlsStream).socket().close(ignored);
    if (tcp) tcp->socket().close(ignored);
    if (wsTls) beast::get_lowest_layer(*wsTls).socket().close(ignored);
    if (wsPlain) beast::get_lowest_layer(*wsPlain).socket().close(ignored);
    if (resolver) resolver->cancel();
    untrackDone();
    while (!inFlight.empty()) {
      ioc.restart();
      ioc.run_for(std::chrono::milliseconds(50));
      untrackDone();
    }
    resolver.reset();
    if (pendingRead) {
      auto& body = parser.get().body();
      body.data = nullptr;
      body.size = 0;
      pendingRead.reset();
      bodyDone = true;
    }
    pendingWsRead.reset();
    active.reset();
    wsClosed = true;
  }

  // Waits for an in-flight asynchronous operation until it completes, the
  // deadline passes, or cancellation is observed. Pumps the io_context on the
  // calling worker thread in short slices. On timeout or cancellation the
  // operation is aborted (socket closed) and the handler is drained before
  // returning, so no handler can reference the connection or its state after
  // this call returns.
  WaitStatus awaitOp(const std::shared_ptr<PendingOp>& op, int64_t deadline) {
    while (!op->done) {
      if (cancelled.load()) {
        abortActive();
        drainAll();
        return kCancelled;
      }
      int64_t remaining = deadline - monotonicMs();
      if (remaining <= 0) {
        abortActive();
        drainAll();
        return kTimedOut;
      }
      int64_t waitMs = std::min<int64_t>(remaining, kIoSlice.count());
      if (tcp) {
        int64_t idle = options.idleTimeoutMs > 0 ? options.idleTimeoutMs : 60000;
        if (idle < waitMs) waitMs = idle;
      }
      ioc.restart();
      ioc.run_for(std::chrono::milliseconds(waitMs));
    }
    return kWaited;
  }

  bool connect(int timeoutMs, std::string& category, std::string& err,
               int64_t absoluteDeadline = 0) {
    category.clear();
    if (!tlsInitError.empty() && (scheme == "https" || scheme == "wss")) {
      category = "tls";
      err = "TLS configuration error: " + tlsInitError;
      return false;
    }
    int64_t deadline = makeDeadline(timeoutMs, options.connectTimeoutMs);
    if (absoluteDeadline > 0) deadline = std::min(deadline, absoluteDeadline);
    error_code ec;
    resolver = std::make_shared<tcp::resolver>(ioc);
    auto results = std::make_shared<tcp::resolver::results_type>();
    auto resolveOp = std::make_shared<PendingOp>();
    active = resolveOp;
    resolver->async_resolve(host, std::to_string(port),
                            [results, resolveOp](error_code e,
                                                 tcp::resolver::results_type r) {
                              *results = std::move(r);
                              resolveOp->finish(e);
                            });
    track(resolveOp);
    WaitStatus rst = awaitOp(resolveOp, deadline);
    active.reset();
    resolver.reset();
    if (rst != kWaited) {
      category = rst == kCancelled ? "cancelled" : "connect";
      err = rst == kCancelled ? "cancelled" : "DNS resolution timeout";
      return false;
    }
    if (resolveOp->ec || results->empty()) {
      category = "connect";
      err = "DNS resolution failed";
      return false;
    }
    // IP pinning: filter the resolved endpoints with the caller's predicate and
    // connect using exactly the accepted list (no second resolution -> no
    // DNS-rebinding TOCTOU between check and connect).
    std::vector<tcp::endpoint> endpoints;
    endpoints.reserve(results->size());
    for (const auto& entry : *results) {
      const tcp::endpoint& ep = entry.endpoint();
      if (options.ipFilter && !options.ipFilter(ep.address().to_string())) continue;
      endpoints.push_back(ep);
    }
    if (endpoints.empty()) {
      category = "connect";
      err = "outbound address rejected by policy";
      return false;
    }
    tcp = std::make_unique<beast::tcp_stream>(ioc);
    auto connectOp = std::make_shared<PendingOp>();
    active = connectOp;
    tcp->async_connect(endpoints, [connectOp](error_code e, const tcp::endpoint&) {
      connectOp->finish(e);
    });
    track(connectOp);
    WaitStatus st = awaitOp(connectOp, deadline);
    active.reset();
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
    if (connectOp->ec) {
      category = "connect";
      err = connectOp->ec.message();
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
      if (absoluteDeadline > 0) tlsDeadline = std::min(tlsDeadline, absoluteDeadline);
      auto hsOp = std::make_shared<PendingOp>();
      active = hsOp;
      tlsStream->async_handshake(asio::ssl::stream_base::client, [hsOp](error_code e) {
        hsOp->finish(e);
      });
      track(hsOp);
      st = awaitOp(hsOp, tlsDeadline);
      active.reset();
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
      if (hsOp->ec) {
        category = "tls";
        err = "TLS handshake failed: " + hsOp->ec.message();
        return false;
      }
    }
    return true;
  }

  // Writes bytes to the active stream within the deadline. Returns 1 ok,
  // 0 timeout, -2 cancelled, -1 error.
  int writeBytes(const std::string& data, int64_t deadline, std::string& err) {
    if (data.empty()) return 1;
    // The buffer must outlive the composed write: a handler that finishes
    // after a timeout would otherwise touch a dead local.
    auto op = std::make_shared<PendingOp>();
    op->buffer = std::make_unique<std::string>(data);
    active = op;
    auto onDone = [op](error_code e, std::size_t) { op->finish(e); };
    if (tlsStream) {
      asio::async_write(*tlsStream, asio::buffer(*op->buffer), onDone);
    } else {
      asio::async_write(*tcp, asio::buffer(*op->buffer), onDone);
    }
    track(op);
    WaitStatus st = awaitOp(op, deadline);
    active.reset();
    if (st == kTimedOut) {
      err = "socket write timeout";
      return 0;
    }
    if (st == kCancelled) {
      err = "cancelled";
      return -2;
    }
    if (op->ec) {
      err = op->ec.message();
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
    auto op = std::make_shared<PendingOp>();
    active = op;
    if (tlsStream) {
      http::async_read_header(*tlsStream, buffer, parser,
                              [op](error_code e, std::size_t) { op->finish(e); });
    } else {
      http::async_read_header(*tcp, buffer, parser,
                              [op](error_code e, std::size_t) { op->finish(e); });
    }
    track(op);
    WaitStatus st = awaitOp(op, deadline);
    active.reset();
    ec = op->ec;
    return st;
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
  // A body read may be kept pending across caller slices: the composed read
  // and its destination buffer live in `pendingRead` until the handler fires.
  // A slice timeout returns Timeout without touching the socket; the next
  // call resumes waiting on the same operation. Cancellation aborts it.
  std::shared_ptr<PendingOp> pendingRead;
  size_t pendingReadCapacity = 0;
  std::shared_ptr<PendingOp> pendingWsRead;

  void abortPendingWsRead() { drainAll(); }

  void startRead(size_t maxBytes) {
    auto& body = parser.get().body();
    auto op = std::make_shared<PendingOp>();
    op->buffer = std::make_unique<std::string>(maxBytes, '\0');
    body.data = &(*op->buffer)[0];
    body.size = op->buffer->size();
    pendingRead = op;
    pendingReadCapacity = maxBytes;
    active = op;
    if (tlsStream) {
      http::async_read_some(*tlsStream, buffer, parser,
                            [op](error_code e, std::size_t) { op->finish(e); });
    } else {
      http::async_read_some(*tcp, buffer, parser,
                            [op](error_code e, std::size_t) { op->finish(e); });
    }
    track(op);
  }

  ReadResult readDecoded(std::string& out, size_t maxBytes, int64_t deadline,
                         std::string& err) {
    out.clear();
    if (bodyDone) return ReadResult::Eof;
    if (maxBytes == 0) maxBytes = 1;
    for (;;) {
      if (cancelled.load()) {
        abortPendingRead();
        return ReadResult::Cancelled;
      }
      if (parser.is_done() && !pendingRead) {
        bodyDone = true;
        return ReadResult::Eof;
      }
      if (!pendingRead) startRead(maxBytes);
      auto op = pendingRead;
      WaitStatus st = awaitSoft(op, deadline);
      if (st == kTimedOut) {
        out.clear();
        return ReadResult::Timeout;
      }
      if (st == kCancelled) {
        abortPendingRead();
        return ReadResult::Cancelled;
      }
      pendingRead.reset();
      active.reset();
      auto& body = parser.get().body();
      size_t produced = pendingReadCapacity - body.size;
      out = std::move(*op->buffer);
      out.resize(produced);
      error_code ec = op->ec;
      body.data = nullptr;
      body.size = 0;
      if (ec == http::error::need_buffer) {
        return produced > 0 ? ReadResult::Data : ReadResult::Eof;
      }
      if (ec == asio::error::eof) {
        bodyDone = true;
        return out.empty() ? ReadResult::Eof : ReadResult::Data;
      }
      if (ec) {
        bodyDone = true;
        out.clear();
        err = ec.message();
        return ReadResult::Error;
      }
      if (produced == 0 && parser.is_done()) {
        bodyDone = true;
        return ReadResult::Eof;
      }
      if (produced > 0) return ReadResult::Data;
      // Zero bytes with no error: keep reading.
    }
  }

  void abortPendingRead() { drainAll(); }

  // Waits for a pending read op up to `deadline`. On deadline expiry the op
  // stays in flight (returns kTimedOut); on cancellation the op is aborted by
  // the caller (abortPendingRead/abortPendingWsRead -> drainAll).
  WaitStatus awaitSoft(const std::shared_ptr<PendingOp>& op, int64_t deadline) {
    while (!op->done) {
      if (cancelled.load()) return kCancelled;
      int64_t remaining = deadline - monotonicMs();
      if (remaining <= 0) return kTimedOut;
      int64_t waitMs = std::min<int64_t>(remaining, kIoSlice.count());
      ioc.restart();
      ioc.run_for(std::chrono::milliseconds(waitMs));
    }
    return kWaited;
  }
};

UpstreamConnection::UpstreamConnection(TransportOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

UpstreamConnection::~UpstreamConnection() = default;

void UpstreamConnection::cancel() { impl_->cancel(); }

void UpstreamConnection::setIpFilter(std::function<bool(const std::string& ip)> filter) {
  impl_->options.ipFilter = std::move(filter);
}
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
  return openHttp(req, errorCategory, errorMessage, sentAnyBodyBytes, responseTimeoutMs, 0);
}

bool UpstreamConnection::openHttp(const UpstreamRequest& req, std::string& errorCategory,
                                 std::string& errorMessage, bool& sentAnyBodyBytes,
                                 int responseTimeoutMs, int64_t deadlineMs) {
  sentAnyBodyBytes = false;
  std::string parseErr;
  if (!parseHttpUrl(req.url, impl_->scheme, impl_->host, impl_->port, impl_->path, parseErr)) {
    errorCategory = "invalid_url";
    errorMessage = parseErr;
    return false;
  }
  if (!isValidHttpToken(req.method)) {
    errorCategory = "invalid_request";
    errorMessage = "invalid HTTP method";
    return false;
  }
  auto clampDeadline = [deadlineMs](int64_t d) {
    return deadlineMs > 0 ? std::min(d, deadlineMs) : d;
  };
  impl_->tls = impl_->scheme == "https" || impl_->scheme == "wss";
  int connectMs = impl_->options.connectTimeoutMs;
  if (deadlineMs > 0) {
    int64_t rem = deadlineMs - monotonicMs();
    if (rem <= 0) {
      errorCategory = "timeout";
      errorMessage = "request deadline exceeded";
      return false;
    }
    connectMs = static_cast<int>(std::min<int64_t>(connectMs, rem));
  }
  if (!impl_->connect(connectMs, errorCategory, errorMessage, deadlineMs)) {
    if (impl_->cancelled.load()) errorCategory = "cancelled";
    return false;
  }

  http::request<http::empty_body> head;
  head.method_string(req.method);
  if (impl_->path.empty() || impl_->path[0] != '/' ||
      impl_->path.find_first_of("\r\n") != std::string::npos ||
      impl_->path.find('\0') != std::string::npos) {
    errorCategory = "invalid_url";
    errorMessage = "invalid request target";
    return false;
  }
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
    if (!isValidHeaderField(kv.first, kv.second)) {
      errorCategory = "invalid_request";
      errorMessage = "invalid upstream header field";
      return false;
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
  int64_t writeDeadline = clampDeadline(makeDeadline(0, impl_->options.idleTimeoutMs));
  if (deadlineMs > 0) writeDeadline = std::min(writeDeadline, deadlineMs);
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
  int64_t headDeadline = clampDeadline(makeDeadline(headTimeout, impl_->options.idleTimeoutMs));
  if (deadlineMs > 0) headDeadline = std::min(headDeadline, deadlineMs);
  WaitStatus st = impl_->readHead(headDeadline, headEc);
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
  return readBodyUntil(out, maxBytes, timeoutMs, 0, errorMessage);
}

ReadResult UpstreamConnection::readBodyUntil(std::string& out, size_t maxBytes, int timeoutMs,
                                             int64_t deadlineMs, std::string& errorMessage) {
  int64_t deadline = makeDeadline(timeoutMs, impl_->options.idleTimeoutMs);
  if (deadlineMs > 0 && deadlineMs < deadline) deadline = deadlineMs;
  return impl_->readDecoded(out, maxBytes, deadline, errorMessage);
}

ReadResult UpstreamConnection::readAll(std::string& out, size_t maxTotalBytes, int timeoutMs,
                                       std::string& errorMessage) {
  return readAll(out, maxTotalBytes, timeoutMs, errorMessage, 0, {});
}

ReadResult UpstreamConnection::readAll(std::string& out, size_t maxTotalBytes, int timeoutMs,
                                       std::string& errorMessage, int64_t deadlineMs,
                                       const std::function<bool()>& alive) {
  out.clear();
  int64_t deadline = makeDeadline(timeoutMs, impl_->options.idleTimeoutMs);
  if (deadlineMs > 0) deadline = std::min(deadline, deadlineMs);
  std::string chunk;
  while (true) {
    if (alive && !alive()) {
      impl_->cancel();
      errorMessage = "cancelled";
      return ReadResult::Cancelled;
    }
    size_t remaining = maxTotalBytes > out.size() ? maxTotalBytes - out.size() : 0;
    if (remaining == 0) {
      if (impl_->bodyDone || impl_->parser.is_done()) return ReadResult::Eof;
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
                                          std::string& errorMessage, int timeoutMs,
                                          int64_t deadlineMs) {
  std::string parseErr;
  if (!parseHttpUrl(req.url, impl_->scheme, impl_->host, impl_->port, impl_->path, parseErr)) {
    errorCategory = "invalid_url";
    errorMessage = parseErr;
    return false;
  }
  if (impl_->scheme != "http" && impl_->scheme != "https") {
    errorCategory = "invalid_url";
    errorMessage = "WebSocket upgrade requires an HTTP(S) URL";
    return false;
  }
  if (impl_->path.empty() || impl_->path[0] != '/' ||
      impl_->path.find_first_of("\r\n") != std::string::npos ||
      impl_->path.find('\0') != std::string::npos) {
    errorCategory = "invalid_url";
    errorMessage = "invalid request target";
    return false;
  }
  impl_->tls = impl_->scheme == "https";
  if (!impl_->connect(impl_->options.connectTimeoutMs, errorCategory, errorMessage,
                      deadlineMs)) {
    if (impl_->cancelled.load()) errorCategory = "cancelled";
    return false;
  }
  int hsTimeout = timeoutMs > 0 ? timeoutMs : impl_->options.connectTimeoutMs;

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
    if (!isValidHeaderField(kv.first, kv.second)) {
      errorCategory = "invalid_request";
      errorMessage = "invalid upstream header field";
      return false;
    }
    upper.set(kv.first, kv.second);
  }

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

  auto hsOp = std::make_shared<PendingOp>();
  impl_->active = hsOp;
  auto start = [&](auto& ws) {
    ws.async_handshake(urlHostHeader(impl_->host, impl_->port, impl_->scheme), impl_->path,
                       [hsOp](error_code e) { hsOp->finish(e); });
  };
  if (impl_->wsTls) start(*impl_->wsTls);
  else start(*impl_->wsPlain);
  impl_->track(hsOp);
  int64_t handshakeDeadline = makeDeadline(hsTimeout, hsTimeout);
  if (deadlineMs > 0) handshakeDeadline = std::min(handshakeDeadline, deadlineMs);
  WaitStatus st = impl_->awaitOp(hsOp, handshakeDeadline);
  impl_->active.reset();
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
  if (hsOp->ec) {
    errorCategory = "websocket_handshake";
    errorMessage = "WebSocket handshake failed: " + hsOp->ec.message();
    return false;
  }
  impl_->wsOpen = true;
  return true;
}

bool UpstreamConnection::sendWebSocketFrame(const std::string& payload, bool isText,
                                            int timeoutMs, std::string& errorMessage,
                                            int64_t deadlineMs) {
  if (!impl_->wsOpen || impl_->wsClosed || (!impl_->wsTls && !impl_->wsPlain)) {
    errorMessage = "WebSocket is closed";
    return false;
  }
  auto op = std::make_shared<PendingOp>();
  op->buffer = std::make_unique<std::string>(payload);
  impl_->active = op;
  auto send = [&](auto& ws) {
    ws.text(isText);
    ws.async_write(asio::buffer(*op->buffer),
                   [op](error_code e, std::size_t) { op->finish(e); });
  };
  if (impl_->wsTls) send(*impl_->wsTls);
  else send(*impl_->wsPlain);
  impl_->track(op);
  int64_t writeDeadline = makeDeadline(timeoutMs, impl_->options.idleTimeoutMs);
  if (deadlineMs > 0) writeDeadline = std::min(writeDeadline, deadlineMs);
  WaitStatus st = impl_->awaitOp(op, writeDeadline);
  impl_->active.reset();
  if (st == kTimedOut) {
    errorMessage = "WebSocket write timeout";
    return false;
  }
  if (st == kCancelled) {
    errorMessage = "cancelled";
    return false;
  }
  if (op->ec) {
    errorMessage = op->ec.message();
    return false;
  }
  return true;
}

ReadResult UpstreamConnection::readWebSocketFrame(std::string& payload, bool& isText,
                                                  int timeoutMs, std::string& errorMessage) {
  return readWebSocketFrameUntil(payload, isText, timeoutMs, 0, errorMessage);
}

ReadResult UpstreamConnection::readWebSocketFrameUntil(std::string& payload, bool& isText,
                                                       int timeoutMs, int64_t deadlineMs,
                                                       std::string& errorMessage) {
  payload.clear();
  isText = true;
  if (!impl_->wsOpen || (!impl_->wsTls && !impl_->wsPlain)) {
    errorMessage = "WebSocket is not connected";
    return ReadResult::Error;
  }
  if (impl_->wsClosed) return ReadResult::Eof;
  int64_t deadline = makeDeadline(timeoutMs, impl_->options.idleTimeoutMs);
  if (deadlineMs > 0 && deadlineMs < deadline) deadline = deadlineMs;
  if (impl_->cancelled.load()) {
    impl_->abortPendingWsRead();
    return ReadResult::Cancelled;
  }
  if (!impl_->pendingWsRead) {
    impl_->buffer.consume(impl_->buffer.size());
    auto op = std::make_shared<PendingOp>();
    impl_->pendingWsRead = op;
    impl_->active = op;
    auto read = [&](auto& ws) {
      ws.async_read(impl_->buffer, [op](error_code e, std::size_t) { op->finish(e); });
    };
    if (impl_->wsTls) read(*impl_->wsTls);
    else read(*impl_->wsPlain);
    impl_->track(op);
  }
  auto op = impl_->pendingWsRead;
  WaitStatus st = impl_->awaitSoft(op, deadline);
  if (st == kTimedOut) return ReadResult::Timeout;
  if (st == kCancelled) {
    impl_->abortPendingWsRead();
    return ReadResult::Cancelled;
  }
  impl_->pendingWsRead.reset();
  impl_->active.reset();
  if (op->ec) {
    if (op->ec == websocket::error::closed || op->ec == asio::error::eof) {
      impl_->wsClosed = true;
      return ReadResult::Eof;
    }
    errorMessage = op->ec.message();
    return ReadResult::Error;
  }
  bool text = impl_->wsTls ? impl_->wsTls->got_text() : impl_->wsPlain->got_text();
  isText = text;
  payload = beast::buffers_to_string(impl_->buffer.data());
  impl_->buffer.consume(impl_->buffer.size());
  return ReadResult::Data;
}

void UpstreamConnection::sendWebSocketClose() {
  if ((!impl_->wsTls && !impl_->wsPlain) || impl_->wsClosed) return;
  impl_->wsClosed = true;
  auto op = std::make_shared<PendingOp>();
  impl_->active = op;
  auto onClose = [op](error_code) { op->finish({}); };
  if (impl_->wsTls) {
    impl_->wsTls->async_close(websocket::close_code::normal, onClose);
  } else {
    impl_->wsPlain->async_close(websocket::close_code::normal, onClose);
  }
  impl_->track(op);
  impl_->awaitOp(op, monotonicMs() + 50);
  impl_->active.reset();
  error_code ignored;
  if (impl_->wsTls) {
    beast::get_lowest_layer(*impl_->wsTls).socket().close(ignored);
  } else {
    beast::get_lowest_layer(*impl_->wsPlain).socket().close(ignored);
  }
}

} // namespace mr