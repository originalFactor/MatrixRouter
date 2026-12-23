#include "matrixrouter/provider/store.h"

#include <cctype>

#include <sqlite3.h>

#include "matrixrouter/core/util.h"
#include "matrixrouter/protocol/normalized.h"
#include "matrixrouter/transport/upstream.h"

namespace mr {
namespace {

const char* kJsonNull = "null";

std::string parseJsonOrCheck(const std::string& in, const char* def) {
  std::string s = trim(in);
  if (s.empty()) return def;
  Json::Value v;
  if (!tryParseJson(s, v)) throw ApiError(400, "invalid_json", "Invalid JSON field");
  return dumpJson(v);
}

void validateUrl(const std::string& url, const char* field) {
  if (!(startsWith(url, "http://") || startsWith(url, "https://") || startsWith(url, "ws://") ||
        startsWith(url, "wss://"))) {
    throw ApiError(400, "invalid_url", std::string(field) + " must be an http(s) or ws(s) URL");
  }
}

ProviderTemplate templateFromRow(const SqlRow& r) {
  ProviderTemplate t;
  t.id = rowText(r, "id");
  t.name = rowText(r, "name");
  t.protocol = rowText(r, "protocol");
  t.baseUrl = rowText(r, "base_url");
  t.authStyle = rowText(r, "auth_style", "bearer");
  t.modelMappingJson = rowText(r, "model_mapping_json", "{}");
  t.capabilitiesJson = rowText(r, "capabilities_json", "{}");
  t.nonsecretHeadersJson = rowText(r, "nonsecret_headers_json", "{}");
  t.configVersion = static_cast<int>(rowInt(r, "config_version", 1));
  t.createdAt = rowText(r, "created_at");
  t.updatedAt = rowText(r, "updated_at");
  return t;
}

ProviderAccount accountFromRow(const SqlRow& r) {
  ProviderAccount a;
  a.id = rowText(r, "id");
  a.templateId = rowText(r, "template_id");
  a.name = rowText(r, "name");
  a.endpoint = rowText(r, "endpoint");
  a.priority = static_cast<int>(rowInt(r, "priority", 100));
  a.weight = static_cast<int>(rowInt(r, "weight", 1));
  a.status = rowText(r, "status", "active");
  a.nonsecretConfigJson = rowText(r, "nonsecret_config_json", "{}");
  if (!rowNull(r, "balance_micros")) a.balanceMicros = rowInt(r, "balance_micros");
  a.balanceCurrency = rowText(r, "balance_currency");
  a.lastCheckinAt = rowText(r, "last_checkin_at");
  a.lastBalanceAt = rowText(r, "last_balance_at");
  a.configVersion = static_cast<int>(rowInt(r, "config_version", 1));
  a.createdAt = rowText(r, "created_at");
  a.updatedAt = rowText(r, "updated_at");
  return a;
}

ProviderKey keyFromRow(const SqlRow& r) {
  ProviderKey k;
  k.id = rowText(r, "id");
  k.accountId = rowText(r, "account_id");
  k.name = rowText(r, "name");
  k.keyCiphertext = rowText(r, "key_ciphertext");
  k.keyPrefix = rowText(r, "key_prefix");
  k.status = rowText(r, "status", "active");
  k.weight = static_cast<int>(rowInt(r, "weight", 1));
  k.cooldownUntil = rowText(r, "cooldown_until");
  k.lastError = rowText(r, "last_error");
  k.lastUsedAt = rowText(r, "last_used_at");
  k.consecutiveFailures = static_cast<int>(rowInt(r, "consecutive_failures"));
  k.createdAt = rowText(r, "created_at");
  k.updatedAt = rowText(r, "updated_at");
  return k;
}

RoutingPolicy policyFromRow(const SqlRow& r) {
  RoutingPolicy p;
  p.id = rowText(r, "id");
  p.name = rowText(r, "name");
  p.scope = rowText(r, "scope");
  p.userId = rowText(r, "user_id");
  p.modelPattern = rowText(r, "model_pattern", "*");
  p.strategy = rowText(r, "strategy", "priority_weighted");
  p.maxAttempts = static_cast<int>(rowInt(r, "max_attempts", 3));
  p.configJson = rowText(r, "config_json", "{}");
  p.enabled = rowInt(r, "enabled", 1) != 0;
  p.configVersion = static_cast<int>(rowInt(r, "config_version", 1));
  p.createdAt = rowText(r, "created_at");
  p.updatedAt = rowText(r, "updated_at");
  return p;
}

QuotaPolicy quotaFromRow(const SqlRow& r) {
  QuotaPolicy q;
  q.id = rowText(r, "id");
  q.userId = rowText(r, "user_id");
  q.maxConcurrent = static_cast<int>(rowInt(r, "max_concurrent", 8));
  q.maxRequestsPerMinute = static_cast<int>(rowInt(r, "max_requests_per_minute", 300));
  q.configVersion = static_cast<int>(rowInt(r, "config_version", 1));
  q.createdAt = rowText(r, "created_at");
  q.updatedAt = rowText(r, "updated_at");
  return q;
}

void validateTemplate(const ProviderTemplate& t,
                      const std::function<bool(const std::string&)>& pluginValidator) {
  if (trim(t.name).empty()) throw ApiError(400, "invalid_argument", "Template name is required");
  Protocol p;
  if (!tryParseProtocolName(t.protocol, p)) {
    if (!pluginValidator || !pluginValidator(t.protocol)) {
      throw ApiError(400, "invalid_protocol", "Unsupported provider protocol");
    }
  }
  validateUrl(t.baseUrl, "base_url");
  if (t.authStyle != "bearer" && t.authStyle != "x-api-key") {
    throw ApiError(400, "invalid_argument", "auth_style must be bearer or x-api-key");
  }
  Json::Value headers;
  if (tryParseJson(t.nonsecretHeadersJson, headers)) {
    if (!headers.isObject()) {
      throw ApiError(400, "invalid_argument", "nonsecret_headers must be a JSON object");
    }
    for (const auto& name : headers.getMemberNames()) {
      if (!headers[name].isString() ||
          !isValidHeaderField(name, headers[name].asString())) {
        throw ApiError(400, "invalid_header",
                       "nonsecret_headers contains an invalid header name or value");
      }
    }
  }
}

void validateAccount(const ProviderAccount& a) {
  if (trim(a.name).empty()) throw ApiError(400, "invalid_argument", "Account name is required");
  if (a.weight < 1) throw ApiError(400, "invalid_argument", "weight must be >= 1");
  if (a.status != "active" && a.status != "disabled") {
    throw ApiError(400, "invalid_argument", "Invalid account status");
  }
  if (!a.endpoint.empty()) validateUrl(a.endpoint, "endpoint");
}

void validatePolicy(const RoutingPolicy& p) {
  if (trim(p.name).empty()) throw ApiError(400, "invalid_argument", "Policy name is required");
  if (p.scope != "global" && p.scope != "user" && p.scope != "model" && p.scope != "user_model") {
    throw ApiError(400, "invalid_argument",
                   "scope must be global, user, model, or user_model");
  }
  if ((p.scope == "user" || p.scope == "user_model") && p.userId.empty()) {
    throw ApiError(400, "invalid_argument", "user_id is required for this scope");
  }
  if ((p.scope == "model" || p.scope == "user_model") && trim(p.modelPattern).empty()) {
    throw ApiError(400, "invalid_argument", "model_pattern is required for this scope");
  }
  if (p.scope == "global" || p.scope == "user") {
    if (trim(p.modelPattern).empty()) {
      // wildcard default handled by caller
    }
  }
  if (p.maxAttempts < 1 || p.maxAttempts > 20) {
    throw ApiError(400, "invalid_argument", "max_attempts must be in 1..20");
  }
  if (p.strategy != "priority_weighted") {
    throw ApiError(400, "invalid_argument", "Unsupported routing strategy");
  }
}

} // namespace

Json::Value templateToJson(const ProviderTemplate& t) {
  Json::Value j(Json::objectValue);
  j["id"] = t.id;
  j["name"] = t.name;
  j["protocol"] = t.protocol;
  j["base_url"] = t.baseUrl;
  j["auth_style"] = t.authStyle;
  Json::Value mm;
  if (!tryParseJson(t.modelMappingJson, mm)) mm = Json::Value(Json::objectValue);
  j["model_mapping"] = mm;
  Json::Value caps;
  if (!tryParseJson(t.capabilitiesJson, caps)) caps = Json::Value(Json::objectValue);
  j["capabilities"] = caps;
  Json::Value hdrs;
  if (!tryParseJson(t.nonsecretHeadersJson, hdrs)) hdrs = Json::Value(Json::objectValue);
  j["nonsecret_headers"] = hdrs;
  j["config_version"] = t.configVersion;
  j["created_at"] = t.createdAt;
  j["updated_at"] = t.updatedAt;
  return j;
}

Json::Value accountToJson(const ProviderAccount& a) {
  Json::Value j(Json::objectValue);
  j["id"] = a.id;
  j["template_id"] = a.templateId;
  j["name"] = a.name;
  j["endpoint"] = a.endpoint;
  j["priority"] = a.priority;
  j["weight"] = a.weight;
  j["status"] = a.status;
  Json::Value cfg;
  if (!tryParseJson(a.nonsecretConfigJson, cfg)) cfg = Json::Value(Json::objectValue);
  j["nonsecret_config"] = cfg;
  j["balance_micros"] = a.balanceMicros ? Json::Value(static_cast<Json::Int64>(*a.balanceMicros))
                                        : Json::Value(Json::nullValue);
  j["balance_currency"] = a.balanceCurrency;
  j["last_checkin_at"] = a.lastCheckinAt;
  j["last_balance_at"] = a.lastBalanceAt;
  j["config_version"] = a.configVersion;
  j["created_at"] = a.createdAt;
  j["updated_at"] = a.updatedAt;
  return j;
}

Json::Value keyToPublicJson(const ProviderKey& k) {
  Json::Value j(Json::objectValue);
  j["id"] = k.id;
  j["account_id"] = k.accountId;
  j["name"] = k.name;
  j["prefix"] = k.keyPrefix;
  j["status"] = k.status;
  j["weight"] = k.weight;
  j["cooldown_until"] = k.cooldownUntil.empty() ? Json::Value(Json::nullValue)
                                               : Json::Value(k.cooldownUntil);
  j["last_error"] = k.lastError;
  j["last_used_at"] = k.lastUsedAt.empty() ? Json::Value(Json::nullValue)
                                           : Json::Value(k.lastUsedAt);
  j["consecutive_failures"] = k.consecutiveFailures;
  j["created_at"] = k.createdAt;
  j["updated_at"] = k.updatedAt;
  return j;
}

Json::Value routingPolicyToJson(const RoutingPolicy& p) {
  Json::Value j(Json::objectValue);
  j["id"] = p.id;
  j["name"] = p.name;
  j["scope"] = p.scope;
  j["user_id"] = p.userId.empty() ? Json::Value(Json::nullValue) : Json::Value(p.userId);
  j["model_pattern"] = p.modelPattern;
  j["strategy"] = p.strategy;
  j["max_attempts"] = p.maxAttempts;
  Json::Value cfg;
  if (!tryParseJson(p.configJson, cfg)) cfg = Json::Value(Json::objectValue);
  j["config"] = cfg;
  j["enabled"] = p.enabled;
  j["config_version"] = p.configVersion;
  j["created_at"] = p.createdAt;
  j["updated_at"] = p.updatedAt;
  return j;
}

Json::Value quotaPolicyToJson(const QuotaPolicy& q) {
  Json::Value j(Json::objectValue);
  j["id"] = q.id;
  j["user_id"] = q.userId;
  j["max_concurrent"] = q.maxConcurrent;
  j["max_requests_per_minute"] = q.maxRequestsPerMinute;
  j["config_version"] = q.configVersion;
  j["created_at"] = q.createdAt;
  j["updated_at"] = q.updatedAt;
  return j;
}

// ---------- Templates ----------

std::vector<ProviderTemplate> ProviderStore::listTemplates() {
  auto rows = db_.query("SELECT * FROM provider_templates ORDER BY created_at ASC");
  std::vector<ProviderTemplate> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(templateFromRow(r));
  return out;
}

std::optional<ProviderTemplate> ProviderStore::getTemplate(const std::string& id) {
  auto row = db_.queryOne("SELECT * FROM provider_templates WHERE id = ?", {SqlValue::text(id)});
  if (!row) return std::nullopt;
  return templateFromRow(*row);
}

ProviderTemplate ProviderStore::createTemplate(ProviderTemplate t) {
  if (t.id == "default") t.id = newId();
  validateTemplate(t, protocolValidator);
  if (t.id.empty()) t.id = newId();
  t.modelMappingJson = parseJsonOrCheck(t.modelMappingJson, "{}");
  t.capabilitiesJson = parseJsonOrCheck(t.capabilitiesJson, "{}");
  t.nonsecretHeadersJson = parseJsonOrCheck(t.nonsecretHeadersJson, "{}");
  t.configVersion = 1;
  t.createdAt = nowIso();
  t.updatedAt = t.createdAt;
  try {
    db_.execute(
        "INSERT INTO provider_templates(id, name, protocol, base_url, auth_style, "
        "model_mapping_json, capabilities_json, nonsecret_headers_json, config_version, "
        "created_at, updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text(t.id), SqlValue::text(t.name), SqlValue::text(t.protocol),
         SqlValue::text(t.baseUrl), SqlValue::text(t.authStyle), SqlValue::text(t.modelMappingJson),
         SqlValue::text(t.capabilitiesJson), SqlValue::text(t.nonsecretHeadersJson),
         SqlValue::integer(t.configVersion), SqlValue::text(t.createdAt),
         SqlValue::text(t.updatedAt)});
  } catch (const SqliteError& e) {
    if ((e.code & 0xff) == SQLITE_CONSTRAINT) {
      throw ApiError(409, "conflict", "Template already exists");
    }
    throw;
  }
  return t;
}

