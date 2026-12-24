#include "ingress/plugin_routes.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <drogon/drogon.h>

#include "app/app_state.h"
#include "ingress/http_helpers.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/plugins/manager.h"

namespace mr {
namespace {

struct RateBucket {
  int64_t windowStart = 0;
  int count = 0;
};

// Per (plugin, route, user/IP) fixed-window rate limiting for plugin routes.
std::mutex g_rateMutex;
std::map<std::string, RateBucket> g_rate;
int64_t g_lastRateSweep = 0;

void sweepRateMapLocked(int64_t now) {
  if (now - g_lastRateSweep < 60000) return;
  g_lastRateSweep = now;
  for (auto it = g_rate.begin(); it != g_rate.end();) {
    if (now - it->second.windowStart >= 120000) it = g_rate.erase(it);
    else ++it;
  }
}

} // namespace

bool pluginRouteCheckRateLimit(const std::string& key, int perMinute) {
  if (perMinute <= 0) return true;
  std::lock_guard<std::mutex> lock(g_rateMutex);
  int64_t now = nowMs();
  sweepRateMapLocked(now);
  auto& b = g_rate[key];
  if (b.windowStart == 0 || now - b.windowStart >= 60000) {
    b.windowStart = now;
    b.count = 0;
  }
  if (b.count >= perMinute) return false;
  b.count++;
  return true;
}

void pluginRouteResetRateLimitsForTest() {
  std::lock_guard<std::mutex> lock(g_rateMutex);
  g_rate.clear();
  g_lastRateSweep = 0;
}

bool pluginOriginIsOpaque(const std::string& origin) {
  // Opaque-origin plugin frontends (sandboxed iframe) send `Origin: null`.
  // Compare trimmed, case-insensitively per the HTML spec ("null" is exact,
  // but tolerate surrounding whitespace from proxies).
  std::string o = trim(origin);
  return o == "null";
}

bool pluginCorsAllowsGrant(bool isPublicRoute, const std::string& origin) {
  // Only the opaque-origin plugin iframe on a public route gets a CORS grant,
  // and never with credentials (no Allow-Credentials header).
  return isPublicRoute && pluginOriginIsOpaque(origin);
}

std::string pluginProbe404BucketKey(const std::string& callerIp) {
  // No `ns` component: one global per-caller bucket, so walking namespace
  // names cannot mint a fresh probe budget per namespace.
  return std::string("__probe404__|") + (callerIp.empty() ? std::string("anonymous") : callerIp);
}

namespace {

bool checkRateLimit(const std::string& key, int perMinute) {
  return pluginRouteCheckRateLimit(key, perMinute);
}

std::string upperStr(std::string m) {
  std::transform(m.begin(), m.end(), m.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return m;
}

std::string upperMethod(const drogon::HttpRequestPtr& req) {
  return upperStr(req->methodString());
}

struct AuthUser {
  bool ok = false;
  bool isAdmin = false;
  std::string id;
  std::string username;
  std::string role;
};

AuthUser authenticatePluginRequest(const drogon::HttpRequestPtr& req) {
  AuthUser out;
  AppState& state = appState();
  std::string token;
  auto authHeader = req->getHeader("authorization");
  if (startsWith(toLower(authHeader), "bearer ")) {
    token = trim(authHeader.substr(7));
  }
  if (token.empty()) {
    auto cookie = req->getCookie("mr_admin_session");
    if (!cookie.empty()) token = cookie;
  }
  if (token.empty()) return out;
  auto sess = state.identity->findAdminSessionByTokenHash(sha256Hex(token));
  if (!sess) return out;
  if (!sess->revokedAt.empty()) return out;
  if (sess->expiresAt < nowIso()) return out;
  auto user = state.identity->findUserById(sess->userId);
  if (!user || user->status != "active") return out;
  out.ok = true;
  out.id = user->id;
  out.username = user->username;
  out.role = user->role;
  out.isAdmin = user->role == "admin";
  return out;
}

void setPluginAssetHeaders(const drogon::HttpResponsePtr& resp, bool isEntry) {
  resp->addHeader("Content-Security-Policy",
                  "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
                  "img-src 'self' data:; connect-src 'self'; frame-ancestors 'self'; "
                  "base-uri 'none'; form-action 'none'; object-src 'none'");
  resp->addHeader("X-Content-Type-Options", "nosniff");
  if (isEntry) {
    resp->addHeader("Cache-Control", "private, no-cache");
  } else {
    // Admin-authenticated assets must never be cached by shared proxies, and
    // plugin reloads change content without changing URLs.
    resp->addHeader("Cache-Control", "private, no-cache");
  }
}

// Handles /<ns>/api/<tail> plugin routes. Returns false when the path is not a
// plugin route (caller falls through to 404).
bool handlePluginApi(const drogon::HttpRequestPtr& req, std::string& ns, std::string& tail) {
  std::string path = req->path();
  if (path.empty() || path[0] != '/') return false;
  size_t apiPos = path.find("/api/");
  if (apiPos == std::string::npos || apiPos < 2) return false;
  ns = path.substr(1, apiPos - 1);
  if (ns.find('/') != std::string::npos) return false;
  tail = path.substr(apiPos + 5);
  return !ns.empty() && !tail.empty();
}

bool handlePluginFrontendPath(const std::string& path, std::string& pluginId,
                              std::string& assetPath) {
  const std::string prefix = "/plugins/";
  if (!startsWith(path, prefix)) return false;
  std::string rest = path.substr(prefix.size());
  size_t slash = rest.find('/');
  if (slash == std::string::npos || slash == 0) {
    pluginId = rest;
    assetPath = "index.html";
    return !pluginId.empty();
  }
  pluginId = rest.substr(0, slash);
  assetPath = rest.substr(slash + 1);
  if (assetPath.empty()) assetPath = "index.html";
  return !pluginId.empty();
}

// Plugin preflight (CORS OPTIONS) handling, shared by the sync advice and the
// regex handler. Drogon answers OPTIONS requests itself BEFORE handlers run
// and echoes the request's Origin in `Access-Control-Allow-Origin` for any
// origin; a sync advice short-circuits plugin API OPTIONS first so only the
// opaque-origin (`null`) iframe on a public route ever receives a grant.
// Returns nullptr when `req` is not an OPTIONS request for a plugin API path.
drogon::HttpResponsePtr handlePluginPreflight(const drogon::HttpRequestPtr& req) {
  if (!req) return nullptr;
  if (req->method() != drogon::Options) return nullptr;
  std::string path = req->path();
  if (path.empty() || path[0] != '/') return nullptr;
  // Console API routes live under /api/... and are handled by the admin
  // controller (same-origin SPA); leave their OPTIONS handling to Drogon.
  if (startsWith(path, "/api/")) return nullptr;
  std::string ns, tail;
  if (!handlePluginApi(req, ns, tail)) return nullptr;
  std::string fullPath = "/" + ns + "/api/" + tail;
  std::string origin = req->getHeader("origin");
  auto sendErr = [&](int status, const std::string& code, const std::string& msg,
                     bool publicRoute) {
    auto resp = errorResponse(status, code, msg);
    if (pluginCorsAllowsGrant(publicRoute, origin)) {
      resp->addHeader("Access-Control-Allow-Origin", "null");
      resp->addHeader("Vary", "Origin");
    }
    return resp;
  };
  AppState& state = appState();
  if (!state.plugins) return sendErr(404, "not_found", "Not found", /*publicRoute=*/false);
  // Preflight for a public route (JSON from the plugin iframe). The requested
  // method decides which route must exist; absent, the path's first public
  // route is used.
  auto routes = state.plugins->listRoutes();
  std::string reqMethod = trim(upperStr(req->getHeader("access-control-request-method")));
  const PluginRouteInfo* pre = nullptr;
  for (const auto& r : routes) {
    if (r.path != fullPath || r.auth != "public") continue;
    if (!reqMethod.empty() && r.method != reqMethod) continue;
    pre = &r;
    break;
  }
  if (!pre) {
    // Preflight probes of unknown routes share the per-caller 404 probe budget
    // with actual requests: one global per-IP bucket (no ns component), so
    // walking namespaces cannot mint a fresh budget per guessed path.
    if (!checkRateLimit(pluginProbe404BucketKey(peerIp(req)), 60)) {
      return sendErr(429, "rate_limited", "Too many requests", true);
    }
    return sendErr(404, "not_found", "Not found", true);
  }
  // Preflight is rate limited with the SAME bucket key as the actual public
  // call (per peer IP, no "OPTIONS" segment) so preflight + follow-up share
  // one budget instead of getting 2x.
  std::string caller = peerIp(req);
  if (caller.empty()) caller = "anonymous";
  std::string rateKey = pre->pluginId + "|" + fullPath + "|" + caller;
  if (!checkRateLimit(rateKey, pre->rateLimitPerMinute)) {
    return sendErr(429, "rate_limited", "Too many requests", true);
  }
  auto resp = drogon::HttpResponse::newHttpResponse();
  resp->setStatusCode(drogon::k204NoContent);
  // Preflight is for the opaque-origin iframe only; any other origin gets no
  // CORS headers (the browser blocks the actual call).
  if (pluginCorsAllowsGrant(/*isPublicRoute=*/true, origin)) {
    resp->addHeader("Access-Control-Allow-Origin", "null");
    resp->addHeader("Access-Control-Allow-Headers", "content-type");
    resp->addHeader("Access-Control-Allow-Methods", pre->method);
    resp->addHeader("Access-Control-Max-Age", "60");
    resp->addHeader("Vary", "Origin, Access-Control-Request-Method");
  }
  return resp;
}

} // namespace

void registerPluginRoutes() {
  // Sync advice (runs before routing): answer plugin API preflights ourselves
  // so Drogon's built-in OPTIONS reply (which echoes any Origin) never applies.
  drogon::app().registerSyncAdvice(
      [](const drogon::HttpRequestPtr& req) -> drogon::HttpResponsePtr {
        return handlePluginPreflight(req);
      });
  // Single catch-all regex handler: Drogon path patterns cannot express a
  // variable-length multi-segment tail, and Drogon has no route removal API,
  // so plugin routes are dispatched through one handler and a registry lookup.
  drogon::app().registerHandlerViaRegex(
      "^/[a-z0-9._-]+/api/.*|^/plugins/[a-z0-9._-]+/.*",
      [](const drogon::HttpRequestPtr& req,
         std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        AppState& state = appState();
        // Console API routes live under /api/...; the regex above also matches
        // /<ns>/api/... so this guard is what keeps plugin dispatch off them.
        if (startsWith(req->path(), "/api/")) {
          cb(errorResponse(404, "not_found", "Not found"));
          return;
        }
        if (!state.plugins) {
          cb(errorResponse(404, "not_found", "Not found"));
          return;
        }
        std::string path = req->path();
        // Frontend assets: /plugins/<id>/... — admin-only. Plugin pages are
        // admin console views; unauthenticated callers must not read package
        // assets.
        std::string fePluginId, assetPath;
        if (handlePluginFrontendPath(path, fePluginId, assetPath)) {
          AuthUser feUser = authenticatePluginRequest(req);
          if (!feUser.isAdmin) {
            cb(errorResponse(401, "unauthorized", "Authentication required"));
            return;
          }
          std::string content, contentType;
          bool isEntry = false;
          if (!state.plugins->readFrontendAsset(fePluginId, assetPath, content, contentType,
                                                isEntry)) {
            cb(errorResponse(404, "not_found", "Not found"));
            return;
          }
          auto resp = drogon::HttpResponse::newHttpResponse();
          resp->setStatusCode(drogon::k200OK);
          resp->setContentTypeCodeAndCustomString(drogon::CT_CUSTOM, contentType);
          resp->setBody(content);
          setPluginAssetHeaders(resp, isEntry);
          cb(resp);
          return;
        }
        // Plugin API routes: /<ns>/api/<tail>
        std::string ns, tail;
        if (!handlePluginApi(req, ns, tail)) {
          cb(errorResponse(404, "not_found", "Not found"));
          return;
        }
        std::string method = upperMethod(req);
        std::string fullPath = "/" + ns + "/api/" + tail;
        // Opaque-origin plugin frontends (sandboxed iframe) send `Origin: null`.
        // Only that origin gets a CORS grant, and only on public routes.
        std::string origin = req->getHeader("origin");
        bool opaqueOrigin = pluginOriginIsOpaque(origin);
        // Sends an error response; public routes echo the CORS grant so the
        // plugin iframe can observe the error (401/413/429) instead of a
        // generic network failure. Only the opaque-origin iframe gets it.
        auto sendErr = [&](int status, const std::string& code, const std::string& msg,
                           bool publicRoute) {
          auto resp = errorResponse(status, code, msg);
          if (pluginCorsAllowsGrant(publicRoute, origin)) {
            resp->addHeader("Access-Control-Allow-Origin", "null");
            resp->addHeader("Vary", "Origin");
          }
          cb(resp);
          return;
        };
        if (method == "OPTIONS") {
          // Normally intercepted by the sync advice before routing (Drogon's
          // built-in OPTIONS reply would echo any Origin); keep the same
          // handler here as a fallback and for direct handler tests.
          if (auto pre = handlePluginPreflight(req)) {
            cb(pre);
            return;
          }
          cb(errorResponse(404, "not_found", "Not found"));
          return;
        }
        PluginRouteRequest pr;
        pr.method = method;
        pr.path = fullPath;
        pr.query = req->query();
        auto headers = req->getHeaders();
        for (const auto& kv : headers) pr.headers[toLower(kv.first)] = kv.second;
        pr.body = std::string(req->body());
        AuthUser user = authenticatePluginRequest(req);
        pr.authenticated = user.ok;
        pr.isAdmin = user.isAdmin;
        pr.userId = user.id;
        pr.username = user.username;
        pr.role = user.role;

        auto routes = state.plugins->listRoutes();
        const PluginRouteInfo* match = nullptr;
        for (const auto& r : routes) {
          if (r.method == method && r.path == fullPath) {
            match = &r;
            break;
          }
        }
        if (!match) {
          // 404 probes are rate limited per caller IP in ONE global bucket
          // keyed only by the caller: an unmatched route must not be an
          // unthrottled oracle to enumerate plugin paths, and changing the
          // namespace must not yield a fresh budget.
          if (!checkRateLimit(pluginProbe404BucketKey(peerIp(req)), 60)) {
            sendErr(429, "rate_limited", "Too many requests", opaqueOrigin);
            return;
          }
          sendErr(404, "not_found", "Not found", opaqueOrigin);
          return;
        }
        const bool isPublic = match->auth == "public";
        // 401 applies to admin/user routes only (never public), so these
        // responses never carry the opaque-origin CORS grant.
        if (match->auth == "admin" && !user.isAdmin) {
          cb(errorResponse(401, "unauthorized", "Authentication required"));
          return;
        }
        if (match->auth == "user" && !user.ok) {
          cb(errorResponse(401, "unauthorized", "Authentication required"));
          return;
        }
        if (pr.body.size() > match->maxBodyBytes) {
          sendErr(413, "payload_too_large", "Request body too large", isPublic);
          return;
        }
        // Anonymous (public) routes are bucketed per caller IP so one client
        // cannot exhaust the shared bucket for everyone.
        std::string caller = user.id;
        if (caller.empty()) {
          std::string clientIp = peerIp(req);
          caller = clientIp.empty() ? "anonymous" : clientIp;
        }
        std::string rateKey = match->pluginId + "|" + fullPath + "|" + caller;
        if (!checkRateLimit(rateKey, match->rateLimitPerMinute)) {
          sendErr(429, "rate_limited", "Too many requests", isPublic);
          return;
        }
        // Dispatches to the plugin JS worker; the caller thread waits at most
        // the plugin js_timeout_ms (bounded, not an unbounded stall).
        PluginRouteResult res = state.plugins->dispatchRoute(pr);
        auto resp = drogon::HttpResponse::newHttpResponse();
        resp->setStatusCode(static_cast<drogon::HttpStatusCode>(res.status));
        resp->setContentTypeCodeAndCustomString(
            drogon::CT_CUSTOM, res.contentType.empty() ? "application/json" : res.contentType);
        resp->setBody(res.body);
        resp->addHeader("X-Content-Type-Options", "nosniff");
        if (pluginCorsAllowsGrant(isPublic, origin)) {
          // Only the opaque-origin (null) plugin iframe gets a CORS grant, and
          // never with credentials: no Allow-Credentials / cookie access.
          resp->addHeader("Access-Control-Allow-Origin", "null");
          resp->addHeader("Vary", "Origin");
        }
        for (const auto& kv : res.headers) {
          resp->addHeader(kv.first, kv.second);
        }
        cb(resp);
      },
      {drogon::Get, drogon::Post, drogon::Put, drogon::Delete, drogon::Patch,
       drogon::Options});
}

} // namespace mr
