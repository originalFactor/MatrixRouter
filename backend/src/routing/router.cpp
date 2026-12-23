#include "matrixrouter/routing/router.h"

#include <algorithm>
#include <map>
#include <random>
#include <set>

#include "matrixrouter/accounting/pricing.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/protocol/protocol.h"

namespace mr {
namespace {

template <typename T, typename WeightFn>
std::vector<T> weightedShuffle(std::vector<T> items, WeightFn weightFn) {
  std::vector<T> out;
  out.reserve(items.size());
  if (items.empty()) return out;
  std::random_device rd;
  std::mt19937_64 rng((static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(nowMs()));
  while (!items.empty()) {
    uint64_t total = 0;
    for (const auto& it : items) total += std::max<uint64_t>(1, weightFn(it));
    std::uniform_int_distribution<uint64_t> dist(1, total);
    uint64_t pick = dist(rng);
    uint64_t acc = 0;
    size_t chosen = 0;
    for (size_t i = 0; i < items.size(); ++i) {
      acc += std::max<uint64_t>(1, weightFn(items[i]));
      if (pick <= acc) {
        chosen = i;
        break;
      }
    }
    out.push_back(std::move(items[chosen]));
    items.erase(items.begin() + static_cast<std::ptrdiff_t>(chosen));
  }
  return out;
}

bool containsString(const std::vector<std::string>& v, const std::string& s) {
  return std::find(v.begin(), v.end(), s) != v.end();
}

} // namespace

Router::Router(SqliteDb& db, const Config& cfg) : db_(db), cfg_(cfg) {}

ProviderTemplate Router::resolveTemplate(const ProviderTemplate& t,
                                         const ProviderTemplate* defaultTpl) {
  if (!defaultTpl || t.id == "default") return t;
  ProviderTemplate r = t;
  if (r.baseUrl.empty() || r.baseUrl == "http://localhost") r.baseUrl = defaultTpl->baseUrl;
  if (r.authStyle.empty()) r.authStyle = defaultTpl->authStyle;

  // Capabilities are never inherited from the default template: a template
  // that does not declare a capability must not silently gain it (the default
  // seed enables vision/reasoning/websocket etc., which would defeat gating).
  {
    Json::Value caps;
    if (tryParseJson(t.capabilitiesJson, caps) && caps.isObject()) {
      r.capabilitiesJson = dumpJson(caps);
    } else {
      r.capabilitiesJson = "{}";
    }
  }

  Json::Value mergedMapping(Json::objectValue);
  if (tryParseJson(defaultTpl->modelMappingJson, mergedMapping) && !mergedMapping.isObject()) {
    mergedMapping = Json::Value(Json::objectValue);
  }
  Json::Value mapping;
  if (tryParseJson(t.modelMappingJson, mapping) && mapping.isObject()) {
    for (const auto& name : mapping.getMemberNames()) mergedMapping[name] = mapping[name];
  }
  r.modelMappingJson = dumpJson(mergedMapping);

  Json::Value mergedHeaders(Json::objectValue);
  if (tryParseJson(defaultTpl->nonsecretHeadersJson, mergedHeaders) &&
      !mergedHeaders.isObject()) {
    mergedHeaders = Json::Value(Json::objectValue);
  }
  Json::Value headers;
  if (tryParseJson(t.nonsecretHeadersJson, headers) && headers.isObject()) {
    for (const auto& name : headers.getMemberNames()) mergedHeaders[name] = headers[name];
  }
  r.nonsecretHeadersJson = dumpJson(mergedHeaders);
  return r;
}

Json::Value Router::parseCapabilitiesJson(const std::string& json) {
  Json::Value v;
  if (!tryParseJson(json, v) || !v.isObject()) return Json::Value(Json::objectValue);
  return v;
}

CapabilitySet Router::capabilitiesFromJson(const Json::Value& caps) {
  CapabilitySet c;
  if (!caps.isObject()) return c;
  c.streaming = jsonBool(caps, "streaming", true);
  c.tools = jsonBool(caps, "tools", true);
  c.jsonMode = jsonBool(caps, "json_mode", true);
  c.jsonSchema = jsonBool(caps, "json_schema", false);
  c.reasoning = jsonBool(caps, "reasoning", false);
  c.vision = jsonBool(caps, "vision", false);
  c.websocket = jsonBool(caps, "websocket", false);
  c.nativeCompaction = jsonBool(caps, "native_compaction", false);
  c.maxContextTokens = jsonInt64(caps, "max_context_tokens", 0);
  if (caps["models"].isArray()) {
    for (const auto& m : caps["models"]) {
      if (m.isString() && !m.asString().empty()) c.models.push_back(m.asString());
    }
  }
  return c;
}

bool Router::templateSupports(const Json::Value& capsJson, const IRRequest& req,
                              Protocol targetProto, bool wsClient, bool allowWsHttpFallback,
                              std::string* reason) {
  CapabilitySet caps = capabilitiesFromJson(capsJson);
  CapabilityRequirements needs = capabilityRequirements(req);
  if (!protocolSupportsRequirements(targetProto, needs)) {
    if (reason) *reason = "protocol cannot express requested parameters";
    return false;
  }
  if (needs.streaming && !caps.streaming) {
    if (reason) *reason = "streaming not supported";
    return false;
  }
  if (needs.tools && !caps.tools) {
    if (reason) *reason = "tools not supported";
    return false;
  }
  if (needs.jsonMode && !caps.jsonMode) {
    if (reason) *reason = "json_mode not supported";
    return false;
  }
  if (needs.jsonSchema && !caps.jsonSchema) {
    if (reason) *reason = "json_schema not supported";
    return false;
  }
  if (needs.vision && !caps.vision) {
    if (reason) *reason = "vision not supported";
    return false;
  }
  if (needs.reasoning && !caps.reasoning) {
    if (reason) *reason = "reasoning not supported";
    return false;
  }
  if (wsClient) {
    if (targetProto == Protocol::OpenAIResponses) {
      if (!caps.websocket && !allowWsHttpFallback) {
        if (reason) *reason = "websocket not supported and HTTP fallback disabled";
        return false;
      }
    } else if (!allowWsHttpFallback) {
      // Chat Completions and Anthropic egress only support HTTP/SSE.
      if (reason) *reason = "HTTP/SSE fallback disabled for non-Responses upstream";
      return false;
    }
  }
  return true;
}

RouteSelection Router::selectCandidates(const std::string& userId, const IRRequest& req,
                                        bool wsClient) {
  ProviderStore store(db_);
  RouteSelection selection;

  // 1. Select the most specific enabled routing policy.
  int bestScore = -1;
  std::string bestUpdated;
  for (const auto& p : store.listEnabledRoutingPolicies()) {
    bool userOk = false;
    if (p.scope == "global" || p.scope == "model") {
      userOk = true;
    } else if (p.scope == "user" || p.scope == "user_model") {
      userOk = (p.userId == userId);
    }
    if (!userOk) continue;
    bool patternOk = true;
    if (p.scope == "model" || p.scope == "user_model") {
      patternOk = globMatch(p.modelPattern, req.model);
    } else if (p.scope == "user" && p.modelPattern != "*" && !p.modelPattern.empty()) {
      patternOk = globMatch(p.modelPattern, req.model);
    }
    if (!patternOk) continue;
    bool exact = (p.modelPattern.find('*') == std::string::npos);
    int score = 0;
    if (p.scope == "user_model") score = 40 + (exact ? 2 : 1);
    else if (p.scope == "user") score = 30 + (p.modelPattern == "*" ? 0 : (exact ? 2 : 1));
    else if (p.scope == "model") score = 20 + (exact ? 2 : 1);
    else score = 10;
    if (!selection.hasExplicitPolicy || score > bestScore ||
        (score == bestScore && p.updatedAt > bestUpdated)) {
      selection.policy = p;
      selection.hasExplicitPolicy = true;
      bestScore = score;
      bestUpdated = p.updatedAt;
    }
  }
  if (!selection.hasExplicitPolicy) {
    selection.policy.name = "default";
    selection.policy.strategy = "priority_weighted";
    selection.policy.maxAttempts = cfg_.gateway.default_max_attempts;
    selection.policy.modelPattern = "*";
  }
  if (selection.policy.maxAttempts < 1) {
    selection.policy.maxAttempts = cfg_.gateway.default_max_attempts;
  }

  // Optional policy constraints from config_json.
  std::vector<std::string> allowedProtocols;
  std::vector<std::string> allowedAccounts;
  std::vector<std::string> excludedAccounts;
  {
    Json::Value cfgJson;
    if (tryParseJson(selection.policy.configJson, cfgJson) && cfgJson.isObject()) {
      auto readList = [&](const char* key, std::vector<std::string>& out) {
        if (cfgJson[key].isArray()) {
          for (const auto& v : cfgJson[key]) {
            if (v.isString()) out.push_back(v.asString());
          }
        }
      };
      readList("allowed_protocols", allowedProtocols);
      readList("allowed_accounts", allowedAccounts);
      readList("exclude_accounts", excludedAccounts);
    }
  }

  // 2. Load templates and active accounts/keys.
  std::map<std::string, ProviderTemplate> templates;
  for (const auto& t : store.listTemplates()) templates[t.id] = t;
  const ProviderTemplate* defaultTpl = nullptr;
  if (auto dit = templates.find("default"); dit != templates.end()) {
    defaultTpl = &dit->second;
  }

  std::string now = nowIso();
  struct AccountEntry {
    ProviderAccount account;
    ProviderTemplate tpl;
    CapabilitySet caps;
    std::string upstreamModel;
    std::vector<ProviderKey> keys;
    Protocol proto = Protocol::OpenAIChat;
  };
  std::vector<AccountEntry> eligible;

  for (const auto& account : store.listAccounts()) {
    if (account.status != "active") continue;
    if (!allowedAccounts.empty() && !containsString(allowedAccounts, account.id)) continue;
    if (containsString(excludedAccounts, account.id)) continue;
    auto tit = templates.find(account.templateId);
    if (tit == templates.end()) continue;
    const ProviderTemplate resolved = resolveTemplate(tit->second, defaultTpl);
    const ProviderTemplate& tpl = resolved;
    Protocol proto;
    bool builtinProtocol = tryParseProtocolName(tpl.protocol, proto);
    std::vector<std::string> pluginModels;
    std::string pluginEndpointTemplate;
    if (!builtinProtocol) {
      if (pluginProtocolResolver_) {
        Protocol wire;
        if (pluginProtocolResolver_(tpl.protocol, wire, pluginModels, pluginEndpointTemplate)) {
          proto = wire;
          builtinProtocol = true;
        }
      }
      if (!builtinProtocol) continue;
    }
    if (!allowedProtocols.empty() && !containsString(allowedProtocols, tpl.protocol)) continue;

    Json::Value capsJson = parseCapabilitiesJson(tpl.capabilitiesJson);
    CapabilitySet caps = capabilitiesFromJson(capsJson);
    Json::Value mapping;
    if (!tryParseJson(tpl.modelMappingJson, mapping) || !mapping.isObject()) {
      mapping = Json::Value(Json::objectValue);
    }
    std::string upstreamModel = mapModelForTemplate(mapping, req.model);
    if (!pluginModels.empty()) {
      for (const auto& m : pluginModels) caps.models.push_back(m);
    }
    if (!caps.models.empty()) {
      bool allowed = containsString(caps.models, req.model) ||
                     containsString(caps.models, upstreamModel) || mapping.isMember(req.model);
      if (!allowed) continue;
    }
    if (!templateSupports(capsJson, req, proto, wsClient, cfg_.gateway.allow_ws_http_fallback)) {
      continue;
    }
    std::vector<ProviderKey> usableKeys;
    for (const auto& k : store.listKeys(account.id)) {
      if (k.status != "active") continue;
      if (!k.cooldownUntil.empty() && k.cooldownUntil > now) continue;
      usableKeys.push_back(k);
    }
    if (usableKeys.empty()) continue;
    AccountEntry entry;
    entry.account = account;
    entry.tpl = tpl;
    entry.caps = caps;
    entry.upstreamModel = upstreamModel;
    entry.keys = std::move(usableKeys);
    entry.proto = proto;
    eligible.push_back(std::move(entry));
  }

  // 3. Order accounts by priority ascending; weighted shuffle within equal priority.
  std::sort(eligible.begin(), eligible.end(),
            [](const AccountEntry& a, const AccountEntry& b) {
              if (a.account.priority != b.account.priority) {
                return a.account.priority < b.account.priority;
              }
              return a.account.createdAt < b.account.createdAt;
            });

  std::vector<AccountEntry> ordered;
  size_t i = 0;
  while (i < eligible.size()) {
    size_t j = i;
    while (j < eligible.size() &&
           eligible[j].account.priority == eligible[i].account.priority) {
      ++j;
    }
    std::vector<AccountEntry> group(eligible.begin() + static_cast<std::ptrdiff_t>(i),
                                    eligible.begin() + static_cast<std::ptrdiff_t>(j));
    auto shuffled = weightedShuffle(std::move(group), [](const AccountEntry& e) -> uint64_t {
      return static_cast<uint64_t>(std::max(1, e.account.weight));
    });
    for (auto& e : shuffled) ordered.push_back(std::move(e));
    i = j;
  }

  for (auto& entry : ordered) {
    auto keys = weightedShuffle(std::move(entry.keys), [](const ProviderKey& k) -> uint64_t {
      return static_cast<uint64_t>(std::max(1, k.weight));
    });
    Protocol proto = entry.proto;
    bool useWs = wsClient && entry.caps.websocket && proto == Protocol::OpenAIResponses;
    for (auto& key : keys) {
      Candidate c;
      c.tpl = entry.tpl;
      c.account = entry.account;
      c.key = std::move(key);
      c.upstreamModel = entry.upstreamModel;
      c.protocol = proto;
      c.useWebSocket = useWs;
      selection.candidates.push_back(std::move(c));
    }
  }
  return selection;
}

} // namespace mr