ProviderTemplate ProviderStore::updateTemplate(const std::string& id, ProviderTemplate t) {
  if (id == "default") {
    throw ApiError(400, "default_template_immutable", "Default provider template cannot be modified");
  }
  validateTemplate(t, protocolValidator);
  Transaction txn(db_);
  auto existing = getTemplate(id);
  if (!existing) throw ApiError(404, "not_found", "Provider template not found");
  t.id = id;
  t.modelMappingJson = parseJsonOrCheck(t.modelMappingJson, "{}");
  t.capabilitiesJson = parseJsonOrCheck(t.capabilitiesJson, "{}");
  t.nonsecretHeadersJson = parseJsonOrCheck(t.nonsecretHeadersJson, "{}");
  t.configVersion = existing->configVersion + 1;
  t.createdAt = existing->createdAt;
  t.updatedAt = nowIso();
  db_.execute(
      "UPDATE provider_templates SET name=?, protocol=?, base_url=?, auth_style=?, "
      "model_mapping_json=?, capabilities_json=?, nonsecret_headers_json=?, config_version=?, "
      "updated_at=? WHERE id=?",
      {SqlValue::text(t.name), SqlValue::text(t.protocol), SqlValue::text(t.baseUrl),
       SqlValue::text(t.authStyle), SqlValue::text(t.modelMappingJson),
       SqlValue::text(t.capabilitiesJson), SqlValue::text(t.nonsecretHeadersJson),
       SqlValue::integer(t.configVersion), SqlValue::text(t.updatedAt), SqlValue::text(id)});
  txn.commit();
  return t;
}

