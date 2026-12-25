#pragma once

#include <string>
#include <vector>

#include "matrixrouter/persistence/db.h"

namespace mr {

// A learned upstream feature rejection scoped to
// provider account + key + upstream model + protocol + feature.
struct CapabilityMarker {
  std::string id;
  std::string accountId;
  std::string keyId;
  std::string model;
  std::string protocol;
  std::string feature;
  std::string fingerprint;
  std::string markedAt;
  std::string expiresAt;
  std::string probeUntil;
  std::string lastError;
};

enum class CapabilityMarkerState {
  Absent, // no marker or configuration fingerprint changed
  Active, // learned unavailable: use fallback without probing
  Probe,  // TTL expired: this request is the single allowed probe
};

struct CapabilityMarkerCheck {
  CapabilityMarkerState state = CapabilityMarkerState::Absent;
  CapabilityMarker marker;
  bool configChanged = false;
};

// Deterministic fingerprint of the configuration that can change upstream
// capability support. Any change invalidates existing markers lazily.
std::string capabilityFingerprint(const std::vector<std::string>& baseUrls,
                                  const std::vector<std::string>& protocolChoices,
                                  const std::string& keyCiphertext,
                                  const std::string& authStyle);

class CapabilityMarkerStore {
 public:
  explicit CapabilityMarkerStore(SqliteDb& db) : db_(db) {}

  static std::string makeId(const std::string& accountId, const std::string& keyId,
                            const std::string& model, const std::string& protocol,
                            const std::string& feature);

  // Checks the marker. Expired markers are claimed atomically as Probe when
  // no other request is already probing; concurrent callers observe Active.
  CapabilityMarkerCheck check(const std::string& accountId, const std::string& keyId,
                              const std::string& model, const std::string& protocol,
                              const std::string& feature, const std::string& fingerprint,
                              const std::string& nowIsoValue, int ttlSeconds,
                              int probeWindowSeconds = 60);

  // Upserts an active marker (also used to renew a failed probe).
  void mark(const std::string& accountId, const std::string& keyId, const std::string& model,
            const std::string& protocol, const std::string& feature,
            const std::string& fingerprint, int ttlSeconds, const std::string& lastError,
            const std::string& nowIsoValue = std::string());

  void clear(const std::string& accountId, const std::string& keyId, const std::string& model,
             const std::string& protocol, const std::string& feature);
  bool clearById(const std::string& id);

  std::vector<CapabilityMarker> list();
  int cleanupExpired(const std::string& nowIsoValue, int graceSeconds = 7 * 86400);

 private:
  SqliteDb& db_;
};

} // namespace mr
