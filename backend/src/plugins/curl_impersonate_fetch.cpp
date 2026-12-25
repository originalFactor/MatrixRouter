#include "curl_impersonate_fetch.h"

#include <curl/curl.h>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#endif

#include "matrixrouter/core/util.h"
#include "matrixrouter/plugins/manager.h"
#include "matrixrouter/transport/upstream.h"

namespace mr {
namespace {

struct TransferBuffer {
  std::string body;
  std::map<std::string, std::string> headers;
  size_t maxBytes = 8 * 1024 * 1024;
  bool tooLarge = false;
};

size_t writeBody(char* data, size_t size, size_t count, void* opaque) {
  auto* buffer = static_cast<TransferBuffer*>(opaque);
  const size_t bytes = size * count;
  if (bytes > buffer->maxBytes - std::min(buffer->maxBytes, buffer->body.size())) {
    buffer->tooLarge = true;
    return 0;
  }
  buffer->body.append(data, bytes);
  return bytes;
}

size_t writeHeader(char* data, size_t size, size_t count, void* opaque) {
  auto* buffer = static_cast<TransferBuffer*>(opaque);
  const size_t bytes = size * count;
  std::string line(data, bytes);
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
  const size_t colon = line.find(':');
  if (colon != std::string::npos && colon > 0) {
    std::string name = line.substr(0, colon);
    std::string value = line.substr(colon + 1);
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.erase(0, 1);
    buffer->headers[name] = value;
  }
  return bytes;
}

bool resolveAddresses(const std::string& host, int port, std::vector<std::string>& addresses) {
  addrinfo hints{};
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;
  addrinfo* result = nullptr;
  const std::string service = std::to_string(port);
  if (getaddrinfo(host.c_str(), service.c_str(), &hints, &result) != 0) return false;
  for (addrinfo* it = result; it; it = it->ai_next) {
    char text[INET6_ADDRSTRLEN] = {};
    if (it->ai_family == AF_INET) {
      const auto* addr = reinterpret_cast<const sockaddr_in*>(it->ai_addr);
      if (!inet_ntop(AF_INET, &addr->sin_addr, text, sizeof(text))) continue;
    } else if (it->ai_family == AF_INET6) {
      const auto* addr = reinterpret_cast<const sockaddr_in6*>(it->ai_addr);
      if (!inet_ntop(AF_INET6, &addr->sin6_addr, text, sizeof(text))) continue;
    } else {
      continue;
    }
    addresses.emplace_back(text);
  }
  freeaddrinfo(result);
  return !addresses.empty();
}

}  // namespace

Json::Value performCurlImpersonateFetch(const std::string& method, const std::string& url,
                                        const std::map<std::string, std::string>& headers,
                                        const std::string& body, int timeoutMs,
                                        bool allowPrivate) {
  Json::Value out(Json::objectValue);
  std::string scheme, host, path, parseError;
  int port = 0;
  if (!parseHttpUrl(url, scheme, host, port, path, parseError)) {
    out["error"] = "fetch failed: invalid_url " + parseError;
    return out;
  }

  std::vector<std::string> addresses;
  if (!allowPrivate && !resolveAddresses(host, port, addresses)) {
    out["error"] = "fetch failed: dns resolution failed";
    return out;
  }
  if (!allowPrivate) {
    for (const auto& address : addresses) {
      if (isPrivateOrReservedIpText(address)) {
        out["error"] = "outbound fetch denied: host resolves to a private address";
        return out;
      }
    }
  }

  CURL* curl = curl_easy_init();
  if (!curl) {
    out["error"] = "fetch unavailable: curl_easy_init failed";
    return out;
  }
  TransferBuffer response;
  curl_slist* requestHeaders = nullptr;
  curl_slist* resolveEntries = nullptr;
  auto fail = [&](const std::string& message) {
    if (requestHeaders) curl_slist_free_all(requestHeaders);
    if (resolveEntries) curl_slist_free_all(resolveEntries);
    curl_easy_cleanup(curl);
    Json::Value error(Json::objectValue);
    error["error"] = message;
    return error;
  };

  if (curl_easy_impersonate(curl, "chrome152", 0) != CURLE_OK) {
    return fail("fetch failed: chrome152 impersonation setup failed");
  }
  if (curl_easy_setopt(curl, CURLOPT_URL, url.c_str()) != CURLE_OK ||
      curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str()) != CURLE_OK ||
      curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
      curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
      curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(std::max(1, timeoutMs))) != CURLE_OK ||
      curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(std::max(1, timeoutMs))) != CURLE_OK ||
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeBody) != CURLE_OK ||
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response) != CURLE_OK ||
      curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, writeHeader) != CURLE_OK ||
      curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response) != CURLE_OK) {
    return fail("fetch failed: curl option setup failed");
  }
  for (const auto& header : headers) {
    requestHeaders = curl_slist_append(requestHeaders, (header.first + ": " + header.second).c_str());
  }
  if (requestHeaders && curl_easy_setopt(curl, CURLOPT_HTTPHEADER, requestHeaders) != CURLE_OK) {
    return fail("fetch failed: request header setup failed");
  }
  if (!body.empty() && curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data()) != CURLE_OK) {
    return fail("fetch failed: request body setup failed");
  }
  if (!allowPrivate) {
    for (const auto& address : addresses) {
      resolveEntries = curl_slist_append(
          resolveEntries, (host + ":" + std::to_string(port) + ":" + address).c_str());
    }
    if (curl_easy_setopt(curl, CURLOPT_RESOLVE, resolveEntries) != CURLE_OK) {
      return fail("fetch failed: address pinning setup failed");
    }
  }

  const CURLcode code = curl_easy_perform(curl);
  long status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
  const std::string errorMessage = code == CURLE_OK ? std::string() : curl_easy_strerror(code);
  if (requestHeaders) curl_slist_free_all(requestHeaders);
  if (resolveEntries) curl_slist_free_all(resolveEntries);
  curl_easy_cleanup(curl);
  if (code != CURLE_OK) {
    out["error"] = "fetch failed: curl " + errorMessage;
    return out;
  }
  if (response.tooLarge) {
    out["error"] = "fetch failed: response too large";
    return out;
  }
  out["status"] = static_cast<Json::Int64>(status);
  Json::Value responseHeaders(Json::objectValue);
  for (const auto& header : response.headers) responseHeaders[header.first] = header.second;
  out["headers"] = responseHeaders;
  out["body_base64"] = base64Encode(response.body);
  return out;
}

}  // namespace mr