void ProviderStore::deleteTemplate(const std::string& id) {
  if (id == "default") {
    throw ApiError(400, "default_template_immutable", "Default provider template cannot be deleted");
  }
  auto row = db_.queryOne("SELECT COUNT(*) AS c FROM provider_accounts WHERE template_id = ?",
                          {SqlValue::text(id)});
  if (row && rowInt(*row, "c") > 0) {
    throw ApiError(409, "template_in_use", "Template is referenced by provider accounts");
  }
  db_.execute("DELETE FROM provider_templates WHERE id = ?", {SqlValue::text(id)});
}

// ---------- Accounts ----------

std::vector<ProviderAccount> ProviderStore::listAccounts(const std::string& templateId) {
  std::vector<SqlRow> rows;
  if (templateId.empty()) {
    rows = db_.query("SELECT * FROM provider_accounts ORDER BY priority ASC, created_at ASC");
  } else {
    rows = db_.query(
        "SELECT * FROM provider_accounts WHERE template_id = ? ORDER BY priority ASC, "
        "created_at ASC",
        {SqlValue::text(templateId)});
  }
  std::vector<ProviderAccount> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(accountFromRow(r));
  return out;
}

std::optional<ProviderAccount> ProviderStore::getAccount(const std::string& id) {
  auto row = db_.queryOne("SELECT * FROM provider_accounts WHERE id = ?", {SqlValue::text(id)});
  if (!row) return std::nullopt;
  return accountFromRow(*row);
}

