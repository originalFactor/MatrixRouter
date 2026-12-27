#include "control/admin_routes.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <fstream>
#include <filesystem>
#include <map>
#include <memory>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <drogon/drogon.h>

#include "app/app_state.h"
#include "app/log.h"
#include "ingress/http_helpers.h"
#include "matrixrouter/accounting/catalog.h"
#include "matrixrouter/accounting/store.h"
#include "matrixrouter/transport/upstream.h"
#include "matrixrouter/audit/store.h"
#include "matrixrouter/core/crypto.h"
#include "matrixrouter/core/settings.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/execution/store.h"
#include "matrixrouter/identity/registration.h"
#include "matrixrouter/identity/store.h"
#include "matrixrouter/mail/mime.h"
#include "matrixrouter/mail/service.h"
#include "matrixrouter/mail/smtp.h"
#include "matrixrouter/provider/config.h"
#include "matrixrouter/provider/store.h"
#include "matrixrouter/routing/capability_markers.h"
#include "matrixrouter/session/store.h"
#include "matrixrouter/plugins/plugin_store.h"
#include "plugins/scheduler.h"

namespace mr {
namespace {

using HttpCallback = std::function<void(const drogon::HttpResponsePtr&)>;

bool isOpaquePluginOrigin(const drogon::HttpRequestPtr& req) {
  return req && req->getHeader("origin") == "null";
}

void addPluginConfigCors(const drogon::HttpRequestPtr& req,
                         const drogon::HttpResponsePtr& response) {
  if (!isOpaquePluginOrigin(req)) return;
  response->addHeader("Access-Control-Allow-Origin", "null");
  response->addHeader("Access-Control-Allow-Credentials", "true");
  response->addHeader("Vary", "Origin");
}
Json::Value bodyJson(const drogon::HttpRequestPtr& req) {
  std::string b = bodyString(req);
  if (trim(b).empty()) return Json::Value(Json::objectValue);
  Json::Value j = parseJson(b);
  if (!j.isObject()) throw ApiError(400, "invalid_json", "Request body must be a JSON object");
  return j;
}

std::string reqStr(const Json::Value& b, const char* key, const std::string& def = "") {
  if (!b.isObject() || !b.isMember(key) || b[key].isNull()) return def;
  if (!b[key].isString()) throw ApiError(400, "invalid_argument", std::string(key) + " must be a string");
  return b[key].asString();
}

std::string reqRequiredStr(const Json::Value& b, const char* key) {
  std::string v = reqStr(b, key);
  if (v.empty()) throw ApiError(400, "invalid_argument", std::string(key) + " is required");
  return v;
}

int64_t reqInt(const Json::Value& b, const char* key, int64_t def) {
  if (!b.isObject() || !b.isMember(key) || b[key].isNull()) return def;
  const Json::Value& v = b[key];
  if (v.isIntegral()) return v.asInt64();
  if (v.isDouble() && std::floor(v.asDouble()) == v.asDouble()) {
    return static_cast<int64_t>(v.asDouble());
  }
  throw ApiError(400, "invalid_argument", std::string(key) + " must be an integer");
}

bool reqBool(const Json::Value& b, const char* key, bool def) {
  if (!b.isObject() || !b.isMember(key) || b[key].isNull()) return def;
  if (!b[key].isBool()) throw ApiError(400, "invalid_argument", std::string(key) + " must be boolean");
  return b[key].asBool();
}

bool hasField(const Json::Value& b, const char* key) {
  return b.isObject() && b.isMember(key) && !b[key].isNull();
}

std::vector<std::string> reqStringArray(const Json::Value& b, const char* key) {
  std::vector<std::string> out;
  if (!b.isObject() || !b.isMember(key) || b[key].isNull()) return out;
  if (b[key].isString()) {
    // Accept newline/comma-separated convenience input as well as JSON array.
    std::string raw = b[key].asString();
    size_t pos = 0;
    while (pos <= raw.size()) {
      size_t next = raw.find_first_of(",\n", pos);
      if (next == std::string::npos) next = raw.size();
      std::string part = trim(raw.substr(pos, next - pos));
      if (!part.empty()) out.push_back(part);
      pos = next + 1;
    }
    return out;
  }
  if (!b[key].isArray()) {
    throw ApiError(400, "invalid_argument", std::string(key) + " must be an array of strings");
  }
  for (const auto& item : b[key]) {
    if (!item.isString()) {
      throw ApiError(400, "invalid_argument",
                     std::string(key) + " must be an array of strings");
    }
    out.push_back(item.asString());
  }
  return out;
}

Json::Value jsonBodyValue(const Json::Value& b, const char* key) {
  const Json::Value& v = b[key];
  if (v.isString()) {
    Json::Value parsed;
    if (!tryParseJson(v.asString(), parsed)) {
      throw ApiError(400, "invalid_json", std::string(key) + " must be valid JSON");
    }
    return parsed;
  }
  return v;
}

std::string jsonFieldToStr(const Json::Value& b, const char* key, const std::string& existing,
                           bool required = false) {
  if (!hasField(b, key)) {
    if (required && existing.empty()) {
      throw ApiError(400, "invalid_argument", std::string(key) + " is required");
    }
    return existing;
  }
  if (b[key].isString()) {
    std::string s = b[key].asString();
    if (!s.empty()) {
      Json::Value parsed;
      if (!tryParseJson(s, parsed)) {
        throw ApiError(400, "invalid_json", std::string(key) + " must be valid JSON");
      }
    }
    return s;
  }
  return dumpJson(b[key]);
}

Json::Value templateConfigFromBody(const Json::Value& body, const Json::Value& existing) {
  Json::Value cfg = existing.isObject() ? existing : Json::Value(Json::objectValue);
  if (hasField(body, "config")) {
    Json::Value v = jsonBodyValue(body, "config");
    if (!v.isObject()) {
      throw ApiError(400, "invalid_argument", "config must be a JSON object");
    }
    cfg = deepMergeJson(cfg, v);
  }
  auto apply = [&](const char* bodyKey, const char* cfgKey) {
    if (!hasField(body, bodyKey)) return;
    Json::Value v = jsonBodyValue(body, bodyKey);
    cfg[cfgKey] = v;
  };
  apply("nonsecret_headers", "headers");
  apply("headers", "headers");
  apply("capabilities", "capabilities");
  apply("timeouts", "timeouts");
  apply("retry", "retry");
  apply("compaction", "compaction");
  return cfg;
}

void applyAccountBody(const Json::Value& body, ProviderAccount& a, bool creating) {
  if (creating) {
    a.name = reqRequiredStr(body, "name");
  } else if (hasField(body, "name")) {
    a.name = reqStr(body, "name");
  }
  if (hasField(body, "template_ids")) {
    a.templateIds = reqStringArray(body, "template_ids");
    a.templateId = a.templateIds.empty() ? "" : a.templateIds.front();
  } else if (hasField(body, "template_id")) {
    std::string tid = reqStr(body, "template_id");
    a.templateIds.clear();
    if (!tid.empty()) a.templateIds.push_back(tid);
    a.templateId = tid;
  }
  if (hasField(body, "base_urls")) {
    a.baseUrls = reqStringArray(body, "base_urls");
  }
  bool endpointProvided = hasField(body, "endpoint");
  if (endpointProvided) a.endpoint = reqStr(body, "endpoint");
  if (!creating && endpointProvided && !hasField(body, "base_urls")) {
    // Legacy endpoint override shape maps to a single base_url.
    a.baseUrls.clear();
    if (!trim(a.endpoint).empty()) a.baseUrls.push_back(trim(a.endpoint));
  }
  if (hasField(body, "models")) a.modelsJson = jsonFieldToStr(body, "models", "[]");
  const auto previousTasks = a.taskConfigJson;
  bool taskProvided = hasField(body, "task_config");
  if (taskProvided) a.taskConfigJson = jsonFieldToStr(body, "task_config", "{}");
  if (hasField(body, "nonsecret_config")) {
    a.nonsecretConfigJson = jsonFieldToStr(body, "nonsecret_config", "{}");
    if (!taskProvided) a.taskConfigJson = a.nonsecretConfigJson;
  }
  if (taskProvided || hasField(body, "nonsecret_config")) {
    if (creating) a.id = newId();
    prepareTaskConfig(appState(), a, previousTasks);
  }
  if (hasField(body, "config") || hasField(body, "model_mapping")) {
    auto cfg = parseJson(a.configJson);
    auto mapping = cfg.get("model_mapping", Json::Value(Json::objectValue));
    if (hasField(body, "config")) cfg = jsonBodyValue(body, "config");
    if (!cfg.isObject()) throw ApiError(400, "invalid_argument", "config must be an object");
    if (hasField(body, "model_mapping")) mapping = jsonBodyValue(body, "model_mapping");
    cfg["model_mapping"] = mapping;
    a.configJson = dumpJson(cfg);
  }
  if (creating || hasField(body, "weight"))
    a.weight = static_cast<int>(reqInt(body, "weight", a.weight));
  if (creating || hasField(body, "priority"))
    a.priority = static_cast<int>(reqInt(body, "priority", a.priority));
  if (creating || hasField(body, "status")) a.status = reqStr(body, "status", a.status);
  // Provide guidance for new-shape requests that omit base URLs.
  if (creating && a.baseUrls.empty() && a.endpoint.empty() && a.templateIds.empty()) {
    throw ApiError(400, "invalid_argument", "base_urls or template_id is required");
  }
}

void applyKeyBody(const Json::Value& body, ProviderKey& k, bool creating) {
  if (hasField(body, "name")) k.name = reqStr(body, "name");
  if (hasField(body, "weight")) k.weight = static_cast<int>(reqInt(body, "weight", k.weight));
  if (hasField(body, "status")) k.status = reqStr(body, "status", k.status);
  if (hasField(body, "protocols")) k.protocols = reqStringArray(body, "protocols");
  if (hasField(body, "models")) k.modelsJson = jsonFieldToStr(body, "models", "[]");
  if (body.isObject() && body.isMember("auth_style")) {
    if (body["auth_style"].isNull()) k.authStyle.clear();
    else if (body["auth_style"].isString()) k.authStyle = body["auth_style"].asString();
    else throw ApiError(400, "invalid_argument", "auth_style must be a string or null");
  }
  if (hasField(body, "config")) k.configJson = jsonFieldToStr(body, "config", k.configJson);
  if (creating && k.name.empty()) k.name = "default";
}

Json::Value keyAdminJson(AppState& state, const ProviderKey& k) {
  Json::Value j = keyToPublicJson(k);
  Json::Value health(Json::objectValue);
  for (const auto& entry : state.providers->listKeyProtocolHealth(k.id)) {
    health[entry.first] = entry.second;
  }
  j["protocol_health"] = health;
  Json::Value configured(Json::objectValue);
  if (!k.pluginTaskConfigCiphertext.empty() && state.masterKey) {
    try {
      Json::Value cfg;
      if (tryParseJson(state.masterKey->decrypt(k.pluginTaskConfigCiphertext,
                                                "provider_key_task:" + k.id), cfg) &&
          cfg.isObject()) {
        for (const auto& type : {"checkin", "balance"}) {
          if (!cfg[type].isObject() || !cfg[type]["credentials"].isObject()) continue;
          Json::Value names(Json::arrayValue);
          for (const auto& name : cfg[type]["credentials"].getMemberNames()) names.append(name);
          configured[type] = names;
          for (const char* field : {"preset", "telegram_account"}) {
            if (cfg[type]["credentials"][field].isString() &&
                !cfg[type]["credentials"][field].asString().empty()) {
              // These values select behavior or an external account. They are safe to
              // return to the admin form. Secret credentials remain name-only.
              j["task_credential_bindings"][type][field] = cfg[type]["credentials"][field];
            }
          }
        }
      }
    } catch (...) {
    }
  }
  j["configured_task_credentials"] = configured;
  return j;
}

std::vector<std::string> reqCronList(const Json::Value& b, const char* key) {
  std::vector<std::string> out;
  if (!b.isObject() || !b.isMember(key) || b[key].isNull()) return out;
  const Json::Value& v = b[key];
  if (v.isArray()) {
    for (const auto& item : v) {
      if (!item.isString()) {
        throw ApiError(400, "invalid_argument", std::string(key) + " must be an array of cron strings");
      }
      out.push_back(item.asString());
    }
    return out;
  }
  if (v.isString()) {
    // Allow a single expression or newline/comma separated list for convenience.
    std::string raw = v.asString();
    size_t pos = 0;
    while (pos <= raw.size()) {
      size_t next = raw.find_first_of(",;\n", pos);
      if (next == std::string::npos) next = raw.size();
      std::string part = trim(raw.substr(pos, next - pos));
      if (!part.empty()) out.push_back(part);
      pos = next + 1;
    }
    return out;
  }
  throw ApiError(400, "invalid_argument", std::string(key) + " must be an array of cron strings");
}

Json::Value cronListJson(const std::vector<std::string>& crons) {
  Json::Value arr(Json::arrayValue);
  for (const auto& c : crons) arr.append(c);
  return arr;
}

int queryInt(const drogon::HttpRequestPtr& req, const std::string& name, int def) {
  std::string v = req->getParameter(name);
  if (v.empty()) return def;
  try {
    return std::stoi(v);
  } catch (...) {
    return def;
  }
}

std::string queryStr(const drogon::HttpRequestPtr& req, const std::string& name) {
  return req->getParameter(name);
}

std::optional<User> requireAdmin(const drogon::HttpRequestPtr& req, const HttpCallback& reply) {
  auto auth = authenticateSession(req);
  if (!auth.ok) {
    reply(errorResponse(401, "unauthenticated", "Authentication required"));
    return std::nullopt;
  }
  if (auth.user.role != "admin") {
    reply(errorResponse(403, "forbidden", "Admin role required"));
    return std::nullopt;
  }
  return auth.user;
}

std::optional<User> requireUser(const drogon::HttpRequestPtr& req, const HttpCallback& reply) {
  auto auth = authenticateSession(req);
  if (!auth.ok) {
    reply(errorResponse(401, "unauthenticated", "Authentication required"));
    return std::nullopt;
  }
  return auth.user;
}

Json::Value walletJson(const std::optional<WalletAccount>& w) {
  if (!w) return Json::Value(Json::nullValue);
  Json::Value j(Json::objectValue);
  j["user_id"] = w->userId;
  j["balance_micros"] = static_cast<Json::Int64>(w->balanceMicros);
  j["currency"] = w->currency;
  j["status"] = w->status;
  j["updated_at"] = w->updatedAt;
  return j;
}

Json::Value ledgerJson(const LedgerEntry& e) {
  Json::Value j(Json::objectValue);
  j["id"] = e.id;
  j["user_id"] = e.userId;
  j["type"] = e.type;
  j["amount_micros"] = static_cast<Json::Int64>(e.amountMicros);
  j["balance_after_micros"] = static_cast<Json::Int64>(e.balanceAfterMicros);
  j["currency"] = e.currency;
  j["idempotency_key"] = e.idempotencyKey;
  j["request_id"] = e.requestId.empty() ? Json::Value(Json::nullValue) : Json::Value(e.requestId);
  j["metadata"] = Json::Value(Json::objectValue);
  Json::Value parsed;
  if (tryParseJson(e.metadataJson, parsed) && parsed.isObject()) j["metadata"] = parsed;
  j["created_at"] = e.createdAt;
  return j;
}

Json::Value billingJson(const BillingRecord& b) {
  Json::Value j(Json::objectValue);
  j["id"] = b.id;
  j["request_id"] = b.requestId;
  j["user_id"] = b.userId;
  j["price_version_id"] = b.priceVersionId.empty() ? Json::Value(Json::nullValue)
                                                   : Json::Value(b.priceVersionId);
  j["amount_micros"] = static_cast<Json::Int64>(b.amountMicros);
  j["currency"] = b.currency;
  j["status"] = b.status;
  j["metadata"] = Json::Value(Json::objectValue);
  Json::Value parsed;
  if (tryParseJson(b.metadataJson, parsed) && parsed.isObject()) j["metadata"] = parsed;
  j["created_at"] = b.createdAt;
  return j;
}

Json::Value usageJson(const UsageRecord& u) {
  Json::Value j(Json::objectValue);
  j["id"] = u.id;
  j["request_id"] = u.requestId;
  j["attempt_id"] = u.attemptId;
  j["provider_account_id"] = u.providerAccountId;
  j["provider_key_id"] = u.providerKeyId;
  j["usage_source"] = u.usageSource;
  j["prompt_tokens"] = static_cast<Json::Int64>(u.promptTokens);
  j["completion_tokens"] = static_cast<Json::Int64>(u.completionTokens);
  j["cache_read_tokens"] = static_cast<Json::Int64>(u.cacheReadTokens);
  j["cache_write_tokens"] = static_cast<Json::Int64>(u.cacheWriteTokens);
  j["reasoning_tokens"] = static_cast<Json::Int64>(u.reasoningTokens);
  j["total_tokens"] = static_cast<Json::Int64>(u.totalTokens);
  j["price_version_id"] = u.priceVersionId.empty() ? Json::Value(Json::nullValue)
                                                   : Json::Value(u.priceVersionId);
  j["currency"] = "USD";
  j["provider_usage"] = Json::Value(Json::nullValue);
  Json::Value pu;
  if (!u.providerUsageJson.empty() && tryParseJson(u.providerUsageJson, pu)) {
    j["provider_usage"] = pu;
  }
  j["gateway_estimate"] = Json::Value(Json::nullValue);
  Json::Value ge;
  if (!u.gatewayEstimateJson.empty() && tryParseJson(u.gatewayEstimateJson, ge)) {
    j["gateway_estimate"] = ge;
  }
  j["created_at"] = u.createdAt;
  return j;
}

Json::Value credentialJson(const Credential& c) {
  Json::Value j(Json::objectValue);
  j["id"] = c.id;
  j["user_id"] = c.userId;
  j["label"] = c.label;
  j["prefix"] = c.prefix;
  j["status"] = c.status;
  j["created_at"] = c.createdAt;
  j["last_used_at"] = c.lastUsedAt.empty() ? Json::Value(Json::nullValue)
                                           : Json::Value(c.lastUsedAt);
  j["revoked_at"] = c.revokedAt.empty() ? Json::Value(Json::nullValue) : Json::Value(c.revokedAt);
  return j;
}

Json::Value sessionJson(const SessionRecord& s) {
  Json::Value j(Json::objectValue);
  j["id"] = s.id;
  j["user_id"] = s.userId;
  j["protocol"] = s.protocol;
  j["model"] = s.model;
  j["title"] = s.title;
  j["status"] = s.status;
  j["created_at"] = s.createdAt;
  j["updated_at"] = s.updatedAt;
  j["expires_at"] = s.expiresAt;
  return j;
}

Json::Value taskJson(const PluginTask& t) {
  Json::Value j(Json::objectValue);
  j["id"] = t.id;
  j["plugin_id"] = t.pluginId;
  j["account_id"] = t.accountId.empty() ? Json::Value(Json::nullValue) : Json::Value(t.accountId);
  j["task_type"] = t.taskType;
  j["status"] = t.status;
  j["idempotency_key"] = t.idempotencyKey;
  j["payload"] = Json::Value(Json::objectValue);
  Json::Value payload;
  if (tryParseJson(t.payloadJson, payload)) j["payload"] = payload;
  j["result"] = Json::Value(Json::nullValue);
  Json::Value res;
  if (!t.resultJson.empty() && tryParseJson(t.resultJson, res)) j["result"] = res;
  j["attempts"] = t.attempts;
  j["max_attempts"] = t.maxAttempts;
  j["last_error"] = t.lastError;
  j["scheduled_at"] = t.scheduledAt;
  j["created_at"] = t.createdAt;
  j["updated_at"] = t.updatedAt;
  j["completed_at"] = t.completedAt.empty() ? Json::Value(Json::nullValue)
                                            : Json::Value(t.completedAt);
  return j;
}

void recordConfigChange(AppState& st, const std::string& actorId, const std::string& action,
                        const std::string& entityType, const std::string& entityId,
                        int configVersion, const Json::Value& snapshot) {
  Json::Value detail(Json::objectValue);
  detail["config_version"] = configVersion;
  st.audit->record("admin", actorId, action, entityType, entityId, dumpJson(detail),
                   configVersion);
  if (configVersion > 0) {
    st.audit->recordConfigVersion(entityType, entityId, configVersion, dumpJson(snapshot),
                                  actorId, action);
  }
}

Json::Value parseJsonColumn(const std::string& s) {
  Json::Value v;
  if (tryParseJson(s, v)) return v;
  return Json::Value(Json::objectValue);
}

// ----------------------------- Handler helpers -----------------------------

bool allowLoginAttempt(AppState& state, const std::string& ip) {
  std::lock_guard<std::mutex> lock(state.loginMutex);
  int64_t minute = nowMs() / 60000;
  auto& w = state.loginWindows[ip];
  if (w.first != minute) {
    w.first = minute;
    w.second = 0;
  }
  if (w.second >= state.cfg.admin.login_rate_limit_per_minute) return false;
  w.second++;
  return true;
}

std::string issueAdminSession(AppState& state, const User& user) {
  std::string token = randomHex(32);
  std::string expires =
      isoFromMs(nowMs() + int64_t(state.cfg.admin.session_ttl_minutes) * 60000LL);
  state.identity->createAdminSession(user.id, sha256Hex(token), expires);
  return token;
}

void handleLogin(const drogon::HttpRequestPtr& req, HttpCallback reply) {
  try {
    AppState& state = appState();
    std::string ip = peerIp(req);
    if (!allowLoginAttempt(state, ip)) {
      reply(errorResponse(429, "rate_limit_exceeded", "Too many login attempts; retry later"));
      return;
    }
    Json::Value body = bodyJson(req);
    std::string username = reqStr(body, "username");
    std::string password = reqStr(body, "password");
    auto user = state.identity->findUserByUsername(username);
    bool canLogin = user && user->canLogin();
    // Verify against a stored hash for real users and against a precomputed
    // constant dummy hash otherwise, padding the PBKDF2 work so unknown,
    // disabled and legacy-hash users all cost one target verification
    // (no username enumeration by response timing, and no double hashing).
    const std::string& storedHash = canLogin ? user->passwordHash : dummyPasswordHash();
    bool valid = verifyPasswordPadded(password, storedHash, kPasswordHashIterations) && canLogin;
    if (!valid) {
      state.audit->record("anonymous", ip, "admin_login_failed", "user", username, "{}");
      reply(errorResponse(401, "invalid_credentials", "Invalid username or password"));
      return;
    }
    if (passwordHashIterations(user->passwordHash) < kPasswordHashIterations) {
      try {
        state.identity->updatePasswordHash(user->id, passwordHash(password));
      } catch (...) {
        // Rehash failure must not block a valid login; the old hash remains valid.
      }
    }
    std::string token = issueAdminSession(state, *user);
    state.audit->record("user", user->id, "admin_login_succeeded", "user", user->id, "{}");
    Json::Value out(Json::objectValue);
    out["user"] = userToJson(*user);
    out["token"] = token;
    auto resp = jsonResponse(200, out);
    setCookie(resp, "mr_admin_session", token, state.cfg.admin.session_ttl_minutes * 60);
    reply(resp);
  } catch (const ApiError& e) {
    reply(errorResponse(e.status, e.code, e.what()));
  } catch (const std::exception&) {
    reply(errorResponse(500, "internal_error", "Internal error"));
  }
}

void handleLogout(const drogon::HttpRequestPtr& req, HttpCallback reply) {
  try {
    std::string token = cookieValue(req, "mr_admin_session");
    if (token.empty()) {
      std::string authz = req->getHeader("authorization");
      if (authz.size() > 7 && toLower(authz.substr(0, 7)) == "bearer ") {
        token = trim(authz.substr(7));
      }
    }
    if (!token.empty()) {
      appState().identity->revokeAdminSessionByTokenHash(sha256Hex(token));
    }
    Json::Value ok(Json::objectValue);
    ok["ok"] = true;
    auto out = jsonResponse(200, ok);
    clearCookie(out, "mr_admin_session");
    reply(out);
  } catch (const std::exception&) {
    reply(errorResponse(500, "internal_error", "Internal error"));
  }
}

void handleAcceptInvite(const drogon::HttpRequestPtr& req, HttpCallback reply) {
  try {
    AppState& state = appState();
    Json::Value body = bodyJson(req);
    std::string token = reqRequiredStr(body, "token");
    std::string password = reqStr(body, "password");
    if (password.size() < 8) {
      throw ApiError(400, "weak_password", "Password must be at least 8 characters");
    }
    auto user = state.identity->findUserByInviteTokenHash(sha256Hex(token));
    if (!user || user->inviteExpiresAt.empty() || user->inviteExpiresAt <= nowIso()) {
      throw ApiError(400, "invalid_invite", "Invite token is invalid or expired");
    }
    state.identity->acceptInvite(user->id, passwordHash(password));
    state.audit->record("user", user->id, "invite_accepted", "user", user->id, "{}");
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    reply(jsonResponse(200, out));
  } catch (const ApiError& e) {
    reply(errorResponse(e.status, e.code, e.what()));
  } catch (const std::exception&) {
    reply(errorResponse(500, "internal_error", "Internal error"));
  }
}

void handleRegistrationOptions(const drogon::HttpRequestPtr& req, HttpCallback reply) {
  (void)req;
  try {
    AppState& state = appState();
    RegistrationConfig cfg = state.settings->getRegistrationConfig();
    Json::Value out(Json::objectValue);
    out["enabled"] = cfg.enabled;
    Json::Value domains(Json::arrayValue);
    for (const auto& d : cfg.allowedEmailDomains) domains.append(d);
    out["allowed_email_domains"] = domains;
    out["code_ttl_seconds"] = cfg.codeTtlSeconds;
    out["resend_cooldown_seconds"] = cfg.resendCooldownSeconds;
    out["product_name"] = cfg.productName;
    reply(jsonResponse(200, out));
  } catch (const ApiError& e) {
    reply(errorResponse(e.status, e.code, e.what()));
  } catch (const std::exception&) {
    reply(errorResponse(500, "internal_error", "Internal error"));
  }
}

void handleRegisterSendCode(const drogon::HttpRequestPtr& req, HttpCallback reply) {
  try {
    AppState& state = appState();
    Json::Value body = bodyJson(req);
    std::string email = reqStr(body, "email");
    SendCodeResult res = state.registration->sendVerificationCode(email, peerIp(req));
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["expires_in_seconds"] = res.expiresInSeconds;
    out["resend_cooldown_seconds"] = res.resendCooldownSeconds;
    out["message"] = res.message;
    reply(jsonResponse(200, out));
  } catch (const ApiError& e) {
    reply(errorResponse(e.status, e.code, e.what()));
  } catch (const std::exception&) {
    reply(errorResponse(500, "internal_error", "Internal error"));
  }
}

void handleRegister(const drogon::HttpRequestPtr& req, HttpCallback reply) {
  try {
    AppState& state = appState();
    std::string ip = peerIp(req);
    if (!allowLoginAttempt(state, ip)) {
      reply(errorResponse(429, "rate_limit_exceeded",
                          "Too many login attempts; retry later"));
      return;
    }
    Json::Value body = bodyJson(req);
    std::string email = reqStr(body, "email");
    std::string username = reqStr(body, "username");
    std::string password = reqStr(body, "password");
    std::string code = trim(reqStr(body, "code"));
    User user = state.registration->registerAccount(email, username, password, code, ip);
    std::string token = issueAdminSession(state, user);
    Json::Value out(Json::objectValue);
    out["user"] = userToJson(user);
    out["token"] = token;
    auto resp = jsonResponse(201, out);
    setCookie(resp, "mr_admin_session", token, state.cfg.admin.session_ttl_minutes * 60);
    reply(resp);
  } catch (const ApiError& e) {
    reply(errorResponse(e.status, e.code, e.what()));
  } catch (const std::exception&) {
    reply(errorResponse(500, "internal_error", "Internal error"));
  }
}

void registerAuthRoutes() {
  drogon::app().registerHandler(
      "/api/auth/registration-options",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        handleRegistrationOptions(req, std::move(cb));
      },
      {drogon::Get});
  drogon::app().registerHandler(
      "/api/auth/register/send-code",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        handleRegisterSendCode(req, std::move(cb));
      },
      {drogon::Post});
  drogon::app().registerHandler(
      "/api/auth/register",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        handleRegister(req, std::move(cb));
      },
      {drogon::Post});
  drogon::app().registerHandler(
      "/api/auth/login",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        handleLogin(req, std::move(cb));
      },
      {drogon::Post});
  drogon::app().registerHandler(
      "/api/auth/logout",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        handleLogout(req, std::move(cb));
      },
      {drogon::Post});
  drogon::app().registerHandler(
      "/api/auth/accept-invite",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        handleAcceptInvite(req, std::move(cb));
      },
      {drogon::Post});
  drogon::app().registerHandler(
      "/api/auth/me",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto auth = authenticateSession(req);
        if (!auth.ok) {
          reply(errorResponse(401, "unauthenticated", "Authentication required"));
          return;
        }
        Json::Value out(Json::objectValue);
        out["user"] = userToJson(auth.user);
        reply(jsonResponse(200, out));
      },
      {drogon::Get});
}

