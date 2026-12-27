#include "matrixrouter/execution/executor.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <optional>
#include <set>
#include <sstream>
#include <thread>

#include "app/log.h"
#include "matrixrouter/accounting/pricing.h"
#include "matrixrouter/accounting/store.h"
#include "matrixrouter/audit/store.h"
#include "matrixrouter/core/settings.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/execution/store.h"
#include "matrixrouter/identity/store.h"
#include "matrixrouter/protocol/protocol.h"
#include "matrixrouter/plugins/ir_json.h"
#include "matrixrouter/plugins/redact.h"
#include "matrixrouter/protocol/stream.h"
#include "matrixrouter/provider/config.h"
#include "matrixrouter/provider/store.h"
#include "matrixrouter/routing/capability_markers.h"
#include "matrixrouter/routing/router.h"
#include "matrixrouter/routing/upstream_errors.h"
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
  int64_t userCostMicros = 0;
};

// Each cache counter is clamped to 100M individually, but the sum could reach
// 200M (200M cache-read + cache-write billed tokens). Cap the combined cache
// total to the same single-counter ceiling so the provider-reported usage
// cannot exceed one counter's limit across both cache fields.
constexpr int64_t kCombinedCacheCounterMax = 100000000LL;

void capCombinedCachePair(int64_t& cacheRead, int64_t& cacheWrite) {
  int64_t totalCache = cacheRead + cacheWrite;
  if (totalCache <= kCombinedCacheCounterMax) return;
  int64_t excess = totalCache - kCombinedCacheCounterMax;
  int64_t fromWrite = std::min<int64_t>(cacheWrite, excess);
  cacheWrite -= fromWrite;
  excess -= fromWrite;
  if (excess > 0) cacheRead = std::max<int64_t>(0, cacheRead - excess);
}

void capCombinedCacheTokens(UsageTokens& tokens) {
  capCombinedCachePair(tokens.cacheReadTokens, tokens.cacheWriteTokens);
}

MergedUsage computeMergedUsage(const Usage& provider, int64_t estPrompt, int64_t estCompletion,
                               const PriceVersion& price) {
  MergedUsage m;
  m.usage = provider;
  // Backfill estimates per side: when a provider did not report a counter, or
  // reported that side as zero while the gateway estimate for it is positive
  // (a plugin provider must not be able to make input or output free by
  // reporting 0 on one side; `0/1` or `1/0` are backfilled independently).
  m.usage = backfillUsageForBilling(provider, estPrompt, estCompletion);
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
    if (provider.raw.isObject() && !provider.raw.empty()) pu["raw"] = provider.raw;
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
  capCombinedCacheTokens(m.tokens);
  m.userCost = computeUserCost(m.tokens, price);
  m.userCostMicros = m.userCost.totalMicros;
  return m;
}

int64_t estimateOutputItemsTokens(const std::vector<IRItem>& items) {
  int64_t total = 0;
  for (const auto& item : items) {
    switch (item.type) {
      case IRItemType::Message:
        for (const auto& p : item.parts) {
          if (p.type == "text" || p.type == "refusal") {
            total += estimateTokensForText(p.text);
          } else if (p.type == "image") {
            total += 256;
          } else if (p.type == "audio" || p.type == "file") {
            total += estimateTokensForText(p.data.empty() ? p.url : p.data);
          }
        }
        break;
      case IRItemType::Reasoning:
        total += estimateTokensForText(item.text);
        for (const auto& s : item.summary) total += estimateTokensForText(s);
        break;
      case IRItemType::FunctionCall:
        total += estimateTokensForText(item.name) + estimateTokensForText(item.arguments) + 8;
        break;
      case IRItemType::FunctionCallOutput:
        total += estimateTokensForText(item.output) + 4;
        break;
      default:
        total += estimateTokensForText(dumpJson(item.raw));
        break;
    }
  }
  return total;
}

std::vector<IREvent> irResponseToEvents(const IRResponse& resp) {
  std::vector<IREvent> events;
  IREvent start;
  start.type = IREventType::ResponseStarted;
  start.responseId = resp.id;
  start.model = resp.model;
  start.usage = resp.usage;
  start.usage.completionTokens = 0;
  events.push_back(start);

  for (const auto& item : resp.output) {
    IRItem started = item;
    std::string itemId = item.id;
    if (itemId.empty()) {
      if (item.type == IRItemType::Message) itemId = "msg_" + newId().substr(0, 12);
      else if (item.type == IRItemType::Reasoning) itemId = "rs_" + newId().substr(0, 12);
      else if (item.type == IRItemType::FunctionCall) itemId = "fc_" + newId().substr(0, 12);
      else itemId = "item_" + newId().substr(0, 12);
      started.id = itemId;
    }
    if (started.type == IRItemType::Message) started.parts.clear();
    else if (started.type == IRItemType::Reasoning) {
      started.text.clear();
      started.summary.clear();
    } else if (started.type == IRItemType::FunctionCall) {
      started.arguments.clear();
    }

    IREvent s;
    s.type = IREventType::ItemStarted;
    s.itemId = itemId;
    s.item = started;
    events.push_back(s);

    if (item.type == IRItemType::Message) {
      for (const auto& p : item.parts) {
        if (p.type == "text" || p.type == "refusal") {
          IREvent d;
          d.type = IREventType::TextDelta;
          d.itemId = itemId;
          d.delta = p.type == "refusal" ? (p.text.empty() ? p.data : p.text) : p.text;
          events.push_back(std::move(d));
        }
      }
    } else if (item.type == IRItemType::Reasoning) {
      std::string text = item.text;
      if (text.empty()) {
        for (size_t i = 0; i < item.summary.size(); ++i) {
          if (i) text += "\n";
          text += item.summary[i];
        }
      }
      if (!text.empty()) {
        IREvent d;
        d.type = IREventType::ReasoningDelta;
        d.itemId = itemId;
        d.delta = text;
        events.push_back(std::move(d));
      }
    } else if (item.type == IRItemType::FunctionCall) {
      if (!item.arguments.empty()) {
        IREvent d;
        d.type = IREventType::FunctionCallArgsDelta;
        d.itemId = itemId;
        d.delta = item.arguments;
        events.push_back(std::move(d));
      }
    }

    IREvent done;
    done.type = IREventType::ItemCompleted;
    done.itemId = itemId;
    done.item = item;
    if (done.item.id.empty()) done.item.id = itemId;
    events.push_back(std::move(done));
  }

  IREvent fin;
  fin.type = IREventType::ResponseCompleted;
  fin.responseId = resp.id;
  fin.model = resp.model;
  fin.stopReason = resp.finishReason;
  fin.usage = resp.usage;
  events.push_back(std::move(fin));
  return events;
}