ProviderAccount ProviderStore::createAccount(ProviderAccount a) {
  validateAccount(a);
  if (a.templateId == "default") {
    throw ApiError(400, "default_template_reserved", "The default template cannot be assigned to an account");
  }
  if (!getTemplate(a.templateId)) {
    throw ApiError(404, "template_not_found", "Provider template not found");
  }
  if (a.id.empty()) a.id = newId();
  a.nonsecretConfigJson = parseJsonOrCheck(a.nonsecretConfigJson, "{}");
  a.configVersion = 1;
  a.createdAt = nowIso();
  a.updatedAt = a.createdAt;
  db_.execute(
      "INSERT INTO provider_accounts(id, template_id, name, endpoint, priority, weight, status, "
      "nonsecret_config_json, config_version, created_at, updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)",
      {SqlValue::text(a.id), SqlValue::text(a.templateId), SqlValue::text(a.name),
       a.endpoint.empty() ? SqlValue::null() : SqlValue::text(a.endpoint),
       SqlValue::integer(a.priority), SqlValue::integer(a.weight), SqlValue::text(a.status),
       SqlValue::text(a.nonsecretConfigJson), SqlValue::integer(a.configVersion),
       SqlValue::text(a.createdAt), SqlValue::text(a.updatedAt)});
  return a;
}