// ----------------------------- User self-service -----------------------------

void registerMeRoutes() {
  drogon::app().registerHandler(
      "/api/me",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto user = requireUser(req, reply);
        if (!user) return;
        Json::Value out(Json::objectValue);
        out["user"] = userToJson(*user);
        out["wallet"] = walletJson(appState().accounting->getWallet(user->id));
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/me/wallet",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto user = requireUser(req, reply);
        if (!user) return;
        reply(jsonResponse(200, walletJson(appState().accounting->getWallet(user->id))));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/me/ledger",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto user = requireUser(req, reply);
        if (!user) return;
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        for (const auto& e : appState().accounting->listLedger(user->id, queryInt(req, "limit", 100),
                                                               queryInt(req, "offset", 0))) {
          arr.append(ledgerJson(e));
        }
        out["entries"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/me/billing",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto user = requireUser(req, reply);
        if (!user) return;
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        for (const auto& b : appState().accounting->listBilling(
                 user->id, queryInt(req, "limit", 100), queryInt(req, "offset", 0))) {
          arr.append(billingJson(b));
        }
        out["records"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/me/usage",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto user = requireUser(req, reply);
        if (!user) return;
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        for (const auto& u : appState().accounting->listUsage(
                 user->id, queryInt(req, "limit", 100), queryInt(req, "offset", 0))) {
          arr.append(usageJson(u));
        }
        out["records"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/me/api-keys",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto user = requireUser(req, reply);
        if (!user) return;
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        for (const auto& c : appState().identity->listCredentials(user->id)) {
          arr.append(credentialJson(c));
        }
        out["keys"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/me/api-keys",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto user = requireUser(req, reply);
        if (!user) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          std::string label = reqStr(body, "label", "default");
          auto key = generateApiKey();
          auto cred = state.identity->createCredential(user->id, label, key.hash, key.prefix);
          Json::Value detail(Json::objectValue);
          detail["credential_id"] = cred.id;
          detail["prefix"] = cred.prefix;
          state.audit->record("user", user->id, "api_key_created", "user_credential", cred.id,
                              dumpJson(detail));
          Json::Value out(Json::objectValue);
          out["key"] = key.fullKey; // returned once
          out["credential"] = credentialJson(cred);
          reply(jsonResponse(201, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/me/api-keys/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& keyId) {
        HttpCallback reply = std::move(cb);
        auto user = requireUser(req, reply);
        if (!user) return;
        bool ok = appState().identity->revokeCredential(user->id, keyId);
        if (!ok) {
          reply(errorResponse(404, "not_found", "API key not found"));
          return;
        }
        appState().audit->record("user", user->id, "api_key_revoked", "user_credential", keyId,
                                 "{}");
        Json::Value out(Json::objectValue);
        out["ok"] = true;
        reply(jsonResponse(200, out));
      },
      {drogon::Delete});

  drogon::app().registerHandler(
      "/api/me/requests",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto user = requireUser(req, reply);
        if (!user) return;
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        for (const auto& r : appState().requests->listRequests(
                 queryInt(req, "limit", 50), queryInt(req, "offset", 0), user->id, "")) {
          arr.append(requestRecordToJson(r));
        }
        out["requests"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/me/sessions",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto user = requireUser(req, reply);
        if (!user) return;
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        for (const auto& s : appState().sessions->listSessions(
                 user->id, queryInt(req, "limit", 50), queryInt(req, "offset", 0))) {
          arr.append(sessionJson(s));
        }
        out["sessions"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/me/sessions/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& sessionId) {
        HttpCallback reply = std::move(cb);
        auto user = requireUser(req, reply);
        if (!user) return;
        try {
          int deleted = appState().sessions->deleteSession(sessionId, user->id);
          Json::Value out(Json::objectValue);
          out["deleted"] = deleted;
          reply(jsonResponse(200, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        }
      },
      {drogon::Delete});
}

// ----------------------------- Admin: users -----------------------------

void registerAdminUserRoutes() {
  drogon::app().registerHandler(
      "/api/users",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        AppState& state = appState();
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        for (const auto& u : state.identity->listUsers()) {
          Json::Value uj = userToJson(u);
          uj["wallet"] = walletJson(state.accounting->getWallet(u.id));
          arr.append(uj);
        }
        out["users"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/users",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          std::string username = trim(reqRequiredStr(body, "username"));
          std::string role = reqStr(body, "role", "user");
          if (role != "admin" && role != "user") {
            throw ApiError(400, "invalid_role", "role must be admin or user");
          }
          if (username.size() < 3 || username.size() > 64) {
            throw ApiError(400, "invalid_argument", "username must be 3..64 characters");
          }
          for (char c : username) {
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.')) {
              throw ApiError(400, "invalid_argument", "username contains invalid characters");
            }
          }
          int ttlHours = static_cast<int>(reqInt(body, "invite_ttl_hours",
                                                 state.cfg.admin.invite_ttl_hours));
          if (ttlHours < 1 || ttlHours > 24 * 30) ttlHours = state.cfg.admin.invite_ttl_hours;
          std::string invite = randomHex(32);
          std::string expires = isoAfterHours(ttlHours);
          User u = state.identity->createUser(username, role, "invited", "", sha256Hex(invite),
                                              expires, state.cfg.accounting.default_currency);
          state.audit->record("admin", actor->id, "user_created", "user", u.id, "{}");
          Json::Value out(Json::objectValue);
          out["user"] = userToJson(u);
          out["invite_token"] = invite; // returned once
          out["invite_expires_at"] = expires;
          reply(jsonResponse(201, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/users/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& userId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        AppState& state = appState();
        auto user = state.identity->findUserById(userId);
        if (!user) {
          reply(errorResponse(404, "not_found", "User not found"));
          return;
        }
        Json::Value out(Json::objectValue);
        out["user"] = userToJson(*user);
        out["wallet"] = walletJson(state.accounting->getWallet(userId));
        if (auto q = state.providers->getQuotaPolicyForUser(userId)) {
          out["quota"] = quotaPolicyToJson(*q);
        } else {
          out["quota"] = Json::Value(Json::nullValue);
        }
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/users/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& userId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          std::optional<std::string> role;
          std::optional<std::string> status;
          if (hasField(body, "role")) role = reqStr(body, "role");
          if (hasField(body, "status")) status = reqStr(body, "status");
          state.identity->updateUser(userId, role, status);
          if (status && *status == "disabled") {
            state.identity->revokeAdminSessionsForUser(userId);
          }
          auto updated = state.identity->findUserById(userId);
          state.audit->record("admin", actor->id, "user_updated", "user", userId,
                              dumpJson(body));
          reply(jsonResponse(200, userToJson(*updated)));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Patch});

  drogon::app().registerHandler(
      "/api/users/{1}/invites",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& userId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          auto user = state.identity->findUserById(userId);
          if (!user) {
            reply(errorResponse(404, "not_found", "User not found"));
            return;
          }
          if (user->status != "invited") {
            reply(errorResponse(409, "invite_not_allowed",
                                "Initialized users cannot receive a new invite link"));
            return;
          }
          Json::Value body = bodyJson(req);
          int ttlHours = static_cast<int>(reqInt(body, "invite_ttl_hours",
                                                 state.cfg.admin.invite_ttl_hours));
          if (ttlHours < 1 || ttlHours > 24 * 30) ttlHours = state.cfg.admin.invite_ttl_hours;
          std::string invite = randomHex(32);
          std::string expires = isoAfterHours(ttlHours);
          state.identity->setInvite(userId, sha256Hex(invite), expires, "invited");
          state.identity->revokeAdminSessionsForUser(userId);
          state.audit->record("admin", actor->id, "user_invited", "user", userId, "{}");
          Json::Value out(Json::objectValue);
          out["invite_token"] = invite;
          out["invite_expires_at"] = expires;
          reply(jsonResponse(200, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/users/{1}/wallet/adjust",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& userId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          if (!state.identity->findUserById(userId)) {
            throw ApiError(404, "not_found", "User not found");
          }
          Json::Value body = bodyJson(req);
          if (!hasField(body, "amount_micros")) {
            throw ApiError(400, "invalid_argument", "amount_micros is required");
          }
          int64_t amount = reqInt(body, "amount_micros", 0);
          std::string idem = reqRequiredStr(body, "idempotency_key");
          if (idem.size() > 160) throw ApiError(400, "invalid_argument", "idempotency_key too long");
          Json::Value meta(Json::objectValue);
          meta["note"] = reqStr(body, "note");
          meta["actor_id"] = actor->id;
          LedgerEntry e = state.accounting->adjust(userId, amount, idem, dumpJson(meta), true);
          Json::Value detail(Json::objectValue);
          detail["amount_micros"] = static_cast<Json::Int64>(amount);
          detail["idempotency_key"] = idem;
          detail["ledger_type"] = e.type;
          state.audit->record("admin", actor->id, "wallet_adjusted", "wallet_account", userId,
                              dumpJson(detail));
          Json::Value out(Json::objectValue);
          out["ledger_entry"] = ledgerJson(e);
          out["wallet"] = walletJson(state.accounting->getWallet(userId));
          reply(jsonResponse(200, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/users/{1}/ledger",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& userId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        AppState& state = appState();
        if (!state.identity->findUserById(userId)) {
          reply(errorResponse(404, "not_found", "User not found"));
          return;
        }
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        for (const auto& e : state.accounting->listLedger(
                 userId, queryInt(req, "limit", 100), queryInt(req, "offset", 0))) {
          arr.append(ledgerJson(e));
        }
        out["entries"] = arr;
        out["wallet"] = walletJson(state.accounting->getWallet(userId));
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/users/{1}/billing",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& userId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        for (const auto& b : appState().accounting->listBilling(
                 userId, queryInt(req, "limit", 100), queryInt(req, "offset", 0))) {
          arr.append(billingJson(b));
        }
        out["records"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/users/{1}/sessions/revoke",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& userId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        appState().identity->revokeAdminSessionsForUser(userId);
        appState().audit->record("admin", actor->id, "user_sessions_revoked", "user", userId, "{}");
        Json::Value out(Json::objectValue);
        out["ok"] = true;
        reply(jsonResponse(200, out));
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/users/{1}/sessions",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& userId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        int deleted = appState().sessions->deleteSessionsForUser(userId);
        appState().audit->record("admin", actor->id, "user_sessions_deleted", "user", userId,
                                 "{}");
        Json::Value out(Json::objectValue);
        out["deleted"] = deleted;
        reply(jsonResponse(200, out));
      },
      {drogon::Delete});

  drogon::app().registerHandler(
      "/api/users/{1}/quota",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& userId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        AppState& state = appState();
        if (!state.identity->findUserById(userId)) {
          reply(errorResponse(404, "not_found", "User not found"));
          return;
        }
        if (auto q = state.providers->getQuotaPolicyForUser(userId)) {
          reply(jsonResponse(200, quotaPolicyToJson(*q)));
        } else {
          reply(jsonResponse(200, Json::Value(Json::nullValue)));
        }
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/users/{1}/quota",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& userId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          if (!state.identity->findUserById(userId)) {
            throw ApiError(404, "not_found", "User not found");
          }
          Json::Value body = bodyJson(req);
          int maxConcurrent = static_cast<int>(
              reqInt(body, "max_concurrent", state.cfg.gateway.max_concurrent_per_user));
          int maxRpm = static_cast<int>(
              reqInt(body, "max_requests_per_minute", state.cfg.admin.api_rate_limit_per_minute));
          QuotaPolicy q = state.providers->upsertQuotaPolicy(userId, maxConcurrent, maxRpm);
          state.audit->record("admin", actor->id, "quota_policy_updated", "quota_policy", q.id,
                              dumpJson(quotaPolicyToJson(q)), q.configVersion);
          state.audit->recordConfigVersion("quota_policy", userId, q.configVersion,
                                           dumpJson(quotaPolicyToJson(q)), actor->id,
                                           "quota_policy_updated");
          reply(jsonResponse(200, quotaPolicyToJson(q)));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Put});
}

// ----------------------------- Admin: provider templates/accounts/keys -------------

void registerAdminProviderRoutes() {
  drogon::app().registerHandler(
      "/api/provider-templates",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        AppState& state = appState();
        for (const auto& t : state.providers->listTemplates()) arr.append(templateToJson(t));
        out["templates"] = arr;
        const auto compaction = state.settings->getCompactionConfig(state.cfg.session.compaction);
        const auto defaults = buildGlobalProviderConfig(state.cfg, compaction);
        for (const auto* section : {"timeouts", "retry", "compaction"}) {
          out["defaults"][section] = defaults[section];
        }
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/provider-templates",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          ProviderTemplate t;
          t.name = reqRequiredStr(body, "name");
          // Legacy difference fields are accepted during the dual-read
          // release; new template writes only store common config.
          if (hasField(body, "protocol")) t.protocol = reqStr(body, "protocol");
          if (hasField(body, "base_url")) t.baseUrl = reqStr(body, "base_url");
          t.authStyle = reqStr(body, "auth_style", "bearer");
          Json::Value cfg = templateConfigFromBody(body, Json::Value(Json::objectValue));
          t.configJson = dumpJson(cfg);
          t.nonsecretHeadersJson =
              hasField(body, "nonsecret_headers")
                  ? jsonFieldToStr(body, "nonsecret_headers", "{}")
                  : (hasField(body, "headers") ? jsonFieldToStr(body, "headers", "{}") : "{}");
          t.capabilitiesJson = jsonFieldToStr(body, "capabilities", "{}");
          t = state.providers->createTemplate(t);
          recordConfigChange(state, actor->id, "provider_template_created", "provider_template",
                             t.id, t.configVersion, templateToJson(t));
          reply(jsonResponse(201, templateToJson(t)));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/provider-templates/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& id) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        auto t = appState().providers->getTemplate(id);
        if (!t) {
          reply(errorResponse(404, "not_found", "Provider template not found"));
          return;
        }
        reply(jsonResponse(200, templateToJson(*t)));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/provider-templates/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& id) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          auto existing = state.providers->getTemplate(id);
          if (!existing) throw ApiError(404, "not_found", "Provider template not found");
          Json::Value body = bodyJson(req);
          ProviderTemplate t = *existing;
          if (hasField(body, "name")) t.name = reqStr(body, "name");
          if (hasField(body, "protocol")) t.protocol = reqStr(body, "protocol");
          if (hasField(body, "base_url")) t.baseUrl = reqStr(body, "base_url");
          if (hasField(body, "auth_style")) t.authStyle = reqStr(body, "auth_style");
          Json::Value existingCfg(Json::objectValue);
          if (!tryParseJson(existing->configJson, existingCfg) || !existingCfg.isObject())
            existingCfg = Json::Value(Json::objectValue);
          Json::Value cfg = templateConfigFromBody(body, existingCfg);
          t.configJson = dumpJson(cfg);
          if (hasField(body, "nonsecret_headers"))
            t.nonsecretHeadersJson = jsonFieldToStr(body, "nonsecret_headers", t.nonsecretHeadersJson);
          else if (hasField(body, "headers"))
            t.nonsecretHeadersJson = jsonFieldToStr(body, "headers", t.nonsecretHeadersJson);
          if (hasField(body, "capabilities"))
            t.capabilitiesJson = jsonFieldToStr(body, "capabilities", t.capabilitiesJson);
          t = state.providers->updateTemplate(id, t);
          recordConfigChange(state, actor->id, "provider_template_updated", "provider_template",
                             t.id, t.configVersion, templateToJson(t));
          reply(jsonResponse(200, templateToJson(t)));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Patch});

  drogon::app().registerHandler(
      "/api/provider-templates/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& id) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          state.providers->deleteTemplate(id);
          state.audit->record("admin", actor->id, "provider_template_deleted", "provider_template",
                              id, "{}");
          Json::Value out(Json::objectValue);
          out["ok"] = true;
          reply(jsonResponse(200, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        }
      },
      {drogon::Delete});

  drogon::app().registerHandler(
      "/api/provider-accounts",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        AppState& state = appState();
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        for (const auto& a : state.providers->listAccounts(queryStr(req, "template_id"))) {
          Json::Value aj = accountToJson(a);
          Json::Value names(Json::arrayValue);
          for (const auto& tid : a.templateIds) {
            if (auto t = state.providers->getTemplate(tid)) {
              names.append(t->name);
              if (!aj.isMember("template_name")) aj["template_name"] = t->name;
            }
          }
          aj["template_names"] = names;
          arr.append(aj);
        }
        out["accounts"] = arr;
        if (state.plugins) out["task_forms"] = state.plugins->taskForms();
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/provider-accounts",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          ProviderAccount a;
          applyAccountBody(body, a, true);
          a = state.providers->createAccount(a);
          recordConfigChange(state, actor->id, "provider_account_created", "provider_account",
                             a.id, a.configVersion, accountToJson(a));
          reply(jsonResponse(201, accountToJson(a)));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/provider-accounts/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& id) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        AppState& state = appState();
        auto a = state.providers->getAccount(id);
        if (!a) {
          reply(errorResponse(404, "not_found", "Provider account not found"));
          return;
        }
        Json::Value out = accountToJson(*a);
        Json::Value keys(Json::arrayValue);
        for (const auto& k : state.providers->listKeys(id)) keys.append(keyAdminJson(state, k));
        out["keys"] = keys;
        Json::Value tpls(Json::arrayValue);
        for (const auto& tid : a->templateIds) {
          if (auto t = state.providers->getTemplate(tid)) {
            tpls.append(templateToJson(*t));
            if (!out.isMember("template")) out["template"] = templateToJson(*t);
          }
        }
        out["templates"] = tpls;
        if (!out.isMember("template") && !a->templateId.empty()) {
          if (auto t = state.providers->getTemplate(a->templateId)) {
            out["template"] = templateToJson(*t);
          }
        }
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/provider-accounts/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& id) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          auto existing = state.providers->getAccount(id);
          if (!existing) throw ApiError(404, "not_found", "Provider account not found");
          Json::Value body = bodyJson(req);
          ProviderAccount a = *existing;
          // Legacy single-template PATCH shape: convert template difference
          // fields when no new-model fields were supplied.
          bool legacyTemplateSwitch = hasField(body, "template_id") &&
                                      !hasField(body, "template_ids") &&
                                      !hasField(body, "base_urls") &&
                                      !hasField(body, "models");
          applyAccountBody(body, a, false);
          if (legacyTemplateSwitch && !a.templateIds.empty()) {
            if (auto tpl = state.providers->getTemplate(a.templateIds.front())) {
              if (!tpl->baseUrl.empty() && !hasField(body, "base_urls") &&
                  !hasField(body, "endpoint"))
                a.baseUrls = {tpl->baseUrl};
            }
          }
          a = state.providers->updateAccount(id, a);
          recordConfigChange(state, actor->id, "provider_account_updated", "provider_account", a.id,
                             a.configVersion, accountToJson(a));
          reply(jsonResponse(200, accountToJson(a)));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Patch});

  drogon::app().registerHandler(
      "/api/provider-accounts/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& id) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          appState().providers->deleteAccount(id);
          appState().audit->record("admin", actor->id, "provider_account_deleted",
                                   "provider_account", id, "{}");
          Json::Value out(Json::objectValue);
          out["ok"] = true;
          reply(jsonResponse(200, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        }
      },
      {drogon::Delete});

  drogon::app().registerHandler(
      "/api/provider-accounts/{1}/tasks",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& accountId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          std::string type = reqStr(body, "type", "checkin");
          std::string idem = reqStr(body, "idempotency_key");
          std::string pluginId = reqStr(body, "plugin_id");
          std::string taskId = enqueuePluginTask(state, accountId, type, actor->id, idem, pluginId);
          Json::Value out(Json::objectValue);
          out["task_id"] = taskId;
          out["plugin_task"] = true;
          reply(jsonResponse(201, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/provider-accounts/{1}/keys",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& accountId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        AppState& state = appState();
        if (!state.providers->getAccount(accountId)) {
          reply(errorResponse(404, "account_not_found", "Provider account not found"));
          return;
        }
        Json::Value arr(Json::arrayValue);
        for (const auto& k : state.providers->listKeys(accountId)) {
          arr.append(keyAdminJson(state, k));
        }
        Json::Value out(Json::objectValue);
        out["keys"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/provider-accounts/{1}/keys",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& accountId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          std::string secret = reqRequiredStr(body, "secret");
          ProviderKey k;
          k.accountId = accountId;
          k.name = "default";
          k.weight = 1;
          k.status = "active";
          applyKeyBody(body, k, true);
          k.keyCiphertext = state.masterKey->encrypt(secret, "provider_key");
          std::string prefix = secret.size() > 6 ? secret.substr(0, 6) + "..." : "***";
          k.keyPrefix = prefix;
          if (body.isMember("task_config")) {
            k.id = newId();
            k.pluginTaskConfigCiphertext = buildProviderKeyTaskConfig(
                state, k, "", jsonFieldToStr(body, "task_config", "{}"));
          }
          k = state.providers->createKey(k);
          Json::Value detail(Json::objectValue);
          detail["provider_key_id"] = k.id;
          detail["account_id"] = accountId;
          detail["prefix"] = k.keyPrefix;
          state.audit->record("admin", actor->id, "provider_key_created", "provider_key", k.id,
                              dumpJson(detail));
          reply(jsonResponse(201, keyAdminJson(state, k)));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/provider-keys/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& keyId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          auto existing = state.providers->getKey(keyId);
          if (!existing) throw ApiError(404, "not_found", "Provider key not found");
          Json::Value body = bodyJson(req);
          ProviderKey k = *existing;
          applyKeyBody(body, k, false);
          std::string taskCiphertext;
          if (body.isMember("task_config")) {
            taskCiphertext = buildProviderKeyTaskConfig(
                state, k, existing->pluginTaskConfigCiphertext,
                jsonFieldToStr(body, "task_config", "{}"));
          }
          k = state.providers->updateKey(keyId, k);
          if (!taskCiphertext.empty()) {
            state.providers->updateKeyPluginTaskConfig(k.id, taskCiphertext);
            k.pluginTaskConfigCiphertext = taskCiphertext;
          }
          state.audit->record("admin", actor->id, "provider_key_updated", "provider_key", keyId,
                              dumpJson(keyToPublicJson(k)));
          reply(jsonResponse(200, keyAdminJson(state, k)));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Patch});

  drogon::app().registerHandler(
      "/api/provider-keys/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& keyId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          appState().providers->deleteKey(keyId);
          appState().audit->record("admin", actor->id, "provider_key_deleted", "provider_key",
                                   keyId, "{}");
          Json::Value out(Json::objectValue);
          out["ok"] = true;
          reply(jsonResponse(200, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        }
      },
      {drogon::Delete});
}

// ----------------------------- Admin: routing, pricing, requests, stats -------

void registerAdminRoutingPricingRoutes() {
  drogon::app().registerHandler(
      "/api/model-routing-config",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        reply(jsonResponse(200, SettingsStore::modelRoutingConfigToJson(
                                  appState().settings->getModelRoutingConfig())));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/model-routing-config",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          auto saved = appState().settings->saveModelRoutingConfig(bodyJson(req));
          Json::Value snapshot = SettingsStore::modelRoutingConfigToJson(saved);
          appState().audit->record("admin", actor->id, "model_routing_config_updated",
                                   "system_setting", "model_routing_config", dumpJson(snapshot));
          reply(jsonResponse(200, snapshot));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Put});

  drogon::app().registerHandler(
      "/api/model-catalog",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          Json::Value out(Json::objectValue);
          Json::Value models(Json::arrayValue);
          for (const auto& model : appState().executor->listRoutingTargets()) models.append(model);
          out["models"] = models;
          reply(jsonResponse(200, out));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/routing-policies",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        Json::Value arr(Json::arrayValue);
        for (const auto& p : appState().providers->listRoutingPolicies()) {
          arr.append(routingPolicyToJson(p));
        }
        Json::Value out(Json::objectValue);
        out["policies"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/routing-policies",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          RoutingPolicy p;
          p.name = reqRequiredStr(body, "name");
          p.scope = reqStr(body, "scope", "global");
          p.userId = reqStr(body, "user_id");
          p.modelPattern = reqStr(body, "model_pattern", "*");
          p.strategy = reqStr(body, "strategy", "priority_weighted");
          p.maxAttempts =
              static_cast<int>(reqInt(body, "max_attempts", state.cfg.gateway.default_max_attempts));
          p.configJson = jsonFieldToStr(body, "config", "{}");
          p.enabled = reqBool(body, "enabled", true);
          p = state.providers->createRoutingPolicy(p);
          recordConfigChange(state, actor->id, "routing_policy_created", "routing_policy", p.id,
                             p.configVersion, routingPolicyToJson(p));
          reply(jsonResponse(201, routingPolicyToJson(p)));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/routing-policies/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& id) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        auto p = appState().providers->getRoutingPolicy(id);
        if (!p) {
          reply(errorResponse(404, "not_found", "Routing policy not found"));
          return;
        }
        reply(jsonResponse(200, routingPolicyToJson(*p)));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/routing-policies/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& id) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          auto existing = state.providers->getRoutingPolicy(id);
          if (!existing) throw ApiError(404, "not_found", "Routing policy not found");
          Json::Value body = bodyJson(req);
          RoutingPolicy p = *existing;
          if (hasField(body, "name")) p.name = reqStr(body, "name");
          if (hasField(body, "scope")) p.scope = reqStr(body, "scope");
          if (hasField(body, "user_id")) p.userId = reqStr(body, "user_id");
          if (hasField(body, "model_pattern")) p.modelPattern = reqStr(body, "model_pattern");
          if (hasField(body, "strategy")) p.strategy = reqStr(body, "strategy");
          if (hasField(body, "max_attempts")) {
            p.maxAttempts = static_cast<int>(reqInt(body, "max_attempts", p.maxAttempts));
          }
          if (hasField(body, "config")) p.configJson = jsonFieldToStr(body, "config", p.configJson);
          if (hasField(body, "enabled")) p.enabled = reqBool(body, "enabled", p.enabled);
          p = state.providers->updateRoutingPolicy(id, p);
          recordConfigChange(state, actor->id, "routing_policy_updated", "routing_policy", p.id,
                             p.configVersion, routingPolicyToJson(p));
          reply(jsonResponse(200, routingPolicyToJson(p)));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Patch});

  drogon::app().registerHandler(
      "/api/routing-policies/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& id) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        appState().providers->deleteRoutingPolicy(id);
        appState().audit->record("admin", actor->id, "routing_policy_deleted", "routing_policy", id,
                                 "{}");
        Json::Value out(Json::objectValue);
        out["ok"] = true;
        reply(jsonResponse(200, out));
      },
      {drogon::Delete});

  drogon::app().registerHandler(
      "/api/price-versions",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        int limit = std::max(1, std::min(500, queryInt(req, "limit", 20)));
        int offset = std::max(0, queryInt(req, "offset", 0));
        int total = 0;
        Json::Value arr(Json::arrayValue);
        for (const auto& p : appState().accounting->listPriceVersionsPaged(limit, offset, &total)) {
          Json::Value j(Json::objectValue);
          j["id"] = p.id;
          j["model_pattern"] = p.modelPattern;
          Json::Value crons(Json::arrayValue);
          for (const auto& c : p.effectiveCrons) crons.append(c);
          j["effective_crons"] = crons;
          j["input_per_million_micros"] = static_cast<Json::Int64>(p.inputPerMillionMicros);
          j["output_per_million_micros"] = static_cast<Json::Int64>(p.outputPerMillionMicros);
          j["cache_read_per_million_micros"] =
              static_cast<Json::Int64>(p.cacheReadPerMillionMicros);
          j["cache_write_per_million_micros"] =
              static_cast<Json::Int64>(p.cacheWritePerMillionMicros);
          j["config_version"] = p.configVersion;
          j["created_at"] = p.createdAt;
          j["updated_at"] = p.updatedAt;
          arr.append(j);
        }
        Json::Value out(Json::objectValue);
        out["price_versions"] = arr;
        out["total"] = total;
        out["limit"] = limit;
        out["offset"] = offset;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/price-versions",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          for (const char* removed : {"provider", "currency", "effective_from", "effective_to",
                                      "provider_input_per_million_micros",
                                      "provider_output_per_million_micros",
                                      "provider_cache_read_per_million_micros"}) {
            if (hasField(body, removed)) {
              throw ApiError(400, "invalid_argument",
                             std::string(removed) + " is no longer supported");
            }
          }
          PriceVersion p;
          p.modelPattern = reqRequiredStr(body, "model_pattern");
          p.effectiveCrons = reqCronList(body, "effective_crons");
          p.inputPerMillionMicros = reqInt(body, "input_per_million_micros", 0);
          p.outputPerMillionMicros = reqInt(body, "output_per_million_micros", 0);
          p.cacheReadPerMillionMicros = reqInt(body, "cache_read_per_million_micros", 0);
          p.cacheWritePerMillionMicros = reqInt(body, "cache_write_per_million_micros", 0);
          p = state.accounting->createPriceVersion(p);
          Json::Value snapshot(Json::objectValue);
          snapshot["id"] = p.id;
          snapshot["model_pattern"] = p.modelPattern;
          snapshot["effective_crons"] = cronListJson(p.effectiveCrons);
          snapshot["input_per_million_micros"] =
              static_cast<Json::Int64>(p.inputPerMillionMicros);
          snapshot["output_per_million_micros"] =
              static_cast<Json::Int64>(p.outputPerMillionMicros);
          snapshot["config_version"] = p.configVersion;
          recordConfigChange(state, actor->id, "price_version_created", "price_version", p.id,
                             p.configVersion, snapshot);
          reply(jsonResponse(201, snapshot));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/price-versions/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& id) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          auto existing = state.accounting->getPriceVersion(id);
          if (!existing) throw ApiError(404, "not_found", "Price version not found");
          Json::Value body = bodyJson(req);
          for (const char* removed : {"provider", "currency", "effective_from", "effective_to",
                                      "provider_input_per_million_micros",
                                      "provider_output_per_million_micros",
                                      "provider_cache_read_per_million_micros"}) {
            if (hasField(body, removed)) {
              throw ApiError(400, "invalid_argument",
                             std::string(removed) + " is no longer supported");
            }
          }
          PriceVersion p = *existing;
          if (hasField(body, "model_pattern")) p.modelPattern = reqStr(body, "model_pattern");
          if (hasField(body, "effective_crons")) {
            p.effectiveCrons = reqCronList(body, "effective_crons");
          }
          if (hasField(body, "input_per_million_micros")) {
            p.inputPerMillionMicros = reqInt(body, "input_per_million_micros", p.inputPerMillionMicros);
          }
          if (hasField(body, "output_per_million_micros")) {
            p.outputPerMillionMicros = reqInt(body, "output_per_million_micros", p.outputPerMillionMicros);
          }
          if (hasField(body, "cache_read_per_million_micros")) {
            p.cacheReadPerMillionMicros =
                reqInt(body, "cache_read_per_million_micros", p.cacheReadPerMillionMicros);
          }
          if (hasField(body, "cache_write_per_million_micros")) {
            p.cacheWritePerMillionMicros =
                reqInt(body, "cache_write_per_million_micros", p.cacheWritePerMillionMicros);
          }
          p = state.accounting->updatePriceVersion(id, p);
          Json::Value snapshot(Json::objectValue);
          snapshot["id"] = p.id;
          snapshot["model_pattern"] = p.modelPattern;
          snapshot["effective_crons"] = cronListJson(p.effectiveCrons);
          snapshot["input_per_million_micros"] =
              static_cast<Json::Int64>(p.inputPerMillionMicros);
          snapshot["output_per_million_micros"] =
              static_cast<Json::Int64>(p.outputPerMillionMicros);
          snapshot["config_version"] = p.configVersion;
          snapshot["updated_at"] = p.updatedAt;
          recordConfigChange(state, actor->id, "price_version_updated", "price_version", p.id,
                             p.configVersion, snapshot);
          reply(jsonResponse(200, snapshot));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Patch});

  drogon::app().registerHandler(
      "/api/price-versions/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& id) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          appState().accounting->deletePriceVersion(id);
          appState().audit->record("admin", actor->id, "price_version_deleted", "price_version", id,
                                   "{}");
          Json::Value out(Json::objectValue);
          out["ok"] = true;
          reply(jsonResponse(200, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        }
      },
      {drogon::Delete});

  // POST /api/price-versions/sync-catalog
  // Fetches the configured pi.dev price catalog, normalizes provider-qualified
  // model ids (e.g. "us.anthropic.claude-x", "vendor/model", "*/model",
  // "*.model"), deduplicates them by bare model name and upserts one price
  // version per model. Runs on the worker pool because it performs blocking
  // outbound HTTP.
  drogon::app().registerHandler(
      "/api/price-versions/sync-catalog",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        Json::Value body;
        try {
          body = bodyJson(req);
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
          return;
        }
        std::string urlOverride = reqStr(body, "url");
        AppState& state = appState();
        std::string catalogUrl =
            urlOverride.empty() ? state.cfg.accounting.catalog_url : urlOverride;
        if (trim(catalogUrl).empty()) {
          reply(errorResponse(400, "invalid_argument", "catalog_url is empty"));
          return;
        }
        std::string actorId = actor->id;
        auto loop = drogon::app().getLoop();
        auto sharedReply = std::make_shared<HttpCallback>(std::move(reply));
        bool submitted = state.pool->submit([loop, sharedReply, actorId, catalogUrl]() {
          Json::Value out(Json::objectValue);
          int status = 200;
          std::string errorCode;
          std::string errorMessage;
          try {
            AppState& st = appState();
            TransportOptions topts;
            topts.connectTimeoutMs = st.cfg.gateway.connect_timeout_ms;
            topts.idleTimeoutMs = st.cfg.gateway.idle_timeout_ms;
            topts.caBundlePath = st.cfg.ca_bundle_path.value_or("");
            topts.insecureSkipTlsVerify = st.cfg.insecure_skip_tls_verify;
            UpstreamConnection conn(topts);
            UpstreamRequest ureq;
            ureq.method = "GET";
            ureq.url = catalogUrl;
            ureq.headers["Accept"] = "application/json";
            std::string errCat, errMsg;
            bool sentAny = false;
            constexpr int kFetchTimeoutMs = 30000;
            if (!conn.openHttp(ureq, errCat, errMsg, sentAny, kFetchTimeoutMs)) {
              status = 502;
              errorCode = "catalog_fetch_failed";
              errorMessage = "catalog fetch failed: " + errCat + " " + errMsg;
            } else {
              int httpStatus = conn.statusCode();
              std::string bodyText;
              std::string readErr;
              ReadResult rr =
                  conn.readAll(bodyText, 32 * 1024 * 1024, kFetchTimeoutMs, readErr);
              if (rr == ReadResult::Error || rr == ReadResult::Timeout) {
                status = 502;
                errorCode = "catalog_fetch_failed";
                errorMessage = "catalog read failed: " + readErr;
              } else if (httpStatus < 200 || httpStatus >= 300) {
                status = 502;
                errorCode = "catalog_fetch_failed";
                errorMessage = "catalog returned HTTP " + std::to_string(httpStatus);
              } else {
                Json::Value catalog;
                if (!tryParseJson(bodyText, catalog) || !catalog.isObject()) {
                  status = 502;
                  errorCode = "catalog_invalid";
                  errorMessage = "catalog payload is not a JSON object";
                } else {
                  int skipped = 0;
                  std::vector<CatalogModel> models = parsePiCatalog(catalog, &skipped);
                  int created = 0, updated = 0, unchanged = 0;
                  Json::Value changes(Json::arrayValue);
                  for (const auto& m : models) {
                    bool wasCreated = false, wasChanged = false;
                    PriceVersion pv = st.accounting->upsertCatalogPrice(m, wasCreated, wasChanged);
                    if (wasCreated) {
                      created++;
                    } else if (wasChanged) {
                      updated++;
                    } else {
                      unchanged++;
                    }
                    if (wasCreated || wasChanged) {
                      Json::Value c(Json::objectValue);
                      c["model"] = m.modelName;
                      c["action"] = wasCreated ? "created" : "updated";
                      c["input_per_million_micros"] =
                          static_cast<Json::Int64>(pv.inputPerMillionMicros);
                      c["output_per_million_micros"] =
                          static_cast<Json::Int64>(pv.outputPerMillionMicros);
                      c["cache_read_per_million_micros"] =
                          static_cast<Json::Int64>(pv.cacheReadPerMillionMicros);
                      c["cache_write_per_million_micros"] =
                          static_cast<Json::Int64>(pv.cacheWritePerMillionMicros);
                      changes.append(c);
                    }
                  }
                  out["ok"] = true;
                  out["source"] = catalogUrl;
                  out["total_models"] = static_cast<int>(models.size());
                  out["created"] = created;
                  out["updated"] = updated;
                  out["unchanged"] = unchanged;
                  out["skipped"] = skipped;
                  out["changes"] = changes;
                  st.audit->record("admin", actorId, "price_catalog_synced", "price_version", "",
                                   dumpJson(out));
                }
              }
            }
          } catch (const std::exception& e) {
            status = 500;
            errorCode = "internal_error";
            errorMessage = "Internal error";
            (void)e;
          }
          Json::Value finalBody;
          int finalStatus = status;
          if (status != 200) {
            finalBody = Json::Value(Json::objectValue);
            Json::Value err(Json::objectValue);
            err["code"] = errorCode;
            err["message"] = errorMessage;
            finalBody["error"] = err;
          } else {
            finalBody = out;
          }
          loop->queueInLoop([sharedReply, finalStatus, finalBody]() {
            (*sharedReply)(jsonResponse(finalStatus, finalBody));
          });
        });
        if (!submitted) {
          reply(errorResponse(503, "busy", "Worker pool is shutting down"));
        }
      },
      {drogon::Post});
}

