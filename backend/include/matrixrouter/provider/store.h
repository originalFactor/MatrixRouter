#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/persistence/db.h"

namespace mr {

struct ProviderTemplate {
  std::string id;
  std::string name;
  // Legacy difference fields retained read-only for dual-read compatibility.
  // Runtime routing uses provider/key fields instead of these.
  std::string protocol;
  std::string baseUrl;
  std::string authStyle = "bearer";
  // Common config layer (canonical values loaded from provider_template_configs).
  std::string modelMappingJson = "{}";
  std::string capabilitiesJson = "{}";
  std::string nonsecretHeadersJson = "{}";
  std::string configJson = "{}";
  int configVersion = 1;
  std::string createdAt;
  std::string updatedAt;
};

struct ProviderAccount {
  std::string id;
  // Legacy single-template column (mirrors templateIds.front() for dual-read).
  std::string templateId;
  std::string name;
  std::string endpoint;
  int priority = 100;
  int weight = 1;
  std::string status = "active";
  std::string nonsecretConfigJson = "{}";
  // New layered provider fields.
  std::vector<std::string> templateIds; // ordered, later overrides earlier
  std::vector<std::string> baseUrls;    // ordered fallback URLs
  std::string authStyle;                // empty = inherit/default bearer
  std::vector<std::string> protocols; // default protocol set
  std::string modelsJson = "[]";
  std::string taskConfigJson = "{}"; // checkin/balance task config
  std::string configJson = "{}";
  std::optional<int64_t> balanceMicros;
  std::string balanceCurrency;
  std::string lastCheckinAt;
  std::string lastBalanceAt;
  int configVersion = 1;
  std::string createdAt;
  std::string updatedAt;
};

struct ProviderKey {
  std::string id;
  std::string accountId;
  std::string name;
  std::string keyCiphertext;
  std::string keyPrefix;
  std::string status = "active";
  int weight = 1;
  // New per-key overrides (empty = inherit provider).
  std::vector<std::string> protocols;
  std::string modelsJson = "[]";
  std::string baseUrl;
  std::string authStyle;
  std::string configJson = "{}";
  std::string cooldownUntil;
  std::string lastError;
  std::string lastUsedAt;
  int consecutiveFailures = 0;
  std::string createdAt;
  std::string updatedAt;
};

struct RoutingPolicy {
  std::string id;
  std::string name;
  std::string scope = "global";
  std::string userId;
  std::string modelPattern = "*";
  std::string strategy = "priority_weighted";
  int maxAttempts = 3;
  std::string configJson = "{}";
  bool enabled = true;
  int configVersion = 1;
  std::string createdAt;
  std::string updatedAt;
};

struct QuotaPolicy {
  std::string id;
  std::string userId;
  int maxConcurrent = 8;
  int maxRequestsPerMinute = 300;
  int configVersion = 1;
  std::string createdAt;
  std::string updatedAt;
};

Json::Value templateToJson(const ProviderTemplate& t);
Json::Value accountToJson(const ProviderAccount& a);
Json::Value keyToPublicJson(const ProviderKey& k);
Json::Value routingPolicyToJson(const RoutingPolicy& p);
Json::Value quotaPolicyToJson(const QuotaPolicy& p);

class ProviderStore {
 public:
  explicit ProviderStore(SqliteDb& db) : db_(db) {}

  // Optional validator for plugin-registered provider protocol ids (phase 4).
  std::function<bool(const std::string&)> protocolValidator;

  // Templates
  std::vector<ProviderTemplate> listTemplates();
  std::optional<ProviderTemplate> getTemplate(const std::string& id);
  ProviderTemplate createTemplate(ProviderTemplate t);
  ProviderTemplate updateTemplate(const std::string& id, ProviderTemplate t);
  void deleteTemplate(const std::string& id);

  // Accounts
  std::vector<ProviderAccount> listAccounts(const std::string& templateId = "");
  std::optional<ProviderAccount> getAccount(const std::string& id);
  ProviderAccount createAccount(ProviderAccount a);
  ProviderAccount updateAccount(const std::string& id, ProviderAccount a);
  void deleteAccount(const std::string& id);
  void updateAccountHealth(const std::string& accountId,
                           const std::optional<int64_t>& balanceMicros,
                           const std::string& balanceCurrency,
                           const std::string& lastCheckinAt,
                           const std::string& lastBalanceAt);

  // Keys
  std::vector<ProviderKey> listKeys(const std::string& accountId);
  std::vector<ProviderKey> listAllKeys();
  std::optional<ProviderKey> getKey(const std::string& id);
  ProviderKey createKey(ProviderKey k);
  ProviderKey updateKeyMeta(const std::string& id, const std::optional<std::string>& status,
                            const std::optional<int>& weight);
  ProviderKey updateKey(const std::string& id, const ProviderKey& k);
  void markKeySuccess(const std::string& id);
  void markKeyFailure(const std::string& id, const std::string& error, bool authFailure,
                      int maxConsecutiveFailures, const std::string& cooldownUntil);
  void deleteKey(const std::string& id);

  // Per-key protocol health (protocol-level failures are isolated from key
  // health; unavailable protocols recover automatically after TTL).
  void markKeyProtocolFailure(const std::string& keyId, const std::string& protocol,
                              const std::string& error, int ttlSeconds);
  void markKeyProtocolSuccess(const std::string& keyId, const std::string& protocol);
  // key_id -> protocol -> unavailable_until (only entries still active at nowIsoValue).
  std::map<std::string, std::map<std::string, std::string>> listUnavailableProtocols(
      const std::string& nowIsoValue);
  std::map<std::string, std::string> listKeyProtocolHealth(const std::string& keyId);

  // Routing policies
  std::vector<RoutingPolicy> listRoutingPolicies();
  std::optional<RoutingPolicy> getRoutingPolicy(const std::string& id);
  std::vector<RoutingPolicy> listEnabledRoutingPolicies();
  RoutingPolicy createRoutingPolicy(RoutingPolicy p);
  RoutingPolicy updateRoutingPolicy(const std::string& id, RoutingPolicy p);
  void deleteRoutingPolicy(const std::string& id);

  // Quota policies
  std::optional<QuotaPolicy> getQuotaPolicyForUser(const std::string& userId);
  QuotaPolicy upsertQuotaPolicy(const std::string& userId, int maxConcurrent,
                                int maxRequestsPerMinute);

 private:
  SqliteDb& db_;
};

} // namespace mr