ProviderAccount ProviderStore::updateAccount(const std::string& id, ProviderAccount a) {
  validateAccount(a);
  Transaction txn(db_);
  auto existing = getAccount(id);
  if (!existing) throw ApiError(404, "not_found", "Provider account not found");
  if (a.templateId == "default") {
    throw ApiError(400, "default_template_reserved", "The default template cannot be assigned to an account");
  }
  if (!getTemplate(a.templateId)) {
    throw ApiError(404, "template_not_found", "Provider template not found");
  }
  a.id = id;
  a.nonsecretConfigJson = parseJsonOrCheck(a.nonsecretConfigJson, "{}");
  a.configVersion = existing->configVersion + 1;
  a.createdAt = existing->createdAt;
  a.updatedAt = nowIso();
  db_.execute(
      "UPDATE provider_accounts SET template_id=?, name=?, endpoint=?, priority=?, weight=?, "
      "status=?, nonsecret_config_json=?, config_version=?, updated_at=? WHERE id=?",
      {SqlValue::text(a.templateId), SqlValue::text(a.name),
       a.endpoint.empty() ? SqlValue::null() : SqlValue::text(a.endpoint),
       SqlValue::integer(a.priority), SqlValue::integer(a.weight), SqlValue::text(a.status),
       SqlValue::text(a.nonsecretConfigJson), SqlValue::integer(a.configVersion),
       SqlValue::text(a.updatedAt), SqlValue::text(id)});
  txn.commit();
  return a;
}

void ProviderStore::deleteAccount(const std::string& id) {
  db_.execute("DELETE FROM provider_accounts WHERE id = ?", {SqlValue::text(id)});
}

