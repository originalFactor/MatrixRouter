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

bool capabilityBool(const Json::Value& caps, const char* key, const char* alias, bool def) {
  if (caps.isMember(key) && caps[key].isBool()) return caps[key].asBool();
  if (alias && caps.isMember(alias) && caps[alias].isBool()) return caps[alias].asBool();
  return def;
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
  // Accept both "streaming" (canonical) and legacy "stream" (seeds/frontend).
  c.streaming = capabilityBool(caps, "streaming", "stream", true);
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

  // 2. Resolve materialized effective configs from the cached catalog, then
  //    filter by live key health / protocol health per request.
  auto catalog = getProviderCatalog(db_, cfg_);
  auto allKeys = store.listAllKeys();
  std::map<std::string, ProviderKey> keyById;
  std::map<std::string, std::vector<ProviderKey>> keysByAccount;
  for (const auto& k : allKeys) {
    keyById[k.id] = k;
    keysByAccount[k.accountId].push_back(k);
  }
  const std::string now = nowIso();
  auto unavailable = store.listUnavailableProtocols(now);
  const Protocol inboundWire = req.sourceProtocol;

  struct CandidateEntry {
    Candidate cand;
    uint64_t weight = 1;
    int priority = 100;
    bool direct = false;
    int healthFailures = 0;
    std::string createdAt;
  };
  std::vector<CandidateEntry> entries;

  for (const auto& account : catalog->accounts) {
    if (account.status != "active") continue;
    if (!allowedAccounts.empty() && !containsString(allowedAccounts, account.id)) continue;
    if (containsString(excludedAccounts, account.id)) continue;
    auto kit = keysByAccount.find(account.id);
    if (kit == keysByAccount.end()) continue;

    for (const auto& freshKey : kit->second) {
      if (freshKey.status != "active") continue;
      if (!freshKey.cooldownUntil.empty() && freshKey.cooldownUntil > now) continue;
      auto effIt = catalog->keys.find(freshKey.id);
      if (effIt == catalog->keys.end()) continue;
      const EffectiveProviderConfig& eff = effIt->second;
      if (eff.baseUrls.empty()) continue; // provider must have a URL

      Json::Value capsJson = Router::parseCapabilitiesJson(eff.materializedTemplate.capabilitiesJson);
      CapabilitySet caps = Router::capabilitiesFromJson(capsJson);

      struct ProtocolOption {
        std::string choice;
        Protocol wire = Protocol::OpenAIChat;
        bool direct = false;
        bool websocket = false;
        std::vector<std::string> pluginModels;
        std::string upstreamModel;
      };
      std::vector<ProtocolOption> usable;
      std::string upstreamModel = req.model;

      for (const auto& rawChoice : eff.protocols) {
        std::string choice = canonicalProtocolChoice(rawChoice);
        if (choice.empty()) continue;
        auto uit = unavailable.find(freshKey.id);
        if (uit != unavailable.end() && uit->second.count(choice)) continue;
        bool direct = false;
        Protocol wire = Protocol::OpenAIChat;
        bool builtin = parseProtocolChoice(choice, wire);
        direct = builtin && wire == inboundWire;
        std::vector<std::string> pluginModels;
        std::string endpointTemplate;
        if (!builtin) {
          if (!pluginProtocolResolver_) continue;
          if (!pluginProtocolResolver_(choice, wire, pluginModels, endpointTemplate)) continue;
          direct = (wire == inboundWire);
        }
        if (!allowedProtocols.empty()) {
          bool allowed = containsString(allowedProtocols, choice) ||
                         containsString(allowedProtocols, rawChoice) ||
                         containsString(allowedProtocols, protocolChoiceForWire(wire)) ||
                         containsString(allowedProtocols, protocolName(wire)) ||
                         containsString(allowedProtocols, protocolWireNameForChoice(choice));
          if (!allowed) continue;
        }
        if (!templateSupports(capsJson, req, wire, wsClient,
                              cfg_.gateway.allow_ws_http_fallback)) {
          continue;
        }

        // Model filter: effective key/provider models, with plugin-provided
        // model list additive when the provider layer does not restrict.
        std::string upstream;
        bool allowed = false;
        if (!eff.models.empty()) {
          allowed = modelListAllows(eff.models, req.model, eff.modelMapping, upstream);
        }
        if (!allowed && !pluginModels.empty()) {
          std::vector<ModelEntry> pm;
          pm.reserve(pluginModels.size());
          for (const auto& m : pluginModels) pm.push_back(ModelEntry{m, ""});
          std::string up2;
          if (modelListAllows(pm, req.model, eff.modelMapping, up2)) {
            allowed = true;
            upstream = up2;
          }
        }
        if (!allowed && eff.models.empty() && pluginModels.empty()) {
          allowed = modelListAllows({}, req.model, eff.modelMapping, upstream);
        }
        if (!allowed) continue;

        ProtocolOption opt;
        opt.choice = choice;
        opt.wire = wire;
        opt.direct = direct;
        opt.websocket = wsClient && caps.websocket && wire == Protocol::OpenAIResponses;
        opt.pluginModels = pluginModels;
        opt.upstreamModel = upstream;
        if (usable.empty()) upstreamModel = upstream;
        usable.push_back(std::move(opt));
      }
      if (usable.empty()) continue;

      size_t primaryIdx = 0;
      for (size_t i = 0; i < usable.size(); ++i) {
        if (usable[i].wire == inboundWire) {
          primaryIdx = i;
          break;
        }
      }
      std::vector<ProtocolOption> ordered;
      ordered.reserve(usable.size());
      ordered.push_back(usable[primaryIdx]);
      for (size_t i = 0; i < usable.size(); ++i) {
        if (i != primaryIdx) ordered.push_back(usable[i]);
      }
      const ProtocolOption& primary = ordered.front();

      Candidate c;
      c.tpl = eff.materializedTemplate;
      c.tpl.baseUrl = eff.baseUrls.front();
      c.tpl.authStyle = eff.authStyle;
      c.tpl.protocol = primary.choice;
      c.account = account;
      c.key = freshKey;
      c.upstreamModel = primary.upstreamModel.empty() ? upstreamModel : primary.upstreamModel;
      c.protocol = primary.wire;
      c.protocolId = primary.choice;
      c.inboundProtocol = inboundWire;
      c.directProtocol = (primary.wire == inboundWire);
      for (const auto& o : ordered) {
        c.protocolChoices.push_back(o.choice);
        c.protocolWires.push_back(o.wire);
      }
      c.baseUrls = eff.baseUrls;
      c.authStyle = eff.authStyle;
      c.useWebSocket = primary.websocket;

      CandidateEntry entry;
      entry.weight = static_cast<uint64_t>(std::max(1, account.weight)) *
                     static_cast<uint64_t>(std::max(1, freshKey.weight));
      entry.priority = account.priority;
      entry.direct = c.directProtocol;
      entry.healthFailures = std::max(0, freshKey.consecutiveFailures);
      entry.createdAt = account.createdAt;
      entry.cand = std::move(c);
      entries.push_back(std::move(entry));
    }
  }

  // 3. Sort key order:
  //    (1) priority ascending (explicit intent; protocol preference never
  //        overrides priority),
  //    (2) direct outbound == inbound first,
  //    (3) lower consecutive-failure health count first,
  //    (4) weighted shuffle inside equal (priority, direct, health) groups by
  //        account.weight * key.weight.
  std::sort(entries.begin(), entries.end(), [](const CandidateEntry& a, const CandidateEntry& b) {
    if (a.priority != b.priority) return a.priority < b.priority;
    if (a.direct != b.direct) return a.direct > b.direct;
    if (a.healthFailures != b.healthFailures) return a.healthFailures < b.healthFailures;
    return a.createdAt < b.createdAt;
  });
  std::vector<CandidateEntry> orderedEntries;
  size_t i = 0;
  while (i < entries.size()) {
    size_t j = i;
    while (j < entries.size() && entries[j].priority == entries[i].priority &&
           entries[j].direct == entries[i].direct &&
           entries[j].healthFailures == entries[i].healthFailures) {
      ++j;
    }
    std::vector<CandidateEntry> group(entries.begin() + static_cast<std::ptrdiff_t>(i),
                                      entries.begin() + static_cast<std::ptrdiff_t>(j));
    auto shuffled = weightedShuffle(std::move(group),
                                    [](const CandidateEntry& e) -> uint64_t { return e.weight; });
    for (auto& e : shuffled) orderedEntries.push_back(std::move(e));
    i = j;
  }
  selection.candidates.reserve(orderedEntries.size());
  for (auto& e : orderedEntries) selection.candidates.push_back(std::move(e.cand));
  return selection;
}

} // namespace mr