void registerAdminInspectionRoutes() {
  drogon::app().registerHandler(
      "/api/dashboard/overview",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireUser(req, reply);
        if (!actor) return;

        AppState& state = appState();
        const int requestedHours = queryInt(req, "range_hours", 24);
        const int hours = requestedHours <= 24 ? 24 : requestedHours <= 24 * 7 ? 24 * 7 : 24 * 30;
        const int bucketMinutes = hours == 24 ? 30 : 24 * 60;
        const int64_t generatedMs = nowMs();
        const int64_t fromMs = generatedMs - static_cast<int64_t>(hours) * 3600 * 1000;
        const int64_t bucketMs = static_cast<int64_t>(bucketMinutes) * 60 * 1000;
        const int64_t alignedFromMs = (fromMs / bucketMs) * bucketMs;
        const std::string fromIso = isoFromMs(alignedFromMs);
        const std::string toIso = isoFromMs(generatedMs);

        auto makeBuckets = [&]() {
          std::vector<Json::Value> out;
          for (int64_t t = alignedFromMs; t < generatedMs; t += bucketMs) {
            Json::Value b(Json::objectValue);
            b["start"] = isoFromMs(t);
            b["requests"] = Json::Int64(0);
            b["succeeded"] = Json::Int64(0);
            b["failed"] = Json::Int64(0);
            b["cancelled"] = Json::Int64(0);
            b["partial"] = Json::Int64(0);
            b["prompt_tokens"] = Json::Int64(0);
            b["completion_tokens"] = Json::Int64(0);
            b["total_tokens"] = Json::Int64(0);
            b["revenue_micros"] = Json::Int64(0);
            out.push_back(std::move(b));
          }
          return out;
        };
        auto bucketIndex = [&](int64_t bucketStart) -> size_t {
          if (bucketStart < alignedFromMs) return std::numeric_limits<size_t>::max();
          const int64_t index = (bucketStart - alignedFromMs) / bucketMs;
          const size_t count = static_cast<size_t>((generatedMs - alignedFromMs + bucketMs - 1) / bucketMs);
          return index < 0 || static_cast<size_t>(index) >= count
                     ? std::numeric_limits<size_t>::max()
                     : static_cast<size_t>(index);
        };
        auto statsForUser = [&](const std::string& userId) {
          Json::Value result(Json::objectValue);
          auto reqRow = state.db->queryOne(
              "SELECT COUNT(*) AS total, "
              "SUM(CASE WHEN status='succeeded' THEN 1 ELSE 0 END) AS succeeded, "
              "SUM(CASE WHEN status='failed' THEN 1 ELSE 0 END) AS failed, "
              "SUM(CASE WHEN status='cancelled' THEN 1 ELSE 0 END) AS cancelled, "
              "SUM(CASE WHEN status='partial' THEN 1 ELSE 0 END) AS partial "
              "FROM request_records WHERE user_id = ? AND created_at >= ? AND created_at < ?",
              {SqlValue::text(userId), SqlValue::text(fromIso), SqlValue::text(toIso)});
          result["from"] = fromIso;
          result["to"] = toIso;
          result["requests"] = reqRow ? Json::Int64(rowInt(*reqRow, "total")) : Json::Int64(0);
          result["succeeded"] = reqRow ? Json::Int64(rowInt(*reqRow, "succeeded")) : Json::Int64(0);
          result["failed"] = reqRow ? Json::Int64(rowInt(*reqRow, "failed")) : Json::Int64(0);
          result["cancelled"] = reqRow ? Json::Int64(rowInt(*reqRow, "cancelled")) : Json::Int64(0);
          result["partial"] = reqRow ? Json::Int64(rowInt(*reqRow, "partial")) : Json::Int64(0);

          auto usageRow = state.db->queryOne(
              "SELECT COALESCE(SUM(u.prompt_tokens),0) AS p, "
              "COALESCE(SUM(u.completion_tokens),0) AS c, COALESCE(SUM(u.total_tokens),0) AS t "
              "FROM usage_records u JOIN request_records r ON r.id = u.request_id "
              "WHERE r.user_id = ? AND u.created_at >= ? AND u.created_at < ?",
              {SqlValue::text(userId), SqlValue::text(fromIso), SqlValue::text(toIso)});
          result["prompt_tokens"] = usageRow ? Json::Int64(rowInt(*usageRow, "p")) : Json::Int64(0);
          result["completion_tokens"] = usageRow ? Json::Int64(rowInt(*usageRow, "c")) : Json::Int64(0);
          result["total_tokens"] = usageRow ? Json::Int64(rowInt(*usageRow, "t")) : Json::Int64(0);

          auto billingRow = state.db->queryOne(
              "SELECT COALESCE(SUM(amount_micros),0) AS revenue FROM billing_records "
              "WHERE user_id = ? AND created_at >= ? AND created_at < ? AND status='settled'",
              {SqlValue::text(userId), SqlValue::text(fromIso), SqlValue::text(toIso)});
          result["revenue_micros"] = billingRow ? Json::Int64(rowInt(*billingRow, "revenue")) : Json::Int64(0);

          auto buckets = makeBuckets();
          const int64_t bucketSeconds = static_cast<int64_t>(bucketMinutes) * 60;
          auto requestRows = state.db->query(
              "SELECT (CAST(strftime('%s', created_at) AS INTEGER) / ?) * ? AS bucket, "
              "COUNT(*) AS total, SUM(CASE WHEN status='succeeded' THEN 1 ELSE 0 END) AS succeeded, "
              "SUM(CASE WHEN status='failed' THEN 1 ELSE 0 END) AS failed, "
              "SUM(CASE WHEN status='cancelled' THEN 1 ELSE 0 END) AS cancelled, "
              "SUM(CASE WHEN status='partial' THEN 1 ELSE 0 END) AS partial "
              "FROM request_records WHERE user_id = ? AND created_at >= ? AND created_at < ? GROUP BY bucket",
              {SqlValue::integer(bucketSeconds), SqlValue::integer(bucketSeconds), SqlValue::text(userId),
               SqlValue::text(fromIso), SqlValue::text(toIso)});
          for (const auto& row : requestRows) {
            size_t i = bucketIndex(rowInt(row, "bucket") * 1000);
            if (i == std::numeric_limits<size_t>::max()) continue;
            buckets[i]["requests"] = Json::Int64(rowInt(row, "total"));
            buckets[i]["succeeded"] = Json::Int64(rowInt(row, "succeeded"));
            buckets[i]["failed"] = Json::Int64(rowInt(row, "failed"));
            buckets[i]["cancelled"] = Json::Int64(rowInt(row, "cancelled"));
            buckets[i]["partial"] = Json::Int64(rowInt(row, "partial"));
          }
          auto usageRows = state.db->query(
              "SELECT (CAST(strftime('%s', u.created_at) AS INTEGER) / ?) * ? AS bucket, "
              "SUM(u.prompt_tokens) AS p, SUM(u.completion_tokens) AS c, SUM(u.total_tokens) AS t "
              "FROM usage_records u JOIN request_records r ON r.id = u.request_id "
              "WHERE r.user_id = ? AND u.created_at >= ? AND u.created_at < ? GROUP BY bucket",
              {SqlValue::integer(bucketSeconds), SqlValue::integer(bucketSeconds), SqlValue::text(userId),
               SqlValue::text(fromIso), SqlValue::text(toIso)});
          for (const auto& row : usageRows) {
            size_t i = bucketIndex(rowInt(row, "bucket") * 1000);
            if (i == std::numeric_limits<size_t>::max()) continue;
            buckets[i]["prompt_tokens"] = Json::Int64(rowInt(row, "p"));
            buckets[i]["completion_tokens"] = Json::Int64(rowInt(row, "c"));
            buckets[i]["total_tokens"] = Json::Int64(rowInt(row, "t"));
          }
          auto billingRows = state.db->query(
              "SELECT (CAST(strftime('%s', created_at) AS INTEGER) / ?) * ? AS bucket, "
              "SUM(amount_micros) AS revenue FROM billing_records "
              "WHERE user_id = ? AND created_at >= ? AND created_at < ? AND status='settled' GROUP BY bucket",
              {SqlValue::integer(bucketSeconds), SqlValue::integer(bucketSeconds), SqlValue::text(userId),
               SqlValue::text(fromIso), SqlValue::text(toIso)});
          for (const auto& row : billingRows) {
            size_t i = bucketIndex(rowInt(row, "bucket") * 1000);
            if (i == std::numeric_limits<size_t>::max()) continue;
            buckets[i]["revenue_micros"] = Json::Int64(rowInt(row, "revenue"));
          }
          Json::Value bucketArray(Json::arrayValue);
          for (auto& bucket : buckets) bucketArray.append(std::move(bucket));
          result["buckets"] = bucketArray;
          return result;
        };

        Json::Value out(Json::objectValue);
        out["generated_at"] = isoFromMs(generatedMs);
        out["range_hours"] = hours;
        out["bucket_minutes"] = bucketMinutes;
        const bool managementView = actor->role == "admin" && queryStr(req, "scope") != "user";
        const bool includeProviderKeys = queryStr(req, "include_provider_keys") == "1" ||
                                        queryStr(req, "include_provider_keys") == "true";
        if (managementView) {
          out["scope"] = "admin";
          out["summary"] = state.accounting->querySummary(fromMs, generatedMs);
          Json::Value buckets(Json::arrayValue);
          for (const auto& b : state.accounting->queryTimeseries(fromMs, generatedMs, bucketMinutes)) {
            Json::Value j(Json::objectValue);
            j["start"] = b.bucketStart;
            j["requests"] = Json::Int64(b.requests);
            j["succeeded"] = Json::Int64(b.succeeded);
            j["failed"] = Json::Int64(b.failed);
            j["cancelled"] = Json::Int64(b.cancelled);
            j["partial"] = Json::Int64(b.partial);
            j["prompt_tokens"] = Json::Int64(b.promptTokens);
            j["completion_tokens"] = Json::Int64(b.completionTokens);
            j["total_tokens"] = Json::Int64(b.totalTokens);
            j["revenue_micros"] = Json::Int64(b.revenueMicros);
            buckets.append(j);
          }
          out["buckets"] = buckets;

          Json::Value counts(Json::objectValue);
          auto count = [&](const std::string& sql, const SqlParams& params = SqlParams()) -> int64_t {
            auto row = state.db->queryOne(sql, params);
            return row ? rowInt(*row, "count") : 0;
          };
          counts["users"] = Json::Int64(count("SELECT COUNT(*) AS count FROM users"));
          counts["active_users"] = Json::Int64(count(
              "SELECT COUNT(*) AS count FROM users WHERE status = ?", {SqlValue::text("active")}));
          counts["provider_accounts"] = Json::Int64(count("SELECT COUNT(*) AS count FROM provider_accounts"));
          counts["active_provider_accounts"] = Json::Int64(count(
              "SELECT COUNT(*) AS count FROM provider_accounts WHERE status = ?", {SqlValue::text("active")}));
          counts["provider_keys"] = Json::Int64(count("SELECT COUNT(*) AS count FROM provider_keys"));
          counts["active_provider_keys"] = Json::Int64(count(
              "SELECT COUNT(*) AS count FROM provider_keys WHERE status = ?", {SqlValue::text("active")}));
          counts["healthy_provider_keys"] = Json::Int64(count(
              "SELECT COUNT(*) AS count FROM provider_keys WHERE status = ? "
              "AND (cooldown_until IS NULL OR cooldown_until = '' OR cooldown_until <= ?) "
              "AND consecutive_failures = 0",
              {SqlValue::text("active"), SqlValue::text(toIso)}));
          auto walletTotal = state.db->queryOne(
              "SELECT COALESCE(SUM(balance_micros),0) AS balance FROM wallet_accounts");
          counts["total_wallet_balance_micros"] = Json::Int64(walletTotal ? rowInt(*walletTotal, "balance") : 0);
          out["counts"] = counts;

          std::map<std::string, ProviderAccount> accounts;
          for (const auto& account : state.providers->listAccounts()) accounts.emplace(account.id, account);
          std::map<std::string, std::map<std::string, Json::Value>> latestTasks;
          for (const auto& row : state.db->query(
                   "SELECT id, task_type, status, payload_json, result_json, last_error, updated_at, completed_at "
                   "FROM plugin_task WHERE task_type IN (?,?) ORDER BY updated_at DESC, id DESC LIMIT 5000",
                   {SqlValue::text("checkin"), SqlValue::text("balance")})) {
            Json::Value payload;
            if (!tryParseJson(rowText(row, "payload_json", "{}"), payload) || !payload.isObject()) continue;
            std::string keyId = jsonString(payload, "provider_key_id");
            if (keyId.empty()) keyId = jsonString(payload, "key_id");
            if (keyId.empty() || latestTasks[keyId].count(rowText(row, "task_type"))) continue;
            Json::Value task(Json::objectValue);
            task["id"] = rowText(row, "id");
            task["task_type"] = rowText(row, "task_type");
            task["status"] = rowText(row, "status");
            task["updated_at"] = rowText(row, "updated_at");
            if (!rowText(row, "completed_at").empty()) task["completed_at"] = rowText(row, "completed_at");
            Json::Value result;
            Json::Value safeResult(Json::objectValue);
            if (tryParseJson(rowText(row, "result_json"), result) && result.isObject()) {
              for (const char* field : {"balance_micros", "currency", "checked_in", "outcome", "message", "error"}) {
                if (result.isMember(field) && (result[field].isString() || result[field].isBool() || result[field].isIntegral())) {
                  task[field] = result[field];
                  safeResult[field] = result[field];
                }
              }
            }
            task["result"] = safeResult;
            if (!rowText(row, "last_error").empty()) task["error"] = rowText(row, "last_error");
            latestTasks[keyId][rowText(row, "task_type")] = task;
          }

          if (includeProviderKeys) {
            Json::Value providerKeys(Json::arrayValue);
            const int64_t bucketSeconds = static_cast<int64_t>(bucketMinutes) * 60;
          for (const auto& key : state.providers->listAllKeys()) {
            Json::Value card(Json::objectValue);
            card["id"] = key.id;
            card["account_id"] = key.accountId;
            card["name"] = key.name;
            card["prefix"] = key.keyPrefix;
            card["status"] = key.status;
            card["cooldown_until"] = key.cooldownUntil.empty() ? Json::Value(Json::nullValue) : Json::Value(key.cooldownUntil);
            card["consecutive_failures"] = key.consecutiveFailures;
            card["last_error"] = key.lastError;
            bool cooldown = !key.cooldownUntil.empty() && key.cooldownUntil > toIso;
            card["health"] = (key.status == "active" && !cooldown && key.consecutiveFailures == 0) ? "healthy" : "unhealthy";
            auto account = accounts.find(key.accountId);
            if (account != accounts.end()) {
              card["account_name"] = account->second.name;
              card["balance_micros"] = account->second.balanceMicros ? Json::Int64(*account->second.balanceMicros) : Json::Value(Json::nullValue);
              card["balance_currency"] = account->second.balanceCurrency.empty() ? Json::Value(Json::nullValue) : Json::Value(account->second.balanceCurrency);
              card["last_balance_at"] = account->second.lastBalanceAt.empty() ? Json::Value(Json::nullValue) : Json::Value(account->second.lastBalanceAt);
              card["last_checkin_at"] = account->second.lastCheckinAt.empty() ? Json::Value(Json::nullValue) : Json::Value(account->second.lastCheckinAt);
            } else {
              card["account_name"] = Json::Value(Json::nullValue);
              card["balance_micros"] = Json::Value(Json::nullValue);
              card["balance_currency"] = Json::Value(Json::nullValue);
              card["last_balance_at"] = Json::Value(Json::nullValue);
              card["last_checkin_at"] = Json::Value(Json::nullValue);
            }
            Json::Value tasks(Json::objectValue);
            for (const char* type : {"checkin", "balance"}) {
              auto it = latestTasks[key.id].find(type);
              tasks[type] = it == latestTasks[key.id].end() ? Json::Value(Json::nullValue) : it->second;
            }
            card["tasks"] = tasks;
            const auto applyTaskHealth = [&](const char* type, const char* timeField,
                                             const char* balanceField, const char* currencyField) {
              const Json::Value& task = tasks[type];
              if (!task.isObject()) return;
              const std::string completedAt = jsonString(task, "completed_at");
              const std::string updatedAt = jsonString(task, "updated_at");
              if (std::string(type) == "checkin") {
                card["checkin_status"] = task.get("status", Json::Value(Json::nullValue));
                if (task["checked_in"].isBool() && task["checked_in"].asBool()) {
                  card[timeField] = completedAt.empty() ? updatedAt : completedAt;
                }
              } else if (task[balanceField].isNumeric()) {
                card[balanceField] = task[balanceField].asInt64();
                if (task[currencyField].isString()) card[currencyField] = task[currencyField];
                card[timeField] = completedAt.empty() ? updatedAt : completedAt;
              }
            };
            applyTaskHealth("checkin", "last_checkin_at", "balance_micros", "balance_currency");
            applyTaskHealth("balance", "last_balance_at", "balance_micros", "balance_currency");
            if (!card.isMember("checkin_status")) card["checkin_status"] = Json::Value(Json::nullValue);

            auto history = makeBuckets();
            auto rows = state.db->query(
                "SELECT (CAST(strftime('%s', started_at) AS INTEGER) / ?) * ? AS bucket, "
                "COUNT(*) AS total, SUM(CASE WHEN status='succeeded' THEN 1 ELSE 0 END) AS succeeded, "
                "SUM(CASE WHEN status='failed' THEN 1 ELSE 0 END) AS failed "
                "FROM request_attempts WHERE provider_key_id = ? AND started_at >= ? AND started_at < ? GROUP BY bucket",
              {SqlValue::integer(bucketSeconds), SqlValue::integer(bucketSeconds), SqlValue::text(key.id),
               SqlValue::text(fromIso), SqlValue::text(toIso)});
            int64_t totalRequests = 0;
            int64_t totalSucceeded = 0;
            int64_t totalFailed = 0;
            for (const auto& row : rows) {
              size_t i = bucketIndex(rowInt(row, "bucket") * 1000);
              if (i == std::numeric_limits<size_t>::max()) continue;
              const int64_t total = rowInt(row, "total");
              const int64_t succeeded = rowInt(row, "succeeded");
              const int64_t failed = rowInt(row, "failed");
              history[i]["succeeded"] = Json::Int64(succeeded);
              history[i]["failed"] = Json::Int64(failed);
              totalRequests += total;
              totalSucceeded += succeeded;
              totalFailed += failed;
            }
            Json::Value historyArray(Json::arrayValue);
            for (auto& bucket : history) historyArray.append(std::move(bucket));
            card["buckets"] = historyArray;
            card["succeeded"] = Json::Int64(totalSucceeded);
            card["failed"] = Json::Int64(totalFailed);
            card["requests"] = Json::Int64(totalRequests);
            providerKeys.append(card);
          }
            out["provider_keys"] = providerKeys;
          }
        } else {
          out["scope"] = "user";
          Json::Value stats = statsForUser(actor->id);
          Json::Value userSummary = stats;
          userSummary.removeMember("buckets");
          out["summary"] = userSummary;
          out["buckets"] = stats["buckets"];
          Json::Value user(Json::objectValue);
          user["id"] = actor->id;
          user["username"] = actor->username;
          user["email"] = actor->email;
          user["role"] = actor->role;
          user["status"] = actor->status;
          user["wallet"] = walletJson(state.accounting->getWallet(actor->id));
          Json::Value keys(Json::arrayValue);
          for (const auto& credential : state.identity->listCredentials(actor->id)) keys.append(credentialJson(credential));
          user["api_keys"] = keys;
          Json::Value counts(Json::objectValue);
          counts["request_count"] = stats["requests"];
          auto usageCount = state.db->queryOne(
              "SELECT COUNT(*) AS count FROM usage_records u JOIN request_records r ON r.id = u.request_id WHERE r.user_id = ?",
              {SqlValue::text(actor->id)});
          counts["usage_count"] = Json::Int64(usageCount ? rowInt(*usageCount, "count") : 0);
          auto sessionCount = state.db->queryOne("SELECT COUNT(*) AS count FROM sessions WHERE user_id = ?", {SqlValue::text(actor->id)});
          counts["session_count"] = Json::Int64(sessionCount ? rowInt(*sessionCount, "count") : 0);
          counts["api_key_count"] = Json::Int64(static_cast<int64_t>(keys.size()));
          user["counts"] = counts;
          user["summary"] = userSummary;
          out["user"] = user;
        }
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/requests",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        int limit = std::max(1, std::min(500, queryInt(req, "limit", 100)));
        int offset = std::max(0, queryInt(req, "offset", 0));
        Json::Value arr(Json::arrayValue);
        for (const auto& r : appState().requests->listRequests(
                 limit, offset, queryStr(req, "user_id"), queryStr(req, "status"))) {
          arr.append(requestRecordToJson(r));
        }
        Json::Value out(Json::objectValue);
        out["requests"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/requests/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& requestId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        AppState& state = appState();
        auto r = state.requests->getRequest(requestId);
        if (!r) {
          reply(errorResponse(404, "not_found", "Request not found"));
          return;
        }
        Json::Value out(Json::objectValue);
        out["request"] = requestRecordToJson(*r);
        Json::Value attempts(Json::arrayValue);
        for (const auto& a : state.requests->attemptsFor(requestId)) {
          attempts.append(requestAttemptToJson(a));
        }
        out["attempts"] = attempts;
        auto usageRow = state.db->queryOne("SELECT * FROM usage_records WHERE request_id = ?",
                                           {SqlValue::text(requestId)});
        if (usageRow) {
          Json::Value u(Json::objectValue);
          u["usage_source"] = rowText(*usageRow, "usage_source");
          u["prompt_tokens"] = static_cast<Json::Int64>(rowInt(*usageRow, "prompt_tokens"));
          u["completion_tokens"] = static_cast<Json::Int64>(rowInt(*usageRow, "completion_tokens"));
          u["cache_read_tokens"] = static_cast<Json::Int64>(rowInt(*usageRow, "cache_read_tokens"));
          u["cache_write_tokens"] =
              static_cast<Json::Int64>(rowInt(*usageRow, "cache_write_tokens"));
          u["reasoning_tokens"] = static_cast<Json::Int64>(rowInt(*usageRow, "reasoning_tokens"));
          u["total_tokens"] = static_cast<Json::Int64>(rowInt(*usageRow, "total_tokens"));
          u["price_version_id"] = rowText(*usageRow, "price_version_id");
          u["provider_usage"] = parseJsonColumn(rowText(*usageRow, "provider_usage_json"));
          u["gateway_estimate"] = parseJsonColumn(rowText(*usageRow, "gateway_estimate_json"));
          out["usage"] = u;
        } else {
          out["usage"] = Json::Value(Json::nullValue);
        }
        if (auto b = state.accounting->findBillingByRequest(requestId)) {
          out["billing"] = billingJson(*b);
        } else {
          out["billing"] = Json::Value(Json::nullValue);
        }
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/usage",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        std::string userId = queryStr(req, "user_id");
        if (userId.empty()) {
          Json::Value out(Json::objectValue);
          Json::Value arr(Json::arrayValue);
          auto rows = appState().db->query(
              "SELECT u.* FROM usage_records u ORDER BY u.created_at DESC LIMIT ?",
              {SqlValue::integer(queryInt(req, "limit", 100))});
          for (const auto& r : rows) {
            UsageRecord u;
            u.id = rowText(r, "id");
            u.requestId = rowText(r, "request_id");
            u.usageSource = rowText(r, "usage_source");
            u.promptTokens = rowInt(r, "prompt_tokens");
            u.completionTokens = rowInt(r, "completion_tokens");
            u.cacheReadTokens = rowInt(r, "cache_read_tokens");
            u.cacheWriteTokens = rowInt(r, "cache_write_tokens");
            u.reasoningTokens = rowInt(r, "reasoning_tokens");
            u.totalTokens = rowInt(r, "total_tokens");
            u.priceVersionId = rowText(r, "price_version_id");
            u.currency = rowText(r, "currency", "USD");
            u.providerUsageJson = rowText(r, "provider_usage_json");
            u.gatewayEstimateJson = rowText(r, "gateway_estimate_json");
            u.createdAt = rowText(r, "created_at");
            arr.append(usageJson(u));
          }
          out["records"] = arr;
          reply(jsonResponse(200, out));
          return;
        }
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        for (const auto& u : appState().accounting->listUsage(
                 userId, queryInt(req, "limit", 100), queryInt(req, "offset", 0))) {
          arr.append(usageJson(u));
        }
        out["records"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/sessions",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        for (const auto& s : appState().sessions->listSessions(
                 queryStr(req, "user_id"), queryInt(req, "limit", 100),
                 queryInt(req, "offset", 0))) {
          Json::Value sj = sessionJson(s);
          if (auto u = appState().identity->findUserById(s.userId)) {
            sj["username"] = u->username;
          }
          arr.append(sj);
        }
        out["sessions"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/sessions/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& sessionId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        AppState& state = appState();
        auto s = state.sessions->getSessionById(sessionId);
        if (!s) {
          reply(errorResponse(404, "not_found", "Session not found"));
          return;
        }
        Json::Value out(Json::objectValue);
        out["session"] = sessionJson(*s);
        Json::Value arr(Json::arrayValue);
        for (const auto& m : state.sessions->listAllMessages(sessionId)) {
          Json::Value mj(Json::objectValue);
          mj["id"] = m.id;
          mj["seq"] = static_cast<Json::Int64>(m.seq);
          mj["role"] = m.role;
          mj["source"] = m.source;
          mj["active"] = m.active;
          mj["content"] = parseJsonColumn(m.contentJson);
          mj["created_at"] = m.createdAt;
          arr.append(mj);
        }
        out["messages"] = arr;
        {
          CompactionCacheStore cacheStore(*state.db);
          if (auto ce = cacheStore.get(s->userId, sessionId, nowIso())) {
            Json::Value cj(Json::objectValue);
            cj["replaced_count"] = ce->replacedCount;
            cj["prefix_hash"] = ce->prefixHash;
            cj["level"] = ce->level;
            cj["created_at"] = ce->createdAt;
            cj["updated_at"] = ce->updatedAt;
            cj["expires_at"] = ce->expiresAt;
            out["compaction_cache"] = cj;
          }
        }
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/sessions/{1}/compact",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& sessionId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        AppState& state = appState();
        std::string actorId = actor->id;
        auto loop = drogon::app().getLoop();
        auto sharedReply = std::make_shared<HttpCallback>(std::move(reply));
        bool submitted = state.pool->submit([loop, sharedReply, actorId, sessionId]() {
          Json::Value out(Json::objectValue);
          int status = 200;
          try {
            AppState& st = appState();
            auto res = st.executor->compactSessionManually(sessionId);
            if (!res.found) {
              status = 404;
              out["error"] = [&]() {
                Json::Value e(Json::objectValue);
                e["code"] = "not_found";
                e["message"] = res.error.empty() ? "Session not found" : res.error;
                return e;
              }();
            } else {
              out["ok"] = res.ok;
              out["session_id"] = sessionId;
              out["level"] = res.level;
              out["before_items"] = res.beforeItems;
              out["after_items"] = res.afterItems;
              out["replaced_count"] = res.replacedCount;
              out["cache_hit"] = res.cacheHit;
              out["fail_open"] = res.failOpen;
              if (!res.warning.empty()) out["warning"] = res.warning;
              if (!res.error.empty()) out["error_message"] = res.error;
              st.audit->record("admin", actorId, "session_compacted", "session", sessionId,
                               dumpJson(out));
            }
          } catch (const std::exception&) {
            status = 500;
            out = Json::Value(Json::objectValue);
            Json::Value e(Json::objectValue);
            e["code"] = "internal_error";
            e["message"] = "Internal error";
            out["error"] = e;
          }
          loop->queueInLoop([sharedReply, status, out]() mutable {
            (*sharedReply)(jsonResponse(status, out));
          });
        });
        if (!submitted) {
          reply(errorResponse(503, "busy", "Worker pool is shutting down"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/sessions/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& sessionId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        int deleted = appState().sessions->deleteSession(sessionId, "");
        appState().audit->record("admin", actor->id, "session_deleted", "session", sessionId,
                                 "{}");
        Json::Value out(Json::objectValue);
        out["deleted"] = deleted;
        reply(jsonResponse(200, out));
      },
      {drogon::Delete});

  drogon::app().registerHandler(
      "/api/audit",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        int limit = std::max(1, std::min(500, queryInt(req, "limit", 100)));
        int offset = std::max(0, queryInt(req, "offset", 0));
        for (const auto& e : appState().audit->listAudit(limit, offset, queryStr(req, "action"))) {
          Json::Value j(Json::objectValue);
          j["id"] = e.id;
          j["actor_type"] = e.actorType;
          j["actor_id"] = e.actorId;
          j["action"] = e.action;
          j["object_type"] = e.objectType;
          j["object_id"] = e.objectId;
          j["config_version"] = e.configVersion ? Json::Value(*e.configVersion)
                                                : Json::Value(Json::nullValue);
          j["detail"] = parseJsonColumn(e.detailJson);
          j["created_at"] = e.createdAt;
          arr.append(j);
        }
        out["events"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/config-versions",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        std::string entityType = queryStr(req, "entity_type");
        std::string entityId = queryStr(req, "entity_id");
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        if (!entityType.empty() && !entityId.empty()) {
          for (const auto& v : appState().audit->listConfigVersions(entityType, entityId)) {
            Json::Value j(Json::objectValue);
            j["id"] = v.id;
            j["entity_type"] = v.entityType;
            j["entity_id"] = v.entityId;
            j["config_version"] = v.configVersion;
            j["snapshot"] = parseJsonColumn(v.snapshotJson);
            j["actor_id"] = v.actorId;
            j["note"] = v.note;
            j["created_at"] = v.createdAt;
            arr.append(j);
          }
        }
        out["versions"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/stats/summary",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        int hours = std::max(1, std::min(24 * 30, queryInt(req, "range_hours", 24)));
        int64_t to = nowMs();
        int64_t from = to - static_cast<int64_t>(hours) * 3600 * 1000;
        Json::Value out = appState().accounting->querySummary(from, to);
        out["range_hours"] = hours;
        out["generated_at"] = isoFromMs(to);
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/stats/timeseries",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        int hours = std::max(1, std::min(24 * 30, queryInt(req, "range_hours", 24)));
        int bucket = std::max(1, std::min(24 * 60, queryInt(req, "bucket_minutes", 15)));
        int64_t to = nowMs();
        int64_t from = to - static_cast<int64_t>(hours) * 3600 * 1000;
        Json::Value out(Json::objectValue);
        out["from"] = isoFromMs(from);
        out["to"] = isoFromMs(to);
        out["bucket_minutes"] = bucket;
        Json::Value arr(Json::arrayValue);
        for (const auto& b : appState().accounting->queryTimeseries(from, to, bucket)) {
          Json::Value j(Json::objectValue);
          j["start"] = b.bucketStart;
          j["requests"] = static_cast<Json::Int64>(b.requests);
          j["succeeded"] = static_cast<Json::Int64>(b.succeeded);
          j["failed"] = static_cast<Json::Int64>(b.failed);
          j["cancelled"] = static_cast<Json::Int64>(b.cancelled);
          j["partial"] = static_cast<Json::Int64>(b.partial);
          j["prompt_tokens"] = static_cast<Json::Int64>(b.promptTokens);
          j["completion_tokens"] = static_cast<Json::Int64>(b.completionTokens);
          j["total_tokens"] = static_cast<Json::Int64>(b.totalTokens);
          j["revenue_micros"] = static_cast<Json::Int64>(b.revenueMicros);
          arr.append(j);
        }
        out["buckets"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/plugins",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        Json::Value out(Json::objectValue);
        out["plugins"] = appState().plugins->listPluginsJson();
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/plugins/install",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          std::string fileName = req->getHeader("x-plugin-filename");
          if (fileName.empty()) fileName = "plugin.zip";
          fileName = std::filesystem::path(fileName).filename().string();
          if (fileName.empty() || fileName.size() > 160) {
            reply(errorResponse(400, "invalid_package", "Invalid plugin file name"));
            return;
          }
          std::filesystem::path temp = std::filesystem::path(state.cfg.database).parent_path() /
                                       ("plugin-upload-" + newId() + ".tmp");
          {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            std::string body = bodyString(req);
            if (!out || body.empty()) {
              reply(errorResponse(400, "invalid_package", "Plugin upload is empty"));
              return;
            }
            out.write(body.data(), static_cast<std::streamsize>(body.size()));
          }
          Json::Value installed;
          std::string code, message;
          bool ok = state.plugins->installUploadedPackage(temp.string(), fileName, installed,
                                                          code, message);
          std::error_code ec;
          std::filesystem::remove(temp, ec);
          if (!ok) {
            reply(errorResponse(400, code.empty() ? "plugin_install_failed" : code,
                                message.empty() ? "Plugin installation failed" : message));
            return;
          }
          state.audit->record("admin", actor->id, "plugin_installed", "plugin",
                              installed["id"].asString(), dumpJson(installed));
          reply(jsonResponse(201, installed));
        } catch (const std::exception& e) {
          reply(errorResponse(500, "internal_error", sanitizeForLog(e.what(), 300)));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/plugin-tasks",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        AppState& state = appState();
        Json::Value out(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        int limit = std::max(1, std::min(500, queryInt(req, "limit", 100)));
        for (const auto& t : state.pluginTasks->listTasks(limit, queryStr(req, "status"),
                                                         queryStr(req, "plugin_id"))) {
          arr.append(taskJson(t));
        }
        out["tasks"] = arr;
        reply(jsonResponse(200, out));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/plugin-tasks/{1}",
      [](const drogon::HttpRequestPtr& req,
         std::function<void(const drogon::HttpResponsePtr&)>&& cb, const std::string& taskId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        auto task = appState().pluginTasks->getTask(taskId);
        if (!task) {
          reply(errorResponse(404, "not_found", "Plugin task not found"));
          return;
        }
        reply(jsonResponse(200, taskJson(*task)));
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/plugin-tasks/{1}/cancel",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& taskId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        auto t = appState().pluginTasks->getTask(taskId);
        if (!t) {
          reply(errorResponse(404, "not_found", "Plugin task not found"));
          return;
        }
        appState().pluginTasks->cancelTask(taskId);
        appState().audit->record("admin", actor->id, "plugin_task_cancelled", "plugin_task",
                                 taskId, "{}");
        Json::Value out(Json::objectValue);
        out["ok"] = true;
        reply(jsonResponse(200, out));
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/plugins/{1}/reset-circuit",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& pluginId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        std::string err;
        if (!appState().plugins->resetCircuit(pluginId, err)) {
          reply(errorResponse(404, "not_found", err.empty() ? "Plugin not found" : err));
          return;
        }
        appState().audit->record("admin", actor->id, "plugin_circuit_reset", "plugin", pluginId,
                                 "{}");
        Json::Value out(Json::objectValue);
        out["ok"] = true;
        reply(jsonResponse(200, out));
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/plugins/{1}/reload",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& pluginId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        std::string err;
        if (!appState().plugins->reloadPlugin(pluginId, err)) {
          reply(errorResponse(400, "plugin_reload_failed", err.empty() ? "Reload failed" : err));
          return;
        }
        Json::Value out(Json::objectValue);
        out["ok"] = true;
        reply(jsonResponse(200, out));
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/plugins/{1}/unload",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& pluginId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        std::string err;
        if (!appState().plugins->unloadPlugin(pluginId, err)) {
          reply(errorResponse(400, "plugin_unload_failed", err.empty() ? "Unload failed" : err));
          return;
        }
        Json::Value out(Json::objectValue);
        out["ok"] = true;
        reply(jsonResponse(200, out));
      },
      {drogon::Post});

  for (const auto& operation : {std::string("enable"), std::string("disable")}) {
    drogon::app().registerHandler(
        "/api/plugins/{1}/" + operation,
        [operation](const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                    const std::string& pluginId) {
          HttpCallback reply = std::move(cb);
          auto actor = requireAdmin(req, reply);
          if (!actor) return;
          std::string err;
          bool enabled = operation == "enable";
          if (!appState().plugins->setPluginEnabled(pluginId, enabled, err)) {
            reply(errorResponse(400, "plugin_state_failed",
                                err.empty() ? "Plugin state update failed" : err));
            return;
          }
          appState().audit->record("admin", actor->id,
                                   enabled ? "plugin_enabled" : "plugin_disabled", "plugin",
                                   pluginId, "{}");
          Json::Value out(Json::objectValue);
          out["ok"] = true;
          out["enabled"] = enabled;
          reply(jsonResponse(200, out));
        },
        {drogon::Post});
  }

  drogon::app().registerHandler(
      "/api/plugins/{1}/config/status",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& pluginId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        Json::Value cfg = appState().plugins->pluginConfig(pluginId);
        Json::Value out(Json::objectValue);
        out["api_id"] = cfg.isMember("api_id") && cfg["api_id"].isIntegral()
                             ? cfg["api_id"].asInt()
                             : 0;
        out["api_hash_configured"] = cfg.isMember("api_hash") && cfg["api_hash"].isString() &&
                                      cfg["api_hash"].asString().size() >= 8;
        auto response = jsonResponse(200, out);
        addPluginConfigCors(req, response);
        reply(response);
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/plugins/{1}/config",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& pluginId) {
        HttpCallback reply = std::move(cb);
        if (req->method() == drogon::Options) {
          auto response = drogon::HttpResponse::newHttpResponse();
          response->setStatusCode(drogon::k204NoContent);
          addPluginConfigCors(req, response);
          if (isOpaquePluginOrigin(req)) {
            response->addHeader("Access-Control-Allow-Headers", "content-type");
            response->addHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
          }
          reply(response);
          return;
        }
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          Json::Value body = bodyJson(req);
          Json::Value cfg = body.isMember("config") ? body["config"] : body;
          std::string err;
          if (!appState().plugins->updatePluginConfig(pluginId, cfg, err)) {
            auto response = errorResponse(400, "plugin_config_invalid",
                                           err.empty() ? "Invalid config" : err);
            addPluginConfigCors(req, response);
            reply(response);
            return;
          }
          Json::Value out(Json::objectValue);
          out["ok"] = true;
          auto response = jsonResponse(200, out);
          addPluginConfigCors(req, response);
          reply(response);
        } catch (const ApiError& e) {
          auto response = errorResponse(e.status, e.code, e.what());
          addPluginConfigCors(req, response);
          reply(response);
        } catch (const std::exception&) {
          auto response = errorResponse(500, "internal_error", "Internal error");
          addPluginConfigCors(req, response);
          reply(response);
        }
      },
      {drogon::Post, drogon::Options});

  drogon::app().registerHandler(
      "/api/plugin-frontends",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        Json::Value out(Json::objectValue);
        out["frontends"] = appState().plugins->listFrontendsJson();
        reply(jsonResponse(200, out));
      },
      {drogon::Get});
}

void registerAdminSettingsRoutes() {
  drogon::app().registerHandler(
      "/api/runtime-config",
      [](const drogon::HttpRequestPtr& req,
         std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Config current = state.settings->getRuntimeConfig(state.cfg);
          reply(jsonResponse(200, SettingsStore::runtimeConfigToJson(current)));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/runtime-config",
      [](const drogon::HttpRequestPtr& req,
         std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Config saved = state.settings->saveRuntimeConfig(bodyJson(req), state.cfg);
          state.cfg = std::move(saved);
          setLogLevel(state.cfg.log_level);
          Json::Value snapshot = SettingsStore::runtimeConfigToJson(state.cfg);
          state.audit->record("admin", actor->id, "runtime_config_updated", "system_setting",
                              "runtime_config", dumpJson(snapshot));
          reply(jsonResponse(200, snapshot));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Put});

  drogon::app().registerHandler(
      "/api/smtp-config",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          SmtpConfig cfg = state.settings->getSmtpConfig(*state.masterKey);
          reply(jsonResponse(200, SettingsStore::smtpConfigToPublicJson(cfg)));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/smtp-config",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          SmtpConfig saved = state.settings->saveSmtpConfig(body, *state.masterKey);
          Json::Value snapshot = SettingsStore::smtpConfigToPublicJson(saved);
          state.audit->record("admin", actor->id, "smtp_config_updated", "system_setting",
                              "smtp_config", dumpJson(snapshot));
          logInfo("SMTP configuration updated (enabled=" +
                  std::string(saved.enabled ? "true" : "false") + ", host=" +
                  sanitizeForLog(saved.host, 120) + ", security=" + saved.security + ")");
          reply(jsonResponse(200, snapshot));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Put});

  drogon::app().registerHandler(
      "/api/smtp-config/test",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          std::string to = trim(reqRequiredStr(body, "to"));
          if (!isValidEmailAddress(to)) {
            throw ApiError(400, "invalid_email", "Enter a valid recipient email address");
          }
          std::string textBody =
              "This is a MatrixRouter SMTP test message.\r\n\r\n"
              "If you received this email, your SMTP settings are working.\r\n";
          std::string htmlBody =
              "<!doctype html><html><body style=\"font-family:Arial,sans-serif;color:#111\">"
              "<p>This is a MatrixRouter SMTP test message.</p>"
              "<p>If you received this email, your SMTP settings are working.</p>"
              "</body></html>";
          HttpCallback completion = reply;
          auto onDone = [completion](const MailSendResult& result) mutable {
            Json::Value out(Json::objectValue);
            out["ok"] = result.ok;
            out["category"] = smtpFailureKindName(result.kind);
            out["message"] = result.message;
            out["curl_code"] = static_cast<Json::Int64>(result.curlCode);
            auto response = jsonResponse(200, out);
            auto loop = drogon::app().getLoop();
            if (loop) {
              loop->queueInLoop([completion, response]() mutable { completion(response); });
            }
          };
          std::string err;
          bool queued = state.mail->sendTest(to, "MatrixRouter SMTP test", textBody, htmlBody,
                                             onDone, &err);
          if (!queued) {
            reply(errorResponse(503, "mail_unavailable", err.empty() ? "SMTP is unavailable" : err));
          }
          state.audit->record("admin", actor->id, "smtp_test_sent", "system_setting",
                              "smtp_config", "{}");
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/api/registration-config",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          reply(jsonResponse(200, SettingsStore::registrationConfigToJson(
                                      state.settings->getRegistrationConfig())));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/registration-config",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          RegistrationConfig saved = state.settings->saveRegistrationConfig(body);
          Json::Value snapshot = SettingsStore::registrationConfigToJson(saved);
          state.audit->record("admin", actor->id, "registration_config_updated",
                              "system_setting", "registration_config", dumpJson(snapshot));
          reply(jsonResponse(200, snapshot));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Put});

  drogon::app().registerHandler(
      "/api/compaction-config",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          CompactionConfig cfg =
              state.settings->getCompactionConfig(state.cfg.session.compaction);
          reply(jsonResponse(200, SettingsStore::compactionConfigToJson(cfg)));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/compaction-config",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          CompactionConfig saved = state.settings->saveCompactionConfig(
              body, state.cfg.session.compaction);
          Json::Value snapshot = SettingsStore::compactionConfigToJson(saved);
          state.audit->record("admin", actor->id, "compaction_config_updated",
                              "system_setting", "compaction_config", dumpJson(snapshot));
          logInfo("compaction configuration updated (max_items=" +
                  std::to_string(saved.max_items) + ", target_ratio=" +
                  std::to_string(saved.target_ratio) + ")");
          reply(jsonResponse(200, snapshot));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Put});

  drogon::app().registerHandler(
      "/api/capability-markers",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          CapabilityMarkerStore store(*state.db);
          std::map<std::string, std::string> accountNames;
          for (const auto& a : state.providers->listAccounts()) accountNames[a.id] = a.name;
          const std::string now = nowIso();
          Json::Value markers(Json::arrayValue);
          for (const auto& m : store.list()) {
            Json::Value j(Json::objectValue);
            j["id"] = m.id;
            j["provider_account_id"] = m.accountId;
            auto ait = accountNames.find(m.accountId);
            j["provider_name"] =
                ait == accountNames.end() ? std::string() : ait->second;
            auto key = state.providers->getKey(m.keyId);
            j["key_prefix"] = key ? key->keyPrefix : std::string();
            j["model"] = m.model;
            j["protocol"] = m.protocol;
            j["feature"] = m.feature;
            j["marked_at"] = m.markedAt;
            j["expires_at"] = m.expiresAt;
            j["probe_until"] = m.probeUntil.empty() ? Json::Value(Json::nullValue)
                                                    : Json::Value(m.probeUntil);
            j["last_error"] = m.lastError;
            j["expired"] = m.expiresAt <= now;
            markers.append(j);
          }
          Json::Value out(Json::objectValue);
          out["markers"] = markers;
          reply(jsonResponse(200, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Get});

  drogon::app().registerHandler(
      "/api/capability-markers/{1}",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& markerId) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          AppState& state = appState();
          CapabilityMarkerStore store(*state.db);
          if (!store.clearById(markerId)) {
            reply(errorResponse(404, "not_found", "Capability marker not found"));
            return;
          }
          state.audit->record("admin", actor->id, "capability_marker_cleared",
                              "capability_marker", markerId, "{}");
          Json::Value out(Json::objectValue);
          out["deleted"] = true;
          reply(jsonResponse(200, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Delete});
  drogon::app().registerHandler(
      "/api/dev/rebuild-restart",
      [](const drogon::HttpRequestPtr& req,
         std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        auto actor = requireAdmin(req, reply);
        if (!actor) return;
        try {
          const char* controlPath = std::getenv("MATRIXROUTER_DEV_CONTROL_FILE");
          if (!controlPath || std::string(controlPath).empty()) {
            reply(errorResponse(404, "dev_control_unavailable", "Dev rebuild control is unavailable"));
            return;
          }
          std::filesystem::path path(controlPath);
          if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
          std::ofstream marker(path, std::ios::trunc);
          if (!marker) {
            reply(errorResponse(503, "dev_control_unavailable", "Could not create the dev rebuild request"));
            return;
          }
          marker << nowIso();
          marker.close();
          Json::Value out(Json::objectValue);
          out["accepted"] = true;
          reply(jsonResponse(202, out));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Could not request a dev rebuild"));
        }
      },
      {drogon::Post});
}

} // namespace

void registerAdminRoutes() {
  registerAuthRoutes();
  registerMeRoutes();
  registerAdminSettingsRoutes();
  registerAdminUserRoutes();
  registerAdminProviderRoutes();
  registerAdminRoutingPricingRoutes();
  registerAdminInspectionRoutes();
}

} // namespace mr