void ProviderStore::updateAccountHealth(const std::string& accountId,
                                        const std::optional<int64_t>& balanceMicros,
                                        const std::string& balanceCurrency,
                                        const std::string& lastCheckinAt,
                                        const std::string& lastBalanceAt) {
  auto existing = getAccount(accountId);
  if (!existing) return;
  db_.execute(
      "UPDATE provider_accounts SET balance_micros = COALESCE(?, balance_micros), "
      "balance_currency = COALESCE(NULLIF(?, ''), balance_currency), "
      "last_checkin_at = COALESCE(NULLIF(?, ''), last_checkin_at), "
      "last_balance_at = COALESCE(NULLIF(?, ''), last_balance_at), updated_at = ? WHERE id = ?",
      {balanceMicros ? SqlValue::integer(*balanceMicros) : SqlValue::null(),
       SqlValue::text(balanceCurrency), SqlValue::text(lastCheckinAt),
       SqlValue::text(lastBalanceAt), SqlValue::text(nowIso()), SqlValue::text(accountId)});
}

// ---------- Keys ----------

std::vector<ProviderKey> ProviderStore::listKeys(const std::string& accountId) {
  auto rows = db_.query(
      "SELECT * FROM provider_keys WHERE account_id = ? ORDER BY created_at ASC, id ASC",
      {SqlValue::text(accountId)});
  std::vector<ProviderKey> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(keyFromRow(r));
  return out;
}

std::optional<ProviderKey> ProviderStore::getKey(const std::string& id) {
  auto row = db_.queryOne("SELECT * FROM provider_keys WHERE id = ?", {SqlValue::text(id)});
  if (!row) return std::nullopt;
  return keyFromRow(*row);
}

ProviderKey ProviderStore::createKey(ProviderKey k) {
  if (k.accountId.empty() || !getAccount(k.accountId)) {
    throw ApiError(404, "account_not_found", "Provider account not found");
  }
  if (k.keyCiphertext.empty()) throw ApiError(400, "invalid_argument", "key secret required");
  if (k.weight < 1) throw ApiError(400, "invalid_argument", "weight must be >= 1");
  if (k.status != "active" && k.status != "disabled") {
    k.status = "active";
  }
  if (k.id.empty()) k.id = newId();
  k.createdAt = nowIso();
  k.updatedAt = k.createdAt;
  db_.execute(
      "INSERT INTO provider_keys(id, account_id, name, key_ciphertext, key_prefix, status, "
      "weight, created_at, updated_at) VALUES(?,?,?,?,?,?,?,?,?)",
      {SqlValue::text(k.id), SqlValue::text(k.accountId), SqlValue::text(k.name),
       SqlValue::text(k.keyCiphertext), SqlValue::text(k.keyPrefix), SqlValue::text(k.status),
       SqlValue::integer(k.weight), SqlValue::text(k.createdAt), SqlValue::text(k.updatedAt)});
  return k;
}

ProviderKey ProviderStore::updateKeyMeta(const std::string& id,
                                         const std::optional<std::string>& status,
                                         const std::optional<int>& weight) {
  auto existing = getKey(id);
  if (!existing) throw ApiError(404, "not_found", "Provider key not found");
  std::string newStatus = status.value_or(existing->status);
  int newWeight = weight.value_or(existing->weight);
  if (newStatus != "active" && newStatus != "disabled" && newStatus != "invalid") {
    throw ApiError(400, "invalid_argument", "Invalid key status");
  }
  if (newWeight < 1) throw ApiError(400, "invalid_argument", "weight must be >= 1");
  existing->status = newStatus;
  existing->weight = newWeight;
  existing->updatedAt = nowIso();
  if (newStatus == "active") {
    existing->cooldownUntil.clear();
    existing->lastError.clear();
    existing->consecutiveFailures = 0;
  }
  db_.execute(
      "UPDATE provider_keys SET status=?, weight=?, cooldown_until=?, last_error=?, "
      "consecutive_failures=?, updated_at=? WHERE id=?",
      {SqlValue::text(existing->status), SqlValue::integer(existing->weight),
       existing->cooldownUntil.empty() ? SqlValue::null() : SqlValue::text(existing->cooldownUntil),
       existing->lastError.empty() ? SqlValue::null() : SqlValue::text(existing->lastError),
       SqlValue::integer(existing->consecutiveFailures), SqlValue::text(existing->updatedAt),
       SqlValue::text(id)});
  return *existing;
}

