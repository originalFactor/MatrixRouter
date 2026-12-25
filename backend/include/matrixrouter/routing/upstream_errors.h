#pragma once

#include <string>

namespace mr {

// Classification of a non-2xx upstream HTTP response.
//
// The gateway no longer predicts upstream feature support. It forwards request
// parameters through the IR and learns from upstream rejections:
//   - Retryable: 408/429/5xx; existing key cooldown/retry semantics apply.
//   - Auth: 401/403; key-level auth handling applies.
//   - ProtocolUnavailable: endpoint/method missing (404/405 without a feature
//     hint); existing per-key protocol health TTL applies.
//   - CapabilityRejection: 400/404/422 whose error text/code/param points to a
//     concrete optional feature (streaming, tools, json_schema, ...). Never
//     marks a key as failed.
//   - ClientInvalid: malformed client request that every upstream would reject.
//     The gateway returns the original upstream error immediately.
//   - AmbiguousInvalid: other 4xx rejections; try one alternative candidate
//     without learning a capability marker.
enum class UpstreamErrorClass {
  Retryable,
  Auth,
  ProtocolUnavailable,
  CapabilityRejection,
  ClientInvalid,
  AmbiguousInvalid
};

struct UpstreamErrorInfo {
  int httpStatus = 0;
  UpstreamErrorClass errorClass = UpstreamErrorClass::AmbiguousInvalid;
  // Feature name when errorClass == CapabilityRejection:
  // streaming | tools | json_mode | json_schema | reasoning | vision |
  // audio | websocket | native_compaction | unknown
  std::string feature;
  std::string message;
  std::string code;
  std::string type;
  std::string param;
};

// Parses an upstream error body and classifies the failure. `secret` (when
// non-empty) is redacted from the returned message.
UpstreamErrorInfo classifyUpstreamError(int httpStatus, const std::string& body,
                                        const std::string& secret = std::string());

// True when the feature has a gateway fallback path that may be learned.
bool featureHasFallback(const std::string& feature);

} // namespace mr
