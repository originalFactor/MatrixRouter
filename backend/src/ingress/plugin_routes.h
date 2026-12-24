#pragma once

#include <cstddef>
#include <string>

namespace mr {

// Registers Drogon wildcard handlers that dispatch plugin routes
// (/<ns>/api/...) and plugin frontend assets (/plugins/<id>/...).
void registerPluginRoutes();

// ---------------------------------------------------------------------------
// CORS / probe-rate-limit helpers (exposed for unit tests; header stays
// Drogon-free).
// ---------------------------------------------------------------------------
// Opaque-origin (`Origin: null`) plugin iframe requests are the only requests
// granted CORS. Any other Origin (including a real site) gets no grant.
bool pluginOriginIsOpaque(const std::string& origin);

// True when a response to this request may carry the opaque-origin CORS grant:
// only public plugin routes, and only when the request's Origin is `null`.
bool pluginCorsAllowsGrant(bool isPublicRoute, const std::string& origin);

// Rate-limit bucket key for unmatched-route (404) probes. Deliberately has no
// `ns` component: a per-namespace bucket let a probe walk arbitrary namespace
// names to get a fresh budget for every guessed path. One per-caller bucket
// bounds total probes across all namespaces.
std::string pluginProbe404BucketKey(const std::string& callerIp);

// Fixed-window per-key rate limit used by plugin routes. Returns true when
// allowed (and consumes a slot), false when the window budget is exhausted.
bool pluginRouteCheckRateLimit(const std::string& key, int perMinute);

// Clears the in-process rate-limit table (tests only).
void pluginRouteResetRateLimitsForTest();

} // namespace mr