void ProviderStore::markKeySuccess(const std::string& id) {
  std::string now = nowIso();
  db_.execute(
      "UPDATE provider_keys SET cooldown_until = NULL, last_error = NULL, "
      "consecutive_failures = 0, last_used_at = ?, updated_at = ? WHERE id = ?",
      {SqlValue::text(now), SqlValue::text(now), SqlValue::text(id)});
}

void ProviderStore::markKeyFailure(const std::string& id, const std::string& error,
                                   bool authFailure, int maxConsecutiveFailures,
                                   const std::string& cooldownUntil) {
  auto existing = getKey(id);
  if (!existing) return;
  int failures = existing->consecutiveFailures + 1;
  bool invalid = authFailure || failures >= maxConsecutiveFailures;
  std::string now = nowIso();
  db_.execute(
      "UPDATE provider_keys SET status = ?, consecutive_failures = ?, cooldown_until = ?, "
      "last_error = ?, last_used_at = ?, updated_at = ? WHERE id = ?",
      {SqlValue::text(invalid ? "invalid" : existing->status), SqlValue::integer(failures),
       (invalid || cooldownUntil.empty()) ? SqlValue::null() : SqlValue::text(cooldownUntil),
       SqlValue::text(sanitizeForLog(error, 300)), SqlValue::text(now), SqlValue::text(now),
       SqlValue::text(id)});
}

void ProviderStore::deleteKey(const std::string& id) {
  auto row = db_.queryOne("SELECT COUNT(*) AS c FROM request_attempts WHERE provider_key_id = ?",
                          {SqlValue::text(id)});
  if (row && rowInt(*row, "c") > 0) {
    auto existing = getKey(id);
    if (!existing) throw ApiError(404, "not_found", "Provider key not found");
    db_.execute("UPDATE provider_keys SET status = 'disabled', updated_at = ? WHERE id = ?",
                {SqlValue::text(nowIso()), SqlValue::text(id)});
    return;
  }
  db_.execute("DELETE FROM provider_keys WHERE id = ?", {SqlValue::text(id)});
}

// ---------- Routing policies ----------

std::vector<RoutingPolicy> ProviderStore::listRoutingPolicies() {
  auto rows = db_.query("SELECT * FROM routing_policies ORDER BY created_at DESC");
  std::vector<RoutingPolicy> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(policyFromRow(r));
  return out;
}

std::optional<RoutingPolicy> ProviderStore::getRoutingPolicy(const std::string& id) {
  auto row = db_.queryOne("SELECT * FROM routing_policies WHERE id = ?", {SqlValue::text(id)});
  if (!row) return std::nullopt;
  return policyFromRow(*row);
}

std::vector<RoutingPolicy> ProviderStore::listEnabledRoutingPolicies() {
  auto rows = db_.query("SELECT * FROM routing_policies WHERE enabled = 1");
  std::vector<RoutingPolicy> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(policyFromRow(r));
  return out;
}

RoutingPolicy ProviderStore::createRoutingPolicy(RoutingPolicy p) {
  if (p.modelPattern.empty()) p.modelPattern = "*";
  validatePolicy(p);
  if (p.id.empty()) p.id = newId();
  p.configJson = parseJsonOrCheck(p.configJson, "{}");
  p.enabled = true;
  p.configVersion = 1;
  p.createdAt = nowIso();
  p.updatedAt = p.createdAt;
  try {
    db_.execute(
        "INSERT INTO routing_policies(id, name, scope, user_id, model_pattern, strategy, "
        "max_attempts, config_json, enabled, config_version, created_at, updated_at) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text(p.id), SqlValue::text(p.name), SqlValue::text(p.scope),
         p.userId.empty() ? SqlValue::null() : SqlValue::text(p.userId),
         SqlValue::text(p.modelPattern), SqlValue::text(p.strategy),
         SqlValue::integer(p.maxAttempts), SqlValue::text(p.configJson),
         SqlValue::integer(p.enabled ? 1 : 0), SqlValue::integer(p.configVersion),
         SqlValue::text(p.createdAt), SqlValue::text(p.updatedAt)});
  } catch (const SqliteError& e) {
    if ((e.code & 0xff) == SQLITE_CONSTRAINT) {
      throw ApiError(400, "invalid_reference", "Routing policy references an invalid user");
    }
    throw;
  }
  return p;
}

