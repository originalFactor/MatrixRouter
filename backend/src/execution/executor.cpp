#include "matrixrouter/execution/executor.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <sstream>

#include "matrixrouter/accounting/pricing.h"
#include "matrixrouter/accounting/store.h"
#include "matrixrouter/audit/store.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/execution/store.h"
#include "matrixrouter/identity/store.h"
#include "matrixrouter/protocol/protocol.h"
#include "matrixrouter/protocol/stream.h"
#include "matrixrouter/provider/store.h"
#include "matrixrouter/routing/router.h"
#include "matrixrouter/session/compaction.h"
#include "matrixrouter/session/store.h"
#include "matrixrouter/transport/upstream.h"

namespace mr {
namespace {

struct MergedUsage {
  Usage usage;
  UsageTokens tokens;
  std::string usageSource = "gateway_estimate";
  std::string providerUsageJson;
  std::string gatewayEstimateJson = "{}";
  CostBreakdown userCost;
  CostBreakdown providerCost;
  int64_t userCostMicros = 0;
  int64_t providerCostMicros = 0;
};

MergedUsage computeMergedUsage(const Usage& provider, int64_t estPrompt, int64_t estCompletion,
                               const PriceVersion& price) {
  MergedUsage m;
  m.usage = provider;
  if (!m.usage.hasPrompt) m.usage.promptTokens = std::max<int64_t>(0, estPrompt);
  if (!m.usage.hasCompletion) m.usage.completionTokens = std::max<int64_t>(0, estCompletion);
  if (provider.hasAnyProviderUsage()) {
    m.usageSource = (provider.hasPrompt && provider.hasCompletion) ? "provider" : "mixed";
    Json::Value pu(Json::objectValue);
    pu["has_prompt"] = provider.hasPrompt;
    pu["has_completion"] = provider.hasCompletion;
    pu["has_cache_read"] = provider.hasCacheRead;
    pu["has_cache_write"] = provider.hasCacheWrite;
    pu["has_reasoning"] = provider.hasReasoning;
    pu["prompt_tokens"] = static_cast<Json::Int64>(provider.promptTokens);
    pu["completion_tokens"] = static_cast<Json::Int64>(provider.completionTokens);
    pu["cache_read_tokens"] = static_cast<Json::Int64>(provider.cacheReadTokens);
    pu["cache_write_tokens"] = static_cast<Json::Int64>(provider.cacheWriteTokens);
    pu["reasoning_tokens"] = static_cast<Json::Int64>(provider.reasoningTokens);
    m.providerUsageJson = dumpJson(pu);
  } else {
    m.usageSource = "gateway_estimate";
    m.providerUsageJson.clear();
  }
  Json::Value ge(Json::objectValue);
  ge["prompt_tokens"] = static_cast<Json::Int64>(estPrompt);
  ge["completion_tokens"] = static_cast<Json::Int64>(estCompletion);
  m.gatewayEstimateJson = dumpJson(ge);

  m.tokens.promptTokens = m.usage.promptTokens;
  m.tokens.completionTokens = m.usage.completionTokens;
  m.tokens.cacheReadTokens = provider.hasCacheRead ? provider.cacheReadTokens : 0;
  m.tokens.cacheWriteTokens = provider.hasCacheWrite ? provider.cacheWriteTokens : 0;
  m.tokens.reasoningTokens = provider.hasReasoning ? provider.reasoningTokens : 0;
  m.userCost = computeUserCost(m.tokens, price);
  m.providerCost = computeProviderCost(m.tokens, price);
  m.userCostMicros = m.userCost.totalMicros;
  m.providerCostMicros = m.providerCost.totalMicros;
  return m;
}

int64_t estimateCompletionTokensFromParts(const std::vector<Part>& parts) {
  int64_t total = 0;
  for (const auto& p : parts) {
    if (p.type == PartType::Text || p.type == PartType::Thinking) {
      total += estimateTokensForText(p.text);
    } else if (p.type == PartType::ToolUse) {
      total += estimateTokensForText(p.toolInputRaw.empty() ? dumpJson(p.toolInput)
                                                           : p.toolInputRaw) +
               8;
    }
  }
  return total;
}

class ResponseAccumulator {
 public:
  void onEvent(const StreamEvent& ev) {
    switch (ev.type) {
      case EventType::TextDelta:
        appendPart(PartType::Text, ev.text);
        break;
      case EventType::ReasoningDelta:
        appendPart(PartType::Thinking, ev.text);
        break;
      case EventType::ToolCallStart: {
        Part p;
        p.type = PartType::ToolUse;
        p.toolUseId = ev.toolCallId;
        p.toolName = ev.toolName;
        p.toolInput = Json::Value(Json::objectValue);
        parts_.push_back(std::move(p));
        toolIndexToPart_[ev.toolIndex] = parts_.size() - 1;
        lastKind_ = PartType::ToolUse;
        lastTextIndex_ = -1;
        break;
      }
      case EventType::ToolCallDelta: {
        auto it = toolIndexToPart_.find(ev.toolIndex);
        if (it == toolIndexToPart_.end()) {
          Part p;
          p.type = PartType::ToolUse;
          p.toolInput = Json::Value(Json::objectValue);
          parts_.push_back(std::move(p));
          it = toolIndexToPart_.emplace(ev.toolIndex, parts_.size() - 1).first;
        }
        parts_[it->second].toolInputRaw += ev.text;
        break;
      }
      case EventType::Finish: {
        for (auto& kv : toolIndexToPart_) {
          Part& p = parts_[kv.second];
          Json::Value parsed;
          if (!p.toolInputRaw.empty() && tryParseJson(p.toolInputRaw, parsed) &&
              parsed.isObject()) {
            p.toolInput = parsed;
          }
        }
        break;
      }
      default:
        break;
    }
  }

  Message toMessage() const {
    Message m;
    m.role = Role::Assistant;
    m.parts = parts_;
    return m;
  }

 private:
  void appendPart(PartType type, const std::string& text) {
    if (text.empty()) return;
    if (lastKind_ == type && lastTextIndex_ >= 0 &&
        parts_[static_cast<size_t>(lastTextIndex_)].type == type) {
      parts_[static_cast<size_t>(lastTextIndex_)].text += text;
      return;
    }
    Part p;
    p.type = type;
    p.text = text;
    parts_.push_back(std::move(p));
    lastTextIndex_ = static_cast<int>(parts_.size()) - 1;
    lastKind_ = type;
  }

