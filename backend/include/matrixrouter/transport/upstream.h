#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace mr {

struct TransportOptions {
  int connectTimeoutMs = 5000;
  int idleTimeoutMs = 60000;
  int maxChunkBytes = 64 * 1024;
  size_t maxHeaderBytes = 64 * 1024;
  size_t maxWebSocketFrameBytes = 8 * 1024 * 1024;
  std::string caBundlePath;
  bool insecureSkipTlsVerify = false;
};

struct UpstreamRequest {
  std::string method = "POST";
  std::string url;
  std::map<std::string, std::string> headers;
  std::string body;
};

enum class ReadResult { Data, Eof, Timeout, Cancelled, Error };

// Blocking upstream HTTP/1.1 + TLS + WebSocket client with incremental body
// decoding and cancellation. Methods other than cancel() must be called from
// one thread; cancel() may be called from another thread.
class UpstreamConnection {
 public:
  explicit UpstreamConnection(TransportOptions options);
  ~UpstreamConnection();
  UpstreamConnection(const UpstreamConnection&) = delete;
  UpstreamConnection& operator=(const UpstreamConnection&) = delete;

  // Connects, sends the request, and reads response headers. Returns true when
  // a valid HTTP response head was received (any status). On transport/protocol
  // failure returns false and fills errorCategory/errorMessage. sentAnyBodyBytes
  // is set when any byte of the request body was written to the socket.
  bool openHttp(const UpstreamRequest& req, std::string& errorCategory,
                std::string& errorMessage, bool& sentAnyBodyBytes,
                int responseTimeoutMs = 0);

  int statusCode() const;
  const std::map<std::string, std::string>& responseHeaders() const;
  std::string responseHeader(const std::string& lowerName) const;

  ReadResult readBody(std::string& out, size_t maxBytes, int timeoutMs, std::string& errorMessage);
  ReadResult readAll(std::string& out, size_t maxTotalBytes, int timeoutMs,
                     std::string& errorMessage);

  bool upgradeWebSocket(const UpstreamRequest& req, std::string& errorCategory,
                        std::string& errorMessage, int timeoutMs = 0);
  ReadResult readWebSocketFrame(std::string& payload, bool& isText, int timeoutMs,
                                std::string& errorMessage);
  bool sendWebSocketFrame(const std::string& payload, bool isText, int timeoutMs,
                          std::string& errorMessage);
  void sendWebSocketClose();

  void cancel();
  bool cancelled() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Parses http/https/ws/wss URLs. Returns false with an error message on failure.
bool parseHttpUrl(const std::string& url, std::string& scheme, std::string& host, int& port,
                  std::string& path, std::string& error);
std::string urlHostHeader(const std::string& host, int port, const std::string& scheme);

} // namespace mr