RoutingPolicy ProviderStore::updateRoutingPolicy(const std::string& id, RoutingPolicy p) {
  Transaction txn(db_);
  auto existing = getRoutingPolicy(id);
  if (!existing) throw ApiError(404, "not_found", "Routing policy not found");
  p.id = id;
  if (p.modelPattern.empty()) p.modelPattern = "*";
  validatePolicy(p);
  p.configJson = parseJsonOrCheck(p.configJson, "{}");
  p.configVersion = existing->configVersion + 1;
  p.createdAt = existing->createdAt;
  p.updatedAt = nowIso();
  db_.execute(
      "UPDATE routing_policies SET name=?, scope=?, user_id=?, model_pattern=?, strategy=?, "
      "max_attempts=?, config_json=?, enabled=?, config_version=?, updated_at=? WHERE id=?",
      {SqlValue::text(p.name), SqlValue::text(p.scope),
       p.userId.empty() ? SqlValue::null() : SqlValue::text(p.userId),
       SqlValue::text(p.modelPattern), SqlValue::text(p.strategy),
       SqlValue::integer(p.maxAttempts), SqlValue::text(p.configJson),
       SqlValue::integer(p.enabled ? 1 : 0), SqlValue::integer(p.configVersion),
       SqlValue::text(p.updatedAt), SqlValue::text(id)});
  txn.commit();
  return p;
}

void ProviderStore::deleteRoutingPolicy(const std::string& id) {
  db_.execute("DELETE FROM routing_policies WHERE id = ?", {SqlValue::text(id)});
}

// ---------- Quota policies ----------

std::optional<QuotaPolicy> ProviderStore::getQuotaPolicyForUser(const std::string& userId) {
  auto row = db_.queryOne("SELECT * FROM quota_policies WHERE user_id = ?",
                          {SqlValue::text(userId)});
  if (!row) return std::nullopt;
  return quotaFromRow(*row);
}

QuotaPolicy ProviderStore::upsertQuotaPolicy(const std::string& userId, int maxConcurrent,
                                             int maxRequestsPerMinute) {
  if (maxConcurrent < 1 || maxRequestsPerMinute < 1) {
    throw ApiError(400, "invalid_argument", "Quota limits must be >= 1");
  }
  Transaction txn(db_);
  auto existing = getQuotaPolicyForUser(userId);
  QuotaPolicy q;
  std::string now = nowIso();
  if (existing) {
    q = *existing;
    q.maxConcurrent = maxConcurrent;
    q.maxRequestsPerMinute = maxRequestsPerMinute;
    q.configVersion += 1;
    q.updatedAt = now;
    db_.execute(
        "UPDATE quota_policies SET max_concurrent=?, max_requests_per_minute=?, "
        "config_version=?, updated_at=? WHERE user_id=?",
        {SqlValue::integer(q.maxConcurrent), SqlValue::integer(q.maxRequestsPerMinute),
         SqlValue::integer(q.configVersion), SqlValue::text(q.updatedAt),
         SqlValue::text(userId)});
  } else {
    q.id = newId();
    q.userId = userId;
    q.maxConcurrent = maxConcurrent;
    q.maxRequestsPerMinute = maxRequestsPerMinute;
    q.configVersion = 1;
    q.createdAt = now;
    q.updatedAt = now;
    try {
      db_.execute(
          "INSERT INTO quota_policies(id, user_id, max_concurrent, max_requests_per_minute, "
          "config_version, created_at, updated_at) VALUES(?,?,?,?,?,?,?)",
          {SqlValue::text(q.id), SqlValue::text(userId), SqlValue::integer(q.maxConcurrent),
           SqlValue::integer(q.maxRequestsPerMinute), SqlValue::integer(q.configVersion),
           SqlValue::text(q.createdAt), SqlValue::text(q.updatedAt)});
    } catch (const SqliteError& e) {
      if ((e.code & 0xff) == SQLITE_CONSTRAINT) {
        throw ApiError(404, "user_not_found", "User not found");
      }
      throw;
    }
  }
  txn.commit();
  return q;
}

} // namespace mr