  std::vector<Part> parts_;
  std::unordered_map<int, size_t> toolIndexToPart_;
  int lastTextIndex_ = -1;
  PartType lastKind_ = PartType::Text;
};

std::string headerValue(const std::map<std::string, std::string>& headers, const std::string& lower) {
  auto it = headers.find(lower);
  if (it != headers.end()) return it->second;
  for (const auto& kv : headers) {
    if (toLower(kv.first) == lower) return kv.second;
  }
  return std::string();
}

void setHeaderCaseInsensitive(std::map<std::string, std::string>& headers, const std::string& name,
                              const std::string& value) {
  std::string ln = toLower(name);
  for (auto it = headers.begin(); it != headers.end();) {
    if (toLower(it->first) == ln) it = headers.erase(it);
    else ++it;
  }
  headers[name] = value;
}

void removeHeaderCaseInsensitive(std::map<std::string, std::string>& headers,
                                 const std::string& name) {
  std::string ln = toLower(name);
  for (auto it = headers.begin(); it != headers.end();) {
    if (toLower(it->first) == ln) it = headers.erase(it);
    else ++it;
  }
}

void applyPluginHeaders(std::map<std::string, std::string>& headers,
                        const std::vector<PluginHeaderOp>& ops) {
  for (const auto& op : ops) {
    if (op.remove) removeHeaderCaseInsensitive(headers, op.name);
    else setHeaderCaseInsensitive(headers, op.name, op.value);
  }
}

std::string endpointPath(Protocol p) {
  switch (p) {
    case Protocol::OpenAIChat:
      return "/chat/completions";
    case Protocol::OpenAIResponses:
      return "/responses";
    case Protocol::AnthropicMessages:
      return "/messages";
  }
  return "/chat/completions";
}

std::string buildUpstreamUrl(const Candidate& cand, bool webSocket) {
  std::string base = trim(cand.account.endpoint.empty() ? cand.tpl.baseUrl : cand.account.endpoint);
  while (!base.empty() && base.back() == '/') base.pop_back();
  std::string path = endpointPath(cand.protocol);
  std::string url = base;
  if (!endsWith(base, path)) url = base + path;
  if (webSocket) {
    if (startsWith(url, "https://")) url = "wss://" + url.substr(8);
    else if (startsWith(url, "http://")) url = "ws://" + url.substr(7);
    else if (!startsWith(url, "ws://") && !startsWith(url, "wss://")) {
      // leave as-is; upgradeWebSocket will reject
    }
  }
  return url;
}

std::string redactSecret(std::string text, const std::string& secret) {
  if (secret.empty()) return text;
  size_t pos = 0;
  while ((pos = text.find(secret, pos)) != std::string::npos) {
    text.replace(pos, secret.size(), "[redacted]");
    pos += 10;
  }
  return text;
}

std::string extractProviderErrorMessage(const std::string& body, const std::string& secret) {
  std::string msg;
  Json::Value j;
  if (tryParseJson(body, j) && j.isObject()) {
    if (j["error"].isObject() && j["error"]["message"].isString()) {
      msg = j["error"]["message"].asString();
    } else if (j["error"].isString()) {
      msg = j["error"].asString();
    } else if (j["message"].isString()) {
      msg = j["message"].asString();
    }
  }
  if (msg.empty()) msg = body;
  msg = redactSecret(msg, secret);
  msg = sanitizeForLog(msg, 300);
  return msg;
}

std::string categoryForHttpStatus(int status) {
  if (status == 400 || status == 413 || status == 422) return "invalid_request";
  if (status == 401 || status == 403) return "auth";
  if (status == 404) return "model_unavailable";
  if (status == 408) return "timeout";
  if (status == 429) return "rate_limit";
  if (status >= 500) return "upstream_5xx";
  return "upstream_4xx";
}

bool httpStatusRetryable(int status) {
  return status == 401 || status == 403 || status == 404 || status == 408 || status == 429 ||
         status == 500 || status == 502 || status == 503 || status == 504;
}

std::string sessionTitle(const NormalizedRequest& req) {
  for (const auto& m : req.messages) {
    if (m.role != Role::User) continue;
    for (const auto& p : m.parts) {
      if (p.type == PartType::Text && !p.text.empty()) {
        return utf8Truncate(sanitizeForLog(p.text, 80), 60);
      }
    }
  }
  return req.model;
}

Json::Value buildBillingMetadata(const std::string& requestId, const std::string& model,
                                 const PriceVersion& price, Protocol upstreamProtocol,
                                 const MergedUsage& mu, const std::string& finishReason) {
  Json::Value md(Json::objectValue);
  md["request_id"] = requestId;
  md["model"] = model;
  md["price_version_id"] = price.id;
  md["currency"] = price.currency;
  md["upstream_protocol"] = protocolName(upstreamProtocol);
  md["usage_source"] = mu.usageSource;
  md["finish_reason"] = finishReason;
  Json::Value rates(Json::objectValue);
  rates["input_per_million_micros"] = static_cast<Json::Int64>(price.inputPerMillionMicros);
  rates["output_per_million_micros"] = static_cast<Json::Int64>(price.outputPerMillionMicros);
  rates["cache_read_per_million_micros"] =
      static_cast<Json::Int64>(price.cacheReadPerMillionMicros);
  rates["cache_write_per_million_micros"] =
      static_cast<Json::Int64>(price.cacheWritePerMillionMicros);
  rates["provider_input_per_million_micros"] =
      static_cast<Json::Int64>(price.providerInputPerMillionMicros);
  rates["provider_output_per_million_micros"] =
      static_cast<Json::Int64>(price.providerOutputPerMillionMicros);
  rates["provider_cache_read_per_million_micros"] =
      static_cast<Json::Int64>(price.providerCacheReadPerMillionMicros);
  md["rates"] = rates;
  Json::Value tokens(Json::objectValue);
  tokens["prompt_tokens"] = static_cast<Json::Int64>(mu.tokens.promptTokens);
  tokens["completion_tokens"] = static_cast<Json::Int64>(mu.tokens.completionTokens);
  tokens["cache_read_tokens"] = static_cast<Json::Int64>(mu.tokens.cacheReadTokens);
  tokens["cache_write_tokens"] = static_cast<Json::Int64>(mu.tokens.cacheWriteTokens);
  tokens["reasoning_tokens"] = static_cast<Json::Int64>(mu.tokens.reasoningTokens);
  tokens["total_tokens"] = static_cast<Json::Int64>(mu.tokens.totalTokens());
  md["tokens"] = tokens;
  Json::Value uc(Json::objectValue);
  uc["input_micros"] = static_cast<Json::Int64>(mu.userCost.inputMicros);
  uc["output_micros"] = static_cast<Json::Int64>(mu.userCost.outputMicros);
  uc["cache_read_micros"] = static_cast<Json::Int64>(mu.userCost.cacheReadMicros);
  uc["cache_write_micros"] = static_cast<Json::Int64>(mu.userCost.cacheWriteMicros);
  uc["total_micros"] = static_cast<Json::Int64>(mu.userCostMicros);
  md["user_cost"] = uc;
  Json::Value pc(Json::objectValue);
  pc["input_micros"] = static_cast<Json::Int64>(mu.providerCost.inputMicros);
  pc["output_micros"] = static_cast<Json::Int64>(mu.providerCost.outputMicros);
  pc["total_micros"] = static_cast<Json::Int64>(mu.providerCostMicros);
  md["provider_cost"] = pc;
  return md;
}

std::string deltaTypeName(EventType t) {
  switch (t) {
    case EventType::TextDelta:
      return "text";
    case EventType::ReasoningDelta:
      return "reasoning";
    case EventType::ToolCallStart:
      return "tool_call_start";
    case EventType::ToolCallDelta:
      return "tool_call";
    case EventType::ToolCallEnd:
      return "tool_call_end";
    case EventType::Finish:
      return "finish";
    case EventType::Error:
      return "error";
    default:
      return "event";
  }
}

} // namespace

GatewayExecutor::GatewayExecutor(SqliteDb& db, const Config& cfg, MasterKey& masterKey,
                                 PluginManager& plugins)
    : db_(db), cfg_(cfg), masterKey_(masterKey), plugins_(plugins) {}

AuthResult GatewayExecutor::authenticateHeaders(
    const std::map<std::string, std::string>& headers) {
  AuthResult res;
  std::string key;
  std::string authz = headerValue(headers, "authorization");
  if (!authz.empty()) {
    if (authz.size() > 7 && toLower(authz.substr(0, 7)) == "bearer ") {
      key = trim(authz.substr(7));
    } else {
      res.status = 401;
      res.code = "invalid_api_key";
      res.message = "Authorization header must use Bearer scheme";
      return res;
    }
  } else {
    key = trim(headerValue(headers, "x-api-key"));
  }
  if (key.empty()) {
    res.status = 401;
    res.code = "missing_api_key";
    res.message = "Missing gateway API key";
    return res;
  }
  IdentityStore identity(db_);
  auto cred = identity.findCredentialByHash(hashApiKey(key));
  if (!cred || cred->status != "active") {
    res.status = 401;
    res.code = "invalid_api_key";
    res.message = "Invalid or revoked gateway API key";
    return res;
  }
  auto user = identity.findUserById(cred->userId);
  if (!user || user->status != "active") {
    res.status = 403;
    res.code = "user_disabled";
    res.message = "User is disabled";
    return res;
  }
  identity.touchCredential(cred->id);
  res.ok = true;
  res.userId = user->id;
  res.credentialId = cred->id;
  res.username = user->username;
  return res;
}

std::string GatewayExecutor::createSessionForUser(const std::string& userId, Protocol protocol) {
  SessionStore sessions(db_);
  std::string id = newId();
  Transaction txn(db_);
  sessions.ensureSessionRowInTx(id, userId, protocolName(protocol), "", cfg_.session.ttl_hours);
  txn.commit();
  return id;
}

std::vector<std::string> GatewayExecutor::listModels() {
  ProviderStore providers(db_);
  std::vector<std::string> models;
  for (const auto& t : providers.listTemplates()) {
    Json::Value caps = Router::parseCapabilitiesJson(t.capabilitiesJson);
    if (caps["models"].isArray()) {
      for (const auto& m : caps["models"]) {
        if (m.isString() && !m.asString().empty()) models.push_back(m.asString());
      }
    }
    Json::Value mapping;
    if (tryParseJson(t.modelMappingJson, mapping) && mapping.isObject()) {
      for (const auto& name : mapping.getMemberNames()) {
        if (mapping[name].isString() && !mapping[name].asString().empty()) {
          models.push_back(name);
          models.push_back(mapping[name].asString());
        } else {
          models.push_back(name);
        }
      }
    }
  }
  std::sort(models.begin(), models.end());
  models.erase(std::unique(models.begin(), models.end()), models.end());
  return models;
}

bool GatewayExecutor::acquireSlot(const std::string& userId, int maxConcurrent) {
  std::lock_guard<std::mutex> lock(admissionMutex_);
  if (globalActive_ >= cfg_.gateway.max_concurrent_global) return false;
  auto it = userActive_.find(userId);
  int cur = it == userActive_.end() ? 0 : it->second;
  if (cur >= maxConcurrent) return false;
  globalActive_++;
  userActive_[userId] = cur + 1;
  return true;
}

void GatewayExecutor::releaseSlot(const std::string& userId) {
  std::lock_guard<std::mutex> lock(admissionMutex_);
  if (globalActive_ > 0) globalActive_--;
  auto it = userActive_.find(userId);
  if (it != userActive_.end()) {
    if (--it->second <= 0) userActive_.erase(it);
  }
}

bool GatewayExecutor::checkRateLimit(const std::string& userId, int limitPerMinute) {
  if (limitPerMinute <= 0) return true;
  std::lock_guard<std::mutex> lock(admissionMutex_);
  int64_t minute = nowMs() / 60000;
  auto& w = rateWindows_[userId];
  if (w.windowStartMs != minute) {
    w.windowStartMs = minute;
    w.count = 0;
  }
  if (w.count >= limitPerMinute) return false;
  w.count++;
  if (rateWindows_.size() > 100000) {
    for (auto it = rateWindows_.begin(); it != rateWindows_.end();) {
      if (it->second.windowStartMs < minute - 1) it = rateWindows_.erase(it);
      else ++it;
    }
  }
  return true;
}

void GatewayExecutor::cancelAll() {
  shuttingDown_.store(true);
  std::lock_guard<std::mutex> lock(activeMutex_);
  for (auto& kv : activeConnections_) {
    if (kv.second) kv.second->cancel();
  }
}

int GatewayExecutor::recoverOnStartup() {
  if (!cfg_.release_reservations_on_start) return 0;
  AccountingStore accounting(db_);
  return accounting.recoverPendingRequests();
}

void GatewayExecutor::runRetentionCleanup() {
  SessionStore sessions(db_);
  sessions.cleanupExpired(nowIso());
  auto cutoffFor = [](int days) -> std::string {
    return isoFromMs(nowMs() - static_cast<int64_t>(days) * 86400000LL);
  };
  if (cfg_.retention.usage_days > 0) {
    db_.execute("DELETE FROM usage_records WHERE created_at < ?",
                {SqlValue::text(cutoffFor(cfg_.retention.usage_days))});
  }
  if (cfg_.retention.billing_days > 0) {
    db_.execute("DELETE FROM billing_records WHERE created_at < ?",
                {SqlValue::text(cutoffFor(cfg_.retention.billing_days))});
  }
  if (cfg_.retention.audit_days > 0) {
    db_.execute("DELETE FROM audit_events WHERE created_at < ?",
                {SqlValue::text(cutoffFor(cfg_.retention.audit_days))});
  }
}

// ============================== execute ==============================

void GatewayExecutor::execute(const GatewayRequest& req, const StartStreamFn& startStream,
                              const FinishHttpFn& finish) {
  const std::string requestId = newId();
  const std::string traceId = randomHex(16);
  const std::string protoName = protocolName(req.protocol);
  std::map<std::string, std::string> baseHeaders;
  baseHeaders["X-MatrixRouter-Request-Id"] = requestId;
  baseHeaders["X-MatrixRouter-Trace-Id"] = traceId;

  auto sendHttpError = [&](int status, const std::string& code, const std::string& message,
                           const std::map<std::string, std::string>& extra = {}) {
    HttpResult r;
    r.status = status;
    r.contentType = "application/json";
    r.body = protocolErrorBody(protoName, status, message, code);
    r.headers = baseHeaders;
    for (const auto& kv : extra) r.headers[kv.first] = kv.second;
    finish(std::move(r));
  };

  if (shuttingDown_.load()) {
    sendHttpError(503, "shutting_down", "Gateway is shutting down");
    return;
  }
  if (req.body.size() > cfg_.gateway.max_request_bytes) {
    sendHttpError(413, "request_too_large", "Request body exceeds configured limit");
    return;
  }

  // 1. Authentication.
  AuthResult auth;
  if (!req.authUserId.empty() && !req.authCredentialId.empty()) {
    auth.ok = true;
    auth.userId = req.authUserId;
    auth.credentialId = req.authCredentialId;
  } else {
    auth = authenticateHeaders(req.headers);
  }
  if (!auth.ok) {
    sendHttpError(auth.status, auth.code, auth.message);
    return;
  }

  // 2. Parse & validate request against the client protocol.
  NormalizedRequest nreq;
  try {
    Json::Value body = parseJson(req.body);
    nreq = parseRequest(req.protocol, body);
    if (req.wsFrames) nreq.stream = true;
  } catch (const ApiError& e) {
    sendHttpError(e.status, e.code, e.what());
    return;
  } catch (const std::exception& e) {
    sendHttpError(400, "invalid_request", e.what());
    return;
  }

  // Rate limit.
  ProviderStore providerStore(db_);
  int maxRpm = cfg_.admin.api_rate_limit_per_minute;
  if (auto q = providerStore.getQuotaPolicyForUser(auth.userId)) {
    maxRpm = q->maxRequestsPerMinute;
  }
  if (!checkRateLimit(auth.userId, maxRpm)) {
    sendHttpError(429, "rate_limit_exceeded", "Request rate limit exceeded for user",
                  {{"Retry-After", "60"}});
    return;
  }

  // 3. Session + history.
  const bool sessionsEnabled = cfg_.session.enabled;
  SessionStore sessionStore(db_);
  std::string sessionId = headerValue(req.headers, "x-matrixrouter-session-id");
  std::vector<Message> storedHistory;
  if (sessionsEnabled) {
    std::string now = nowIso();
    if (!sessionId.empty()) {
      auto sess = sessionStore.getSessionForUser(sessionId, auth.userId);
      if (!sess || sess->expiresAt <= now) {
        sendHttpError(404, "session_not_found", "Session not found or expired");
        return;
      }
      for (const auto& m : sessionStore.activeMessages(sessionId)) {
        try {
          Json::Value mj = parseJson(m.contentJson);
          storedHistory.push_back(messageFromJson(mj));
        } catch (...) {
        }
      }
    } else {
      sessionId = newId();
    }
  } else {
    sessionId.clear();
  }
  if (sessionsEnabled && !sessionId.empty()) {
    baseHeaders["X-MatrixRouter-Session-Id"] = sessionId;
  }

  // 4. Price version bound for the lifetime of this request.
  AccountingStore accounting(db_);
  std::string now = nowIso();
  auto priceOpt = accounting.findActivePrice(nreq.model, "", now);
  if (!priceOpt) priceOpt = accounting.findActivePriceAnyProvider(nreq.model, now);
  if (!priceOpt) {
    sendHttpError(400, "price_not_configured",
                  "No active price version configured for model " + nreq.model);
    return;
  }
  PriceVersion price = *priceOpt;

  int64_t promptEst = estimatePromptTokens(nreq) + estimateMessagesTokens(storedHistory);
  int64_t maxOutEst =
      nreq.maxTokens.value_or(std::max<int64_t>(cfg_.gateway.default_output_tokens, 4096));
  int64_t reserveMicros =
      estimateReserveMicros(price, promptEst, maxOutEst, cfg_.gateway.reserve_floor_micros);

  // 5. Concurrency slot.
  int maxUserConcurrent = cfg_.gateway.max_concurrent_per_user;
  if (auto q = providerStore.getQuotaPolicyForUser(auth.userId)) {
    maxUserConcurrent = q->maxConcurrent;
  }
  if (!acquireSlot(auth.userId, maxUserConcurrent)) {
    sendHttpError(429, "concurrency_limit_exceeded", "Too many concurrent requests for user",
                  {{"Retry-After", "1"}});
    return;
  }
  bool slotHeld = true;

  RequestStore requestStore(db_);

  // 6. Atomic reservation + request record + session row.
  bool admitted = false;
  int64_t requestDeadlineMs = nowMs() + cfg_.gateway.request_timeout_ms;
  int64_t ttftDeadlineMs = nowMs() + cfg_.gateway.ttft_timeout_ms;
  try {
    Transaction txn(db_);
    Json::Value meta(Json::objectValue);
    meta["reserve_estimate_prompt_tokens"] = static_cast<Json::Int64>(promptEst);
    meta["reserve_estimate_max_output_tokens"] = static_cast<Json::Int64>(maxOutEst);
    meta["price_version_id"] = price.id;
    accounting.reserveInTx(auth.userId, requestId, reserveMicros, dumpJson(meta));
    RequestRecord rr;
    rr.id = requestId;
    rr.userId = auth.userId;
    rr.credentialId = auth.credentialId;
    rr.sessionId = sessionId;
    rr.model = nreq.model;
    rr.protocol = protoName;
    rr.status = "reserved";
    rr.isStream = nreq.stream || req.wsFrames;
    rr.traceId = traceId;
    rr.priceVersionId = price.id;
    rr.createdAt = nowIso();
    rr.startedAt = rr.createdAt;
    requestStore.createRequestInTx(rr);
    if (sessionsEnabled && !sessionId.empty()) {
      sessionStore.ensureSessionRowInTx(sessionId, auth.userId, protoName, nreq.model,
                                        cfg_.session.ttl_hours);
    }
    txn.commit();
    admitted = true;
  } catch (const ApiError& e) {
    if (slotHeld) {
      releaseSlot(auth.userId);
      slotHeld = false;
    }
    sendHttpError(e.status, e.code, e.what());
    return;
  } catch (const std::exception& e) {
    if (slotHeld) {
      releaseSlot(auth.userId);
      slotHeld = false;
    }
    sendHttpError(500, "internal_error", "Failed to admit request");
    return;
  }

  bool settled = false;
  auto finalize = [&](SettlementInput in, const std::function<void()>& sessionCommit) {
    if (settled) return;
    settled = true;
    in.requestId = requestId;
    in.userId = auth.userId;
    in.priceVersionId = price.id;
    in.currency = price.currency;
    in.gatewayEstimateJson =
        in.gatewayEstimateJson.empty() ? "{\"prompt_tokens\":0,\"completion_tokens\":0}"
                                       : in.gatewayEstimateJson;
    in.billingMetadataJson = in.billingMetadataJson.empty() ? "{}" : in.billingMetadataJson;
    try {
      accounting.settle(in, sessionCommit);
    } catch (const std::exception& e) {
      (void)e;
    }
    if (slotHeld) {
      releaseSlot(auth.userId);
      slotHeld = false;
    }
  };

  auto failPreCommit = [&](int clientStatus, const std::string& category,
                           const std::string& message, const std::string& code,
                           const std::string& requestStatus = "failed",
                           const std::map<std::string, std::string>& extraHeaders = {}) {
    SettlementInput si;
    si.requestStatus = requestStatus;
    si.errorCategory = category;
    si.errorMessage = sanitizeForLog(message, 300);
    si.clientStatusCode = clientStatus;
    si.committed = false;
    si.usageSource = "gateway_estimate";
    si.gatewayEstimateJson = "{\"prompt_tokens\":0,\"completion_tokens\":0}";
    si.billingMetadataJson = "{}";
    finalize(si, nullptr);
    sendHttpError(clientStatus, code, message, extraHeaders);
  };

  // 7. Compaction plan (only committed on terminal success).
  CompactionConfig ccfg;
  ccfg.thresholdTokens = cfg_.session.compaction_threshold_tokens;
  ccfg.keepRecentTokens = cfg_.session.keep_recent_tokens;
  ccfg.snippetChars = cfg_.session.summary_snippet_chars;
  CompactionPlan compactionPlan =
      planCompaction(sessionsEnabled ? storedHistory : std::vector<Message>{}, nreq.messages, ccfg);
  NormalizedRequest effectiveReq = nreq;
  effectiveReq.messages = compactionPlan.effectiveHistory.empty() ? nreq.messages
                                                                  : compactionPlan.effectiveHistory;

  try {
    // 8. Plugin on_request hook.
    PluginRequestState pstate;
    PluginRequestMeta pmeta;
    pmeta.requestId = requestId;
    pmeta.userId = auth.userId;
    pmeta.sessionId = sessionId;
    pmeta.model = nreq.model;
    pmeta.protocol = protoName;
    pmeta.traceId = traceId;
    pmeta.stream = nreq.stream || req.wsFrames;
    pmeta.attemptBudget = static_cast<uint32_t>(cfg_.gateway.default_max_attempts);
    {
      Json::Value metaJson(Json::objectValue);
      metaJson["stream"] = pmeta.stream;
      metaJson["model"] = nreq.model;
      metaJson["protocol"] = protoName;
      metaJson["has_tools"] = nreq.hasTools();
      metaJson["session_id"] = sessionId;
      pstate.setExtension("matrixrouter.request", 1, dumpJson(metaJson));
    }
    PluginDecision pluginDecision = plugins_.onRequest(pstate, pmeta);
    if (pluginDecision.abort) {
      std::string code =
          pluginDecision.errorCode.empty() ? "request_rejected" : pluginDecision.errorCode;
      std::string message = pluginDecision.errorMessage.empty() ? "Request rejected by plugin"
                                                                : pluginDecision.errorMessage;
      failPreCommit(403, "plugin_error", message, code);
      return;
    }

    // 9. Candidate selection.
    Router router(db_, cfg_);
    RouteSelection selection = router.selectCandidates(auth.userId, nreq, req.wsFrames);
    if (selection.candidates.empty()) {
      bool anyAccount = false;
      for (const auto& a : providerStore.listAccounts()) {
        if (a.status == "active") {
          anyAccount = true;
          break;
        }
      }
      if (anyAccount) {
        failPreCommit(400, "unsupported_capability",
                      "No provider supports the requested capabilities or parameters",
                      "unsupported_capability");
      } else {
        failPreCommit(503, "no_candidate", "No provider candidates are configured",
                      "no_candidate");
      }
      return;
    }
    requestStore.updateRoute(requestId, selection.policy.id, "", "", "", "");
    pstate.setExtension("matrixrouter.policy",
                        static_cast<uint32_t>(std::max(0, selection.policy.configVersion)),
                        dumpJson(routingPolicyToJson(selection.policy)));

    TransportOptions topts;
    topts.connectTimeoutMs = cfg_.gateway.connect_timeout_ms;
    topts.idleTimeoutMs = cfg_.gateway.idle_timeout_ms;
    topts.maxChunkBytes = static_cast<int>(cfg_.gateway.max_upstream_chunk_bytes);
    topts.caBundlePath = cfg_.ca_bundle_path.value_or("");
    topts.insecureSkipTlsVerify = cfg_.insecure_skip_tls_verify;

    std::vector<Candidate> remaining = selection.candidates;
    const int maxAttempts = std::max(1, selection.policy.maxAttempts);
    std::string previousErrorCategory;
    int attemptNo = 0;

    while (!remaining.empty() && attemptNo < maxAttempts) {
      if (shuttingDown_.load()) {
        failPreCommit(503, "shutting_down", "Gateway is shutting down", "shutting_down");
        return;
      }
      if (req.clientAlive && !req.clientAlive()) {
        failPreCommit(499, "cancelled", "Client disconnected", "client_closed", "cancelled");
        return;
      }
      attemptNo++;

      // Plugin on_upstream_select over remaining candidates.
      std::vector<PluginCandidateView> views;
      views.reserve(remaining.size());
      for (const auto& c : remaining) {
        PluginCandidateView v;
        v.accountId = c.account.id;
        v.templateId = c.tpl.id;
        v.protocol = protocolName(c.protocol);
        v.model = c.upstreamModel;
        v.priority = c.account.priority;
        v.weight = static_cast<uint32_t>(std::max(1, c.account.weight));
        views.push_back(std::move(v));
      }
      uint32_t selected = 0;
      PluginDecision selDecision = plugins_.onUpstreamSelect(
          pstate, requestId, selection.policy.id, previousErrorCategory, views,
          static_cast<uint32_t>(attemptNo), selected);
      if (selDecision.abort) {
        std::string code = selDecision.errorCode.empty() ? "plugin_error" : selDecision.errorCode;
        std::string message = selDecision.errorMessage.empty()
                                  ? "Upstream selection rejected by plugin"
                                  : selDecision.errorMessage;
        failPreCommit(503, "plugin_error", message, code);
        return;
      }
      if (selected >= remaining.size()) selected = 0;
      Candidate cand = remaining[selected];
      remaining.erase(remaining.begin() + static_cast<std::ptrdiff_t>(selected));

      const std::string upProto = protocolName(cand.protocol);
      const bool streaming = nreq.stream || req.wsFrames;

      // Decrypt the provider key (never logged).
      std::string secret;
      try {
        secret = masterKey_.decrypt(cand.key.keyCiphertext);
      } catch (...) {
        RequestAttempt at;
        at.requestId = requestId;
        at.attemptNo = attemptNo;
        at.providerTemplateId = cand.tpl.id;
        at.providerAccountId = cand.account.id;
        at.providerKeyId = cand.key.id;
        at.upstreamProtocol = upProto;
        at.model = cand.upstreamModel;
        at.status = "failed";
        at.errorCategory = "internal_key_decrypt";
        at.errorMessage = "provider key decryption failed";
        std::string aid = requestStore.createAttempt(at);
        requestStore.finishAttempt(aid, "failed", 0, "internal_key_decrypt",
                                   "provider key decryption failed", false);
        previousErrorCategory = "internal_key_decrypt";
        continue;
      }

      // Build upstream request.
      Json::Value upBody;
      try {
        upBody = encodeRequest(cand.protocol, effectiveReq, cand.upstreamModel, streaming);
      } catch (const ApiError& e) {
        failPreCommit(e.status, e.code, e.what(), e.code);
        return;
      } catch (const std::exception& e) {
        failPreCommit(500, "internal_error", "Failed to encode upstream request",
                      "internal_error");
        return;
      }

      std::map<std::string, std::string> upHeaders;
      upHeaders["Content-Type"] = "application/json";
      upHeaders["Accept"] = streaming ? "text/event-stream" : "application/json";
      if (cand.tpl.authStyle == "x-api-key") {
        upHeaders["x-api-key"] = secret;
      } else {
        upHeaders["Authorization"] = "Bearer " + secret;
      }
      if (cand.protocol == Protocol::AnthropicMessages) {
        upHeaders["anthropic-version"] = "2023-06-01";
      }
      {
        Json::Value hdrs;
        if (tryParseJson(cand.tpl.nonsecretHeadersJson, hdrs) && hdrs.isObject()) {
          for (const auto& name : hdrs.getMemberNames()) {
            if (!hdrs[name].isString()) continue;
            std::string ln = toLower(name);
            if (ln == "host" || ln == "connection" || ln == "content-length" ||
                ln == "transfer-encoding" || ln == "authorization" || ln == "x-api-key" ||
                ln == "cookie") {
              continue;
            }
            setHeaderCaseInsensitive(upHeaders, name, hdrs[name].asString());
          }
        }
      }
      applyPluginHeaders(upHeaders, pluginDecision.headerOps);
      upHeaders["X-MatrixRouter-Request-Id"] = requestId;

      // Record attempt start and update route fields.
      RequestAttempt attempt;
      attempt.requestId = requestId;
      attempt.attemptNo = attemptNo;
      attempt.providerTemplateId = cand.tpl.id;
      attempt.providerAccountId = cand.account.id;
      attempt.providerKeyId = cand.key.id;
      attempt.upstreamProtocol = upProto;
      attempt.model = cand.upstreamModel;
      attempt.status = "started";
      std::string attemptId = requestStore.createAttempt(attempt);
      requestStore.updateRoute(requestId, selection.policy.id, upProto, cand.tpl.id,
                               cand.account.id, cand.key.id);

      auto conn = std::make_shared<UpstreamConnection>(topts);
      const std::string connKey = requestId + ":" + std::to_string(attemptNo);
      {
        std::lock_guard<std::mutex> lock(activeMutex_);
        activeConnections_[connKey] = conn;
      }
      struct ConnGuard {
        GatewayExecutor* self;
        std::string key;
        ~ConnGuard() {
          std::lock_guard<std::mutex> lock(self->activeMutex_);
          self->activeConnections_.erase(key);
        }
      } connGuard{this, connKey};

      const std::string upstreamUrl = buildUpstreamUrl(cand, cand.useWebSocket);

      auto completeFailure = [&](int clientStatus, const std::string& category,
                                 const std::string& message, const std::string& code,
                                 const std::map<std::string, std::string>& extra = {}) {
        requestStore.finishAttempt(attemptId, "failed", 0, category, message, false);
        SettlementInput si;
        si.requestStatus = "failed";
        si.errorCategory = category;
        si.errorMessage = sanitizeForLog(message, 300);
        si.clientStatusCode = clientStatus;
        si.committed = false;
        si.usageSource = "gateway_estimate";
        si.gatewayEstimateJson = "{\"prompt_tokens\":0,\"completion_tokens\":0}";
        si.billingMetadataJson = "{}";
        si.attemptId = attemptId;
        si.providerAccountId = cand.account.id;
        si.providerKeyId = cand.key.id;
        si.providerTemplateId = cand.tpl.id;
        si.upstreamProtocol = upProto;
        si.routePolicyId = selection.policy.id;
        finalize(si, nullptr);
        sendHttpError(clientStatus, code, message, extra);
      };

      auto keyCooldown = [&](int status) {
        int cooldownSeconds = cfg_.gateway.cooldown_seconds;
        if (status == 429) {
          int64_t retryAfter = parseRetryAfterSeconds(
              conn->responseHeader("retry-after"), cfg_.gateway.cooldown_max_seconds);
          if (retryAfter >= 0) cooldownSeconds = static_cast<int>(retryAfter);
        }
        if (cooldownSeconds > cfg_.gateway.cooldown_max_seconds) {
          cooldownSeconds = cfg_.gateway.cooldown_max_seconds;
        }
        return isoAfterSeconds(std::max(1, cooldownSeconds));
      };

      // ================= NON-STREAMING ATTEMPT =================
      if (!streaming) {
        UpstreamRequest ureq;
        ureq.method = "POST";
        ureq.url = upstreamUrl;
        ureq.headers = upHeaders;
        ureq.body = dumpJson(upBody);
        std::string ec, em;
        bool sentBody = false;
        int64_t remMs = requestDeadlineMs - nowMs();
        int headTimeout = static_cast<int>(
            std::min<int64_t>(cfg_.gateway.idle_timeout_ms, std::max<int64_t>(1000, remMs)));
        bool opened = conn->openHttp(ureq, ec, em, sentBody, headTimeout);
        if (!opened) {
          bool cancelledByClient =
              ec == "cancelled" || (req.clientAlive && !req.clientAlive());
          bool canRetry = !cancelledByClient && !sentBody &&
                          (ec == "connect" || ec == "tls" || ec == "network" ||
                           ec == "timeout") &&
                          nowMs() < requestDeadlineMs && !remaining.empty() &&
                          attemptNo < maxAttempts;
          if (canRetry) {
            requestStore.finishAttempt(attemptId, "network_error", 0, ec, em, false);
            previousErrorCategory = ec;
            continue;
          }
          if (cancelledByClient) {
            requestStore.finishAttempt(attemptId, "cancelled", 0, "cancelled", "client closed",
                                       false);
            SettlementInput si;
            si.requestStatus = "cancelled";
            si.errorCategory = "cancelled";
            si.errorMessage = "client disconnected";
            si.clientStatusCode = 499;
            si.usageSource = "gateway_estimate";
            si.gatewayEstimateJson = "{\"prompt_tokens\":0,\"completion_tokens\":0}";
            si.billingMetadataJson = "{}";
            si.attemptId = attemptId;
            si.providerAccountId = cand.account.id;
            si.providerKeyId = cand.key.id;
            si.providerTemplateId = cand.tpl.id;
            finalize(si, nullptr);
            sendHttpError(499, "client_closed", "Client disconnected");
            return;
          }
          completeFailure(502, ec.empty() ? "network" : ec,
                          em.empty() ? "Upstream connection failed" : em, "upstream_error");
          return;
        }

        int httpStatus = conn->statusCode();
        if (httpStatus >= 200 && httpStatus < 300) {
          std::string body;
          std::string rerr;
          int64_t remMs2 = requestDeadlineMs - nowMs();
          int readTimeout = static_cast<int>(std::min<int64_t>(
              cfg_.gateway.idle_timeout_ms, std::max<int64_t>(1000, remMs2)));
          ReadResult rr =
              conn->readAll(body, cfg_.gateway.max_upstream_response_bytes, readTimeout, rerr);
          if (rr != ReadResult::Eof) {
            bool cancelledByClient =
                rr == ReadResult::Cancelled || (req.clientAlive && !req.clientAlive());
            std::string cat = cancelledByClient ? "cancelled"
                                                : (rr == ReadResult::Timeout ? "timeout"
                                                                             : "network");
            std::string msg = cancelledByClient
                                  ? "Client disconnected"
                                  : (rerr.empty() ? "Upstream response read failed" : rerr);
            requestStore.finishAttempt(attemptId, cancelledByClient ? "cancelled" : "failed", 0,
                                       cat, msg, false);
            SettlementInput si;
            si.requestStatus = cancelledByClient ? "cancelled" : "failed";
            si.errorCategory = cat;
            si.errorMessage = sanitizeForLog(msg, 300);
            si.clientStatusCode = cancelledByClient ? 499 : 502;
            si.usageSource = "gateway_estimate";
            si.gatewayEstimateJson = "{\"prompt_tokens\":0,\"completion_tokens\":0}";
            si.billingMetadataJson = "{}";
            si.attemptId = attemptId;
            si.providerAccountId = cand.account.id;
            si.providerKeyId = cand.key.id;
            si.providerTemplateId = cand.tpl.id;
            finalize(si, nullptr);
            if (cancelledByClient) sendHttpError(499, "client_closed", "Client disconnected");
            else sendHttpError(502, "upstream_error", msg);
            return;
          }
          Json::Value respJson;
          if (!tryParseJson(body, respJson) || !respJson.isObject()) {
            completeFailure(502, "upstream_invalid_response",
                            "Upstream returned invalid JSON", "upstream_invalid_response");
            return;
          }
          NormalizedResponse nresp;
          try {
            nresp = parseResponse(cand.protocol, respJson, cand.upstreamModel);
          } catch (const ApiError& e) {
            completeFailure(502, e.code, e.what(), e.code);
            return;
          }
          int64_t estPrompt = estimatePromptTokens(effectiveReq);
          int64_t estCompletion = estimateCompletionTokensFromParts(nresp.parts);
          MergedUsage mu = computeMergedUsage(nresp.usage, estPrompt, estCompletion, price);
          nresp.usage = mu.usage;
          Json::Value clientResp = encodeResponse(req.protocol, nresp, nreq.model, requestId);

          requestStore.finishAttempt(attemptId, "succeeded", httpStatus, "", "", true);
          ProviderStore(db_).markKeySuccess(cand.key.id);

          SettlementInput si;
          si.requestStatus = "succeeded";
          si.finishReason = nresp.stopReason;
          si.clientStatusCode = 200;
          si.committed = true;
          si.usage.promptTokens = mu.tokens.promptTokens;
          si.usage.completionTokens = mu.tokens.completionTokens;
          si.usage.cacheReadTokens = mu.tokens.cacheReadTokens;
          si.usage.cacheWriteTokens = mu.tokens.cacheWriteTokens;
          si.usage.reasoningTokens = mu.tokens.reasoningTokens;
          si.actualMicros = mu.userCostMicros;
          si.providerCostMicros = mu.providerCostMicros;
          si.usageSource = mu.usageSource;
          si.providerUsageJson = mu.providerUsageJson;
          si.gatewayEstimateJson = mu.gatewayEstimateJson;
          si.attemptId = attemptId;
          si.providerAccountId = cand.account.id;
          si.providerKeyId = cand.key.id;
          si.providerTemplateId = cand.tpl.id;
          si.upstreamProtocol = upProto;
          si.routePolicyId = selection.policy.id;
          si.billingMetadataJson =
              dumpJson(buildBillingMetadata(requestId, nreq.model, price, cand.protocol, mu,
                                            nresp.stopReason));
          Message assistantMsg;
          assistantMsg.role = Role::Assistant;
          assistantMsg.parts = nresp.parts;
          std::function<void()> sessionCommit;
          if (sessionsEnabled && !sessionId.empty()) {
            sessionCommit = [&]() {
              sessionStore.commitTurnInTx(sessionId, auth.userId, protoName, nreq.model,
                                          sessionTitle(nreq), compactionPlan, nreq.messages,
                                          assistantMsg, cfg_.session.ttl_hours);
            };
          }
          finalize(si, sessionCommit);
          HttpResult hr;
          hr.status = 200;
          hr.contentType = "application/json";
          hr.body = dumpJson(clientResp);
          hr.headers = baseHeaders;
          finish(std::move(hr));
          return;
        }

        // Non-2xx response.
        int httpStatusCopy = httpStatus;
        std::string errBody;
        std::string rerr;
        int64_t remMs2 = requestDeadlineMs - nowMs();
        int errReadTimeout = static_cast<int>(
            std::min<int64_t>(3000, std::max<int64_t>(500, remMs2)));
        conn->readAll(errBody, 8192, errReadTimeout, rerr);
        std::string providerMsg = extractProviderErrorMessage(errBody, secret);
        if (providerMsg.empty()) {
          providerMsg = "Upstream provider returned HTTP " + std::to_string(httpStatusCopy);
        }
        std::string cat = categoryForHttpStatus(httpStatusCopy);
        bool retryable = httpStatusRetryable(httpStatusCopy) && !remaining.empty() &&
                         attemptNo < maxAttempts && nowMs() < requestDeadlineMs;
        requestStore.finishAttempt(attemptId, "http_error", httpStatusCopy, cat,
                                   providerMsg, false);
        bool authFailure = (httpStatusCopy == 401 || httpStatusCopy == 403);
        if (authFailure || httpStatusCopy == 404 || httpStatusCopy == 408 ||
            httpStatusCopy == 429 || httpStatusCopy >= 500) {
          std::string cooldown;
          if (!authFailure && httpStatusCopy != 404) cooldown = keyCooldown(httpStatusCopy);
          ProviderStore(db_).markKeyFailure(
              cand.key.id, cat + " HTTP " + std::to_string(httpStatusCopy), authFailure,
              cfg_.gateway.key_max_consecutive_failures, cooldown);
        }
        if (retryable) {
          previousErrorCategory = cat;
          continue;
        }
        int clientStatus = 502;
        std::string code = "upstream_error";
        std::map<std::string, std::string> extra;
        if (authFailure) {
          clientStatus = 502;
          code = "upstream_auth_error";
          providerMsg = "Provider authentication failed";
        } else if (httpStatusCopy == 404) {
          clientStatus = 404;
          code = "model_unavailable";
        } else if (httpStatusCopy == 429) {
          clientStatus = 429;
          code = "upstream_rate_limited";
          extra["Retry-After"] = std::to_string(cfg_.gateway.cooldown_seconds);
        } else if (httpStatusCopy == 400 || httpStatusCopy == 413 || httpStatusCopy == 422 ||
                   httpStatusCopy == 409) {
          clientStatus = 400;
          code = "upstream_invalid_request";
        } else if (httpStatusCopy == 408) {
          clientStatus = 504;
          code = "upstream_timeout";
        }
        SettlementInput si;
        si.requestStatus = "failed";
        si.errorCategory = cat;
        si.errorMessage = sanitizeForLog(providerMsg, 300);
        si.clientStatusCode = clientStatus;
        si.committed = false;
        si.usageSource = "gateway_estimate";
        si.gatewayEstimateJson = "{\"prompt_tokens\":0,\"completion_tokens\":0}";
        si.billingMetadataJson = "{}";
        si.attemptId = attemptId;
        si.providerAccountId = cand.account.id;
        si.providerKeyId = cand.key.id;
        si.providerTemplateId = cand.tpl.id;
        si.upstreamProtocol = upProto;
        si.routePolicyId = selection.policy.id;
        finalize(si, nullptr);
        sendHttpError(clientStatus, code, providerMsg, extra);
        return;
      }

      // ================= STREAMING ATTEMPT =================
      int httpStatus = 0;

      if (cand.useWebSocket) {
        UpstreamRequest ureq;
        ureq.url = upstreamUrl;
        ureq.headers = upHeaders;
        std::string ec, em;
        int64_t remMs = requestDeadlineMs - nowMs();
        int hsTimeout = static_cast<int>(
            std::min<int64_t>(cfg_.gateway.ttft_timeout_ms, std::max<int64_t>(500, remMs)));
        if (!conn->upgradeWebSocket(ureq, ec, em, hsTimeout)) {
          bool cancelledByClient = ec == "cancelled" || (req.clientAlive && !req.clientAlive());
          bool canRetry = !cancelledByClient && nowMs() < requestDeadlineMs && !remaining.empty() &&
                          attemptNo < maxAttempts;
          if (canRetry) {
            requestStore.finishAttempt(attemptId, "network_error", 0, ec, em, false);
            previousErrorCategory = ec;
            continue;
          }
          if (cancelledByClient) {
            requestStore.finishAttempt(attemptId, "cancelled", 0, "cancelled", "client closed",
                                       false);
            SettlementInput si;
            si.requestStatus = "cancelled";
            si.errorCategory = "cancelled";
            si.errorMessage = "client disconnected";
            si.clientStatusCode = 499;
            si.usageSource = "gateway_estimate";
            si.gatewayEstimateJson = "{\"prompt_tokens\":0,\"completion_tokens\":0}";
            si.billingMetadataJson = "{}";
            si.attemptId = attemptId;
            si.providerAccountId = cand.account.id;
            si.providerKeyId = cand.key.id;
            si.providerTemplateId = cand.tpl.id;
            finalize(si, nullptr);
            sendHttpError(499, "client_closed", "Client disconnected");
            return;
          }
          completeFailure(502, ec.empty() ? "network" : ec,
                          em.empty() ? "Upstream WebSocket handshake failed" : em,
                          "upstream_error");
          return;
        }
        Json::Value frameBody = upBody;
        if (cand.protocol == Protocol::OpenAIResponses) {
          frameBody["type"] = "response.create";
        } else if (cand.protocol == Protocol::AnthropicMessages) {
          frameBody["type"] = "message.create";
        }
        std::string sendErr;
        int64_t remMs2 = requestDeadlineMs - nowMs();
        if (!conn->sendWebSocketFrame(dumpJson(frameBody), true,
                                      static_cast<int>(std::max<int64_t>(1000, remMs2)),
                                      sendErr)) {
          completeFailure(502, "network", sendErr.empty() ? "Failed to send upstream request" : sendErr,
                          "upstream_error");
          return;
        }
        httpStatus = 101;
      } else {
        UpstreamRequest ureq;
        ureq.method = "POST";
        ureq.url = upstreamUrl;
        ureq.headers = upHeaders;
        ureq.body = dumpJson(upBody);
        std::string ec, em;
        bool sentBody = false;
        int64_t remMs = requestDeadlineMs - nowMs();
        int headTimeout = static_cast<int>(
            std::min<int64_t>(cfg_.gateway.ttft_timeout_ms, std::max<int64_t>(200, remMs)));
        if (!conn->openHttp(ureq, ec, em, sentBody, headTimeout)) {
          bool cancelledByClient = ec == "cancelled" || (req.clientAlive && !req.clientAlive());
          bool canRetry = !cancelledByClient && !sentBody &&
                          (ec == "connect" || ec == "tls" || ec == "network" ||
                           ec == "timeout") &&
                          nowMs() < requestDeadlineMs && !remaining.empty() &&
                          attemptNo < maxAttempts;
          if (canRetry) {
            requestStore.finishAttempt(attemptId, "network_error", 0, ec, em, false);
            previousErrorCategory = ec;
            continue;
          }
          if (cancelledByClient) {
            requestStore.finishAttempt(attemptId, "cancelled", 0, "cancelled", "client closed",
                                       false);
            SettlementInput si;
            si.requestStatus = "cancelled";
            si.errorCategory = "cancelled";
            si.errorMessage = "client disconnected";
            si.clientStatusCode = 499;
            si.usageSource = "gateway_estimate";
            si.gatewayEstimateJson = "{\"prompt_tokens\":0,\"completion_tokens\":0}";
            si.billingMetadataJson = "{}";
            si.attemptId = attemptId;
            si.providerAccountId = cand.account.id;
            si.providerKeyId = cand.key.id;
            si.providerTemplateId = cand.tpl.id;
            finalize(si, nullptr);
            sendHttpError(499, "client_closed", "Client disconnected");
            return;
          }
          completeFailure(502, ec.empty() ? "network" : ec,
                          em.empty() ? "Upstream connection failed" : em, "upstream_error");
          return;
        }
        httpStatus = conn->statusCode();
        if (httpStatus < 200 || httpStatus >= 300) {
          std::string errBody;
          std::string rerr;
          int64_t remMs2 = requestDeadlineMs - nowMs();
          int errReadTimeout = static_cast<int>(
              std::min<int64_t>(3000, std::max<int64_t>(500, remMs2)));
          conn->readAll(errBody, 8192, errReadTimeout, rerr);
          std::string providerMsg = extractProviderErrorMessage(errBody, secret);
          if (providerMsg.empty()) {
            providerMsg = "Upstream provider returned HTTP " + std::to_string(httpStatus);
          }
          std::string cat = categoryForHttpStatus(httpStatus);
          bool retryable = httpStatusRetryable(httpStatus) && !remaining.empty() &&
                           attemptNo < maxAttempts && nowMs() < requestDeadlineMs;
          requestStore.finishAttempt(attemptId, "http_error", httpStatus, cat, providerMsg,
                                     false);
          bool authFailure = (httpStatus == 401 || httpStatus == 403);
          if (authFailure || httpStatus == 404 || httpStatus == 408 || httpStatus == 429 ||
              httpStatus >= 500) {
            std::string cooldown;
            if (!authFailure && httpStatus != 404) cooldown = keyCooldown(httpStatus);
            ProviderStore(db_).markKeyFailure(
                cand.key.id, cat + " HTTP " + std::to_string(httpStatus), authFailure,
                cfg_.gateway.key_max_consecutive_failures, cooldown);
          }
          if (retryable) {
            previousErrorCategory = cat;
            continue;
          }
          int clientStatus = 502;
          std::string code = "upstream_error";
          std::map<std::string, std::string> extra;
          if (authFailure) {
            clientStatus = 502;
            code = "upstream_auth_error";
            providerMsg = "Provider authentication failed";
          } else if (httpStatus == 404) {
            clientStatus = 404;
            code = "model_unavailable";
          } else if (httpStatus == 429) {
            clientStatus = 429;
            code = "upstream_rate_limited";
            extra["Retry-After"] = std::to_string(cfg_.gateway.cooldown_seconds);
          } else if (httpStatus == 400 || httpStatus == 413 || httpStatus == 422 ||
                     httpStatus == 409) {
            clientStatus = 400;
            code = "upstream_invalid_request";
          } else if (httpStatus == 408) {
            clientStatus = 504;
            code = "upstream_timeout";
          }
          SettlementInput si;
          si.requestStatus = "failed";
          si.errorCategory = cat;
          si.errorMessage = sanitizeForLog(providerMsg, 300);
          si.clientStatusCode = clientStatus;
          si.committed = false;
          si.usageSource = "gateway_estimate";
          si.gatewayEstimateJson = "{\"prompt_tokens\":0,\"completion_tokens\":0}";
          si.billingMetadataJson = "{}";
          si.attemptId = attemptId;
          si.providerAccountId = cand.account.id;
          si.providerKeyId = cand.key.id;
          si.providerTemplateId = cand.tpl.id;
          si.upstreamProtocol = upProto;
          si.routePolicyId = selection.policy.id;
          finalize(si, nullptr);
          sendHttpError(clientStatus, code, providerMsg, extra);
          return;
        }
      }

      // ---- Upstream 2xx or WS upgraded: from here on the attempt is committed ----
      const bool wsUpstream = cand.useWebSocket;
      std::string ctype = toLower(conn->responseHeader("content-type"));
      bool isSse = wsUpstream || ctype.find("text/event-stream") != std::string::npos;

      // Some providers ignore stream=true and return a JSON body. Handle that
      // before committing the client stream.
      if (!wsUpstream && !isSse) {
        std::string body;
        std::string rerr;
        int64_t remMs = requestDeadlineMs - nowMs();
        int readTimeout = static_cast<int>(
            std::min<int64_t>(cfg_.gateway.idle_timeout_ms, std::max<int64_t>(1000, remMs)));
        ReadResult rr =
            conn->readAll(body, cfg_.gateway.max_upstream_response_bytes, readTimeout, rerr);
        if (rr != ReadResult::Eof) {
          completeFailure(502, rr == ReadResult::Timeout ? "timeout" : "network",
                          rerr.empty() ? "Failed to read upstream response" : rerr,
                          "upstream_error");
          return;
        }
        Json::Value respJson;
        if (!tryParseJson(body, respJson) || !respJson.isObject()) {
          completeFailure(502, "upstream_invalid_response", "Upstream returned invalid JSON",
                          "upstream_invalid_response");
          return;
        }
        NormalizedResponse nresp;
        try {
          nresp = parseResponse(cand.protocol, respJson, cand.upstreamModel);
        } catch (const ApiError& e) {
          completeFailure(502, e.code, e.what(), e.code);
          return;
        }
        int64_t estPrompt = estimatePromptTokens(effectiveReq);
        int64_t estCompletion = estimateCompletionTokensFromParts(nresp.parts);
        MergedUsage mu = computeMergedUsage(nresp.usage, estPrompt, estCompletion, price);
        nresp.usage = mu.usage;

        std::map<std::string, std::string> streamHeaders = baseHeaders;
        if (!req.wsFrames) {
          streamHeaders["Content-Type"] = "text/event-stream; charset=utf-8";
          streamHeaders["Cache-Control"] = "no-cache";
          streamHeaders["Connection"] = "keep-alive";
          streamHeaders["X-Accel-Buffering"] = "no";
        }
        std::shared_ptr<StreamSink> sink;
        try {
          sink = startStream(200, streamHeaders);
        } catch (...) {
          sink = nullptr;
        }
        if (!sink) {
          requestStore.finishAttempt(attemptId, "cancelled", httpStatus, "cancelled",
                                     "client disconnected before stream start", false);
          SettlementInput si;
          si.requestStatus = "cancelled";
          si.errorCategory = "cancelled";
          si.errorMessage = "client disconnected before stream start";
          si.clientStatusCode = 499;
          si.usage.promptTokens = mu.tokens.promptTokens;
          si.usage.completionTokens = mu.tokens.completionTokens;
          si.usage.cacheReadTokens = mu.tokens.cacheReadTokens;
          si.usage.cacheWriteTokens = mu.tokens.cacheWriteTokens;
          si.usage.reasoningTokens = mu.tokens.reasoningTokens;
          si.actualMicros = mu.userCostMicros;
          si.providerCostMicros = mu.providerCostMicros;
          si.usageSource = mu.usageSource;
          si.providerUsageJson = mu.providerUsageJson;
          si.gatewayEstimateJson = mu.gatewayEstimateJson;
          si.attemptId = attemptId;
          si.providerAccountId = cand.account.id;
          si.providerKeyId = cand.key.id;
          si.providerTemplateId = cand.tpl.id;
          si.upstreamProtocol = upProto;
          si.routePolicyId = selection.policy.id;
          finalize(si, nullptr);
          return;
        }
        requestStore.markCommitted(requestId);
        StreamEncoder encoder(req.protocol, nreq.model, requestId);
        ResponseAccumulator acc;
        std::vector<StreamEvent> evs;
        StreamEvent startEv;
        startEv.type = EventType::Start;
        evs.push_back(startEv);
        int toolIdx = 0;
        for (const auto& p : nresp.parts) {
          if (p.type == PartType::Text) {
            StreamEvent e;
            e.type = EventType::TextDelta;
            e.text = p.text;
            acc.onEvent(e);
            evs.push_back(e);
          } else if (p.type == PartType::Thinking) {
            StreamEvent e;
            e.type = EventType::ReasoningDelta;
            e.text = p.text;
            acc.onEvent(e);
            evs.push_back(e);
          } else if (p.type == PartType::ToolUse) {
            StreamEvent s;
            s.type = EventType::ToolCallStart;
            s.toolIndex = toolIdx;
            s.toolCallId = p.toolUseId;
            s.toolName = p.toolName;
            acc.onEvent(s);
            evs.push_back(s);
            std::string args = p.toolInputRaw.empty() ? dumpJson(p.toolInput) : p.toolInputRaw;
            if (!args.empty()) {
              StreamEvent d;
              d.type = EventType::ToolCallDelta;
              d.toolIndex = toolIdx;
              d.text = args;
              acc.onEvent(d);
              evs.push_back(d);
            }
            StreamEvent en;
            en.type = EventType::ToolCallEnd;
            en.toolIndex = toolIdx;
            evs.push_back(en);
            toolIdx++;
          }
        }
        StreamEvent fin;
        fin.type = EventType::Finish;
        fin.stopReason = nresp.stopReason;
        fin.usage = mu.usage;
        acc.onEvent(fin);
        evs.push_back(fin);
        StreamEvent done;
        done.type = EventType::Done;
        evs.push_back(done);

        bool clientClosed = false;
        for (const auto& ev : evs) {
          auto outs = encoder.encode(ev);
          for (const auto& o : outs) {
            const std::string& data = req.wsFrames ? o.wsFrame : o.sse;
            if (!data.empty() && !sink->push(data)) {
              clientClosed = true;
              break;
            }
          }
          if (clientClosed) break;
        }
        requestStore.finishAttempt(attemptId, "succeeded", httpStatus, "", "", true);
        ProviderStore(db_).markKeySuccess(cand.key.id);
        SettlementInput si;
        si.requestStatus = clientClosed ? "cancelled" : "succeeded";
        si.finishReason = nresp.stopReason;
        si.clientStatusCode = clientClosed ? 499 : 200;
        si.committed = true;
        si.usage.promptTokens = mu.tokens.promptTokens;
        si.usage.completionTokens = mu.tokens.completionTokens;
        si.usage.cacheReadTokens = mu.tokens.cacheReadTokens;
        si.usage.cacheWriteTokens = mu.tokens.cacheWriteTokens;
        si.usage.reasoningTokens = mu.tokens.reasoningTokens;
        si.actualMicros = mu.userCostMicros;
        si.providerCostMicros = mu.providerCostMicros;
        si.usageSource = mu.usageSource;
        si.providerUsageJson = mu.providerUsageJson;
        si.gatewayEstimateJson = mu.gatewayEstimateJson;
        si.attemptId = attemptId;
        si.providerAccountId = cand.account.id;
        si.providerKeyId = cand.key.id;
        si.providerTemplateId = cand.tpl.id;
        si.upstreamProtocol = upProto;
        si.routePolicyId = selection.policy.id;
        si.billingMetadataJson =
            dumpJson(buildBillingMetadata(requestId, nreq.model, price, cand.protocol, mu,
                                          nresp.stopReason));
        if (clientClosed) {
          si.errorCategory = "cancelled";
          si.errorMessage = "client disconnected during stream";
          finalize(si, nullptr);
          sink->abort();
          return;
        }
        std::function<void()> sessionCommit;
        if (sessionsEnabled && !sessionId.empty()) {
          Message assistantMsg = acc.toMessage();
          sessionCommit = [&]() {
            sessionStore.commitTurnInTx(sessionId, auth.userId, protoName, nreq.model,
                                        sessionTitle(nreq), compactionPlan, nreq.messages,
                                        assistantMsg, cfg_.session.ttl_hours);
          };
        }
        finalize(si, sessionCommit);
        sink->finish();
        return;
      }

      // ---- Commit the client stream ----
      std::map<std::string, std::string> streamHeaders = baseHeaders;
      if (!req.wsFrames) {
        streamHeaders["Content-Type"] = "text/event-stream; charset=utf-8";
        streamHeaders["Cache-Control"] = "no-cache";
        streamHeaders["Connection"] = "keep-alive";
        streamHeaders["X-Accel-Buffering"] = "no";
      }
      std::shared_ptr<StreamSink> sink;
      try {
        sink = startStream(200, streamHeaders);
      } catch (...) {
        sink = nullptr;
      }
      if (!sink) {
        conn->cancel();
        requestStore.finishAttempt(attemptId, "cancelled", httpStatus, "cancelled",
                                   "client disconnected before stream start", false);
        // Upstream accepted the request, so settle estimated prompt usage.
        MergedUsage mu = computeMergedUsage(Usage(), estimatePromptTokens(effectiveReq), 0, price);
        SettlementInput si;
        si.requestStatus = "cancelled";
        si.errorCategory = "cancelled";
        si.errorMessage = "client disconnected before stream start";
        si.clientStatusCode = 499;
        si.usage.promptTokens = mu.tokens.promptTokens;
        si.usage.completionTokens = mu.tokens.completionTokens;
        si.usage.cacheReadTokens = mu.tokens.cacheReadTokens;
        si.usage.cacheWriteTokens = mu.tokens.cacheWriteTokens;
        si.usage.reasoningTokens = mu.tokens.reasoningTokens;
        si.actualMicros = mu.userCostMicros;
        si.providerCostMicros = mu.providerCostMicros;
        si.usageSource = mu.usageSource;
        si.providerUsageJson = mu.providerUsageJson;
        si.gatewayEstimateJson = mu.gatewayEstimateJson;
        si.attemptId = attemptId;
        si.providerAccountId = cand.account.id;
        si.providerKeyId = cand.key.id;
        si.providerTemplateId = cand.tpl.id;
        si.upstreamProtocol = upProto;
        si.routePolicyId = selection.policy.id;
        finalize(si, nullptr);
        return;
      }
      requestStore.markCommitted(requestId);

      int64_t lastDataMs = nowMs();
      StreamDecoder decoder(cand.protocol);
      StreamEncoder encoder(req.protocol, nreq.model, requestId);
      ResponseAccumulator acc;
      uint64_t chunkSeq = 0;
      bool clientClosed = false;
      bool pluginAborted = false;
      bool encoderErrorEmitted = false;
      bool gotFinish = false;
      bool gotDone = false;
      bool gotError = false;
      bool firstEventSeen = false;
      bool hasMerged = false;
      std::string finalStopReason;
      std::string finalErrorCode;
      std::string finalErrorMessage;
      std::string pluginErrorCode;
      std::string pluginErrorMessage;
      std::string upstreamErrorCode;
      std::string upstreamErrorMessage;
      MergedUsage lastMerged;

      auto pushOutputs = [&](const std::vector<StreamEncoder::Output>& outs) -> bool {
        for (const auto& o : outs) {
          const std::string& data = req.wsFrames ? o.wsFrame : o.sse;
          if (data.empty()) continue;
          if (!sink->push(data)) return false;
        }
        return true;
      };

      auto emitErrorFrame = [&](int status, const std::string& message,
                                const std::string& code) -> bool {
        if (encoderErrorEmitted) return true;
        encoderErrorEmitted = true;
        auto outs = encoder.encodeError(status, message, code);
        return pushOutputs(outs);
      };

      auto processEvents = [&](std::vector<StreamEvent>& events) {
        for (auto& ev : events) {
          if (clientClosed || pluginAborted || gotError) break;
          if (ev.type == EventType::Start) {
            auto outs = encoder.encode(ev);
            if (!pushOutputs(outs)) {
              clientClosed = true;
              break;
            }
          } else if (ev.type == EventType::TextDelta || ev.type == EventType::ReasoningDelta ||
                     ev.type == EventType::ToolCallDelta) {
            acc.onEvent(ev);
            PluginDecision cpd = plugins_.onResponseChunk(
                pstate, requestId, protoName, deltaTypeName(ev.type), ev.text, ++chunkSeq,
                static_cast<uint32_t>(attemptNo), false);
            if (cpd.abort) {
              pluginAborted = true;
              pluginErrorCode = cpd.errorCode;
              pluginErrorMessage = cpd.errorMessage;
              break;
            }
            auto outs = encoder.encode(ev);
            if (!pushOutputs(outs)) {
              clientClosed = true;
              break;
            }
          } else if (ev.type == EventType::ToolCallStart || ev.type == EventType::ToolCallEnd) {
            acc.onEvent(ev);
            auto outs = encoder.encode(ev);
            if (!pushOutputs(outs)) {
              clientClosed = true;
              break;
            }
          } else if (ev.type == EventType::Finish) {
            gotFinish = true;
            finalStopReason = ev.stopReason;
            acc.onEvent(ev);
            if (!hasMerged) {
              int64_t estPrompt = estimatePromptTokens(effectiveReq);
              int64_t estCompletion = estimateTokensForText(decoder.accumulatedText());
              lastMerged = computeMergedUsage(ev.usage, estPrompt, estCompletion, price);
              hasMerged = true;
            }
            StreamEvent fin = ev;
            fin.usage = lastMerged.usage;
            PluginDecision cpd = plugins_.onResponseChunk(
                pstate, requestId, protoName, "finish", fin.stopReason, ++chunkSeq,
                static_cast<uint32_t>(attemptNo), true);
            if (cpd.abort) {
              pluginAborted = true;
              pluginErrorCode = cpd.errorCode;
              pluginErrorMessage = cpd.errorMessage;
              break;
            }
            auto outs = encoder.encode(fin);
            if (!pushOutputs(outs)) {
              clientClosed = true;
              break;
            }
          } else if (ev.type == EventType::Error) {
            gotError = true;
            finalErrorCode = ev.errorCode.empty() ? ev.errorCategory : ev.errorCode;
            finalErrorMessage = ev.text;
            auto outs = encoder.encode(ev);
            encoderErrorEmitted = true;
            if (!pushOutputs(outs)) clientClosed = true;
            break;
          } else if (ev.type == EventType::Done) {
            gotDone = true;
            auto outs = encoder.encode(ev);
            if (!pushOutputs(outs)) {
              clientClosed = true;
              break;
            }
          }
        }
      };

      while (true) {
        if (req.clientAlive && !req.clientAlive()) {
          clientClosed = true;
          conn->cancel();
          break;
        }
        if (sink->isClosed()) {
          clientClosed = true;
          conn->cancel();
          break;
        }
        if (nowMs() > requestDeadlineMs) {
          upstreamErrorCode = "timeout";
          upstreamErrorMessage = "Request deadline exceeded";
          conn->cancel();
          break;
        }
        if (!firstEventSeen && nowMs() > ttftDeadlineMs) {
          upstreamErrorCode = "ttft_timeout";
          upstreamErrorMessage = "Timed out waiting for first upstream event";
          conn->cancel();
          break;
        }
        if (nowMs() - lastDataMs > cfg_.gateway.idle_timeout_ms) {
          upstreamErrorCode = "timeout";
          upstreamErrorMessage = "Upstream stream idle timeout exceeded";
          conn->cancel();
          break;
        }
        int64_t slice = std::min<int64_t>(
            {250, std::max<int64_t>(1, requestDeadlineMs - nowMs()),
             static_cast<int64_t>(cfg_.gateway.idle_timeout_ms)});
        if (slice < 1) slice = 1;
        std::vector<StreamEvent> events;
        ReadResult rr = ReadResult::Timeout;
        std::string rerr;
        if (wsUpstream) {
          std::string frame;
          bool isText = false;
          rr = conn->readWebSocketFrame(frame, isText, static_cast<int>(slice), rerr);
          if (rr == ReadResult::Data) {
            if (!isText) {
              upstreamErrorCode = "invalid_upstream_stream";
              upstreamErrorMessage = "Upstream sent a binary WebSocket frame";
              conn->cancel();
              break;
            }
            try {
              events = decoder.feedFrame(frame);
            } catch (const std::exception& e) {
              upstreamErrorCode = "invalid_upstream_stream";
              upstreamErrorMessage = e.what();
              conn->cancel();
              break;
            }
          }
        } else {
          std::string chunk;
          rr = conn->readBody(chunk, cfg_.gateway.max_upstream_chunk_bytes,
                              static_cast<int>(slice), rerr);
          if (rr == ReadResult::Data) {
            try {
              events = decoder.feed(chunk.data(), chunk.size());
            } catch (const std::exception& e) {
              upstreamErrorCode = "invalid_upstream_stream";
              upstreamErrorMessage = e.what();
              conn->cancel();
              break;
            }
          }
        }
        if (rr == ReadResult::Data) lastDataMs = nowMs();
        if (!events.empty()) {
          firstEventSeen = true;
          processEvents(events);
          if (clientClosed || pluginAborted) {
            conn->cancel();
            break;
          }
          if (gotError || gotFinish) break;
        }
        if (rr == ReadResult::Eof) {
          auto tail = decoder.finish();
          if (!tail.empty()) processEvents(tail);
          break;
        }
        if (rr == ReadResult::Timeout || rr == ReadResult::Data) continue;
        if (rr == ReadResult::Cancelled) {
          if (sink->isClosed() || conn->cancelled()) {
            if (sink->isClosed()) clientClosed = true;
            else {
              upstreamErrorCode = "network";
              upstreamErrorMessage = "Upstream request cancelled";
            }
          }
          break;
        }
        if (rr == ReadResult::Error) {
          upstreamErrorCode = "stream_interrupted";
          upstreamErrorMessage = rerr.empty() ? "Upstream read error" : rerr;
          break;
        }
      }

      bool success = gotFinish && !gotError && !clientClosed && !pluginAborted &&
                     upstreamErrorMessage.empty();
      if (success) {
        if (!hasMerged) {
          int64_t estPrompt = estimatePromptTokens(effectiveReq);
          int64_t estCompletion = estimateTokensForText(decoder.accumulatedText());
          lastMerged = computeMergedUsage(decoder.usage(), estPrompt, estCompletion, price);
          hasMerged = true;
        }
        if (!gotDone) {
          StreamEvent done;
          done.type = EventType::Done;
          auto outs = encoder.encode(done);
          if (!pushOutputs(outs)) {
            clientClosed = true;
            success = false;
          }
        }
        if (wsUpstream) conn->sendWebSocketClose();
        if (success) {
          requestStore.finishAttempt(attemptId, "succeeded", httpStatus, "", "", true);
          ProviderStore(db_).markKeySuccess(cand.key.id);
          SettlementInput si;
          si.requestStatus = "succeeded";
          si.finishReason = finalStopReason;
          si.clientStatusCode = 200;
          si.committed = true;
          si.usage.promptTokens = lastMerged.tokens.promptTokens;
          si.usage.completionTokens = lastMerged.tokens.completionTokens;
          si.usage.cacheReadTokens = lastMerged.tokens.cacheReadTokens;
          si.usage.cacheWriteTokens = lastMerged.tokens.cacheWriteTokens;
          si.usage.reasoningTokens = lastMerged.tokens.reasoningTokens;
          si.actualMicros = lastMerged.userCostMicros;
          si.providerCostMicros = lastMerged.providerCostMicros;
          si.usageSource = lastMerged.usageSource;
          si.providerUsageJson = lastMerged.providerUsageJson;
          si.gatewayEstimateJson = lastMerged.gatewayEstimateJson;
          si.attemptId = attemptId;
          si.providerAccountId = cand.account.id;
          si.providerKeyId = cand.key.id;
          si.providerTemplateId = cand.tpl.id;
          si.upstreamProtocol = upProto;
          si.routePolicyId = selection.policy.id;
          si.billingMetadataJson =
              dumpJson(buildBillingMetadata(requestId, nreq.model, price, cand.protocol,
                                            lastMerged, finalStopReason));
          std::function<void()> sessionCommit;
          if (sessionsEnabled && !sessionId.empty()) {
            Message assistantMsg = acc.toMessage();
            sessionCommit = [&]() {
              sessionStore.commitTurnInTx(sessionId, auth.userId, protoName, nreq.model,
                                          sessionTitle(nreq), compactionPlan, nreq.messages,
                                          assistantMsg, cfg_.session.ttl_hours);
            };
          }
          finalize(si, sessionCommit);
          sink->finish();
          return;
        }
      }

      // Non-success after commit: never switch providers; terminate with protocol error.
      std::string requestStatus;
      std::string errorCategory;
      std::string errorMessage;
      std::string errorCode;
      std::string clientErrorCode;
      if (clientClosed) {
        requestStatus = "cancelled";
        errorCategory = "cancelled";
        errorMessage = "Client disconnected";
        clientErrorCode = "client_closed";
      } else if (pluginAborted) {
        requestStatus = "failed";
        errorCategory = "plugin_error";
        errorMessage = pluginErrorMessage.empty() ? "Response aborted by plugin"
                                                 : pluginErrorMessage;
        errorCode = pluginErrorCode.empty() ? "response_aborted" : pluginErrorCode;
        clientErrorCode = errorCode;
      } else if (gotError) {
        requestStatus = "partial";
        errorCategory = finalErrorCode.empty() ? "stream_interrupted" : finalErrorCode;
        errorMessage = finalErrorMessage.empty() ? "Upstream stream error" : finalErrorMessage;
        errorCode = errorCategory;
        clientErrorCode = errorCategory;
      } else {
        requestStatus = "partial";
        errorCategory = upstreamErrorCode.empty() ? "stream_interrupted" : upstreamErrorCode;
        errorMessage = upstreamErrorMessage.empty() ? "Upstream stream interrupted"
                                                   : upstreamErrorMessage;
        errorCode = errorCategory;
        clientErrorCode = errorCategory;
      }
      if (!clientClosed && !encoderErrorEmitted) {
        int errStatus = (errorCategory == "timeout" || errorCategory == "ttft_timeout") ? 504 : 502;
        if (!emitErrorFrame(errStatus, errorMessage, clientErrorCode)) clientClosed = true;
      }
      MergedUsage mu = computeMergedUsage(decoder.usage(), estimatePromptTokens(effectiveReq),
                                          estimateTokensForText(decoder.accumulatedText()), price);
      requestStore.finishAttempt(attemptId, clientClosed ? "cancelled" : "committed_error",
                                 httpStatus, errorCategory, errorMessage, true);
      if (!clientClosed && !pluginAborted) {
        ProviderStore(db_).markKeyFailure(cand.key.id,
                                          errorCategory + ": " + sanitizeForLog(errorMessage, 200),
                                          false, cfg_.gateway.key_max_consecutive_failures,
                                          isoAfterSeconds(cfg_.gateway.cooldown_seconds));
      }
      SettlementInput si;
      si.requestStatus = clientClosed ? "cancelled" : requestStatus;
      si.finishReason = finalStopReason;
      si.errorCategory = errorCategory;
      si.errorMessage = sanitizeForLog(errorMessage, 300);
      si.clientStatusCode = clientClosed ? 499 : 200;
      si.committed = true;
      si.usage.promptTokens = mu.tokens.promptTokens;
      si.usage.completionTokens = mu.tokens.completionTokens;
      si.usage.cacheReadTokens = mu.tokens.cacheReadTokens;
      si.usage.cacheWriteTokens = mu.tokens.cacheWriteTokens;
      si.usage.reasoningTokens = mu.tokens.reasoningTokens;
      si.actualMicros = mu.userCostMicros;
      si.providerCostMicros = mu.providerCostMicros;
      si.usageSource = mu.usageSource;
      si.providerUsageJson = mu.providerUsageJson;
      si.gatewayEstimateJson = mu.gatewayEstimateJson;
      si.attemptId = attemptId;
      si.providerAccountId = cand.account.id;
      si.providerKeyId = cand.key.id;
      si.providerTemplateId = cand.tpl.id;
      si.upstreamProtocol = upProto;
      si.routePolicyId = selection.policy.id;
      si.billingMetadataJson =
          dumpJson(buildBillingMetadata(requestId, nreq.model, price, cand.protocol, mu,
                                        finalStopReason));
      finalize(si, nullptr);
      if (clientClosed) sink->abort();
      else sink->finish();
      return;
    }

    // Attempts exhausted without returning (e.g., only key decrypt failures).
    failPreCommit(502, "upstream_error", "All provider candidates failed", "upstream_error");
    return;
  } catch (const ApiError& e) {
    if (!settled) {
      failPreCommit(e.status, e.code, e.what(), e.code);
    }
    return;
  } catch (const std::exception& e) {
    if (!settled) {
      failPreCommit(500, "internal_error", "Internal gateway error", "internal_error");
    }
    return;
  }
}

} // namespace mr