std::string headerValue(const std::map<std::string, std::string>& headers,
                        const std::string& lower) {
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

bool requestPassthroughEnabled(const Candidate& cand, const char* field) {
  Json::Value cfg;
  if (!tryParseJson(cand.tpl.configJson, cfg) || !cfg.isObject() ||
      !cfg["request_passthrough"].isObject()) {
    return true;
  }
  const auto& value = cfg["request_passthrough"][field];
  return !value.isBool() || value.asBool();
}

bool isClientHeaderSafeToForward(const std::string& name) {
  const std::string lower = toLower(name);
  if (lower == "host" || lower == "connection" || lower == "content-length" ||
      lower == "transfer-encoding" || lower == "authorization" || lower == "x-api-key" ||
      lower == "cookie" || lower == "proxy-authorization" || lower == "content-type" ||
      lower == "accept" || startsWith(lower, "x-matrixrouter-")) {
    return false;
  }
  return true;
}
bool isValidHeaderField(const std::string& s, bool name) {
  for (unsigned char c : s) {
    if (c == '\r' || c == '\n' || c == '\0') return false;
    if (name && (c <= 0x20 || c >= 0x7f || c == ':' || c == '(' || c == ')' || c == ',' ||
                 c == '/' || c == ';' || c == '<' || c == '=' || c == '>' || c == '?' ||
                 c == '@' || c == '[' || c == '\\' || c == ']' || c == '{' || c == '}' ||
                 c == '"')) {
      return false;
    }
  }
  return true;
}

bool isCredentialHeader(const std::string& name) {
  return isCredentialHeaderName(toLower(name));
}

// Redacts credential-looking query parameter values from a URL before the URL
// is exposed to plugins.
std::string redactUrlCredentials(const std::string& url) {
  return redactUrlForPlugin(url);
}

bool isAllowedHeaderModification(const std::string& lname) {
  return !isForbiddenHeaderModification(lname);
}

void applyPluginHeaders(std::map<std::string, std::string>& headers,
                        const std::vector<PluginHeaderOp>& ops) {
  for (const auto& op : ops) {
    if (op.name.empty() || !isValidHeaderField(op.name, true) ||
        !isValidHeaderField(op.value, false)) {
      continue;
    }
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

std::string activeBaseUrl(const Candidate& cand, size_t baseIndex = 0) {
  if (!cand.baseUrls.empty()) {
    size_t idx = std::min(baseIndex, cand.baseUrls.size() - 1);
    return trim(cand.baseUrls[idx]);
  }
  if (!trim(cand.tpl.baseUrl).empty()) return trim(cand.tpl.baseUrl);
  return trim(cand.account.endpoint);
}

std::string buildUpstreamUrl(const Candidate& cand) {
  std::string base =
      activeBaseUrl(cand, cand.baseUrls.empty() ? 0 : std::min(cand.baseUrlIndex,
                                                               cand.baseUrls.size() - 1));
  while (!base.empty() && base.back() == '/') base.pop_back();
  std::string path = endpointPath(cand.protocol);
  std::string url = base;
  if (!endsWith(base, path)) url = base + path;
  return url;
}

std::string joinEndpointUrl(const std::string& baseIn, const std::string& pathIn) {
  std::string base = trim(baseIn);
  std::string path = trim(pathIn);
  while (!base.empty() && base.back() == '/') base.pop_back();
  if (path.empty()) return base;
  if (path[0] != '/') path = "/" + path;
  if (endsWith(base, path)) return base;
  if (endsWith(base, "/v1") && startsWith(path, "/v1/")) return base + path.substr(3);
  return base + path;
}

bool resolveProviderSelector(SqliteDb& db, const std::string& selectorRaw,
                             std::string& accountId, std::string& templateId) {
  accountId.clear();
  templateId.clear();
  std::string selector = trim(selectorRaw);
  if (selector.empty()) return true;
  if (startsWith(selector, "account:")) {
    accountId = trim(selector.substr(8));
    return !accountId.empty();
  }
  if (startsWith(selector, "template:")) {
    templateId = trim(selector.substr(9));
    return !templateId.empty();
  }
  ProviderStore store(db);
  for (const auto& account : store.listAccounts()) {
    if (account.id == selector || account.name == selector) {
      accountId = account.id;
      return true;
    }
  }
  for (const auto& t : store.listTemplates()) {
    if (t.id == selector || t.name == selector) {
      templateId = t.id;
      return true;
    }
  }
  return false;
}

constexpr const char* kSessionHeaders[] = {"session-id", "session_id", "x-session-id"};
constexpr const char* kThreadHeaders[] = {
    "thread-id", "thread_id", "x-thread-id", "conversation-id", "conversation_id", "x-conversation-id"};

RotationContext rotationContext(const GatewayRequest& req, const IRRequest& input,
                                const std::string& gatewayId) {
  if (req.skipSession) return req.summaryRotation;
  RotationContext ctx;
  for (auto name : kSessionHeaders) {
    ctx.clientId = trim(headerValue(req.headers, name));
    if (!ctx.clientId.empty()) break;
  }
  if (ctx.clientId.empty()) ctx.clientId = trim(jsonString(input.raw, "session_id"));
  if (ctx.clientId.empty()) ctx.clientId = trim(jsonString(input.metadata, "session_id"));
  if (ctx.clientId.empty()) {
    for (auto name : kThreadHeaders) {
      ctx.clientId = trim(headerValue(req.headers, name));
      if (!ctx.clientId.empty()) break;
    }
  }
  if (ctx.clientId.empty()) ctx.clientId = trim(jsonString(input.raw, "conversation_id"));
  if (ctx.clientId.empty()) ctx.clientId = trim(jsonString(input.raw, "prompt_cache_key"));
  if (ctx.clientId.empty()) ctx.clientId = gatewayId;
  // Use the persisted gateway identity for later explicit continuations.
  ctx.identity = ctx.clientId;
  if (!gatewayId.empty() && (ctx.clientId == gatewayId ||
      headerValue(req.headers, "session-id") == ctx.clientId ||
      headerValue(req.headers, "x-session-id") == ctx.clientId)) {
    ctx.identity = gatewayId;
  }
  return ctx;
}

// Serialize calls only within a single rotation budget. No SQLite lock is
// held across network I/O. Failed attempts release the slot without publishing.
class UpstreamSessionCall {
 public:
  bool begin(SqliteDb& db, const std::string& user, const RotationContext& ctx,
             int64_t deadline, const std::function<bool()>& alive = {}) {
    if (!ctx.limit || ctx.identity.empty()) return true;
    Json::Value scope(Json::arrayValue);
    for (const auto& part : {user, ctx.accountId, ctx.model, ctx.identity}) scope.append(part);
    scope_ = sha256Hex(dumpJson(scope));
    {
      static std::mutex guard;
      static std::map<std::string, std::weak_ptr<std::timed_mutex>> active;
      std::lock_guard lock(guard);
      std::erase_if(active, [](const auto& entry) { return entry.second.expired(); });
      auto& weak = active[scope_];
      mutex_ = weak.lock();
      if (!mutex_) {
        mutex_ = std::make_shared<std::timed_mutex>();
        weak = mutex_;
      }
    }
    lock_ = std::unique_lock(*mutex_, std::defer_lock);
    while (!lock_.try_lock_for(std::chrono::milliseconds(25))) {
      if (nowMs() >= deadline || (alive && !alive())) return false;
    }
    if (nowMs() >= deadline || (alive && !alive())) return false;
    auto row = db.queryOne("SELECT upstream_id, requests FROM upstream_sessions "
                           "WHERE scope=? AND expires_at>?",
                           {SqlValue::text(scope_), SqlValue::text(nowIso())});
    if (row) {
      count_ = static_cast<int>(rowInt(*row, "requests"));
      mapped_ = rowText(*row, "upstream_id");
    }
    if (count_ >= ctx.limit) {
      count_ = 0;
      mapped_ = newId();
    }
    id_ = mapped_.empty() ? ctx.clientId : mapped_;
    return true;
  }

  bool remapped() const { return !mapped_.empty(); }

  void apply(std::map<std::string, std::string>& headers, Json::Value& body) const {
    if (id_.empty()) return;
    setHeaderCaseInsensitive(headers, "session-id", id_);
    setHeaderCaseInsensitive(headers, "session_id", id_);
    if (mapped_.empty()) return;
    removeHeaderCaseInsensitive(headers, "x-codex-turn-state");
    for (auto& [name, value] : headers) {
      auto lower = toLower(name);
      for (auto alias : kSessionHeaders) if (lower == alias) value = id_;
      for (auto alias : kThreadHeaders) if (lower == alias) value = id_;
    }
    if (!body.isObject()) return;
    for (auto field : {"session_id", "conversation_id", "prompt_cache_key"}) {
      if (!jsonString(body, field).empty()) body[field] = id_;
    }
    if (body.isMember("metadata") && body["metadata"].isObject() &&
        !jsonString(body["metadata"], "session_id").empty())
      body["metadata"]["session_id"] = id_;
  }

  void success(SqliteDb& db, int ttlHours) {
    if (!lock_.owns_lock()) return;
    try {
      db.execute("INSERT OR REPLACE INTO upstream_sessions(scope, upstream_id, requests, expires_at) "
                 "VALUES(?,?,?,?)",
                 {SqlValue::text(scope_), SqlValue::text(mapped_), SqlValue::integer(count_ + 1),
                  SqlValue::text(isoAfterHours(ttlHours))});
    } catch (const SqliteError&) {
      // A completed inference must still settle if recording the mapping fails.
      logWarn("Unable to persist upstream session count");
    }
    lock_.unlock();
  }

 private:
  std::shared_ptr<std::timed_mutex> mutex_;
  std::unique_lock<std::timed_mutex> lock_;
  std::string scope_;
  std::string mapped_;
  std::string id_;
  int count_ = 0;
};

struct UpstreamJsonResult {
  bool transportOk = false;
  int status = 0;
  Json::Value body;
  std::string errorBody;
};

UpstreamJsonResult requestJsonUpstream(const Config& cfg, const Candidate& cand,
                                       const std::string& secret, const std::string& url,
                                       Json::Value body, int timeoutMs,
                                       const UpstreamSessionCall* session = nullptr) {
  UpstreamJsonResult result;
  TransportOptions opts;
  int timeout = std::max(100, timeoutMs);
  opts.connectTimeoutMs = std::min(cfg.gateway.connect_timeout_ms, timeout);
  opts.idleTimeoutMs = timeout;
  opts.maxChunkBytes = static_cast<int>(cfg.gateway.max_upstream_chunk_bytes);
  opts.caBundlePath = cfg.ca_bundle_path.value_or("");
  opts.insecureSkipTlsVerify = cfg.insecure_skip_tls_verify;

  std::map<std::string, std::string> headers;
  headers["Content-Type"] = "application/json";
  headers["Accept"] = "application/json";
  const std::string authStyle = cand.authStyle.empty() ? cand.tpl.authStyle : cand.authStyle;
  if (authStyle == "x-api-key") {
    headers["x-api-key"] = secret;
  } else {
    headers["Authorization"] = "Bearer " + secret;
  }
  {
    Json::Value hdrs;
    if (tryParseJson(cand.tpl.nonsecretHeadersJson, hdrs) && hdrs.isObject()) {
      for (const auto& name : hdrs.getMemberNames()) {
        if (!hdrs[name].isString()) continue;
        std::string ln = toLower(name);
        if (ln == "host" || ln == "connection" || ln == "content-length" ||
            ln == "transfer-encoding" || ln == "authorization" || ln == "x-api-key" ||
            ln == "cookie" || ln == "proxy-authorization") {
          continue;
        }
        setHeaderCaseInsensitive(headers, name, hdrs[name].asString());
      }
    }
  }

  if (session) session->apply(headers, body);
  UpstreamConnection conn(opts);
  UpstreamRequest ureq;
  ureq.method = body.isNull() ? "GET" : "POST";
  ureq.url = url;
  ureq.headers = headers;
  if (!body.isNull()) ureq.body = dumpJson(body);
  std::string ec, em;
  bool sentBody = false;
  int64_t deadline = steadyNowMs() + timeout;
  if (!conn.openHttp(ureq, ec, em, sentBody, timeout, deadline)) return result;
  result.transportOk = true;
  result.status = conn.statusCode();
  if (body.isNull()) {
    timeout = static_cast<int>(deadline - steadyNowMs());
    if (timeout <= 0 || result.status != 200) return result;
  }
  std::string rerr;
  if (result.status < 200 || result.status >= 300) {
    conn.readAll(result.errorBody, 8192, timeout, rerr);
    return result;
  }
  std::string responseBody;
  ReadResult rr =
      conn.readAll(responseBody, cfg.gateway.max_upstream_response_bytes, timeout, rerr);
  if (rr != ReadResult::Eof) {
    result.transportOk = false;
    return result;
  }
  if (!tryParseJson(responseBody, result.body)) {
    result.body = Json::Value(Json::objectValue);
  }
  return result;
}

ModelDiscovery modelDiscovery(const Config& cfg, const MasterKey& masterKey,
                              int64_t deadline = 0, std::function<bool()> alive = {}) {
  if (!deadline) deadline = nowMs() + cfg.gateway.request_timeout_ms;
  return [&cfg, &masterKey, deadline, alive](const EffectiveProviderConfig& eff, const ProviderKey& key) {
    constexpr int kDiscoveryTimeoutMs = 5000;
    constexpr int kFailureTtlMs = 15000;
    constexpr int kSuccessTtlMs = 300000;
    auto& cache = *eff.discovery;
    {
      std::unique_lock lock(cache.mutex);
      while (cache.discovering) {
        if ((alive && !alive()) || deadline - nowMs() < 100) return std::vector<ModelEntry>{};
        cache.cv.wait_for(lock, std::chrono::milliseconds(50));
        if (cache.expiresAt > steadyNowMs()) return cache.models;
      }
      if (cache.expiresAt > steadyNowMs()) return cache.models;
      if ((alive && !alive()) || deadline - nowMs() < 100) return std::vector<ModelEntry>{};
      cache.discovering = true;
      cache.models.clear();
    }

    std::vector<ModelEntry> discovered;
    bool success = false;
    try {
      Candidate candidate;
      candidate.tpl = eff.materializedTemplate;
      candidate.authStyle = eff.authStyle;
      std::string secret;
      try {
        secret = masterKey.decrypt(key.keyCiphertext);
      } catch (const CryptoError&) {
        secret.clear();
      }
      if (!secret.empty()) {
        for (const auto& base : eff.baseUrls) {
          auto remaining = std::min<int64_t>(kDiscoveryTimeoutMs, deadline - nowMs());
          if (remaining < 100 || (alive && !alive())) break;
          auto result = requestJsonUpstream(cfg, candidate, secret,
                                            joinEndpointUrl(base, "/models"), Json::Value(),
                                            static_cast<int>(remaining));
          if (!result.transportOk || result.status != 200 || !result.body.isObject() ||
              !result.body["data"].isArray()) continue;
          std::set<std::string> seen;
          for (const auto& item : result.body["data"]) {
            if (!item.isObject() || !item["id"].isString()) continue;
            auto name = trim(item["id"].asString());
            if (!name.empty() && seen.insert(name).second) discovered.push_back({name, ""});
          }
          success = true;
          break;
        }
      }
    } catch (const std::exception& e) {
      logWarn("model discovery failed: " + sanitizeForLog(e.what(), 300));
    } catch (...) {
      logWarn("model discovery failed: unknown exception");
    }

    std::vector<ModelEntry> result;
    {
      std::lock_guard lock(cache.mutex);
      cache.models = std::move(discovered);
      cache.expiresAt = steadyNowMs() + (success ? kSuccessTtlMs : kFailureTtlMs);
      cache.discovering = false;
      result = cache.models;
    }
    cache.cv.notify_all();
    return result;
  };
}

Json::Value buildResponsesCompactionBody(const IRRequest& requestTemplate,
                                         const std::vector<IRItem>& segment,
                                         const std::string& upstreamModel, bool withTrigger) {
  IRRequest sub = requestTemplate;
  sub.input = segment;
  sub.previousResponseId.reset();
  sub.stream = false;
  Json::Value encoded = encodeRequest(Protocol::OpenAIResponses, sub, upstreamModel, false);
  Json::Value body(Json::objectValue);
  body["model"] = upstreamModel;
  Json::Value input = encoded.isMember("input") && encoded["input"].isArray()
                          ? encoded["input"]
                          : Json::Value(Json::arrayValue);
  if (withTrigger) {
    Json::Value trigger(Json::objectValue);
    trigger["type"] = "compaction_trigger";
    input.append(trigger);
  }
  body["input"] = input;
  for (const char* key : {"instructions", "tools", "tool_choice", "parallel_tool_calls",
                          "reasoning"}) {
    if (encoded.isMember(key)) body[key] = encoded[key];
  }
  return body;
}

std::optional<IRItem> parseCompactionResponseOutput(const Json::Value& body,
                                                    bool requireCompactionItem) {
  if (!body.isObject() || !body["output"].isArray()) return std::nullopt;
  std::vector<IRItem> items;
  for (const auto& rawItem : body["output"]) {
    if (!rawItem.isObject()) continue;
    try {
      items.push_back(parseResponsesItemJson(rawItem));
    } catch (...) {
    }
  }
  if (items.empty()) return std::nullopt;
  for (const auto& item : items) {
    if (item.type == IRItemType::Compaction) return item;
  }
  if (requireCompactionItem) return std::nullopt;
  if (items.size() == 1) return items.front();
  std::string combined;
  for (const auto& item : items) {
    if (item.type != IRItemType::Message) continue;
    for (const auto& p : item.parts) {
      if (p.type != "text" && p.type != "refusal") continue;
      if (!combined.empty()) combined += "\n";
      combined += p.text.empty() ? p.data : p.text;
    }
  }
  if (!combined.empty()) return makeCompactedTextItem(combined);
  return items.front();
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

std::string categoryForUpstreamError(const UpstreamErrorInfo& info) {
  switch (info.errorClass) {
    case UpstreamErrorClass::Retryable:
    case UpstreamErrorClass::Auth:
      return categoryForHttpStatus(info.httpStatus);
    case UpstreamErrorClass::ProtocolUnavailable:
      return info.httpStatus == 404 ? "model_unavailable" : "protocol_unavailable";
    case UpstreamErrorClass::CapabilityRejection:
      return "capability_rejection";
    case UpstreamErrorClass::ClientInvalid:
      return "invalid_request";
    case UpstreamErrorClass::AmbiguousInvalid:
      return "ambiguous_invalid";
  }
  return "upstream_error";
}

std::string keyLogLabel(const ProviderKey& key) {
  if (!key.keyPrefix.empty()) return sanitizeForLog(key.keyPrefix, 32);
  return key.id.empty() ? std::string("unknown") : key.id.substr(0, 8);
}

std::string candidateFingerprint(const Candidate& c) {
  std::string auth = c.authStyle.empty() ? c.tpl.authStyle : c.authStyle;
  return capabilityFingerprint(c.baseUrls, c.protocolChoices, c.key.keyCiphertext, auth);
}

std::string markerLogFields(const Candidate& c) {
  return "provider=" + c.account.id + " key=" + keyLogLabel(c.key) +
         " model=" + sanitizeForLog(c.upstreamModel, 80) +
         " protocol=" + sanitizeForLog(c.protocolId, 40);
}

std::string sessionTitle(const IRRequest& req) {
  for (const auto& item : req.input) {
    if (item.type != IRItemType::Message || item.role != "user") continue;
    for (const auto& p : item.parts) {
      if (p.type == "text" && !p.text.empty()) {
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
  md["currency"] = "USD";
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
  rates["effective_crons"] = [&]() {
    Json::Value arr(Json::arrayValue);
    for (const auto& c : price.effectiveCrons) arr.append(c);
    return arr;
  }();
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
  return md;
}

} // namespace

Usage backfillUsageForBilling(const Usage& provider, int64_t estPrompt,
                              int64_t estCompletion) {
  Usage out = provider;
  int64_t ep = std::max<int64_t>(0, estPrompt);
  int64_t ec = std::max<int64_t>(0, estCompletion);
  if (!out.hasPrompt || (out.hasPrompt && out.promptTokens == 0 && ep > 0)) {
    out.promptTokens = ep;
    if (!out.hasPrompt) out.hasPrompt = false; // remain "not reported" semantics
  }
  if (!out.hasCompletion || (out.hasCompletion && out.completionTokens == 0 && ec > 0)) {
    out.completionTokens = ec;
  }
  // Combined cache fields share the single-counter ceiling: the billed cache
  // total is at most 100M across cache-read + cache-write.
  capCombinedCachePair(out.cacheReadTokens, out.cacheWriteTokens);
  return out;
}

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
  return listVisibleProviderModels(db_, cfg_, modelDiscovery(cfg_, masterKey_));
}

std::vector<std::string> GatewayExecutor::listRoutingTargets() {
  return listVisibleProviderModels(db_, cfg_, modelDiscovery(cfg_, masterKey_), true, true);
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
  CompactionCacheStore cacheStore(db_);
  cacheStore.cleanupExpired(nowIso());
  CapabilityMarkerStore markerStore(db_);
  markerStore.cleanupExpired(nowIso());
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
  {
    std::lock_guard<std::mutex> lock(responseStateMutex_);
    const int64_t cutoff = nowMs() - 24LL * 3600LL * 1000LL;
    for (auto it = responseStates_.begin(); it != responseStates_.end();) {
      if (it->second.createdAtMs < cutoff) it = responseStates_.erase(it);
      else ++it;
    }
  }
}

void GatewayExecutor::dropConnectionResponses(const std::string& connectionId) {
  if (connectionId.empty()) return;
  std::lock_guard<std::mutex> lock(responseStateMutex_);
  for (auto it = responseStates_.begin(); it != responseStates_.end();) {
    if (!it->second.store && it->second.connectionId == connectionId) {
      it = responseStates_.erase(it);
    } else {
      ++it;
    }
  }
}

std::optional<GatewayExecutor::StoredResponseState> GatewayExecutor::findStoredResponse(
    const std::string& id, const std::string& connectionId) {
  std::lock_guard<std::mutex> lock(responseStateMutex_);
  auto it = responseStates_.find(id);
  if (it == responseStates_.end()) return std::nullopt;
  if (nowMs() - it->second.createdAtMs > 24LL * 3600LL * 1000LL) {
    responseStates_.erase(it);
    return std::nullopt;
  }
  if (!it->second.store && it->second.connectionId != connectionId) return std::nullopt;
  return it->second;
}

void GatewayExecutor::storeResponseState(const std::string& id, StoredResponseState state) {
  std::lock_guard<std::mutex> lock(responseStateMutex_);
  if (responseStates_.size() >= 4096) {
    int64_t oldestMs = std::numeric_limits<int64_t>::max();
    std::string oldestKey;
    for (const auto& kv : responseStates_) {
      if (kv.second.createdAtMs < oldestMs) {
        oldestMs = kv.second.createdAtMs;
        oldestKey = kv.first;
      }
    }
    if (!oldestKey.empty()) responseStates_.erase(oldestKey);
  }
  responseStates_[id] = std::move(state);
}

CompactionOperators GatewayExecutor::buildCompactionOperators(
    const CompactionConfig& ccfg, const std::string& userId, const std::string& credentialId,
    const IRRequest& requestTemplate, const std::optional<Candidate>& primary,
    const RotationContext& rotation) {
  CompactionOperators ops;

  // Level a: Responses-native compaction trigger. Available for Responses
  // upstreams; config/learned markers decide whether it is attempted.
  if (primary && primary->protocol == Protocol::OpenAIResponses) {
    Candidate pc = *primary;
    ops.nativeTrigger = [this, pc, requestTemplate, ccfg, rotation, userId](
                            const std::vector<IRItem>& segment)
        -> std::optional<IRItem> {
      try {
        const std::string fp = candidateFingerprint(pc);
        CapabilityMarkerStore markers(db_);
        const int ttl = cfg_.gateway.capability_marker_ttl_seconds;
        CapabilityMarkerCheck mc =
            markers.check(pc.account.id, pc.key.id, pc.upstreamModel, pc.protocolId,
                          "native_compaction", fp, nowIso(), ttl);
        bool probe = false;
        if (mc.state == CapabilityMarkerState::Active) {
          logInfo("capability_marker_hit feature=native_compaction " + markerLogFields(pc));
          logInfo("fallback_trigger feature=native_compaction action=compact_endpoint " +
                  markerLogFields(pc));
          return std::nullopt;
        }
        if (mc.state == CapabilityMarkerState::Probe) {
          probe = true;
          logInfo("capability_marker_probe_start feature=native_compaction " +
                  markerLogFields(pc));
        } else if (mc.configChanged) {
          logInfo("capability_marker_invalidated feature=native_compaction " +
                  markerLogFields(pc));
        }
        std::string secret = masterKey_.decrypt(pc.key.keyCiphertext);
        Json::Value body =
            buildResponsesCompactionBody(requestTemplate, segment, pc.upstreamModel, true);
        std::string url = buildUpstreamUrl(pc);
        UpstreamSessionCall call;
        if (!call.begin(db_, userId, rotation, nowMs() + ccfg.timeout_ms)) return std::nullopt;
        auto resp = requestJsonUpstream(cfg_, pc, secret, url, body, ccfg.timeout_ms, &call);
        if (resp.status >= 200 && resp.status < 300) call.success(db_, cfg_.session.ttl_hours);
        if (!resp.transportOk) {
          if (probe) {
            markers.mark(pc.account.id, pc.key.id, pc.upstreamModel, pc.protocolId,
                         "native_compaction", fp, ttl, "native compaction transport failure");
            logInfo("capability_marker_probe_failure feature=native_compaction " +
                    markerLogFields(pc));
          }
          return std::nullopt;
        }
        if (resp.status >= 200 && resp.status < 300) {
          auto parsed = parseCompactionResponseOutput(resp.body, true);
          if (parsed.has_value()) {
            if (probe) {
              markers.clear(pc.account.id, pc.key.id, pc.upstreamModel, pc.protocolId,
                           "native_compaction");
              logInfo("capability_marker_probe_success feature=native_compaction " +
                      markerLogFields(pc));
              logInfo("capability_marker_cleared feature=native_compaction " +
                      markerLogFields(pc));
            }
            return parsed;
          }
          if (probe) {
            markers.mark(pc.account.id, pc.key.id, pc.upstreamModel, pc.protocolId,
                         "native_compaction", fp, ttl, "native compaction response missing item");
            logInfo("capability_marker_probe_failure feature=native_compaction " +
                    markerLogFields(pc));
          }
          return std::nullopt;
        }
        UpstreamErrorInfo einfo = classifyUpstreamError(resp.status, resp.errorBody, secret);
        bool learnable = (resp.status == 400 || resp.status == 404 || resp.status == 405 ||
                          resp.status == 422) &&
                         einfo.errorClass != UpstreamErrorClass::Retryable &&
                         einfo.errorClass != UpstreamErrorClass::Auth &&
                         einfo.errorClass != UpstreamErrorClass::ClientInvalid;
        if (learnable) {
          markers.mark(pc.account.id, pc.key.id, pc.upstreamModel, pc.protocolId,
                       "native_compaction", fp, ttl, einfo.message);
          logInfo("upstream_error class=capability_rejection feature=native_compaction status=" +
                  std::to_string(resp.status) + " " + markerLogFields(pc));
          logInfo("capability_marker_marked feature=native_compaction " + markerLogFields(pc));
          logInfo("fallback_trigger feature=native_compaction action=compact_endpoint " +
                  markerLogFields(pc));
          if (probe) {
            logInfo("capability_marker_probe_failure feature=native_compaction " +
                    markerLogFields(pc));
          }
        } else if (probe) {
          markers.mark(pc.account.id, pc.key.id, pc.upstreamModel, pc.protocolId,
                       "native_compaction", fp, ttl, einfo.message);
          logInfo("capability_marker_probe_failure feature=native_compaction " +
                  markerLogFields(pc));
        }
        return std::nullopt;
      } catch (...) {
        return std::nullopt;
      }
    };
  }

  // Level b uses the selected Responses provider and its current key.
  ops.compactEndpoint = [this, ccfg, requestTemplate, target = primary, rotation, userId](
                            const std::vector<IRItem>& segment) -> std::optional<IRItem> {
    try {
      if (!target || target->protocol != Protocol::OpenAIResponses) return std::nullopt;
      std::string secret = masterKey_.decrypt(target->key.keyCiphertext);
      std::string base = activeBaseUrl(*target);
      std::string url = joinEndpointUrl(base, ccfg.compact_endpoint_path);
      Json::Value body =
          buildResponsesCompactionBody(requestTemplate, segment, target->upstreamModel, false);
      UpstreamSessionCall call;
      if (!call.begin(db_, userId, rotation, nowMs() + ccfg.timeout_ms)) return std::nullopt;
      auto resp = requestJsonUpstream(cfg_, *target, secret, url, body, ccfg.timeout_ms, &call);
      if (resp.status >= 200 && resp.status < 300) call.success(db_, cfg_.session.ttl_hours);
      if (!resp.transportOk || resp.status < 200 || resp.status >= 300) return std::nullopt;
      return parseCompactionResponseOutput(resp.body, false);
    } catch (...) {
      return std::nullopt;
    }
  };

  // Level c: summary model through the normal executor path (pricing, wallet
  // accounting, rate limit, retries). skipCompaction prevents recursion.
  ops.summary = [this, ccfg, userId, credentialId, rotation](
                    const std::vector<IRItem>& segment) -> std::optional<IRItem> {
    if (trim(ccfg.summary_model).empty()) return std::nullopt;
    std::string forceAccountId;
    std::string forceTemplateId;
    if (!trim(ccfg.summary_provider).empty()) {
      if (!resolveProviderSelector(db_, ccfg.summary_provider, forceAccountId,
                                   forceTemplateId)) {
        return std::nullopt;
      }
    }
    std::string transcript = renderItemsTranscript(segment);
    if (transcript.empty()) transcript = "(empty conversation segment)";
    std::string prompt = ccfg.summary_prompt.empty()
                             ? "Summarize the following conversation concisely:\n\n{conversation}"
                             : ccfg.summary_prompt;
    auto replaceAll = [](std::string& s, const std::string& from, const std::string& to) {
      size_t pos = 0;
      while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
      }
    };
    bool hadPlaceholder = prompt.find("{conversation}") != std::string::npos ||
                          prompt.find("{{conversation}}") != std::string::npos ||
                          prompt.find("{transcript}") != std::string::npos;
    replaceAll(prompt, "{{conversation}}", transcript);
    replaceAll(prompt, "{conversation}", transcript);
    replaceAll(prompt, "{transcript}", transcript);
    if (!hadPlaceholder) prompt += "\n\n" + transcript;

    Json::Value msg(Json::objectValue);
    msg["role"] = "user";
    msg["content"] = prompt;
    Json::Value messages(Json::arrayValue);
    messages.append(msg);
    Json::Value body(Json::objectValue);
    body["model"] = ccfg.summary_model;
    body["stream"] = false;
    body["messages"] = messages;

    GatewayRequest summaryReq;
    summaryReq.protocol = Protocol::OpenAIChat;
    summaryReq.body = dumpJson(body);
    summaryReq.authUserId = userId;
    summaryReq.authCredentialId = credentialId;
    summaryReq.skipCompaction = true;
    summaryReq.skipSession = true;
    summaryReq.skipConcurrency = true;
    summaryReq.timeoutMs = ccfg.timeout_ms;
    summaryReq.summaryRotation = rotation;
    summaryReq.forceAccountId = forceAccountId;
    summaryReq.forceTemplateId = forceTemplateId;

    bool got = false;
    HttpResult captured;
    StartStreamFn unusedStream = [](int, const std::map<std::string, std::string>&)
        -> std::shared_ptr<StreamSink> { return nullptr; };
    FinishHttpFn capture = [&got, &captured](HttpResult&& result) {
      captured = std::move(result);
      got = true;
    };
    execute(summaryReq, unusedStream, capture);
    if (!got || captured.status != 200) return std::nullopt;
    Json::Value parsed;
    if (!tryParseJson(captured.body, parsed) || !parsed.isObject()) return std::nullopt;
    std::string content;
    if (parsed["choices"].isArray() && parsed["choices"][0].isObject()) {
      const auto& m = parsed["choices"][0]["message"];
      if (m.isObject()) {
        if (m["content"].isString()) {
          content = m["content"].asString();
        } else if (m["content"].isArray()) {
          for (const auto& p : m["content"]) {
            if (p.isObject() && p["text"].isString()) content += p["text"].asString();
          }
        }
      }
    }
    if (content.empty() && parsed["output_text"].isString()) {
      content = parsed["output_text"].asString();
    }
    content = trim(content);
    if (content.empty()) return std::nullopt;
    return makeCompactedTextItem(content);
  };

  return ops;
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
                           const std::map<std::string, std::string>& extra = {},
                           const std::string& type = "") {
    HttpResult r;
    r.status = status;
    r.contentType = "application/json";
    r.body = protocolErrorBody(protoName, status, message, code, type);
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

  // 2. Parse & validate request against the client protocol into IR.
  IRRequest nreq;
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

  // Resolve Responses previous_response_id by expanding stored conversation
  // items into the IR input. IR itself always carries full context.
  std::vector<IRItem> conversationInput = nreq.input;
  if (nreq.previousResponseId) {
    auto prev = findStoredResponse(*nreq.previousResponseId, req.wsConnectionId);
    if (!prev) {
      sendHttpError(400, "previous_response_not_found",
                    "Previous response not found: " + *nreq.previousResponseId);
      return;
    }
    std::vector<IRItem> combined = prev->items;
    combined.insert(combined.end(), nreq.input.begin(), nreq.input.end());
    nreq.input = std::move(combined);
    conversationInput = nreq.input;
    nreq.previousResponseId.reset();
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
  // Every request is recorded in a session: stateful requests use the
  // X-MatrixRouter-Session-Id header, stateless requests derive a stable id
  // from client headers or user+model+first item (user id is mixed in).
  const bool sessionsEnabled = cfg_.session.enabled && !req.skipSession;
  SessionStore sessionStore(db_);
  std::string sessionId = headerValue(req.headers, "x-matrixrouter-session-id");
  const bool statefulSession = !sessionId.empty();
  std::vector<IRItem> storedItems;
  if (sessionsEnabled) {
    std::string nowCheck = nowIso();
    if (statefulSession) {
      auto sess = sessionStore.getSessionForUser(sessionId, auth.userId);
      if (!sess || sess->expiresAt <= nowCheck) {
        sendHttpError(404, "session_not_found", "Session not found or expired");
        return;
      }
      storedItems = sessionStore.activeItems(sessionId);
    } else {
      sessionId = deriveStatelessSessionId(auth.userId, nreq.model, nreq.input, req.headers,
                                           nullptr);
    }
  } else {
    sessionId.clear();
  }
  if (sessionsEnabled && !sessionId.empty()) {
    baseHeaders["X-MatrixRouter-Session-Id"] = sessionId;
  }

  // Warmup (Responses WebSocket generate=false): no model output, no upstream
  // call and no charge; only the response id is returned for chaining.
  if (!nreq.generate) {
    const bool clientStreaming = nreq.stream || req.wsFrames;
    IRResponse emptyResp;
    emptyResp.id = "resp_" + requestId;
    emptyResp.model = nreq.model;
    emptyResp.finishReason = "end_turn";
    emptyResp.status = "completed";
    if (sessionsEnabled && sessionId.empty()) sessionId = newId();
    if (sessionsEnabled && !sessionId.empty()) {
      baseHeaders["X-MatrixRouter-Session-Id"] = sessionId;
    }
    {
      Transaction txn(db_);
      RequestStore requestStore(db_);
      RequestRecord rr;
      rr.id = requestId;
      rr.userId = auth.userId;
      rr.credentialId = auth.credentialId;
      rr.sessionId = sessionId;
      rr.model = nreq.model;
      rr.protocol = protoName;
      rr.status = "succeeded";
      rr.isStream = clientStreaming;
      rr.traceId = traceId;
      rr.priceVersionId = "";
      rr.createdAt = nowIso();
      rr.startedAt = rr.createdAt;
      requestStore.createRequestInTx(rr);
      txn.commit();
    }
    if (req.protocol == Protocol::OpenAIResponses) {
      StoredResponseState st;
      st.items = conversationInput;
      st.store = nreq.store;
      st.connectionId = req.wsConnectionId;
      st.createdAtMs = nowMs();
      storeResponseState(emptyResp.id, std::move(st));
    }
    if (nreq.stream || req.wsFrames) {
      std::shared_ptr<StreamSink> sink;
      try {
        sink = startStream(200, baseHeaders);
      } catch (...) {
        sink = nullptr;
      }
      if (!sink) return;
      StreamEncoder encoder(req.protocol, nreq.model, requestId, req.wsStreamId,
                            nreq.streamIncludeUsage);
      auto evs = irResponseToEvents(emptyResp);
      for (const auto& ev : evs) {
        for (const auto& o : encoder.encode(ev)) {
          const std::string& data = req.wsFrames ? o.wsFrame : o.sse;
          if (!data.empty() && !sink->push(data)) break;
        }
      }
      sink->finish();
      return;
    }
    Json::Value clientResp = encodeResponse(req.protocol, emptyResp, nreq.model, requestId);
    HttpResult hr;
    hr.status = 200;
    hr.contentType = "application/json";
    hr.body = dumpJson(clientResp);
    hr.headers = baseHeaders;
    finish(std::move(hr));
    return;
  }

  // 4. Price version bound for the lifetime of this request.
  AccountingStore accounting(db_);
  std::string now = nowIso();
  auto priceOpt = accounting.findActivePrice(nreq.model, now);
  if (!priceOpt) {
    sendHttpError(400, "price_not_configured",
                  "No active price version configured for model " + nreq.model);
    return;
  }
  PriceVersion price = *priceOpt;

  IRRequest estimateReq = nreq;
  if (!storedItems.empty()) {
    std::vector<IRItem> estimateItems = storedItems;
    estimateItems.insert(estimateItems.end(), nreq.input.begin(), nreq.input.end());
    estimateReq.input = std::move(estimateItems);
  }
  int64_t promptEst = estimatePromptTokens(estimateReq);
  int64_t maxOutEst =
      nreq.maxOutputTokens.value_or(std::max<int64_t>(cfg_.gateway.default_output_tokens, 4096));
  int64_t reserveMicros =
      estimateReserveMicros(price, promptEst, maxOutEst, cfg_.gateway.reserve_floor_micros);

  // 5. Concurrency slot. Internal summary calls run while the outer request
  // already holds a user slot, so they skip slot admission to avoid deadlock.
  int maxUserConcurrent = cfg_.gateway.max_concurrent_per_user;
  if (auto q = providerStore.getQuotaPolicyForUser(auth.userId)) {
    maxUserConcurrent = q->maxConcurrent;
  }
  bool slotHeld = false;
  if (!req.skipConcurrency) {
    if (!acquireSlot(auth.userId, maxUserConcurrent)) {
      sendHttpError(429, "concurrency_limit_exceeded", "Too many concurrent requests for user",
                    {{"Retry-After", "1"}});
      return;
    }
    slotHeld = true;
  }

  RequestStore requestStore(db_);

  // 6. Atomic reservation + request record + session row.
  bool admitted = false;
  const int requestTimeoutMs =
      req.timeoutMs > 0 ? req.timeoutMs : cfg_.gateway.request_timeout_ms;
  int64_t requestDeadlineMs = nowMs() + requestTimeoutMs;
  int64_t ttftDeadlineMs = nowMs() + std::min(cfg_.gateway.ttft_timeout_ms, requestTimeoutMs);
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
  } catch (const std::exception&) {
    if (slotHeld) {
      releaseSlot(auth.userId);
      slotHeld = false;
    }
    sendHttpError(500, "internal_error", "Failed to admit request");
    return;
  }
  (void)admitted;

  bool settled = false;
  auto finalize = [&](SettlementInput in, const std::function<void()>& sessionCommit) {
    if (settled) return;
    in.requestId = requestId;
    in.userId = auth.userId;
    in.priceVersionId = price.id;
    in.currency = "USD";
    in.gatewayEstimateJson =
        in.gatewayEstimateJson.empty() ? "{\"prompt_tokens\":0,\"completion_tokens\":0}"
                                       : in.gatewayEstimateJson;
    in.billingMetadataJson = in.billingMetadataJson.empty() ? "{}" : in.billingMetadataJson;
    // Settle BEFORE marking the request settled or releasing the user
    // concurrency slot: a failed settlement must stay retryable and must not
    // be mistaken for a completed one.
    try {
      accounting.settle(in, sessionCommit);
      settled = true;
    } catch (const std::exception& e) {
      logWarn("settlement failed request=" + requestId + " trace=" + traceId +
              " error=" + sanitizeForLog(e.what(), 200));
      try {
        // Persist the recoverable state without touching the reservation or
        // the stable settle idempotency keys. The maintenance loop retries it.
        SettlementInput failure = in;
        failure.errorCategory = "settlement_failed";
        failure.errorMessage = sanitizeForLog(e.what(), 300);
        failure.requestStatus = "failed";
        accounting.markSettlementFailure(failure);
      } catch (const std::exception& persistError) {
        logWarn("settlement failure persistence error request=" + requestId + " trace=" +
                traceId + " error=" + sanitizeForLog(persistError.what(), 200));
      }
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

  const bool clientStreaming = nreq.stream || req.wsFrames;

  // Compaction state filled after candidate selection (needs upstream protocol
  // and template capabilities) and captured by the success session commit.
  IRRequest effectiveReq = nreq;
  std::vector<IRItem> effectiveContextForCommit = nreq.input;
  bool replaceSessionActive = !statefulSession;

  // 7. Plugin on_request hook.
  try {
    auto pstate = std::make_shared<PluginRequestState>();
    PluginRequestMeta pmeta;
    pmeta.requestId = requestId;
    pmeta.userId = auth.userId;
    pmeta.sessionId = sessionId;
    pmeta.model = nreq.model;
    pmeta.protocol = protoName;
    pmeta.traceId = traceId;
    pmeta.stream = clientStreaming;
    pmeta.attemptBudget = static_cast<uint32_t>(cfg_.gateway.default_max_attempts);
    {
      Json::Value metaJson(Json::objectValue);
      metaJson["stream"] = pmeta.stream;
      metaJson["model"] = nreq.model;
      metaJson["protocol"] = protoName;
      metaJson["has_tools"] = nreq.hasTools();
      metaJson["session_id"] = sessionId;
      pstate->setExtension("matrixrouter.request", 1, dumpJson(metaJson));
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
    Router router(db_, cfg_, modelDiscovery(cfg_, masterKey_, requestDeadlineMs, req.clientAlive));
    router.setPluginProtocolResolver([this](const std::string& protocolId, Protocol& wire,
                                             std::vector<std::string>& models,
                                             std::string& endpointTemplate) -> bool {
      for (const auto& def : plugins_.listProviderDefs()) {
        // Resolve by the provider definition id only (the exact id used by
        // templates at runtime); matching on pluginId would let a provider
        // definition of one plugin shadow another definition with the same
        // protocol id. The first definition wins (listProviderDefs order).
        if (def.id != protocolId) continue;
        Protocol p;
        if (def.customProtocol) {
          // Custom protocols bypass built-in encode/decode; the wire protocol
          // is only used for capability gating (placeholder OpenAI chat).
          wire = Protocol::OpenAIChat;
          if (def.models.isArray()) {
            for (const auto& m : def.models) {
              if (m.isString()) models.push_back(m.asString());
            }
          }
          endpointTemplate = def.endpointTemplate;
          return true;
        }
        if (!tryParseProtocolName(def.protocol, p)) continue;
        wire = p;
        if (def.models.isArray()) {
          for (const auto& m : def.models) {
            if (m.isString()) models.push_back(m.asString());
          }
        }
        endpointTemplate = def.endpointTemplate;
        return true;
      }
      return false;
    });
    RouteSelection selection = router.selectCandidates(auth.userId, nreq, req.wsFrames, sessionId);
    if (!req.forceAccountId.empty() || !req.forceTemplateId.empty()) {
      std::vector<Candidate> filtered;
      for (auto& c : selection.candidates) {
        if (!req.forceAccountId.empty() && c.account.id != req.forceAccountId) continue;
        if (!req.forceTemplateId.empty() && c.tpl.id != req.forceTemplateId &&
            std::find(c.account.templateIds.begin(), c.account.templateIds.end(),
                      req.forceTemplateId) == c.account.templateIds.end())
          continue;
        filtered.push_back(std::move(c));
      }
      selection.candidates = std::move(filtered);
    }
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
    pstate->setExtension("matrixrouter.policy",
                        static_cast<uint32_t>(std::max(0, selection.policy.configVersion)),
                        dumpJson(routingPolicyToJson(selection.policy)));

    auto rotation = rotationContext(req, nreq, sessionId);
    // 9b. Automatic compaction (IR item-count trigger, four-level fallback).
    if (!req.skipCompaction) {
      SettingsStore settingsStore(db_);
      CompactionConfig ccfg =
          settingsStore.getCompactionConfig(cfg_.session.compaction);
      const Candidate& primaryCand = selection.candidates.front();
      Json::Value effCfg(Json::objectValue);
      if (!tryParseJson(primaryCand.tpl.configJson, effCfg) || !effCfg.isObject()) {
        effCfg = Json::Value(Json::objectValue);
      }
      applyEffectiveCompactionConfig(ccfg, effCfg);
      rotation.accountId = primaryCand.account.id;
      rotation.model = primaryCand.upstreamModel;
      rotation.limit = ccfg.max_requests;
      // Levels a/b are available for Responses upstreams; each level's config
      // switch and learned fallback markers decide what is attempted.
      bool responsesLevelsAllowed = primaryCand.protocol == Protocol::OpenAIResponses;

      std::vector<IRItem> contextItems;
      contextItems.reserve(storedItems.size() + nreq.input.size());
      if (statefulSession) {
        contextItems.insert(contextItems.end(), storedItems.begin(), storedItems.end());
      }
      contextItems.insert(contextItems.end(), nreq.input.begin(), nreq.input.end());

      std::optional<CompactionCacheEntry> cache;
      if (sessionsEnabled && !sessionId.empty()) {
        CompactionCacheStore cacheStore(db_);
        cache = cacheStore.get(auth.userId, sessionId, nowIso());
      }
      CompactionOperators ops =
          buildCompactionOperators(ccfg, auth.userId, auth.credentialId, nreq, primaryCand, rotation);
      CompactionPlanResult compaction =
          planAndApplyCompaction(contextItems, cache, ccfg, responsesLevelsAllowed, ops);

      if (compaction.failOpen) {
        logWarn("compaction fail-open request=" + requestId + " user=" + auth.userId +
                " session=" + sessionId + " before=" + std::to_string(compaction.beforeItems) +
                " after=" + std::to_string(compaction.afterItems) +
                " warning=" + sanitizeForLog(compaction.warning, 160));
      } else if (compaction.rebuilt || compaction.cacheHit) {
        logInfo("compaction request=" + requestId + " user=" + auth.userId + " session=" +
                sessionId + " cache_hit=" + (compaction.cacheHit ? "true" : "false") +
                " rebuilt=" + (compaction.rebuilt ? "true" : "false") + " level=" +
                compactionLevelName(compaction.lastLevel) + " before=" +
                std::to_string(compaction.beforeItems) + " after=" +
                std::to_string(compaction.afterItems));
      }
      if (compaction.cacheUpdate && sessionsEnabled && !sessionId.empty()) {
        CompactionCacheEntry entry = *compaction.cacheUpdate;
        CompactionCacheStore cacheStore(db_);
        bool saved = cacheStore.upsert(auth.userId, sessionId, entry.replacedCount,
                                       entry.prefixHash, entry.compressedItem, entry.level,
                                       ccfg.cache_ttl_hours);
        (void)saved;
      }
      effectiveReq = nreq;
      effectiveReq.input = compaction.items;
      effectiveContextForCommit = compaction.items;
      if (!statefulSession) {
        replaceSessionActive = true;
      } else {
        replaceSessionActive = compaction.cacheHit || compaction.rebuilt;
      }
    } else {
      effectiveContextForCommit = nreq.input;
      replaceSessionActive = !statefulSession;
    }

    TransportOptions topts;
    topts.connectTimeoutMs = cfg_.gateway.connect_timeout_ms;
    topts.idleTimeoutMs = req.timeoutMs > 0
                              ? std::min(cfg_.gateway.idle_timeout_ms, requestTimeoutMs)
                              : cfg_.gateway.idle_timeout_ms;
    topts.maxChunkBytes = static_cast<int>(cfg_.gateway.max_upstream_chunk_bytes);
    topts.caBundlePath = cfg_.ca_bundle_path.value_or("");
    topts.insecureSkipTlsVerify = cfg_.insecure_skip_tls_verify;

    std::vector<Candidate> remaining = selection.candidates;
    int maxAttempts = std::max(1, selection.policy.maxAttempts);
    if (!selection.hasExplicitPolicy && !remaining.empty()) {
      Json::Value frontCfg;
      if (tryParseJson(remaining.front().tpl.configJson, frontCfg) && frontCfg.isObject() &&
          frontCfg["retry"].isObject() && frontCfg["retry"]["max_attempts"].isIntegral()) {
        int retryMax = static_cast<int>(frontCfg["retry"]["max_attempts"].asInt64());
        if (retryMax >= 1 && retryMax <= 20) maxAttempts = retryMax;
      }
    }
    std::string previousErrorCategory;
    int attemptNo = 0;
    std::vector<Candidate> retryQueue;
    // Anti-abuse guards: at most one same-class adaptive fallback retry per
    // request, and at most one alternative candidate for ambiguous 4xx.
    std::set<std::string> fallbackUsed;
    bool ambiguousCandidateTried = false;
    CapabilityMarkerStore markerStore(db_);
    const int markerTtl = cfg_.gateway.capability_marker_ttl_seconds;
    const int64_t globalRequestDeadlineMs = requestDeadlineMs;

    auto applyProtocolChoice = [&](Candidate& c, size_t idx) {
      if (idx < c.protocolChoices.size()) c.protocolId = c.protocolChoices[idx];
      if (idx < c.protocolWires.size()) c.protocol = c.protocolWires[idx];
      // Feature switches are not predicted; Responses WS clients try upstream
      // WS for Responses egress and fall back to HTTP/SSE on rejection.
      c.useWebSocket =
          req.wsFrames && !c.forceHttp && c.protocol == Protocol::OpenAIResponses;
    };
    auto enqueueBaseUrlFallback = [&](const Candidate& c) -> bool {
      if (c.baseUrlIndex + 1 >= c.baseUrls.size()) return false;
      Candidate next = c;
      next.baseUrlIndex = c.baseUrlIndex + 1;
      retryQueue.insert(retryQueue.begin(), std::move(next));
      return true;
    };
    auto enqueueProtocolFallback = [&](const Candidate& c) -> bool {
      if (c.protocolChoiceIndex + 1 >= c.protocolChoices.size()) return false;
      Candidate next = c;
      next.protocolChoiceIndex = c.protocolChoiceIndex + 1;
      next.baseUrlIndex = 0;
      applyProtocolChoice(next, next.protocolChoiceIndex);
      retryQueue.insert(retryQueue.begin(), std::move(next));
      return true;
    };
    auto retryBackoffMsFor = [&](const Candidate& c) -> int {
      int backoff = cfg_.gateway.retry_backoff_ms;
      double mult = cfg_.gateway.retry_backoff_multiplier;
      int cap = cfg_.gateway.retry_max_backoff_ms;
      Json::Value effCfg;
      if (tryParseJson(c.tpl.configJson, effCfg) && effCfg.isObject() &&
          effCfg["retry"].isObject()) {
        const auto& r = effCfg["retry"];
        if (r["backoff_ms"].isIntegral()) backoff = static_cast<int>(r["backoff_ms"].asInt64());
        if (r["backoff_multiplier"].isNumeric())
          mult = r["backoff_multiplier"].asDouble();
        if (r["max_backoff_ms"].isIntegral())
          cap = static_cast<int>(r["max_backoff_ms"].asInt64());
      }
      if (backoff <= 0) return 0;
      double delay = static_cast<double>(backoff);
      for (int i = 1; i < attemptNo; ++i) delay *= mult;
      if (cap > 0 && delay > cap) delay = cap;
      return static_cast<int>(std::min<double>(delay, 600000.0));
    };
    auto waitRetryBackoff = [&](int delayMs) -> bool {
      const int64_t endMs = nowMs() + std::max(0, delayMs);
      while (true) {
        if (shuttingDown_.load()) return false;
        if (req.clientAlive && !req.clientAlive()) return false;
        const int64_t remainingMs = endMs - nowMs();
        if (remainingMs <= 0) return true;
        std::this_thread::sleep_for(
            std::chrono::milliseconds(std::min<int64_t>(50, remainingMs)));
      }
    };

    while ((!remaining.empty() || !retryQueue.empty()) && attemptNo < maxAttempts) {
      if (shuttingDown_.load()) {
        failPreCommit(503, "shutting_down", "Gateway is shutting down", "shutting_down");
        return;
      }
      if (req.clientAlive && !req.clientAlive()) {
        failPreCommit(499, "cancelled", "Client disconnected", "client_closed", "cancelled");
        return;
      }
      attemptNo++;

      Candidate cand;
      if (!retryQueue.empty()) {
        cand = retryQueue.front();
        retryQueue.erase(retryQueue.begin());
      } else {
        // Plugin on_upstream_select over remaining candidates.
        std::vector<PluginCandidateView> views;
        views.reserve(remaining.size());
        for (const auto& c : remaining) {
          PluginCandidateView v;
          v.accountId = c.account.id;
          v.templateId = c.tpl.id;
          v.protocol = protocolName(c.protocol);
          v.model = c.upstreamModel;
          v.priority = -c.account.weight;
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
        cand = remaining[selected];
        remaining.erase(remaining.begin() + static_cast<std::ptrdiff_t>(selected));
      }
      // Apply effective per-candidate timeouts (global < templates < provider <
      // key) without extending the request-wide deadline.
      int candidateMaxRequests = 0;
      int candConnectMs = cfg_.gateway.connect_timeout_ms;
      int candTtftMs = cfg_.gateway.ttft_timeout_ms;
      int candIdleMs = cfg_.gateway.idle_timeout_ms;
      {
        Json::Value effCfg;
        if (tryParseJson(cand.tpl.configJson, effCfg) && effCfg.isObject() &&
            effCfg["timeouts"].isObject()) {
          candidateMaxRequests = static_cast<int>(jsonInt64(effCfg["compaction"], "max_requests", 0));
          const auto& t = effCfg["timeouts"];
          if (t["connect_ms"].isIntegral() && t["connect_ms"].asInt64() > 0)
            candConnectMs = static_cast<int>(t["connect_ms"].asInt64());
          if (t["ttft_ms"].isIntegral() && t["ttft_ms"].asInt64() > 0)
            candTtftMs = static_cast<int>(t["ttft_ms"].asInt64());
          if (t["idle_ms"].isIntegral() && t["idle_ms"].asInt64() > 0)
            candIdleMs = static_cast<int>(t["idle_ms"].asInt64());
          if (t["total_ms"].isIntegral()) {
            int totalMs = static_cast<int>(t["total_ms"].asInt64());
            if (totalMs > 0) {
              requestDeadlineMs =
                  std::min(globalRequestDeadlineMs, nowMs() + static_cast<int64_t>(totalMs));
            } else {
              requestDeadlineMs = globalRequestDeadlineMs;
            }
          } else {
            requestDeadlineMs = globalRequestDeadlineMs;
          }
        } else {
          requestDeadlineMs = globalRequestDeadlineMs;
        }
      }
      topts.connectTimeoutMs = candConnectMs;
      topts.idleTimeoutMs =
          req.timeoutMs > 0 ? std::min(candIdleMs, requestTimeoutMs) : candIdleMs;
      ttftDeadlineMs =
          nowMs() + std::min<int64_t>(candTtftMs, std::max<int64_t>(0, requestDeadlineMs - nowMs()));
      applyProtocolChoice(cand, cand.protocolChoiceIndex);

      const std::string upProto = protocolName(cand.protocol);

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

      const std::string candFp = candidateFingerprint(cand);
      // Decide outbound transport and streaming mode from learned markers.
      bool wsUpstream = cand.useWebSocket && !cand.forceHttp;
      bool wsProbe = false;
      if (wsUpstream) {
        CapabilityMarkerCheck wmc = markerStore.check(
            cand.account.id, cand.key.id, cand.upstreamModel, cand.protocolId, "websocket",
            candFp, nowIso(), markerTtl);
        if (wmc.state == CapabilityMarkerState::Active) {
          logInfo("capability_marker_hit feature=websocket " + markerLogFields(cand));
          if (cfg_.gateway.allow_ws_http_fallback) {
            wsUpstream = false;
            cand.useWebSocket = false;
          } else {
            previousErrorCategory = "capability_marker_ws_unavailable";
            continue;
          }
        } else if (wmc.state == CapabilityMarkerState::Probe) {
          wsProbe = true;
          logInfo("capability_marker_probe_start feature=websocket " + markerLogFields(cand));
        } else if (wmc.configChanged) {
          logInfo("capability_marker_invalidated feature=websocket " + markerLogFields(cand));
        }
      }
      bool useStream = true;
      bool streamingProbe = false;
      if (!wsUpstream) {
        CapabilityMarkerCheck smc = markerStore.check(
            cand.account.id, cand.key.id, cand.upstreamModel, cand.protocolId, "streaming",
            candFp, nowIso(), markerTtl);
        if (cand.forceNonStream) {
          useStream = false;
        } else if (smc.state == CapabilityMarkerState::Active) {
          useStream = false;
          logInfo("capability_marker_hit feature=streaming " + markerLogFields(cand));
        } else if (smc.state == CapabilityMarkerState::Probe) {
          useStream = true;
          streamingProbe = true;
          logInfo("capability_marker_probe_start feature=streaming " + markerLogFields(cand));
        } else if (smc.configChanged) {
          logInfo("capability_marker_invalidated feature=streaming " + markerLogFields(cand));
        }
      }

      // Build upstream request. Default egress is streaming (SSE or Responses
      // WS); learned markers or explicit fallback switch to non-streaming HTTP.
      Json::Value upBody;
      try {
        upBody = encodeRequest(cand.protocol, effectiveReq, cand.upstreamModel, useStream,
                               requestPassthroughEnabled(cand, "body"));
      } catch (const ApiError& e) {
        failPreCommit(e.status, e.code, e.what(), e.code);
        return;
      } catch (const std::exception&) {
        failPreCommit(500, "internal_error", "Failed to encode upstream request",
                      "internal_error");
        return;
      }

      std::map<std::string, std::string> upHeaders;
      upHeaders["Content-Type"] = "application/json";
      upHeaders["Accept"] = useStream ? "text/event-stream" : "application/json";
      if ((cand.authStyle.empty() ? cand.tpl.authStyle : cand.authStyle) == "x-api-key") {
        upHeaders["x-api-key"] = secret;
      } else {
        upHeaders["Authorization"] = "Bearer " + secret;
      }
      if (cand.protocol == Protocol::AnthropicMessages) {
        upHeaders["anthropic-version"] = "2026-10-21";
      }
      {
        Json::Value hdrs;
        if (tryParseJson(cand.tpl.nonsecretHeadersJson, hdrs) && hdrs.isObject()) {
          for (const auto& name : hdrs.getMemberNames()) {
            if (!hdrs[name].isString()) continue;
            std::string ln = toLower(name);
            if (ln == "host" || ln == "connection" || ln == "content-length" ||
                ln == "transfer-encoding" || ln == "authorization" || ln == "x-api-key" ||
                ln == "cookie" || ln == "proxy-authorization") {
              continue;
            }
            setHeaderCaseInsensitive(upHeaders, name, hdrs[name].asString());
          }
        }
      }
      if (requestPassthroughEnabled(cand, "headers")) {
        for (const auto& kv : req.headers) {
          if (!isClientHeaderSafeToForward(kv.first) || !isValidHeaderField(kv.first, true) ||
              !isValidHeaderField(kv.second, false) ||
              !headerValue(upHeaders, toLower(kv.first)).empty()) {
            continue;
          }
          setHeaderCaseInsensitive(upHeaders, kv.first, kv.second);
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
      // Every live attempt gets exactly one finishAttempt. Explicit
      // completions below disable the guard; the destructor closes any path
      // that leaves the scope without finishing (build/transform failures,
      // invalid targets, middleware rejections, cancellation, exceptions).
      struct AttemptGuard {
        RequestStore* store = nullptr;
        std::string id;
        bool active = true;
        void finish(const std::string& status, int httpStatus,
                    const std::string& errorCategory, const std::string& errorMessage,
                    bool committed) {
          if (!active) return;
          active = false;
          try {
            store->finishAttempt(id, status, httpStatus, errorCategory, errorMessage,
                                 committed);
          } catch (...) {
          }
        }
        ~AttemptGuard() {
          finish("failed", 0, "internal_error", "attempt ended without a terminal result",
                 false);
        }
      } attemptGuard{&requestStore, attemptId};

      // UpstreamRequest middleware phase (after encode + header assembly,
      // before the connection is opened): plugins may patch endpoint/method/
      // body/headers or short-circuit the request.
      const std::string activeBase =
          activeBaseUrl(cand, cand.baseUrls.empty() ? 0 : cand.baseUrlIndex);
      std::string upstreamUrl = buildUpstreamUrl(cand);
      std::string upstreamMethod = "POST";
      std::string upstreamBodyOverride;
      bool hasBodyOverride = false;
      // Plugin provider (mode A): apply endpointTemplate and transform hook.
      // Copy the matched definition: listProviderDefs returns by value, so a
      // pointer into the temporary would dangle after the loop.
      std::optional<PluginProviderDef> pluginProviderOpt;
      std::optional<PluginProviderDef> customProviderOpt;
      for (const auto& def : plugins_.listProviderDefs()) {
        if (def.id != cand.protocolId) continue;
        if (def.customProtocol) customProviderOpt = def;
        else pluginProviderOpt = def;
      }
      const PluginProviderDef* pluginProvider =
          pluginProviderOpt ? &*pluginProviderOpt : nullptr;
      const PluginProviderDef* customProvider =
          customProviderOpt ? &*customProviderOpt : nullptr;
      if (customProvider) {
        Json::Value reqCtx(Json::objectValue);
        reqCtx["requestId"] = requestId;
        reqCtx["attemptNo"] = attemptNo;
        reqCtx["model"] = nreq.model;
        reqCtx["protocol"] = protoName;
        reqCtx["accountId"] = cand.account.id;
        reqCtx["templateId"] = cand.tpl.id;
        reqCtx["baseUrl"] = redactUrlCredentials(activeBase);
        reqCtx["endpoint"] = redactUrlCredentials(activeBase);
        Json::Value irReqJson = irRequestSummaryToJson(effectiveReq);
        irReqJson["upstream_model"] = cand.upstreamModel;
        Json::Value built;
        std::string errCode, errMsg;
        bool okBuild = plugins_.invokeProviderDefFn(customProvider->pluginId,
                                                    customProvider->defIndex, "buildRequest",
                                                    {irReqJson, reqCtx}, built, errCode, errMsg);
        if (!okBuild || !built.isObject()) {
          failPreCommit(503, "plugin_error",
                        errMsg.empty() ? "Custom provider buildRequest failed" : errMsg,
                        errCode.empty() ? "plugin_error" : errCode);
          return;
        }
        std::string burl = built.isMember("url") && built["url"].isString()
                               ? built["url"].asString()
                               : "";
        if (!startsWith(burl, "http://") && !startsWith(burl, "https://")) {
          failPreCommit(503, "plugin_error", "Custom provider buildRequest returned invalid url",
                        "plugin_error");
          return;
        }
        upstreamUrl = burl;
        if (built.isMember("method") && built["method"].isString()) {
          std::string m = built["method"].asString();
          for (char& c : m) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
          upstreamMethod = m;
        }
        if (built.isMember("headers") && built["headers"].isObject()) {
          for (const auto& name : built["headers"].getMemberNames()) {
            if (!built["headers"][name].isString()) continue;
            if (!isAllowedHeaderModification(toLower(name))) continue;
            setHeaderCaseInsensitive(upHeaders, name, built["headers"][name].asString());
          }
        }
        if (built.isMember("body_base64") && built["body_base64"].isString()) {
          try {
            upstreamBodyOverride = base64Decode(built["body_base64"].asString());
            hasBodyOverride = true;
          } catch (...) {
          }
        } else if (built.isMember("body") && built["body"].isString()) {
          upstreamBodyOverride = built["body"].asString();
          hasBodyOverride = true;
        }
      }
      if (pluginProvider) {
        if (!pluginProvider->endpointTemplate.empty()) {
          std::string base = trim(activeBase);
          while (!base.empty() && base.back() == '/') base.pop_back();
          std::string path = pluginProvider->endpointTemplate;
          std::string tmpl = path;
          auto replaceAll = [](std::string& str, const std::string& from, const std::string& to) {
            size_t pos = 0;
            while ((pos = str.find(from, pos)) != std::string::npos) {
              str.replace(pos, from.size(), to);
              pos += to.size();
            }
          };
          replaceAll(tmpl, "{{base_url}}", base);
          replaceAll(tmpl, "{{path}}", endpointPath(cand.protocol));
          if (startsWith(tmpl, "http://") || startsWith(tmpl, "https://")) {
            upstreamUrl = tmpl;
          } else {
            upstreamUrl = base + (startsWith(tmpl, "/") ? tmpl : "/" + tmpl);
          }
        }
        // transform(irRequestJson, ctx) -> { headers?, body? }
        Json::Value trCtx(Json::objectValue);
        trCtx["requestId"] = requestId;
        trCtx["attemptNo"] = attemptNo;
        trCtx["model"] = nreq.model;
        trCtx["protocol"] = protoName;
        trCtx["accountId"] = cand.account.id;
        trCtx["templateId"] = cand.tpl.id;
        trCtx["endpoint"] = redactUrlCredentials(upstreamUrl);
        trCtx["baseUrl"] = redactUrlCredentials(activeBase);
        Json::Value irJson(Json::objectValue);
        irJson["model"] = cand.upstreamModel;
        irJson["messages"] = dumpJson(upBody);
        Json::Value out;
        std::string errCode, errMsg;
        bool transformed = plugins_.invokeProviderDefFn(
            pluginProvider->pluginId, pluginProvider->defIndex, "transform",
            {irJson, trCtx}, out, errCode, errMsg);
        if (!transformed) {
          // Missing transform is allowed (mode A provider with no transform).
          if (errCode != "provider_missing") {
            failPreCommit(503, "plugin_error",
                          errMsg.empty() ? "Plugin provider transform failed" : errMsg,
                          errCode.empty() ? "plugin_error" : errCode);
            return;
          }
        } else if (out.isObject()) {
          if (out.isMember("headers") && out["headers"].isObject()) {
            for (const auto& name : out["headers"].getMemberNames()) {
              std::string ln = toLower(name);
              if (!isAllowedHeaderModification(ln)) continue;
              if (out["headers"][name].isNull()) {
                for (auto hit = upHeaders.begin(); hit != upHeaders.end();) {
                  if (toLower(hit->first) == ln) hit = upHeaders.erase(hit);
                  else ++hit;
                }
              } else if (out["headers"][name].isString()) {
                setHeaderCaseInsensitive(upHeaders, name, out["headers"][name].asString());
              }
            }
          }
          if (out.isMember("body") && out["body"].isString()) {
            upstreamBodyOverride = out["body"].asString();
            hasBodyOverride = true;
          }
        }
      }
      // Provider plugins (mode A endpointTemplate and mode B buildRequest) may
      // only target the provider's configured origin: the request carries the
      // account credential, so a plugin must not redirect it elsewhere.
      if (pluginProvider || customProvider) {
        std::string anchorUrl = trim(activeBase);
        std::string as, ah, ap, ae, us, uh, up, ue;
        int aport = 0, uport = 0;
        auto normalizeScheme = [](std::string sc) {
          if (sc == "ws") return std::string("http");
          if (sc == "wss") return std::string("https");
          return sc;
        };
        bool okAnchor = parseHttpUrl(anchorUrl, as, ah, aport, ap, ae);
        bool okUp = parseHttpUrl(upstreamUrl, us, uh, uport, up, ue);
        if (!okAnchor || !okUp || toLower(ah) != toLower(uh) ||
            normalizeScheme(as) != normalizeScheme(us) || aport != uport) {
          failPreCommit(503, "plugin_error",
                        "Custom provider attempted to change the upstream host",
                        "plugin_provider_target_denied");
          return;
        }
      }
      {
        ExtensionHostContext upCtx;
        upCtx.requestId = requestId;
        upCtx.attemptNo = static_cast<uint32_t>(attemptNo);
        upCtx.userId = auth.userId;
        upCtx.model = nreq.model;
        upCtx.protocol = protoName;
        upCtx.sessionId = sessionId;
        upCtx.stream = clientStreaming;
        upCtx.accountId = cand.account.id;
        upCtx.templateId = cand.tpl.id;
        upCtx.providerProtocol = upProto;
        upCtx.providerModel = cand.upstreamModel;
        upCtx.endpoint = activeBase;
        upCtx.baseUrl = activeBase;
        Json::Value payload(Json::objectValue);
        payload["method"] = upstreamMethod;
        payload["url"] = redactUrlCredentials(upstreamUrl);
        // Redact credential-bearing headers before handing the payload to
        // plugins: authorization / api keys must never enter JS or a plugin.
        Json::Value hdrJson(Json::objectValue);
        for (const auto& kv : upHeaders) {
          if (isCredentialHeader(kv.first)) continue;
          hdrJson[kv.first] = kv.second;
        }
        payload["headers"] = hdrJson;
        payload["body"] = dumpJson(upBody);
        PluginDecision upDecision = plugins_.invokePhase(
            ExtensionPhase::UpstreamRequest, pstate, pmeta, upCtx, &payload);
        if (upDecision.abort) {
          std::string code = upDecision.errorCode.empty() ? "plugin_error" : upDecision.errorCode;
          std::string message = upDecision.errorMessage.empty()
                                    ? "Upstream request rejected by plugin"
                                    : upDecision.errorMessage;
          failPreCommit(503, "plugin_error", message, code);
          return;
        }
        if (upDecision.shortCircuit) {
          const PluginHttpResponse& sc = *upDecision.shortCircuit;
          attemptGuard.finish("failed", 0, "plugin_short_circuit",
                              "request short-circuited by plugin", false);
          SettlementInput si;
          si.requestStatus = "failed";
          si.errorCategory = "plugin_short_circuit";
          si.errorMessage = "request short-circuited by plugin";
          si.clientStatusCode = sc.status;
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
          HttpResult hr;
          hr.status = sc.status;
          hr.contentType = sc.contentType.empty() ? "application/json" : sc.contentType;
          hr.body = sc.body;
          hr.headers = sc.headers;
          finish(std::move(hr));
          return;
        }
        if (upDecision.upstreamPatch) {
          const UpstreamPatch& up = *upDecision.upstreamPatch;
          if (up.endpoint && !up.endpoint->empty()) {
            // Plugin endpoint patches are restricted to the selected
            // provider's origin (scheme+host+port): a plugin cannot redirect
            // the authenticated request to another host.
            std::string os, oh, op, oe, es, eh, ep, ee;
            int oport = 0, eport = 0;
            if (parseHttpUrl(upstreamUrl, os, oh, oport, op, oe) &&
                parseHttpUrl(*up.endpoint, es, eh, eport, ep, ee)) {
              std::string hostA = toLower(oh), hostB = toLower(eh);
              if (hostA == hostB && os == es && oport == eport) {
                upstreamUrl = *up.endpoint;
              }
            }
          }
          if (up.method && !up.method->empty()) {
            std::string m = *up.method;
            for (char& c : m) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (m == "GET" || m == "POST" || m == "PUT" || m == "PATCH" || m == "DELETE") {
              upstreamMethod = m;
            }
          }
          if (up.body) {
            upstreamBodyOverride = *up.body;
            hasBodyOverride = true;
          }
          for (const auto& kv : up.headers) {
            std::string ln = toLower(kv.first);
            if (!isAllowedHeaderModification(ln)) continue;
            if (kv.second.empty()) {
              for (auto hit = upHeaders.begin(); hit != upHeaders.end();) {
                if (toLower(hit->first) == ln) hit = upHeaders.erase(hit);
                else ++hit;
              }
            } else {
              setHeaderCaseInsensitive(upHeaders, kv.first, kv.second);
            }
          }
        }
      }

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

      auto completeFailure = [&](int clientStatus, const std::string& category,
                                 const std::string& message, const std::string& code,
                                 const std::map<std::string, std::string>& extra = {}) {
        attemptGuard.finish("failed", 0, category, message, false);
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

      auto budget = rotation;
      if (!req.skipSession) {
        budget.accountId = cand.account.id;
        budget.model = cand.upstreamModel;
        budget.limit = candidateMaxRequests;
      } else if (budget.accountId != cand.account.id) {
        budget.limit = 0;
      }
      UpstreamSessionCall sessionCall;
      if (!sessionCall.begin(db_, auth.userId, budget, requestDeadlineMs, req.clientAlive)) {
        if (req.clientAlive && !req.clientAlive())
          completeFailure(499, "client_closed", "Client disconnected", "cancelled");
        else
          completeFailure(504, "timeout", "Upstream session wait timed out", "timeout");
        return;
      }
      if (budget.limit && !req.skipSession) {
        for (auto name : kThreadHeaders) {
          const auto value = headerValue(req.headers, name);
          if (!value.empty()) setHeaderCaseInsensitive(upHeaders, name, value);
        }
        const auto alias = headerValue(req.headers, "x-session-id");
        if (!alias.empty()) setHeaderCaseInsensitive(upHeaders, "x-session-id", alias);
      }
      if (hasBodyOverride && sessionCall.remapped()) {
        Json::Value parsed;
        if (tryParseJson(upstreamBodyOverride, parsed) && parsed.isObject()) {
          sessionCall.apply(upHeaders, parsed);
          upstreamBodyOverride = dumpJson(parsed);
        } else {
          sessionCall.apply(upHeaders, upBody);
        }
      } else {
        sessionCall.apply(upHeaders, upBody);
      }

      // ================= UPSTREAM STREAM CONNECT =================
      // Transport deadlines use a monotonic clock; translate the wall-clock
      // request deadline once per attempt.
      const int64_t requestDeadlineSteadyMs =
          steadyNowMs() + std::max<int64_t>(0, requestDeadlineMs - nowMs());
      int httpStatus = 0;
      if (wsUpstream) {
        UpstreamRequest ureq;
        ureq.url = upstreamUrl;
        ureq.headers = upHeaders;
        std::string ec, em;
        int64_t remMs = requestDeadlineMs - nowMs();
        int hsTimeout = static_cast<int>(
            std::min<int64_t>(candTtftMs, std::max<int64_t>(500, remMs)));
        if (!conn->upgradeWebSocket(ureq, ec, em, hsTimeout, requestDeadlineSteadyMs)) {
          bool cancelledByClient = ec == "cancelled" || (req.clientAlive && !req.clientAlive());
          bool handshakeRejected = !cancelledByClient && ec == "websocket_handshake";
          bool canRetry = !cancelledByClient && nowMs() < requestDeadlineMs &&
                          attemptNo < maxAttempts;
          if (handshakeRejected) {
            markerStore.mark(cand.account.id, cand.key.id, cand.upstreamModel,
                             cand.protocolId, "websocket", candFp, markerTtl, em);
            logInfo("upstream_error class=capability_rejection feature=websocket status=0 " +
                    markerLogFields(cand));
            logInfo("capability_marker_marked feature=websocket " + markerLogFields(cand));
            if (wsProbe) {
              logInfo("capability_marker_probe_failure feature=websocket " +
                      markerLogFields(cand));
            }
            if (canRetry && cfg_.gateway.allow_ws_http_fallback &&
                !fallbackUsed.count("websocket")) {
              fallbackUsed.insert("websocket");
              Candidate next = cand;
              next.forceHttp = true;
              next.useWebSocket = false;
              retryQueue.insert(retryQueue.begin(), std::move(next));
              attemptGuard.finish("http_error", 0, "websocket_handshake",
                                         em, false);
              previousErrorCategory = "websocket_handshake";
              logInfo("fallback_trigger feature=websocket action=http_sse " +
                      markerLogFields(cand));
              continue;
            }
          }
          if (canRetry) {
            bool variant = enqueueBaseUrlFallback(cand) || enqueueProtocolFallback(cand);
            if (variant || !remaining.empty() || !retryQueue.empty()) {
              attemptGuard.finish("network_error", 0, ec, em, false);
              previousErrorCategory = ec;
              int delay = retryBackoffMsFor(cand);
              if (delay > 0 && !waitRetryBackoff(delay)) {
                if (shuttingDown_.load())
                  failPreCommit(503, "shutting_down", "Gateway is shutting down", "shutting_down");
                else
                  failPreCommit(499, "cancelled", "Client disconnected", "client_closed", "cancelled");
                return;
              }
              continue;
            }
          }
          if (cancelledByClient) {
            attemptGuard.finish("cancelled", 0, "cancelled", "client closed",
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
        if (hasBodyOverride) {
          Json::Value parsedBody;
          if (tryParseJson(upstreamBodyOverride, parsedBody)) frameBody = parsedBody;
        }
        if (cand.protocol == Protocol::OpenAIResponses) {
          frameBody["type"] = "response.create";
          frameBody.removeMember("stream");
          frameBody.removeMember("stream_options");
        } else if (cand.protocol == Protocol::AnthropicMessages) {
          frameBody["type"] = "message.create";
        }
        std::string sendErr;
        int64_t remMs2 = requestDeadlineMs - nowMs();
        if (!conn->sendWebSocketFrame(dumpJson(frameBody), true,
                                      static_cast<int>(std::max<int64_t>(1000, remMs2)),
                                      sendErr, requestDeadlineSteadyMs)) {
          completeFailure(502, "network",
                          sendErr.empty() ? "Failed to send upstream request" : sendErr,
                          "upstream_error");
          return;
        }
        httpStatus = 101;
      } else {
        UpstreamRequest ureq;
        ureq.method = upstreamMethod;
        ureq.url = upstreamUrl;
        ureq.headers = upHeaders;
        ureq.body = hasBodyOverride ? upstreamBodyOverride : dumpJson(upBody);
        std::string ec, em;
        bool sentBody = false;
        int64_t remMs = requestDeadlineMs - nowMs();
        int headTimeout = static_cast<int>(
            std::min<int64_t>(candTtftMs, std::max<int64_t>(200, remMs)));
        if (!conn->openHttp(ureq, ec, em, sentBody, headTimeout, requestDeadlineSteadyMs)) {
          bool cancelledByClient = ec == "cancelled" || (req.clientAlive && !req.clientAlive());
          bool canRetry = !cancelledByClient && !sentBody &&
                          (ec == "connect" || ec == "tls" || ec == "network" ||
                           ec == "timeout") &&
                          nowMs() < requestDeadlineMs && attemptNo < maxAttempts;
          if (canRetry) {
            bool variant = enqueueBaseUrlFallback(cand) || enqueueProtocolFallback(cand);
            if (variant || !remaining.empty() || !retryQueue.empty()) {
              attemptGuard.finish("network_error", 0, ec, em, false);
              previousErrorCategory = ec;
              int delay = retryBackoffMsFor(cand);
              if (delay > 0 && !waitRetryBackoff(delay)) {
                if (shuttingDown_.load())
                  failPreCommit(503, "shutting_down", "Gateway is shutting down", "shutting_down");
                else
                  failPreCommit(499, "cancelled", "Client disconnected", "client_closed", "cancelled");
                return;
              }
              continue;
            }
          }
          if (cancelledByClient) {
            attemptGuard.finish("cancelled", 0, "cancelled", "client closed",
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
          conn->readAll(errBody, 8192, errReadTimeout, rerr, requestDeadlineSteadyMs,
                        req.clientAlive);
          UpstreamErrorInfo einfo = classifyUpstreamError(httpStatus, errBody, secret);
          std::string providerMsg =
              einfo.message.empty()
                  ? ("Upstream provider returned HTTP " + std::to_string(httpStatus))
                  : einfo.message;
          std::string cat = categoryForUpstreamError(einfo);
          bool protocolLevelFailure =
              einfo.errorClass == UpstreamErrorClass::ProtocolUnavailable;
          bool authFailure = einfo.errorClass == UpstreamErrorClass::Auth;
          attemptGuard.finish("http_error", httpStatus, cat, providerMsg,
                                     false);
          auto finishRawUpstream = [&]() {
            SettlementInput si;
            si.requestStatus = "failed";
            si.errorCategory = cat;
            si.errorMessage = sanitizeForLog(providerMsg, 300);
            si.clientStatusCode = httpStatus;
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
            std::string code =
                einfo.code.empty() ? std::string("upstream_rejected") : einfo.code;
            sendHttpError(httpStatus, code, providerMsg, {}, einfo.type);
          };
          if (einfo.errorClass == UpstreamErrorClass::ClientInvalid) {
            logInfo("upstream_error class=client_invalid status=" +
                    std::to_string(httpStatus) + " " + markerLogFields(cand));
            finishRawUpstream();
            return;
          }
          if (einfo.errorClass == UpstreamErrorClass::AmbiguousInvalid) {
            logInfo("upstream_error class=ambiguous_invalid status=" +
                    std::to_string(httpStatus) + " " + markerLogFields(cand));
            if (!ambiguousCandidateTried && attemptNo < maxAttempts &&
                nowMs() < requestDeadlineMs) {
              bool variant = enqueueProtocolFallback(cand);
              if (variant || !remaining.empty() || !retryQueue.empty()) {
                ambiguousCandidateTried = true;
                previousErrorCategory = "ambiguous_invalid";
                logInfo("fallback_trigger feature=ambiguous action=candidate_switch " +
                        markerLogFields(cand));
                continue;
              }
            }
            finishRawUpstream();
            return;
          }
          if (einfo.errorClass == UpstreamErrorClass::CapabilityRejection) {
            const std::string feature = einfo.feature.empty() ? "unknown" : einfo.feature;
            logInfo("upstream_error class=capability_rejection feature=" + feature +
                    " status=" + std::to_string(httpStatus) + " " + markerLogFields(cand));
            bool fallbackTriggered = false;
            if (featureHasFallback(feature)) {
              if (feature == "streaming" && useStream) {
                markerStore.mark(cand.account.id, cand.key.id, cand.upstreamModel,
                                 cand.protocolId, "streaming", candFp, markerTtl, providerMsg);
                logInfo("capability_marker_marked feature=streaming " +
                        markerLogFields(cand));
                if (streamingProbe) {
                  logInfo("capability_marker_probe_failure feature=streaming " +
                          markerLogFields(cand));
                }
                if (!fallbackUsed.count("streaming") && attemptNo < maxAttempts &&
                    nowMs() < requestDeadlineMs) {
                  fallbackUsed.insert("streaming");
                  Candidate next = cand;
                  next.forceNonStream = true;
                  retryQueue.insert(retryQueue.begin(), std::move(next));
                  previousErrorCategory = "capability_rejection";
                  logInfo("fallback_trigger feature=streaming action=non_stream " +
                          markerLogFields(cand));
                  fallbackTriggered = true;
                }
              } else if (feature == "native_compaction" || feature == "websocket") {
                markerStore.mark(cand.account.id, cand.key.id, cand.upstreamModel,
                                 cand.protocolId, feature, candFp, markerTtl, providerMsg);
                logInfo("capability_marker_marked feature=" + feature + " " +
                        markerLogFields(cand));
              }
            }
            if (fallbackTriggered) continue;
            bool canContinue = attemptNo < maxAttempts && nowMs() < requestDeadlineMs;
            if (canContinue) {
              bool variant = enqueueProtocolFallback(cand);
              if (variant || !remaining.empty() || !retryQueue.empty()) {
                previousErrorCategory = "capability_rejection";
                logInfo("fallback_trigger feature=" + feature + " action=candidate_switch " +
                        markerLogFields(cand));
                continue;
              }
            }
            finishRawUpstream();
            return;
          }
          if (protocolLevelFailure) {
            // Protocol-level failure (missing endpoint / method): isolate the
            // key+protocol with a TTL probe window; never blacklist the key.
            ProviderStore(db_).markKeyProtocolFailure(
                cand.key.id, cand.protocolId,
                "protocol HTTP " + std::to_string(httpStatus) + ": " + providerMsg,
                cfg_.gateway.protocol_failure_ttl_seconds);
            previousErrorCategory = "protocol_unavailable";
            bool canContinue =
                attemptNo < maxAttempts && nowMs() < requestDeadlineMs;
            bool variant = false;
            if (canContinue) variant = enqueueProtocolFallback(cand);
            if (canContinue && (variant || !remaining.empty() || !retryQueue.empty())) {
              int delay = retryBackoffMsFor(cand);
              if (delay > 0 && !waitRetryBackoff(delay)) {
                if (shuttingDown_.load())
                  failPreCommit(503, "shutting_down", "Gateway is shutting down", "shutting_down");
                else
                  failPreCommit(499, "cancelled", "Client disconnected", "client_closed", "cancelled");
                return;
              }
              continue;
            }
          } else {
            if (authFailure || httpStatus == 408 || httpStatus == 429 || httpStatus >= 500) {
              std::string cooldown;
              if (!authFailure) cooldown = keyCooldown(httpStatus);
              ProviderStore(db_).markKeyFailure(
                  cand.key.id, cat + " HTTP " + std::to_string(httpStatus), authFailure,
                  cfg_.gateway.key_max_consecutive_failures, cooldown);
            }
            bool retryable = httpStatusRetryable(httpStatus) && attemptNo < maxAttempts &&
                             nowMs() < requestDeadlineMs &&
                             (!remaining.empty() || !retryQueue.empty());
            if (retryable) {
              previousErrorCategory = cat;
              int delay = retryBackoffMsFor(cand);
              if (delay > 0 && !waitRetryBackoff(delay)) {
                if (shuttingDown_.load())
                  failPreCommit(503, "shutting_down", "Gateway is shutting down", "shutting_down");
                else
                  failPreCommit(499, "cancelled", "Client disconnected", "client_closed", "cancelled");
                return;
              }
              continue;
            }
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
          sendHttpError(clientStatus, code, providerMsg, extra, einfo.type);
          return;
        }
      }

      // ---- Upstream 2xx or WS upgraded: from here on this attempt is committed ----
      const std::string ctype = toLower(conn->responseHeader("content-type"));
      const bool isSse = wsUpstream || ctype.find("text/event-stream") != std::string::npos;
      std::optional<IRResponse> fallbackResp;
      if (!wsUpstream && !isSse && !customProvider) {
        std::string body;
        std::string rerr;
        int64_t remMs = requestDeadlineMs - nowMs();
        int readTimeout = static_cast<int>(
            std::min<int64_t>(candIdleMs, std::max<int64_t>(1000, remMs)));
        ReadResult rr =
            conn->readAll(body, cfg_.gateway.max_upstream_response_bytes, readTimeout, rerr,
                          requestDeadlineSteadyMs, req.clientAlive);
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
        try {
          fallbackResp = parseResponse(cand.protocol, respJson, cand.upstreamModel);
        } catch (const ApiError& e) {
          completeFailure(502, e.code, e.what(), e.code);
          return;
        }
      }

      // ---- Client stream start (only for streaming clients) ----
      std::shared_ptr<StreamSink> sink;
      if (clientStreaming) {
        std::map<std::string, std::string> streamHeaders = baseHeaders;
        if (!req.wsFrames) {
          streamHeaders["Content-Type"] = "text/event-stream; charset=utf-8";
          streamHeaders["Cache-Control"] = "no-cache";
          streamHeaders["Connection"] = "keep-alive";
          streamHeaders["X-Accel-Buffering"] = "no";
        }
        try {
          sink = startStream(200, streamHeaders);
        } catch (...) {
          sink = nullptr;
        }
        if (auto bounded = std::dynamic_pointer_cast<BoundedStreamQueue>(sink)) {
          const int64_t remainingMs = std::max<int64_t>(0, requestDeadlineMs - nowMs());
          bounded->setPushDeadlineMs(steadyNowMs() + remainingMs);
        }
        if (!sink) {
          conn->cancel();
          attemptGuard.finish("cancelled", httpStatus, "cancelled",
                                     "client disconnected before stream start", false);
          MergedUsage mu =
              computeMergedUsage(Usage(), estimatePromptTokens(effectiveReq), 0, price);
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
      }

      int64_t lastDataMs = nowMs();
      StreamDecoder decoder(cand.protocol);
      StreamEncoder encoder(req.protocol, nreq.model, requestId, req.wsStreamId,
                            nreq.streamIncludeUsage);
      IRStreamAccumulator acc;
      uint64_t chunkSeq = 0;
      bool clientClosed = false;
      bool pluginAborted = false;
      bool encoderErrorEmitted = false;
      bool gotFinish = false;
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
        if (!clientStreaming) return true;
        for (const auto& o : outs) {
          const std::string& data = req.wsFrames ? o.wsFrame : o.sse;
          if (data.empty()) continue;
          if (!sink->push(data)) return false;
        }
        return true;
      };

      auto emitEvent = [&](const IREvent& ev) -> bool {
        if (!clientStreaming) return true;
        auto outs = encoder.encode(ev);
        return pushOutputs(outs);
      };

      auto emitErrorFrame = [&](int status, const std::string& message,
                                const std::string& code) -> bool {
        if (!clientStreaming || encoderErrorEmitted) return true;
        encoderErrorEmitted = true;
        auto outs = encoder.encodeError(status, message, code);
        return pushOutputs(outs);
      };

      auto processEvents = [&](std::vector<IREvent>& events) {
        for (auto& ev : events) {
          if (clientClosed || pluginAborted || gotError) break;
          acc.onEvent(ev);
          if (ev.type == IREventType::ResponseStarted) {
            if (!emitEvent(ev)) {
              clientClosed = true;
              break;
            }
          } else if (ev.type == IREventType::TextDelta ||
                     ev.type == IREventType::ReasoningDelta ||
                     ev.type == IREventType::FunctionCallArgsDelta) {
            if (clientStreaming) {
              PluginDecision cpd = plugins_.onResponseChunk(
                  pstate, requestId, protoName, irEventDeltaType(ev), ev.delta, ++chunkSeq,
                  static_cast<uint32_t>(attemptNo), false);
              if (cpd.abort) {
                pluginAborted = true;
                pluginErrorCode = cpd.errorCode;
                pluginErrorMessage = cpd.errorMessage;
                break;
              }
              if (cpd.chunkPatch) {
                if (cpd.chunkPatch->drop) continue;
                if (cpd.chunkPatch->delta) ev.delta = *cpd.chunkPatch->delta;
              }
            }
            if (!emitEvent(ev)) {
              clientClosed = true;
              break;
            }
          } else if (ev.type == IREventType::ItemStarted ||
                     ev.type == IREventType::ItemCompleted) {
            if (!emitEvent(ev)) {
              clientClosed = true;
              break;
            }
          } else if (ev.type == IREventType::UsageUpdated || ev.type == IREventType::Ping) {
            if (!emitEvent(ev)) {
              clientClosed = true;
              break;
            }
          } else if (ev.type == IREventType::ResponseCompleted) {
            gotFinish = true;
            finalStopReason = ev.stopReason;
            if (!hasMerged) {
              int64_t estPrompt = estimatePromptTokens(effectiveReq);
              IRResponse partial = acc.response();
              int64_t estCompletion = estimateOutputItemsTokens(partial.output);
              if (estCompletion == 0) estCompletion = estimateTokensForText(decoder.accumulatedText());
              lastMerged = computeMergedUsage(ev.usage, estPrompt, estCompletion, price);
              hasMerged = true;
            }
            IREvent fin = ev;
            fin.usage = lastMerged.usage;
            if (clientStreaming) {
              PluginDecision cpd = plugins_.onResponseChunk(
                  pstate, requestId, protoName, "finish", fin.stopReason, ++chunkSeq,
                  static_cast<uint32_t>(attemptNo), true);
              if (cpd.abort) {
                pluginAborted = true;
                pluginErrorCode = cpd.errorCode;
                pluginErrorMessage = cpd.errorMessage;
                break;
              }
            }
            if (!emitEvent(fin)) {
              clientClosed = true;
              break;
            }
          } else if (ev.type == IREventType::ResponseFailed) {
            gotError = true;
            finalErrorCode = ev.error.code.empty() ? ev.error.type : ev.error.code;
            finalErrorMessage =
                ev.error.message.empty() ? "Upstream stream error" : ev.error.message;
            if (!emitEvent(ev)) clientClosed = true;
            encoderErrorEmitted = true;
            break;
          }
        }
      };

      if (customProvider) {
        firstEventSeen = true;
        std::string fullBody;
        std::string rerr;
        int64_t remainingMs = std::max<int64_t>(1, requestDeadlineMs - nowMs());
        int readTimeout = static_cast<int>(
            std::min<int64_t>(requestTimeoutMs, remainingMs));
        ReadResult rr = conn->readAll(fullBody, cfg_.gateway.max_upstream_response_bytes,
                                      std::max(1000, readTimeout), rerr,
                                      requestDeadlineSteadyMs, req.clientAlive);
        if (rr == ReadResult::Error || rr == ReadResult::Timeout ||
            rr == ReadResult::Cancelled) {
          upstreamErrorCode = rr == ReadResult::Timeout ? "timeout" : "stream_interrupted";
          upstreamErrorMessage = rerr.empty() ? "Upstream read failed" : rerr;
        } else {
          Json::Value parseArg(Json::objectValue);
          parseArg["status"] = httpStatus;
          Json::Value hdrs(Json::objectValue);
          for (const auto& kv : conn->responseHeaders()) hdrs[kv.first] = kv.second;
          parseArg["headers"] = hdrs;
          parseArg["body_base64"] = base64Encode(fullBody);
          Json::Value parseCtx(Json::objectValue);
          parseCtx["requestId"] = requestId;
          parseCtx["attemptNo"] = attemptNo;
          parseCtx["model"] = nreq.model;
          parseCtx["protocol"] = protoName;
          parseCtx["stream"] = clientStreaming;
          Json::Value outEvents;
          std::string errCode, errMsg;
          bool okParse = plugins_.invokeProviderDefFn(
              customProvider->pluginId, customProvider->defIndex, "parseResponse",
              {parseArg, parseCtx}, outEvents, errCode, errMsg);
          if (!okParse) {
            gotError = true;
            finalErrorCode = errCode.empty() ? "plugin_error" : errCode;
            finalErrorMessage =
                errMsg.empty() ? "Custom provider parseResponse failed" : errMsg;
          } else {
            std::vector<IREvent> events;
            uint64_t lastSeq = 0;
            bool monotonicOk = true;
            std::string parseErr;
            if (outEvents.isArray()) {
              for (const auto& evj : outEvents) {
                IREvent ev;
                if (!irEventFromJson(evj, ev, parseErr)) {
                  monotonicOk = false;
                  break;
                }
                if (ev.sequence != 0) {
                  if (ev.sequence <= lastSeq) {
                    monotonicOk = false;
                    break;
                  }
                  lastSeq = ev.sequence;
                } else {
                  ev.sequence = ++lastSeq;
                }
                events.push_back(std::move(ev));
              }
            } else {
              monotonicOk = false;
              parseErr = "parseResponse must return an array of events";
            }
            if (!monotonicOk) {
              gotError = true;
              finalErrorCode = "plugin_invalid_event_sequence";
              finalErrorMessage = parseErr.empty() ? "plugin events must have monotonic sequence"
                                                   : parseErr;
            } else {
              processEvents(events);
            }
          }
        }
      } else if (fallbackResp) {
        firstEventSeen = true;
        auto events = irResponseToEvents(*fallbackResp);
        processEvents(events);
      } else {
        while (true) {
          if (req.clientAlive && !req.clientAlive()) {
            clientClosed = true;
            conn->cancel();
            break;
          }
          if (clientStreaming && sink && sink->isClosed()) {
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
          if (nowMs() - lastDataMs > candIdleMs) {
            upstreamErrorCode = "timeout";
            upstreamErrorMessage = "Upstream stream idle timeout exceeded";
            conn->cancel();
            break;
          }
          int64_t slice = std::min<int64_t>(
              {250, std::max<int64_t>(1, requestDeadlineMs - nowMs()),
               static_cast<int64_t>(candIdleMs)});
          if (slice < 1) slice = 1;
          std::vector<IREvent> events;
          ReadResult rr = ReadResult::Timeout;
          std::string rerr;
          if (wsUpstream) {
            std::string frame;
            bool isText = false;
            rr = conn->readWebSocketFrameUntil(frame, isText, static_cast<int>(slice),
                                               requestDeadlineSteadyMs, rerr);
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
            rr = conn->readBodyUntil(chunk, cfg_.gateway.max_upstream_chunk_bytes,
                                     static_cast<int>(slice), requestDeadlineSteadyMs, rerr);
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
            if (clientStreaming && sink->isClosed()) clientClosed = true;
            else if (sink && sink->isClosed()) clientClosed = true;
            else {
              upstreamErrorCode = "network";
              upstreamErrorMessage = "Upstream request cancelled";
            }
            break;
          }
          if (rr == ReadResult::Error) {
            upstreamErrorCode = "stream_interrupted";
            upstreamErrorMessage = rerr.empty() ? "Upstream read error" : rerr;
            break;
          }
        }
      }

      bool success = gotFinish && !gotError && !clientClosed && !pluginAborted &&
                     upstreamErrorMessage.empty();
      if (success) {
        IRResponse irResp = acc.response();
        irResp.finishReason = finalStopReason.empty() ? irResp.finishReason : finalStopReason;
        if (!hasMerged) {
          int64_t estPrompt = estimatePromptTokens(effectiveReq);
          int64_t estCompletion = estimateOutputItemsTokens(irResp.output);
          if (estCompletion == 0) estCompletion = estimateTokensForText(decoder.accumulatedText());
          Usage usage = irResp.usage.hasAnyProviderUsage() ? irResp.usage : decoder.usage();
          lastMerged = computeMergedUsage(usage, estPrompt, estCompletion, price);
          hasMerged = true;
        }
        irResp.usage = lastMerged.usage;
        if (wsUpstream) conn->sendWebSocketClose();
        if (wsUpstream) {
          if (wsProbe) {
            logInfo("capability_marker_probe_success feature=websocket " +
                    markerLogFields(cand));
          }
          markerStore.clear(cand.account.id, cand.key.id, cand.upstreamModel, cand.protocolId,
                            "websocket");
          if (wsProbe) {
            logInfo("capability_marker_cleared feature=websocket " + markerLogFields(cand));
          }
        }
        if (streamingProbe) {
          markerStore.clear(cand.account.id, cand.key.id, cand.upstreamModel, cand.protocolId,
                            "streaming");
          logInfo("capability_marker_probe_success feature=streaming " +
                  markerLogFields(cand));
          logInfo("capability_marker_cleared feature=streaming " + markerLogFields(cand));
        }
        std::string streamingMode = "native";
        if (clientStreaming) {
          if (fallbackResp.has_value()) streamingMode = "synthesized";
        } else if (!fallbackResp.has_value() && !wsUpstream) {
          streamingMode = "aggregated";
        }
        logInfo("request_path transport=" + std::string(wsUpstream ? "ws" : "http") +
                " streaming_mode=" + streamingMode +
                " client_stream=" + (clientStreaming ? "true" : "false") + " " +
                markerLogFields(cand));
        sessionCall.success(db_, cfg_.session.ttl_hours);
        attemptGuard.finish("succeeded", httpStatus, "", "", true);
        {
          ProviderStore ps(db_);
          ps.markKeySuccess(cand.key.id);
          ps.markKeyProtocolSuccess(cand.key.id, cand.protocolId);
        }
        SettlementInput si;
        si.requestStatus = "succeeded";
        si.finishReason = irResp.finishReason;
        si.clientStatusCode = 200;
        si.committed = true;
        si.usage.promptTokens = lastMerged.tokens.promptTokens;
        si.usage.completionTokens = lastMerged.tokens.completionTokens;
        si.usage.cacheReadTokens = lastMerged.tokens.cacheReadTokens;
        si.usage.cacheWriteTokens = lastMerged.tokens.cacheWriteTokens;
        si.usage.reasoningTokens = lastMerged.tokens.reasoningTokens;
        si.actualMicros = lastMerged.userCostMicros;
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
            dumpJson(buildBillingMetadata(requestId, nreq.model, price, cand.protocol, lastMerged,
                                          irResp.finishReason));
        std::function<void()> sessionCommit;
        if (sessionsEnabled && !sessionId.empty()) {
          std::vector<IRItem> assistantItems = irResp.output;
          sessionCommit = [&, assistantItems, replaceActive = replaceSessionActive,
                           effectiveItems = effectiveContextForCommit,
                           currentItems = nreq.input]() {
            sessionStore.commitTurnItemsInTx(sessionId, auth.userId, protoName, nreq.model,
                                             sessionTitle(nreq), currentItems, assistantItems,
                                             replaceActive, effectiveItems,
                                             cfg_.session.ttl_hours);
          };
        }
        finalize(si, sessionCommit);
        // ResponseComplete observation phase (after settlement, read-only).
        {
          ExtensionHostContext completeCtx;
          completeCtx.requestId = requestId;
          completeCtx.attemptNo = static_cast<uint32_t>(attemptNo);
          completeCtx.userId = auth.userId;
          completeCtx.model = nreq.model;
          completeCtx.protocol = protoName;
          completeCtx.sessionId = sessionId;
          completeCtx.stream = clientStreaming;
          completeCtx.accountId = cand.account.id;
          completeCtx.templateId = cand.tpl.id;
          completeCtx.providerProtocol = upProto;
          completeCtx.providerModel = cand.upstreamModel;
          Json::Value summary(Json::objectValue);
          summary["request_id"] = requestId;
          summary["status"] = si.requestStatus;
          summary["stop_reason"] = irResp.finishReason;
          summary["model"] = nreq.model;
          summary["usage"] = [&]() {
            Json::Value u(Json::objectValue);
            u["prompt_tokens"] = static_cast<Json::Int64>(lastMerged.tokens.promptTokens);
            u["completion_tokens"] =
                static_cast<Json::Int64>(lastMerged.tokens.completionTokens);
            u["total_tokens"] = static_cast<Json::Int64>(lastMerged.tokens.promptTokens +
                                                         lastMerged.tokens.completionTokens);
            u["cache_read_tokens"] = static_cast<Json::Int64>(lastMerged.tokens.cacheReadTokens);
            u["cache_write_tokens"] =
                static_cast<Json::Int64>(lastMerged.tokens.cacheWriteTokens);
            u["reasoning_tokens"] = static_cast<Json::Int64>(lastMerged.tokens.reasoningTokens);
            return u;
          }();
          summary["billing"] = [&]() {
            Json::Value b(Json::objectValue);
            b["amount_micros"] = static_cast<Json::Int64>(lastMerged.userCostMicros);
            b["currency"] = "USD";
            return b;
          }();
          // The snapshot keeps the historical "capabilities" key name but now
          // describes the actual outbound path rather than predicted feature
          // flags.
          Json::Value capInfo(Json::objectValue);
          capInfo["outbound_transport"] = wsUpstream ? "ws" : "http";
          capInfo["streaming_mode"] = streamingMode;
          summary["capabilities"] = capInfo;
          plugins_.invokePhase(ExtensionPhase::ResponseComplete, pstate, pmeta, completeCtx,
                               &summary);
        }
        if (req.protocol == Protocol::OpenAIResponses) {
          StoredResponseState st;
          st.items = effectiveContextForCommit;
          for (const auto& item : irResp.output) st.items.push_back(item);
          st.store = nreq.store;
          st.connectionId = req.wsConnectionId;
          st.createdAtMs = nowMs();
          storeResponseState("resp_" + requestId, std::move(st));
        }
        if (clientStreaming) {
          sink->finish();
        } else {
          Json::Value clientResp = encodeResponse(req.protocol, irResp, nreq.model, requestId);
          HttpResult hr;
          hr.status = 200;
          hr.contentType = "application/json";
          hr.body = dumpJson(clientResp);
          hr.headers = baseHeaders;
          finish(std::move(hr));
        }
        return;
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
      int errStatus = (errorCategory == "timeout" || errorCategory == "ttft_timeout") ? 504 : 502;
      if (streamingProbe) {
        markerStore.mark(cand.account.id, cand.key.id, cand.upstreamModel, cand.protocolId,
                         "streaming", candFp, markerTtl, errorMessage);
        logInfo("capability_marker_probe_failure feature=streaming " + markerLogFields(cand));
      }
      if (wsProbe) {
        markerStore.mark(cand.account.id, cand.key.id, cand.upstreamModel, cand.protocolId,
                         "websocket", candFp, markerTtl, errorMessage);
        logInfo("capability_marker_probe_failure feature=websocket " + markerLogFields(cand));
      }
      if (clientStreaming && !clientClosed && !encoderErrorEmitted) {
        if (!emitErrorFrame(errStatus, errorMessage, clientErrorCode)) clientClosed = true;
      }
      MergedUsage mu = computeMergedUsage(decoder.usage(), estimatePromptTokens(effectiveReq),
                                          estimateTokensForText(decoder.accumulatedText()), price);
      attemptGuard.finish(clientClosed ? "cancelled" : "committed_error",
                                 httpStatus, errorCategory, errorMessage, true);
      if (!clientClosed && !pluginAborted) {
        ProviderStore(db_).markKeyFailure(
            cand.key.id, errorCategory + ": " + sanitizeForLog(errorMessage, 200), false,
            cfg_.gateway.key_max_consecutive_failures, isoAfterSeconds(cfg_.gateway.cooldown_seconds));
      }
      SettlementInput si;
      si.requestStatus = clientClosed ? "cancelled" : requestStatus;
      si.finishReason = finalStopReason;
      si.errorCategory = errorCategory;
      si.errorMessage = sanitizeForLog(errorMessage, 300);
      si.clientStatusCode = clientClosed ? 499 : (clientStreaming ? 200 : errStatus);
      si.committed = clientStreaming;
      si.usage.promptTokens = mu.tokens.promptTokens;
      si.usage.completionTokens = mu.tokens.completionTokens;
      si.usage.cacheReadTokens = mu.tokens.cacheReadTokens;
      si.usage.cacheWriteTokens = mu.tokens.cacheWriteTokens;
      si.usage.reasoningTokens = mu.tokens.reasoningTokens;
      si.actualMicros = mu.userCostMicros;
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
      if (clientStreaming) {
        if (clientClosed) sink->abort();
        else sink->finish();
      } else {
        sendHttpError(errStatus, clientErrorCode.empty() ? "upstream_error" : clientErrorCode,
                      errorMessage);
      }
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
  } catch (const std::exception&) {
    if (!settled) {
      failPreCommit(500, "internal_error", "Internal gateway error", "internal_error");
    }
    return;
  }
}

GatewayExecutor::ManualCompactionResult GatewayExecutor::compactSessionManually(
    const std::string& sessionId) {
  ManualCompactionResult result;
  SessionStore sessions(db_);
  auto session = sessions.getSessionById(sessionId);
  if (!session) {
    result.found = false;
    result.error = "Session not found";
    return result;
  }
  std::vector<IRItem> items = sessions.activeItems(sessionId);
  result.beforeItems = countContextItems(items);
  result.afterItems = result.beforeItems;
  if (items.size() < 2) {
    result.ok = true;
    result.level = "none";
    return result;
  }

  SettingsStore settingsStore(db_);
  CompactionConfig ccfg = settingsStore.getCompactionConfig(cfg_.session.compaction);

  IRRequest requestTemplate;
  requestTemplate.sourceProtocol = Protocol::OpenAIChat;
  Protocol sessionProto = Protocol::OpenAIChat;
  if (tryParseProtocolName(session->protocol, sessionProto)) {
    requestTemplate.sourceProtocol = sessionProto;
  }
  requestTemplate.model = session->model;
  std::optional<Candidate> primary;
  if (!session->model.empty()) {
    Router router(db_, cfg_, modelDiscovery(cfg_, masterKey_));
    RouteSelection selection = router.selectCandidates(session->userId, requestTemplate, false,
                                                       sessionId);
    if (!selection.candidates.empty()) primary = selection.candidates.front();
  }
  bool responsesLevelsAllowed = false;
  if (primary) {
    Json::Value effCfg(Json::objectValue);
    if (!tryParseJson(primary->tpl.configJson, effCfg) || !effCfg.isObject()) {
      effCfg = Json::Value(Json::objectValue);
    }
    applyEffectiveCompactionConfig(ccfg, effCfg);
    responsesLevelsAllowed = primary->protocol == Protocol::OpenAIResponses;
  }

  std::string credentialId;
  {
    IdentityStore identity(db_);
    for (const auto& c : identity.listCredentials(session->userId)) {
      if (c.status == "active") {
        credentialId = c.id;
        break;
      }
    }
  }

  RotationContext rotation{sessionId, sessionId};
  if (primary) {
    rotation.accountId = primary->account.id;
    rotation.model = primary->upstreamModel;
    rotation.limit = ccfg.max_requests;
  }
  CompactionOperators ops = buildCompactionOperators(
      ccfg, session->userId, credentialId, requestTemplate, primary, rotation);
  int cut = chooseCompactionCut(items, ccfg);
  if (cut < 2) {
    result.ok = true;
    result.level = "none";
    return result;
  }
  std::vector<IRItem> segment(items.begin(), items.begin() + cut);
  SegmentCompressionResult seg =
      compressSegment(segment, ccfg, responsesLevelsAllowed, ops);
  if (!seg.ok) {
    result.ok = false;
    result.failOpen = true;
    result.warning = seg.warning;
    result.error = seg.warning.empty() ? "compaction failed" : seg.warning;
    return result;
  }

  std::vector<IRItem> newItems;
  newItems.reserve(items.size() - static_cast<size_t>(cut) + 1);
  newItems.push_back(seg.item);
  for (size_t i = static_cast<size_t>(cut); i < items.size(); ++i) {
    newItems.push_back(items[i]);
  }
  std::string prefixHash = hashItemPrefix(items, static_cast<size_t>(cut));

  try {
    Transaction txn(db_);
    sessions.commitTurnItemsInTx(sessionId, session->userId, session->protocol, session->model,
                                 session->title, {}, {}, true, newItems,
                                 cfg_.session.ttl_hours);
    txn.commit();
  } catch (const std::exception& e) {
    result.ok = false;
    result.error = std::string("failed to persist compacted session: ") + e.what();
    return result;
  }
  if (cfg_.session.enabled) {
    CompactionCacheStore cacheStore(db_);
    cacheStore.upsert(session->userId, sessionId, cut, prefixHash, seg.item,
                      compactionLevelName(seg.level), ccfg.cache_ttl_hours);
  }
  result.ok = true;
  result.level = compactionLevelName(seg.level);
  result.afterItems = countContextItems(newItems);
  result.replacedCount = cut;
  logInfo("compaction manual session=" + sessionId + " user=" + session->userId + " level=" +
          result.level + " before=" + std::to_string(result.beforeItems) + " after=" +
          std::to_string(result.afterItems));
  return result;
}

} // namespace mr
