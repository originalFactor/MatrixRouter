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

Router::Router(SqliteDb& db, const Config& cfg, ModelDiscovery discover)
    : db_(db), cfg_(cfg), discover_(std::move(discover)) {}

RouteSelection Router::selectCandidates(const std::string& userId, const IRRequest& req,
                                        bool wsClient, const std::string& sessionId) {
  ProviderStore store(db_);
  RouteSelection selection;
  (void)userId;
  const auto requirements = capabilityRequirements(req);

  // Resolve a custom client id to one or more provider or aggregate targets.
  // Target ids are deliberately resolved independently from custom ids, so a
  // route named "model-a" never shadows an aggregate target named "model-a".
  std::vector<std::string> targets{req.model};
  for (const auto& p : store.listEnabledRoutingPolicies()) {
    if (p.scope != "global" || p.modelPattern != req.model) continue;
    Json::Value cfgJson;
    if (!tryParseJson(p.configJson, cfgJson) || !cfgJson.isObject() ||
        !cfgJson["targets"].isArray()) continue;
    std::vector<std::string> routeTargets;
    for (const auto& target : cfgJson["targets"]) {
      if (target.isString() && !trim(target.asString()).empty()) {
        routeTargets.push_back(trim(target.asString()));
      }
    }
    if (routeTargets.empty()) continue;
    if (!selection.hasExplicitPolicy || p.updatedAt > selection.policy.updatedAt) {
      selection.policy = p;
      selection.hasExplicitPolicy = true;
      targets = std::move(routeTargets);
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

  // Optional target filters from the route config.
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

  struct Target {
    std::string provider;
    std::string model;
  };
  std::vector<Target> resolvedTargets;
  for (const auto& raw : targets) {
    const auto slash = raw.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= raw.size()) {
      resolvedTargets.push_back({"", raw});
    } else {
      resolvedTargets.push_back({raw.substr(0, slash), raw.substr(slash + 1)});
    }
  }

  struct CandidateEntry {
    Candidate cand;
    uint64_t weight = 1;
    int providerWeight = 1;
    bool direct = false;
    int healthFailures = 0;
    std::string createdAt;
  };
  std::vector<CandidateEntry> entries;

  for (const auto& account : catalog->accounts) {
    if (account.status != "active") continue;
    if (!allowedAccounts.empty() && !containsString(allowedAccounts, account.id)) continue;
    if (containsString(excludedAccounts, account.id)) continue;
    std::vector<Target> accountTargets;
    for (const auto& target : resolvedTargets) {
      if (target.provider.empty() || target.provider == account.id || target.provider == account.name) {
        accountTargets.push_back(target);
      }
    }
    if (accountTargets.empty()) continue;
    auto kit = keysByAccount.find(account.id);
    if (kit == keysByAccount.end()) continue;

    for (const auto& freshKey : kit->second) {
      if (freshKey.status != "active") continue;
      if (!freshKey.cooldownUntil.empty() && freshKey.cooldownUntil > now) continue;
      auto effIt = catalog->keys.find(freshKey.id);
      if (effIt == catalog->keys.end()) continue;
      const EffectiveProviderConfig& eff = effIt->second;
      if (eff.baseUrls.empty()) continue; // provider must have a URL

      std::vector<ModelEntry> fetched;
      bool discoveryAttempted = false;

      struct ProtocolOption {
        std::string choice;
        Protocol wire = Protocol::OpenAIChat;
        bool direct = false;
        bool websocket = false;
        std::vector<std::string> pluginModels;
        std::string upstreamModel;
      };
      std::vector<ProtocolOption> usable;
      std::string upstreamModel;
      for (const auto& target : accountTargets) {
        upstreamModel = target.model;
        break;
      }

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
        if (!protocolSupportsRequirements(wire, requirements)) continue;
        // Global WS policy: Chat/Anthropic egress only supports HTTP/SSE, so a
        // Responses WS client cannot be served when HTTP fallback is disabled.
        if (wsClient && !cfg_.gateway.allow_ws_http_fallback &&
            wire != Protocol::OpenAIResponses) {
          continue;
        }

        if (eff.models.empty() && discover_ && !discoveryAttempted) {
          fetched = discover_(eff, freshKey);
          discoveryAttempted = true;
        }
        const auto& available = eff.models.empty() ? fetched : eff.models;
        std::string upstream;
        bool targetAllowed = false;
        for (const auto& target : accountTargets) {
          if (available.empty()) {
            upstream = mapModelForTemplate(eff.modelMapping, target.model);
            targetAllowed = containsString(pluginModels, upstream);
          } else {
            targetAllowed = modelListAllows(available, target.model, eff.modelMapping, upstream);
          }
          if (targetAllowed) break;
        }
        if (!targetAllowed) {
          continue;
        }

        ProtocolOption opt;
        opt.choice = choice;
        opt.wire = wire;
        opt.direct = direct;
        opt.websocket = wsClient && wire == Protocol::OpenAIResponses;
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
      entry.weight = static_cast<uint64_t>(std::max(1, freshKey.weight));
      entry.providerWeight = account.weight;
      entry.direct = c.directProtocol;
      entry.healthFailures = std::max(0, freshKey.consecutiveFailures);
      entry.createdAt = account.createdAt;
      entry.cand = std::move(c);
      entries.push_back(std::move(entry));
    }
  }

  // Prefer higher provider weights, then direct protocols and healthier keys.
  std::sort(entries.begin(), entries.end(), [](const CandidateEntry& a, const CandidateEntry& b) {
    if (a.cand.account.priority != b.cand.account.priority) {
      return a.cand.account.priority < b.cand.account.priority;
    }
    if (a.providerWeight != b.providerWeight) return a.providerWeight > b.providerWeight;
    if (a.direct != b.direct) return a.direct > b.direct;
    if (a.healthFailures != b.healthFailures) return a.healthFailures < b.healthFailures;
    return a.createdAt < b.createdAt;
  });
  std::vector<CandidateEntry> orderedEntries;
  size_t i = 0;
  while (i < entries.size()) {
    size_t j = i;
    while (j < entries.size() && entries[j].providerWeight == entries[i].providerWeight &&
           entries[j].cand.account.priority == entries[i].cand.account.priority &&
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
  if (!sessionId.empty() && !selection.candidates.empty()) {
    auto row = db_.queryOne(
        "SELECT provider_account_id FROM request_records WHERE session_id = ? AND committed = 1 "
        "AND provider_account_id IS NOT NULL ORDER BY finished_at DESC, created_at DESC LIMIT 1",
        {SqlValue::text(sessionId)});
    if (row) {
      const std::string sticky = rowText(*row, "provider_account_id");
      auto stickyIt = std::find_if(selection.candidates.begin(), selection.candidates.end(),
                                   [&](const Candidate& c) { return c.account.id == sticky; });
      if (stickyIt != selection.candidates.end()) {
        const int stickyPriority = stickyIt->account.priority;
        auto first = std::find_if(selection.candidates.begin(), selection.candidates.end(),
                                  [&](const Candidate& c) {
                                    return c.account.priority == stickyPriority;
                                  });
        auto last = std::find_if(first, selection.candidates.end(), [&](const Candidate& c) {
          return c.account.priority != stickyPriority;
        });
        std::stable_partition(first, last,
                              [&](const Candidate& c) { return c.account.id == sticky; });
      }
    }
  }
  return selection;
}

} // namespace mr
