#include "matrixrouter/provider/store.h"

#include <algorithm>
#include <cctype>
#include <set>

#include <sqlite3.h>

#include "matrixrouter/core/util.h"
#include "matrixrouter/protocol/normalized.h"
#include "matrixrouter/provider/config.h"
#include "matrixrouter/transport/upstream.h"

namespace mr {
namespace {

std::string parseJsonOrCheck(const std::string& in, const char* def) {
  std::string s = trim(in);
  if (s.empty()) return def;
  Json::Value v;
  if (!tryParseJson(s, v)) throw ApiError(400, "invalid_json", "Invalid JSON field");
  return dumpJson(v);
}

Json::Value parseJsonOrObject(const std::string& in, const char* field) {
  std::string s = trim(in);
  if (s.empty()) return Json::Value(Json::objectValue);
  Json::Value v;
  if (!tryParseJson(s, v) || !v.isObject()) {
    throw ApiError(400, "invalid_argument", std::string(field) + " must be a JSON object");
  }
  return v;
}

void validateUrl(const std::string& url, const char* field) {
  if (!(startsWith(url, "http://") || startsWith(url, "https://") || startsWith(url, "ws://") ||
        startsWith(url, "wss://"))) {
    throw ApiError(400, "invalid_url", std::string(field) + " must be an http(s) or ws(s) URL");
  }
}

void validateAuthStyle(const std::string& style, bool allowEmpty) {
  if (style.empty() && allowEmpty) return;
  if (style != "bearer" && style != "x-api-key") {
    throw ApiError(400, "invalid_argument", "auth_style must be bearer or x-api-key");
  }
}

void validateHeaders(const Json::Value& headers) {
  if (!headers.isObject()) {
    throw ApiError(400, "invalid_argument", "nonsecret_headers must be a JSON object");
  }
  for (const auto& name : headers.getMemberNames()) {
    if (!headers[name].isString() || !isValidHeaderField(name, headers[name].asString())) {
      throw ApiError(400, "invalid_header",
                     "nonsecret_headers contains an invalid header name or value");
    }
  }
}

void validateLayerConfig(const Json::Value& cfg) {
  if (!cfg.isObject()) throw ApiError(400, "invalid_argument", "config must be a JSON object");
  if (cfg.isMember("headers")) validateHeaders(cfg["headers"]);
  if (cfg.isMember("capabilities") && !cfg["capabilities"].isObject()) {
    throw ApiError(400, "invalid_argument", "capabilities must be a JSON object");
  }
  if (cfg.isMember("model_mapping")) {
    if (!cfg["model_mapping"].isObject()) {
      throw ApiError(400, "invalid_argument", "model_mapping must be a JSON object");
    }
    for (const auto& name : cfg["model_mapping"].getMemberNames()) {
      if (!cfg["model_mapping"][name].isString() ||
          cfg["model_mapping"][name].asString().empty()) {
        throw ApiError(400, "invalid_argument",
                       "model_mapping values must be non-empty strings");
      }
    }
  }
  auto checkObj = [&](const char* key) {
    if (cfg.isMember(key) && !cfg[key].isObject()) {
      throw ApiError(400, "invalid_argument", std::string(key) + " must be a JSON object");
    }
  };
  checkObj("timeouts");
  checkObj("retry");
  checkObj("compaction");
  if (cfg["timeouts"].isObject()) {
    for (const char* k : {"connect_ms", "ttft_ms", "idle_ms", "total_ms"}) {
      if (cfg["timeouts"].isMember(k) &&
          (!cfg["timeouts"][k].isIntegral() || cfg["timeouts"][k].asInt64() < 0 ||
           cfg["timeouts"][k].asInt64() > 86400000)) {
        throw ApiError(400, "invalid_argument",
                       std::string("timeouts.") + k + " must be a non-negative integer");
      }
    }
  }
  if (cfg["retry"].isObject()) {
    if (cfg["retry"].isMember("max_attempts") &&
        (!cfg["retry"]["max_attempts"].isIntegral() ||
         cfg["retry"]["max_attempts"].asInt64() < 1 ||
         cfg["retry"]["max_attempts"].asInt64() > 20)) {
      throw ApiError(400, "invalid_argument", "retry.max_attempts must be in 1..20");
    }
    for (const char* k : {"backoff_ms", "max_backoff_ms"}) {
      if (cfg["retry"].isMember(k) &&
          (!cfg["retry"][k].isIntegral() || cfg["retry"][k].asInt64() < 0 ||
           cfg["retry"][k].asInt64() > 600000)) {
        throw ApiError(400, "invalid_argument",
                       std::string("retry.") + k + " must be a non-negative integer");
      }
    }
    if (cfg["retry"].isMember("backoff_multiplier") &&
        (!cfg["retry"]["backoff_multiplier"].isNumeric() ||
         cfg["retry"]["backoff_multiplier"].asDouble() < 1.0 ||
         cfg["retry"]["backoff_multiplier"].asDouble() > 10.0)) {
      throw ApiError(400, "invalid_argument", "retry.backoff_multiplier must be in 1..10");
    }
  }
  if (cfg["compaction"].isObject()) {
    const auto& c = cfg["compaction"];
    if (c.isMember("max_items") &&
        (!c["max_items"].isIntegral() || c["max_items"].asInt64() < 2)) {
      throw ApiError(400, "invalid_argument", "compaction.max_items must be >= 2");
    }
    if (c.isMember("keep_recent_items") &&
        (!c["keep_recent_items"].isIntegral() || c["keep_recent_items"].asInt64() < 0)) {
      throw ApiError(400, "invalid_argument", "compaction.keep_recent_items must be >= 0");
    }
    if (c.isMember("max_items") && c.isMember("keep_recent_items") &&
        c["keep_recent_items"].asInt64() >= c["max_items"].asInt64()) {
      throw ApiError(400, "invalid_argument",
                     "compaction.keep_recent_items must be < max_items");
    }
  }
}

std::vector<std::string> parseStringArrayField(const std::string& json, const char* field) {
  std::vector<std::string> out;
  std::string s = trim(json);
  if (s.empty()) return out;
  Json::Value arr;
  if (!tryParseJson(s, arr) || !arr.isArray()) {
    throw ApiError(400, "invalid_argument", std::string(field) + " must be a JSON array");
  }
  for (const auto& item : arr) {
    if (item.isString() && !trim(item.asString()).empty()) out.push_back(item.asString());
  }
  return out;
}

std::string dumpStringArray(const std::vector<std::string>& v) {
  Json::Value arr(Json::arrayValue);
  for (const auto& s : v) arr.append(s);
  return dumpJson(arr);
}

std::vector<std::string> normalizeProtocols(const std::vector<std::string>& raw,
                                            const std::function<bool(const std::string&)>&
                                                pluginValidator) {
  std::vector<std::string> out;
  for (const auto& r : raw) {
    std::string c = canonicalProtocolChoice(r);
    if (c.empty()) continue;
    if (!isBuiltinProtocolChoice(c) && (!pluginValidator || !pluginValidator(c))) {
      throw ApiError(400, "invalid_protocol", "Unsupported provider protocol: " + c);
    }
    if (std::find(out.begin(), out.end(), c) == out.end()) out.push_back(c);
  }
  return out;
}

Json::Value configFromTemplateColumns(const std::string& headersJson,
                                      const std::string& capabilitiesJson,
                                      const std::string& modelMappingJson) {
  Json::Value cfg(Json::objectValue);
  Json::Value headers;
  if (tryParseJson(headersJson, headers) && headers.isObject()) cfg["headers"] = headers;
  else cfg["headers"] = Json::Value(Json::objectValue);
  Json::Value caps;
  if (tryParseJson(capabilitiesJson, caps) && caps.isObject()) {
    caps.removeMember("models");
    cfg["capabilities"] = caps;
  } else {
    cfg["capabilities"] = Json::Value(Json::objectValue);
  }
  Json::Value mapping;
  if (tryParseJson(modelMappingJson, mapping) && mapping.isObject()) {
    cfg["model_mapping"] = mapping;
  } else {
    cfg["model_mapping"] = Json::Value(Json::objectValue);
  }
  return cfg;
}

Json::Value canonicalTemplateConfig(ProviderTemplate t) {
  Json::Value cfg(Json::objectValue);
  if (!trim(t.configJson).empty()) {
    Json::Value parsed;
    if (!tryParseJson(t.configJson, parsed) || !parsed.isObject()) {
      throw ApiError(400, "invalid_argument", "Template config must be a JSON object");
    }
    cfg = parsed;
  }
  if (!cfg.isMember("headers") || !cfg["headers"].isObject()) {
    Json::Value headers;
    if (tryParseJson(t.nonsecretHeadersJson, headers) && headers.isObject())
      cfg["headers"] = headers;
    else cfg["headers"] = Json::Value(Json::objectValue);
  }
  if (!cfg.isMember("capabilities") || !cfg["capabilities"].isObject()) {
    Json::Value caps;
    if (tryParseJson(t.capabilitiesJson, caps) && caps.isObject()) {
      caps.removeMember("models");
      cfg["capabilities"] = caps;
    } else {
      cfg["capabilities"] = Json::Value(Json::objectValue);
    }
  } else if (cfg["capabilities"].isObject()) {
    cfg["capabilities"].removeMember("models");
  }
  if (!cfg.isMember("model_mapping") || !cfg["model_mapping"].isObject()) {
    Json::Value mapping;
    if (tryParseJson(t.modelMappingJson, mapping) && mapping.isObject())
      cfg["model_mapping"] = mapping;
    else cfg["model_mapping"] = Json::Value(Json::objectValue);
  }
  cfg["headers"] = cfg["headers"].isObject() ? cfg["headers"] : Json::Value(Json::objectValue);
  cfg["capabilities"] =
      cfg["capabilities"].isObject() ? cfg["capabilities"] : Json::Value(Json::objectValue);
  cfg["model_mapping"] =
      cfg["model_mapping"].isObject() ? cfg["model_mapping"] : Json::Value(Json::objectValue);
  validateLayerConfig(cfg);
  return cfg;
}

ProviderTemplate templateBaseFromRow(const SqlRow& r) {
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

void applyTemplateConfig(ProviderTemplate& t, const std::optional<SqlRow>& cfgRow) {
  Json::Value cfg;
  if (cfgRow) {
    if (!tryParseJson(rowText(*cfgRow, "config_json", "{}"), cfg) || !cfg.isObject())
      cfg = Json::Value(Json::objectValue);
  } else {
    cfg = configFromTemplateColumns(t.nonsecretHeadersJson, t.capabilitiesJson,
                                    t.modelMappingJson);
  }
  if (!cfg.isMember("headers") || !cfg["headers"].isObject())
    cfg["headers"] = Json::Value(Json::objectValue);
  if (!cfg.isMember("capabilities") || !cfg["capabilities"].isObject())
    cfg["capabilities"] = Json::Value(Json::objectValue);
  else if (cfg["capabilities"].isObject()) cfg["capabilities"].removeMember("models");
  if (!cfg.isMember("model_mapping") || !cfg["model_mapping"].isObject())
    cfg["model_mapping"] = Json::Value(Json::objectValue);
  t.configJson = dumpJson(cfg);
  t.nonsecretHeadersJson = dumpJson(cfg["headers"]);
  t.capabilitiesJson = dumpJson(cfg["capabilities"]);
  t.modelMappingJson = dumpJson(cfg["model_mapping"]);
}

struct LegacyTemplateFields {
  std::string protocol;
  std::string baseUrl;
  std::string authStyle;
  std::string modelMappingJson;
  std::string capabilitiesJson;
};

std::optional<LegacyTemplateFields> loadLegacyTemplateFields(SqliteDb& db,
                                                             const std::string& id) {
  auto row = db.queryOne(
      "SELECT protocol, base_url, auth_style, model_mapping_json, capabilities_json "
      "FROM provider_templates WHERE id = ?",
      {SqlValue::text(id)});
  if (!row) return std::nullopt;
  LegacyTemplateFields f;
  f.protocol = rowText(*row, "protocol");
  f.baseUrl = rowText(*row, "base_url");
  f.authStyle = rowText(*row, "auth_style", "bearer");
  f.modelMappingJson = rowText(*row, "model_mapping_json", "{}");
  f.capabilitiesJson = rowText(*row, "capabilities_json", "{}");
  return f;
}

ProviderAccount accountBaseFromRow(const SqlRow& r) {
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

void applyAccountSettings(ProviderAccount& a, const std::optional<SqlRow>& settings) {
  if (settings) {
    a.templateIds = parseStringArrayField(rowText(*settings, "template_ids_json", "[]"),
                                          "template_ids");
    a.baseUrls =
        parseStringArrayField(rowText(*settings, "base_urls_json", "[]"), "base_urls");
    a.authStyle = rowText(*settings, "auth_style", "bearer");
    if (a.authStyle.empty()) a.authStyle = "bearer";
    std::vector<std::string> protoRaw =
        parseStringArrayField(rowText(*settings, "protocols_json", "[]"), "protocols");
    a.protocols.clear();
    for (const auto& p : protoRaw) {
      std::string c = canonicalProtocolChoice(p);
      if (!c.empty() && std::find(a.protocols.begin(), a.protocols.end(), c) ==
                            a.protocols.end())
        a.protocols.push_back(c);
    }
    a.modelsJson = rowText(*settings, "models_json", "[]");
    if (trim(a.modelsJson).empty()) a.modelsJson = "[]";
    a.taskConfigJson = rowText(*settings, "task_config_json", "{}");
    a.configJson = rowText(*settings, "config_json", "{}");
    a.templateId = a.templateIds.empty() ? std::string() : a.templateIds.front();
  } else {
    // Dual-read fallback for rows without side settings.
    a.templateIds.clear();
    if (!a.templateId.empty()) a.templateIds.push_back(a.templateId);
    a.baseUrls.clear();
    if (!trim(a.endpoint).empty()) a.baseUrls.push_back(trim(a.endpoint));
    a.authStyle = "bearer";
    a.protocols.clear();
    a.modelsJson = "[]";
    a.taskConfigJson =
        trim(a.nonsecretConfigJson).empty() ? "{}" : a.nonsecretConfigJson;
    a.configJson = "{}";
  }
}

ProviderKey keyBaseFromRow(const SqlRow& r) {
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

void applyKeySettings(ProviderKey& k, const std::optional<SqlRow>& settings) {
  if (!settings) return;
  std::vector<std::string> raw = parseStringArrayField(
      rowText(*settings, "protocols_json", "[]"), "protocols");
  k.protocols.clear();
  for (const auto& p : raw) {
    std::string c = canonicalProtocolChoice(p);
    if (!c.empty() && std::find(k.protocols.begin(), k.protocols.end(), c) == k.protocols.end())
      k.protocols.push_back(c);
  }
  k.modelsJson = rowText(*settings, "models_json", "[]");
  if (trim(k.modelsJson).empty()) k.modelsJson = "[]";
  k.baseUrl = rowText(*settings, "base_url");
  k.authStyle = rowText(*settings, "auth_style");
  k.configJson = rowText(*settings, "config_json", "{}");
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
  if (!t.protocol.empty()) {
    Protocol p;
    if (!tryParseProtocolName(t.protocol, p)) {
      if (!pluginValidator || !pluginValidator(t.protocol)) {
        throw ApiError(400, "invalid_protocol", "Unsupported provider protocol");
      }
    }
  }
  if (!t.baseUrl.empty()) validateUrl(t.baseUrl, "base_url");
  validateAuthStyle(t.authStyle.empty() ? "bearer" : t.authStyle, true);
  canonicalTemplateConfig(t);
}

void validateAccount(const ProviderAccount& a,
                     const std::function<bool(const std::string&)>& pluginValidator) {
  if (trim(a.name).empty()) throw ApiError(400, "invalid_argument", "Account name is required");
  if (a.weight < 1) throw ApiError(400, "invalid_argument", "weight must be >= 1");
  if (a.status != "active" && a.status != "disabled") {
    throw ApiError(400, "invalid_argument", "Invalid account status");
  }
  if (!a.endpoint.empty()) validateUrl(a.endpoint, "endpoint");
  if (a.baseUrls.empty()) {
    throw ApiError(400, "invalid_argument", "base_urls must contain at least one URL");
  }
  for (const auto& u : a.baseUrls) {
    if (trim(u).empty()) throw ApiError(400, "invalid_argument", "base_urls contains an empty URL");
    validateUrl(trim(u), "base_urls");
  }
  validateAuthStyle(a.authStyle.empty() ? "bearer" : a.authStyle, false);
  normalizeProtocols(a.protocols, pluginValidator);
  bool ok = false;
  normalizeModelsJson(parseJson(trim(a.modelsJson).empty() ? "[]" : a.modelsJson), &ok);
  if (!ok) {
    throw ApiError(400, "invalid_argument",
                   "models must be an array of strings or {name, upstream} objects");
  }
  parseJsonOrObject(a.taskConfigJson, "task_config");
  Json::Value cfg = parseJsonOrObject(a.configJson, "config");
  validateLayerConfig(cfg);
}

void validateKey(const ProviderKey& k,
                 const std::function<bool(const std::string&)>& pluginValidator) {
  if (k.weight < 1) throw ApiError(400, "invalid_argument", "weight must be >= 1");
  if (k.status != "active" && k.status != "disabled" && k.status != "invalid") {
    throw ApiError(400, "invalid_argument", "Invalid key status");
  }
  if (!k.baseUrl.empty()) validateUrl(k.baseUrl, "base_url");
  validateAuthStyle(k.authStyle, true);
  normalizeProtocols(k.protocols, pluginValidator);
  bool ok = false;
  normalizeModelsJson(parseJson(trim(k.modelsJson).empty() ? "[]" : k.modelsJson), &ok);
  if (!ok) {
    throw ApiError(400, "invalid_argument",
                   "models must be an array of strings or {name, upstream} objects");
  }
  Json::Value cfg = parseJsonOrObject(k.configJson, "config");
  validateLayerConfig(cfg);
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
  // Legacy fields are returned read-only during the dual-read release.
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
  j["headers"] = hdrs;
  Json::Value cfg;
  if (!tryParseJson(t.configJson, cfg) || !cfg.isObject()) cfg = Json::Value(Json::objectValue);
  j["timeouts"] = cfg.isMember("timeouts") && cfg["timeouts"].isObject()
                      ? cfg["timeouts"]
                      : Json::Value(Json::objectValue);
  j["retry"] = cfg.isMember("retry") && cfg["retry"].isObject()
                   ? cfg["retry"]
                   : Json::Value(Json::objectValue);
  j["compaction"] = cfg.isMember("compaction") && cfg["compaction"].isObject()
                        ? cfg["compaction"]
                        : Json::Value(Json::objectValue);
  j["config_version"] = t.configVersion;
  j["created_at"] = t.createdAt;
  j["updated_at"] = t.updatedAt;
  return j;
}

Json::Value accountToJson(const ProviderAccount& a) {
  Json::Value j(Json::objectValue);
  j["id"] = a.id;
  j["template_id"] = a.templateId;
  Json::Value tids(Json::arrayValue);
  for (const auto& id : a.templateIds) tids.append(id);
  j["template_ids"] = tids;
  j["name"] = a.name;
  j["endpoint"] = a.endpoint;
  Json::Value urls(Json::arrayValue);
  for (const auto& u : a.baseUrls) urls.append(u);
  j["base_urls"] = urls;
  j["auth_style"] = a.authStyle;
  Json::Value protos(Json::arrayValue);
  for (const auto& p : a.protocols) protos.append(p);
  j["protocols"] = protos;
  Json::Value models;
  if (!tryParseJson(a.modelsJson, models) || !models.isArray())
    models = Json::Value(Json::arrayValue);
  j["models"] = models;
  Json::Value taskCfg;
  if (!tryParseJson(a.taskConfigJson, taskCfg) || !taskCfg.isObject())
    taskCfg = Json::Value(Json::objectValue);
  for (auto* root : {&taskCfg, taskCfg.isMember("sidecar") ? &taskCfg["sidecar"] : nullptr}) {
    if (!root || !root->isObject()) continue;
    for (const char* type : {"checkin", "balance"}) {
      if (root->isMember(type) && (*root)[type].isObject()) {
        (*root)[type].removeMember("_sealed");
        (*root)[type].removeMember("_binding");
      }
    }
  }
  j["task_config"] = taskCfg;
  j["config"] =
      tryParseJson(a.configJson, taskCfg) && taskCfg.isObject() ? taskCfg
                                                                : Json::Value(Json::objectValue);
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
  Json::Value protos(Json::arrayValue);
  for (const auto& p : k.protocols) protos.append(p);
  j["protocols"] = protos;
  Json::Value models;
  if (!tryParseJson(k.modelsJson, models) || !models.isArray())
    models = Json::Value(Json::arrayValue);
  j["models"] = models;
  j["base_url"] = k.baseUrl.empty() ? Json::Value(Json::nullValue) : Json::Value(k.baseUrl);
  j["auth_style"] = k.authStyle.empty() ? Json::Value(Json::nullValue)
                                        : Json::Value(k.authStyle);
  Json::Value cfg;
  if (!tryParseJson(k.configJson, cfg) || !cfg.isObject())
    cfg = Json::Value(Json::objectValue);
  j["config"] = cfg;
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
  std::map<std::string, SqlRow> cfgRows;
  for (const auto& r : db_.query("SELECT * FROM provider_template_configs")) {
    cfgRows[rowText(r, "template_id")] = r;
  }
  std::vector<ProviderTemplate> out;
  out.reserve(rows.size());
  for (const auto& r : rows) {
    ProviderTemplate t = templateBaseFromRow(r);
    auto cit = cfgRows.find(t.id);
    applyTemplateConfig(t, cit == cfgRows.end() ? std::nullopt
                                                : std::optional<SqlRow>(cit->second));
    out.push_back(std::move(t));
  }
  return out;
}

std::optional<ProviderTemplate> ProviderStore::getTemplate(const std::string& id) {
  auto row = db_.queryOne("SELECT * FROM provider_templates WHERE id = ?", {SqlValue::text(id)});
  if (!row) return std::nullopt;
  ProviderTemplate t = templateBaseFromRow(*row);
  auto cfgRow = db_.queryOne("SELECT * FROM provider_template_configs WHERE template_id = ?",
                             {SqlValue::text(id)});
  applyTemplateConfig(t, cfgRow);
  return t;
}

ProviderTemplate ProviderStore::createTemplate(ProviderTemplate t) {
  if (t.id == "default") t.id = newId();
  // Preserve raw legacy capabilities (including models) in the legacy column
  // for old-shape account hydration during the dual-read release.
  std::string legacyCapabilitiesInput = t.capabilitiesJson;
  validateTemplate(t, protocolValidator);
  if (t.id.empty()) t.id = newId();
  if (t.authStyle.empty()) t.authStyle = "bearer";
  Json::Value cfg = canonicalTemplateConfig(t);
  t.configJson = dumpJson(cfg);
  t.nonsecretHeadersJson = dumpJson(cfg["headers"]);
  t.capabilitiesJson = dumpJson(cfg["capabilities"]);
  t.modelMappingJson = dumpJson(cfg["model_mapping"]);
  t.configVersion = 1;
  t.createdAt = nowIso();
  t.updatedAt = t.createdAt;
  std::string legacyCaps = t.capabilitiesJson;
  {
    Json::Value rawCaps;
    if (tryParseJson(legacyCapabilitiesInput, rawCaps) && rawCaps.isObject() &&
        rawCaps.isMember("models")) {
      legacyCaps = dumpJson(rawCaps);
    }
  }
  try {
    Transaction txn(db_);
    db_.execute(
        "INSERT INTO provider_templates(id, name, protocol, base_url, auth_style, "
        "model_mapping_json, capabilities_json, nonsecret_headers_json, config_version, "
        "created_at, updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text(t.id), SqlValue::text(t.name), SqlValue::text(t.protocol),
         SqlValue::text(t.baseUrl), SqlValue::text(t.authStyle),
         SqlValue::text(t.modelMappingJson), SqlValue::text(legacyCaps),
         SqlValue::text(t.nonsecretHeadersJson), SqlValue::integer(t.configVersion),
         SqlValue::text(t.createdAt), SqlValue::text(t.updatedAt)});
    db_.execute(
        "INSERT OR REPLACE INTO provider_template_configs(template_id, config_json, updated_at) "
        "VALUES(?,?,?)",
        {SqlValue::text(t.id), SqlValue::text(t.configJson), SqlValue::text(t.updatedAt)});
    txn.commit();
  } catch (const SqliteError& e) {
    if ((e.code & 0xff) == SQLITE_CONSTRAINT) {
      throw ApiError(409, "conflict", "Template already exists");
    }
    throw;
  }
  invalidateProviderCatalogCache(&db_);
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
  if (t.authStyle.empty()) t.authStyle = existing->authStyle.empty() ? "bearer" : existing->authStyle;
  std::string legacyCapabilitiesInput = t.capabilitiesJson;
  Json::Value cfg = canonicalTemplateConfig(t);
  t.configJson = dumpJson(cfg);
  t.nonsecretHeadersJson = dumpJson(cfg["headers"]);
  t.capabilitiesJson = dumpJson(cfg["capabilities"]);
  t.modelMappingJson = dumpJson(cfg["model_mapping"]);
  std::string legacyCaps = t.capabilitiesJson;
  {
    Json::Value rawCaps;
    if (tryParseJson(legacyCapabilitiesInput, rawCaps) && rawCaps.isObject() &&
        rawCaps.isMember("models")) {
      legacyCaps = dumpJson(rawCaps);
    }
  }
  t.configVersion = existing->configVersion + 1;
  t.createdAt = existing->createdAt;
  t.updatedAt = nowIso();
  // Keep legacy protocol/base_url/auth columns when they were not supplied in
  // the patch (store keeps existing values from caller).
  db_.execute(
      "UPDATE provider_templates SET name=?, protocol=?, base_url=?, auth_style=?, "
      "model_mapping_json=?, capabilities_json=?, nonsecret_headers_json=?, config_version=?, "
      "updated_at=? WHERE id=?",
      {SqlValue::text(t.name), SqlValue::text(t.protocol), SqlValue::text(t.baseUrl),
       SqlValue::text(t.authStyle), SqlValue::text(t.modelMappingJson),
       SqlValue::text(legacyCaps), SqlValue::text(t.nonsecretHeadersJson),
       SqlValue::integer(t.configVersion), SqlValue::text(t.updatedAt), SqlValue::text(id)});
  db_.execute(
      "INSERT OR REPLACE INTO provider_template_configs(template_id, config_json, updated_at) "
      "VALUES(?,?,?)",
      {SqlValue::text(id), SqlValue::text(t.configJson), SqlValue::text(t.updatedAt)});
  txn.commit();
  invalidateProviderCatalogCache(&db_);
  return t;
}

void ProviderStore::deleteTemplate(const std::string& id) {
  if (id == "default") {
    throw ApiError(400, "default_template_immutable", "Default provider template cannot be deleted");
  }
  bool inUse = false;
  for (const auto& r : db_.query("SELECT template_ids_json FROM provider_account_settings")) {
    for (const auto& tid : parseStringArrayField(rowText(r, "template_ids_json", "[]"),
                                                 "template_ids")) {
      if (tid == id) {
        inUse = true;
        break;
      }
    }
    if (inUse) break;
  }
  if (!inUse) {
    auto row = db_.queryOne(
        "SELECT COUNT(*) AS c FROM provider_accounts a LEFT JOIN provider_account_settings s "
        "ON s.account_id = a.id WHERE a.template_id = ? AND s.account_id IS NULL",
        {SqlValue::text(id)});
    if (row && rowInt(*row, "c") > 0) inUse = true;
  }
  if (inUse) {
    throw ApiError(409, "template_in_use", "Template is referenced by provider accounts");
  }
  db_.execute("DELETE FROM provider_templates WHERE id = ?", {SqlValue::text(id)});
  invalidateProviderCatalogCache(&db_);
}

// ---------- Accounts ----------

std::vector<ProviderAccount> ProviderStore::listAccounts(const std::string& templateId) {
  auto rows = db_.query("SELECT * FROM provider_accounts ORDER BY priority ASC, created_at ASC");
  std::map<std::string, SqlRow> settings;
  for (const auto& r : db_.query("SELECT * FROM provider_account_settings")) {
    settings[rowText(r, "account_id")] = r;
  }
  std::vector<ProviderAccount> out;
  out.reserve(rows.size());
  for (const auto& r : rows) {
    ProviderAccount a = accountBaseFromRow(r);
    auto sit = settings.find(a.id);
    applyAccountSettings(a, sit == settings.end() ? std::nullopt
                                                  : std::optional<SqlRow>(sit->second));
    if (sit == settings.end()) {
      if (auto tpl = getTemplate(a.templateId)) {
        if (a.baseUrls.empty() && !tpl->baseUrl.empty()) a.baseUrls.push_back(tpl->baseUrl);
        if (a.protocols.empty() && !tpl->protocol.empty())
          a.protocols.push_back(canonicalProtocolChoice(tpl->protocol));
        if (a.authStyle.empty()) a.authStyle = tpl->authStyle.empty() ? "bearer" : tpl->authStyle;
        if (trim(a.modelsJson) == "[]") {
          Json::Value caps;
          if (tryParseJson(tpl->capabilitiesJson, caps) && caps["models"].isArray()) {
            a.modelsJson = normalizeModelsJson(caps["models"]);
          }
        }
      }
    }
    if (!templateId.empty() &&
        std::find(a.templateIds.begin(), a.templateIds.end(), templateId) ==
            a.templateIds.end()) {
      continue;
    }
    out.push_back(std::move(a));
  }
  return out;
}

std::optional<ProviderAccount> ProviderStore::getAccount(const std::string& id) {
  auto row = db_.queryOne("SELECT * FROM provider_accounts WHERE id = ?", {SqlValue::text(id)});
  if (!row) return std::nullopt;
  ProviderAccount a = accountBaseFromRow(*row);
  auto sit = db_.queryOne("SELECT * FROM provider_account_settings WHERE account_id = ?",
                          {SqlValue::text(id)});
  applyAccountSettings(a, sit);
  if (!sit) {
    if (auto tpl = getTemplate(a.templateId)) {
      if (a.baseUrls.empty() && !tpl->baseUrl.empty()) a.baseUrls.push_back(tpl->baseUrl);
      if (a.protocols.empty() && !tpl->protocol.empty())
        a.protocols.push_back(canonicalProtocolChoice(tpl->protocol));
      if (a.authStyle.empty()) a.authStyle = tpl->authStyle.empty() ? "bearer" : tpl->authStyle;
    }
  }
  return a;
}

ProviderAccount ProviderStore::createAccount(ProviderAccount a) {
  if (a.templateIds.empty() && !a.templateId.empty()) a.templateIds.push_back(a.templateId);
  bool explicitDefault = a.templateId == "default";
  for (const auto& tid : a.templateIds) {
    if (tid == "default") explicitDefault = true;
  }
  if (explicitDefault) {
    throw ApiError(400, "default_template_reserved",
                   "The default template cannot be assigned to an account");
  }
  // Hydrate legacy single-template API shape into the new provider fields.
  bool legacyShape = a.baseUrls.empty() && a.protocols.empty() &&
                     (trim(a.modelsJson).empty() || trim(a.modelsJson) == "[]");
  if (!a.templateIds.empty()) {
    for (const auto& tid : a.templateIds) {
      auto tpl = getTemplate(tid);
      if (!tpl) throw ApiError(404, "template_not_found", "Provider template not found");
    }
    auto legacy = loadLegacyTemplateFields(db_, a.templateIds.front());
    if (legacy && legacyShape) {
      if (a.baseUrls.empty() && trim(a.endpoint).empty() && !trim(legacy->baseUrl).empty())
        a.baseUrls.push_back(trim(legacy->baseUrl));
      if (a.baseUrls.empty() && !trim(a.endpoint).empty())
        a.baseUrls.push_back(trim(a.endpoint));
      if (a.protocols.empty() && !trim(legacy->protocol).empty())
        a.protocols.push_back(canonicalProtocolChoice(legacy->protocol));
      if (trim(a.modelsJson).empty() || trim(a.modelsJson) == "[]") {
        Json::Value caps;
        if (tryParseJson(legacy->capabilitiesJson, caps) && caps["models"].isArray() &&
            !caps["models"].empty()) {
          a.modelsJson = normalizeModelsJson(caps["models"]);
        }
      }
      if (!legacy->authStyle.empty()) a.authStyle = legacy->authStyle;
      Json::Value cfg = parseJsonOrObject(a.configJson, "config");
      if (!cfg.isMember("model_mapping") || !cfg["model_mapping"].isObject() ||
          cfg["model_mapping"].empty()) {
        Json::Value mapping;
        if (tryParseJson(legacy->modelMappingJson, mapping) && mapping.isObject() &&
            !mapping.empty()) {
          cfg["model_mapping"] = mapping;
          a.configJson = dumpJson(cfg);
        }
      }
    }
  }
  if (a.baseUrls.empty() && !trim(a.endpoint).empty()) a.baseUrls.push_back(trim(a.endpoint));
  if (a.authStyle.empty()) a.authStyle = "bearer";
  a.protocols = normalizeProtocols(a.protocols, protocolValidator);
  bool modelsOk = false;
  a.modelsJson = normalizeModelsJson(
      parseJson(trim(a.modelsJson).empty() ? "[]" : a.modelsJson), &modelsOk);
  if (!modelsOk) {
    throw ApiError(400, "invalid_argument",
                   "models must be an array of strings or {name, upstream} objects");
  }
  if (trim(a.taskConfigJson).empty() || trim(a.taskConfigJson) == "{}") {
    if (!trim(a.nonsecretConfigJson).empty() && trim(a.nonsecretConfigJson) != "{}")
      a.taskConfigJson = parseJsonOrCheck(a.nonsecretConfigJson, "{}");
  }
  a.taskConfigJson = dumpJson(parseJsonOrObject(a.taskConfigJson, "task_config"));
  Json::Value cfg = parseJsonOrObject(a.configJson, "config");
  a.configJson = dumpJson(cfg);
  validateAccount(a, protocolValidator);
  if (a.templateIds.empty()) a.templateId.clear();
  else a.templateId = a.templateIds.front();
  if (a.id.empty()) a.id = newId();
  a.configVersion = 1;
  a.createdAt = nowIso();
  a.updatedAt = a.createdAt;
  std::string legacyTemplateId = a.templateId.empty() ? "default" : a.templateId;
  try {
    Transaction txn(db_);
    db_.execute(
        "INSERT INTO provider_accounts(id, template_id, name, endpoint, priority, weight, status, "
        "nonsecret_config_json, config_version, created_at, updated_at) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text(a.id), SqlValue::text(legacyTemplateId), SqlValue::text(a.name),
         a.endpoint.empty() ? SqlValue::null() : SqlValue::text(a.endpoint),
         SqlValue::integer(a.priority), SqlValue::integer(a.weight), SqlValue::text(a.status),
         SqlValue::text(a.nonsecretConfigJson), SqlValue::integer(a.configVersion),
         SqlValue::text(a.createdAt), SqlValue::text(a.updatedAt)});
    db_.execute(
        "INSERT OR REPLACE INTO provider_account_settings(account_id, template_ids_json, "
        "base_urls_json, auth_style, protocols_json, models_json, task_config_json, config_json, "
        "updated_at) VALUES(?,?,?,?,?,?,?,?,?)",
        {SqlValue::text(a.id), SqlValue::text(dumpStringArray(a.templateIds)),
         SqlValue::text(dumpStringArray(a.baseUrls)), SqlValue::text(a.authStyle),
         SqlValue::text(dumpStringArray(a.protocols)), SqlValue::text(a.modelsJson),
         SqlValue::text(a.taskConfigJson), SqlValue::text(a.configJson),
         SqlValue::text(a.updatedAt)});
    txn.commit();
  } catch (const SqliteError& e) {
    if ((e.code & 0xff) == SQLITE_CONSTRAINT) {
      throw ApiError(400, "invalid_reference", "Provider account references an invalid template");
    }
    throw;
  }
  invalidateProviderCatalogCache(&db_);
  return a;
}

ProviderAccount ProviderStore::updateAccount(const std::string& id, ProviderAccount a) {
  if (a.templateIds.empty() && !a.templateId.empty()) a.templateIds.push_back(a.templateId);
  Transaction txn(db_);
  auto existing = getAccount(id);
  if (!existing) throw ApiError(404, "not_found", "Provider account not found");
  if (std::find(a.templateIds.begin(), a.templateIds.end(), "default") != a.templateIds.end()) {
    throw ApiError(400, "default_template_reserved",
                   "The default template cannot be assigned to an account");
  }
  for (const auto& tid : a.templateIds) {
    if (tid == "default") {
      throw ApiError(400, "default_template_reserved",
                     "The default template cannot be assigned to an account");
    }
    if (!getTemplate(tid)) throw ApiError(404, "template_not_found", "Provider template not found");
  }
  if (a.baseUrls.empty() && !trim(a.endpoint).empty()) a.baseUrls.push_back(trim(a.endpoint));
  if (a.authStyle.empty()) a.authStyle = existing->authStyle.empty() ? "bearer" : existing->authStyle;
  a.id = id;
  a.protocols = normalizeProtocols(a.protocols, protocolValidator);
  bool modelsOk = false;
  a.modelsJson = normalizeModelsJson(
      parseJson(trim(a.modelsJson).empty() ? "[]" : a.modelsJson), &modelsOk);
  if (!modelsOk) {
    throw ApiError(400, "invalid_argument",
                   "models must be an array of strings or {name, upstream} objects");
  }
  a.taskConfigJson = dumpJson(parseJsonOrObject(a.taskConfigJson, "task_config"));
  a.configJson = dumpJson(parseJsonOrObject(a.configJson, "config"));
  if (a.templateIds.empty()) a.templateId.clear();
  else a.templateId = a.templateIds.front();
  validateAccount(a, protocolValidator);
  a.configVersion = existing->configVersion + 1;
  a.createdAt = existing->createdAt;
  a.updatedAt = nowIso();
  std::string legacyTemplateId = a.templateId.empty() ? "default" : a.templateId;
  db_.execute(
      "UPDATE provider_accounts SET template_id=?, name=?, endpoint=?, priority=?, weight=?, "
      "status=?, nonsecret_config_json=?, config_version=?, updated_at=? WHERE id=?",
      {SqlValue::text(legacyTemplateId), SqlValue::text(a.name),
       a.endpoint.empty() ? SqlValue::null() : SqlValue::text(a.endpoint),
       SqlValue::integer(a.priority), SqlValue::integer(a.weight), SqlValue::text(a.status),
       SqlValue::text(a.nonsecretConfigJson), SqlValue::integer(a.configVersion),
       SqlValue::text(a.updatedAt), SqlValue::text(id)});
  db_.execute(
      "INSERT OR REPLACE INTO provider_account_settings(account_id, template_ids_json, "
      "base_urls_json, auth_style, protocols_json, models_json, task_config_json, config_json, "
      "updated_at) VALUES(?,?,?,?,?,?,?,?,?)",
      {SqlValue::text(id), SqlValue::text(dumpStringArray(a.templateIds)),
       SqlValue::text(dumpStringArray(a.baseUrls)), SqlValue::text(a.authStyle),
       SqlValue::text(dumpStringArray(a.protocols)), SqlValue::text(a.modelsJson),
       SqlValue::text(a.taskConfigJson), SqlValue::text(a.configJson),
       SqlValue::text(a.updatedAt)});
  txn.commit();
  invalidateProviderCatalogCache(&db_);
  return a;
}

void ProviderStore::deleteAccount(const std::string& id) {
  db_.execute("DELETE FROM provider_accounts WHERE id = ?", {SqlValue::text(id)});
  invalidateProviderCatalogCache(&db_);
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
  std::map<std::string, SqlRow> settings;
  for (const auto& r : db_.query("SELECT * FROM provider_key_settings")) {
    settings[rowText(r, "key_id")] = r;
  }
  std::vector<ProviderKey> out;
  out.reserve(rows.size());
  for (const auto& r : rows) {
    ProviderKey k = keyBaseFromRow(r);
    auto sit = settings.find(k.id);
    applyKeySettings(k, sit == settings.end() ? std::nullopt : std::optional<SqlRow>(sit->second));
    out.push_back(std::move(k));
  }
  return out;
}

std::vector<ProviderKey> ProviderStore::listAllKeys() {
  auto rows = db_.query("SELECT * FROM provider_keys ORDER BY created_at ASC, id ASC");
  std::map<std::string, SqlRow> settings;
  for (const auto& r : db_.query("SELECT * FROM provider_key_settings")) {
    settings[rowText(r, "key_id")] = r;
  }
  std::vector<ProviderKey> out;
  out.reserve(rows.size());
  for (const auto& r : rows) {
    ProviderKey k = keyBaseFromRow(r);
    auto sit = settings.find(k.id);
    applyKeySettings(k, sit == settings.end() ? std::nullopt : std::optional<SqlRow>(sit->second));
    out.push_back(std::move(k));
  }
  return out;
}

std::optional<ProviderKey> ProviderStore::getKey(const std::string& id) {
  auto row = db_.queryOne("SELECT * FROM provider_keys WHERE id = ?", {SqlValue::text(id)});
  if (!row) return std::nullopt;
  ProviderKey k = keyBaseFromRow(*row);
  auto settings = db_.queryOne("SELECT * FROM provider_key_settings WHERE key_id = ?",
                               {SqlValue::text(id)});
  applyKeySettings(k, settings);
  return k;
}

ProviderKey ProviderStore::createKey(ProviderKey k) {
  if (k.accountId.empty() || !getAccount(k.accountId)) {
    throw ApiError(404, "account_not_found", "Provider account not found");
  }
  if (k.keyCiphertext.empty()) throw ApiError(400, "invalid_argument", "key secret required");
  if (k.weight < 1) throw ApiError(400, "invalid_argument", "weight must be >= 1");
  if (k.status != "active" && k.status != "disabled") k.status = "active";
  if (k.authStyle.empty()) k.authStyle.clear();
  k.protocols = normalizeProtocols(k.protocols, protocolValidator);
  bool modelsOk = false;
  k.modelsJson = normalizeModelsJson(
      parseJson(trim(k.modelsJson).empty() ? "[]" : k.modelsJson), &modelsOk);
  if (!modelsOk) {
    throw ApiError(400, "invalid_argument",
                   "models must be an array of strings or {name, upstream} objects");
  }
  k.configJson = dumpJson(parseJsonOrObject(k.configJson, "config"));
  validateKey(k, protocolValidator);
  if (k.id.empty()) k.id = newId();
  k.createdAt = nowIso();
  k.updatedAt = k.createdAt;
  Transaction txn(db_);
  db_.execute(
      "INSERT INTO provider_keys(id, account_id, name, key_ciphertext, key_prefix, status, "
      "weight, created_at, updated_at) VALUES(?,?,?,?,?,?,?,?,?)",
      {SqlValue::text(k.id), SqlValue::text(k.accountId), SqlValue::text(k.name),
       SqlValue::text(k.keyCiphertext), SqlValue::text(k.keyPrefix), SqlValue::text(k.status),
       SqlValue::integer(k.weight), SqlValue::text(k.createdAt), SqlValue::text(k.updatedAt)});
  db_.execute(
      "INSERT OR REPLACE INTO provider_key_settings(key_id, protocols_json, models_json, "
      "base_url, auth_style, config_json, updated_at) VALUES(?,?,?,?,?,?,?)",
      {SqlValue::text(k.id), SqlValue::text(dumpStringArray(k.protocols)),
       SqlValue::text(k.modelsJson),
       k.baseUrl.empty() ? SqlValue::null() : SqlValue::text(k.baseUrl),
       k.authStyle.empty() ? SqlValue::null() : SqlValue::text(k.authStyle),
       SqlValue::text(k.configJson), SqlValue::text(k.updatedAt)});
  txn.commit();
  invalidateProviderCatalogCache(&db_);
  return k;
}

ProviderKey ProviderStore::updateKey(const std::string& id, const ProviderKey& k) {
  auto existing = getKey(id);
  if (!existing) throw ApiError(404, "not_found", "Provider key not found");
  ProviderKey updated = *existing;
  updated.name = k.name;
  updated.status = k.status;
  updated.weight = k.weight;
  updated.protocols = normalizeProtocols(k.protocols, protocolValidator);
  bool modelsOk = false;
  updated.modelsJson = normalizeModelsJson(
      parseJson(trim(k.modelsJson).empty() ? "[]" : k.modelsJson), &modelsOk);
  if (!modelsOk) {
    throw ApiError(400, "invalid_argument",
                   "models must be an array of strings or {name, upstream} objects");
  }
  updated.baseUrl = trim(k.baseUrl);
  updated.authStyle = trim(k.authStyle);
  updated.configJson = dumpJson(parseJsonOrObject(k.configJson, "config"));
  validateKey(updated, protocolValidator);
  updated.updatedAt = nowIso();
  if (updated.status == "active") {
    updated.cooldownUntil.clear();
    updated.lastError.clear();
    updated.consecutiveFailures = 0;
  }
  Transaction txn(db_);
  db_.execute(
      "UPDATE provider_keys SET name=?, status=?, weight=?, cooldown_until=?, last_error=?, "
      "consecutive_failures=?, updated_at=? WHERE id=?",
      {SqlValue::text(updated.name), SqlValue::text(updated.status),
       SqlValue::integer(updated.weight),
       updated.cooldownUntil.empty() ? SqlValue::null() : SqlValue::text(updated.cooldownUntil),
       updated.lastError.empty() ? SqlValue::null() : SqlValue::text(updated.lastError),
       SqlValue::integer(updated.consecutiveFailures), SqlValue::text(updated.updatedAt),
       SqlValue::text(id)});
  db_.execute(
      "INSERT OR REPLACE INTO provider_key_settings(key_id, protocols_json, models_json, "
      "base_url, auth_style, config_json, updated_at) VALUES(?,?,?,?,?,?,?)",
      {SqlValue::text(id), SqlValue::text(dumpStringArray(updated.protocols)),
       SqlValue::text(updated.modelsJson),
       updated.baseUrl.empty() ? SqlValue::null() : SqlValue::text(updated.baseUrl),
       updated.authStyle.empty() ? SqlValue::null() : SqlValue::text(updated.authStyle),
       SqlValue::text(updated.configJson), SqlValue::text(updated.updatedAt)});
  txn.commit();
  invalidateProviderCatalogCache(&db_);
  return updated;
}

ProviderKey ProviderStore::updateKeyMeta(const std::string& id,
                                         const std::optional<std::string>& status,
                                         const std::optional<int>& weight) {
  auto existing = getKey(id);
  if (!existing) throw ApiError(404, "not_found", "Provider key not found");
  ProviderKey updated = *existing;
  if (status) updated.status = *status;
  if (weight) updated.weight = *weight;
  return updateKey(id, updated);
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

void ProviderStore::markKeyProtocolFailure(const std::string& keyId, const std::string& protocol,
                                           const std::string& error, int ttlSeconds) {
  std::string proto = canonicalProtocolChoice(protocol);
  if (proto.empty()) return;
  int ttl = std::max(1, std::min(ttlSeconds, 86400));
  std::string until = isoAfterSeconds(ttl);
  std::string now = nowIso();
  db_.execute(
      "INSERT INTO provider_key_protocol_health(key_id, protocol, unavailable_until, "
      "last_error, updated_at) VALUES(?,?,?,?,?) "
      "ON CONFLICT(key_id, protocol) DO UPDATE SET unavailable_until=excluded.unavailable_until, "
      "last_error=excluded.last_error, updated_at=excluded.updated_at",
      {SqlValue::text(keyId), SqlValue::text(proto), SqlValue::text(until),
       SqlValue::text(sanitizeForLog(error, 300)), SqlValue::text(now)});
}

void ProviderStore::markKeyProtocolSuccess(const std::string& keyId, const std::string& protocol) {
  std::string proto = canonicalProtocolChoice(protocol);
  if (proto.empty()) return;
  db_.execute("DELETE FROM provider_key_protocol_health WHERE key_id = ? AND protocol = ?",
              {SqlValue::text(keyId), SqlValue::text(proto)});
}

std::map<std::string, std::map<std::string, std::string>>
ProviderStore::listUnavailableProtocols(const std::string& nowIsoValue) {
  std::map<std::string, std::map<std::string, std::string>> out;
  for (const auto& r : db_.query(
           "SELECT key_id, protocol, unavailable_until FROM provider_key_protocol_health "
           "WHERE unavailable_until > ?",
           {SqlValue::text(nowIsoValue)})) {
    out[rowText(r, "key_id")][rowText(r, "protocol")] = rowText(r, "unavailable_until");
  }
  return out;
}

std::map<std::string, std::string> ProviderStore::listKeyProtocolHealth(
    const std::string& keyId) {
  std::map<std::string, std::string> out;
  std::string now = nowIso();
  for (const auto& r : db_.query(
           "SELECT protocol, unavailable_until FROM provider_key_protocol_health "
           "WHERE key_id = ? AND unavailable_until > ?",
           {SqlValue::text(keyId), SqlValue::text(now)})) {
    out[rowText(r, "protocol")] = rowText(r, "unavailable_until");
  }
  return out;
}

void ProviderStore::deleteKey(const std::string& id) {
  auto row = db_.queryOne("SELECT COUNT(*) AS c FROM request_attempts WHERE provider_key_id = ?",
                          {SqlValue::text(id)});
  if (row && rowInt(*row, "c") > 0) {
    auto existing = getKey(id);
    if (!existing) throw ApiError(404, "not_found", "Provider key not found");
    db_.execute("UPDATE provider_keys SET status = 'disabled', updated_at = ? WHERE id = ?",
                {SqlValue::text(nowIso()), SqlValue::text(id)});
    invalidateProviderCatalogCache(&db_);
    return;
  }
  db_.execute("DELETE FROM provider_keys WHERE id = ?", {SqlValue::text(id)});
  invalidateProviderCatalogCache(&db_);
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
