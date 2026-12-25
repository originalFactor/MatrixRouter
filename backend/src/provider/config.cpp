#include "matrixrouter/provider/config.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <mutex>

#include "matrixrouter/core/settings.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/protocol/protocol.h"

namespace mr {
namespace {

std::atomic<uint64_t> gCatalogGeneration{1};

struct CacheEntry {
  uint64_t generation = 0;
  std::string globalSignature;
  std::shared_ptr<const ProviderCatalogSnapshot> snapshot;
};

std::mutex gCacheMutex;
std::map<const SqliteDb*, CacheEntry> gCache;

Json::Value parseObjectOrEmpty(const std::string& json) {
  Json::Value v;
  if (!tryParseJson(json, v) || !v.isObject()) return Json::Value(Json::objectValue);
  return v;
}

void ensureObjectMember(Json::Value& obj, const char* key) {
  if (!obj.isObject()) obj = Json::Value(Json::objectValue);
  if (!obj.isMember(key) || !obj[key].isObject()) {
    obj[key] = Json::Value(Json::objectValue);
  }
}

std::vector<std::string> stringArrayFromJson(const Json::Value& v) {
  std::vector<std::string> out;
  if (!v.isArray()) return out;
  for (const auto& item : v) {
    std::string s;
    if (item.isString()) s = trim(item.asString());
    else continue;
    if (s.empty()) continue;
    if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
  }
  return out;
}

ProviderTemplate templateConfigView(const ProviderTemplate& t) {
  ProviderTemplate r = t;
  Json::Value cfg = parseObjectOrEmpty(t.configJson);
  if (!cfg.isMember("headers") || !cfg["headers"].isObject())
    cfg["headers"] = parseObjectOrEmpty(t.nonsecretHeadersJson);
  if (!cfg.isMember("capabilities") || !cfg["capabilities"].isObject())
    cfg["capabilities"] = parseObjectOrEmpty(t.capabilitiesJson);
  if (!cfg.isMember("model_mapping") || !cfg["model_mapping"].isObject())
    cfg["model_mapping"] = parseObjectOrEmpty(t.modelMappingJson);
  ensureObjectMember(cfg, "headers");
  ensureObjectMember(cfg, "capabilities");
  ensureObjectMember(cfg, "model_mapping");
  r.configJson = dumpJson(cfg);
  r.nonsecretHeadersJson = dumpJson(cfg["headers"]);
  r.capabilitiesJson = dumpJson(cfg["capabilities"]);
  r.modelMappingJson = dumpJson(cfg["model_mapping"]);
  return r;
}

EffectiveProviderConfig materializeConfig(
    const Config& cfg, const ProviderTemplate* defaultTemplate,
    const std::map<std::string, ProviderTemplate>& templates, const Json::Value& globalConfig,
    const ProviderAccount& account, const ProviderKey& key) {
  EffectiveProviderConfig eff;
  eff.accountId = account.id;
  eff.keyId = key.id;
  eff.templateIds = account.templateIds;
  if (eff.templateIds.empty() && !account.templateId.empty() &&
      account.templateId != "default") {
    eff.templateIds.push_back(account.templateId);
  }
  if (!eff.templateIds.empty()) {
    eff.primaryTemplateId = eff.templateIds.front();
    auto it = templates.find(eff.primaryTemplateId);
    if (it != templates.end()) eff.primaryTemplateName = it->second.name;
  }

  Json::Value merged = deepMergeJson(Json::Value(Json::objectValue), globalConfig);
  for (const auto& tid : eff.templateIds) {
    auto it = templates.find(tid);
    if (it == templates.end()) continue;
    ProviderTemplate tv = templateConfigView(it->second);
    merged = deepMergeJson(merged, parseObjectOrEmpty(tv.configJson));
  }
  (void)defaultTemplate;
  merged = deepMergeJson(merged, parseObjectOrEmpty(account.configJson));
  merged = deepMergeJson(merged, parseObjectOrEmpty(key.configJson));
  ensureObjectMember(merged, "headers");
  ensureObjectMember(merged, "capabilities");
  ensureObjectMember(merged, "model_mapping");
  eff.config = merged;

  // Effective ordered protocol set: key override > provider default > global.
  std::vector<std::string> rawProtocols;
  if (!key.protocols.empty()) rawProtocols = key.protocols;
  else if (!account.protocols.empty()) rawProtocols = account.protocols;
  else rawProtocols = stringArrayFromJson(globalConfig["protocols"]);
  for (const auto& p : rawProtocols) {
    std::string c = canonicalProtocolChoice(p);
    if (!c.empty()) eff.protocols.push_back(c);
  }

  // Effective model list: key override > provider model list. An empty key
  // list inherits the provider (and never turns into "allow all" when the
  // provider itself lists models).
  Json::Value keyModelsJson;
  if (!tryParseJson(key.modelsJson, keyModelsJson)) keyModelsJson = Json::Value(Json::arrayValue);
  std::vector<ModelEntry> keyModels = parseModelEntriesJson(keyModelsJson);
  if (!keyModels.empty()) {
    eff.models = keyModels;
  } else {
    Json::Value acctModelsJson;
    if (!tryParseJson(account.modelsJson, acctModelsJson))
      acctModelsJson = Json::Value(Json::arrayValue);
    eff.models = parseModelEntriesJson(acctModelsJson);
  }

  // Effective model mapping: layered config mapping plus explicit model-entry
  // upstream overrides from the effective model list.
  eff.modelMapping = merged["model_mapping"].isObject() ? merged["model_mapping"]
                                                        : Json::Value(Json::objectValue);
  for (const auto& m : eff.models) {
    if (!m.name.empty() && !m.upstream.empty()) eff.modelMapping[m.name] = m.upstream;
  }

  // Effective base URLs: key override > provider URL list/legacy endpoint.
  if (!trim(key.baseUrl).empty()) {
    eff.baseUrls.push_back(trim(key.baseUrl));
  } else {
    eff.baseUrls = account.baseUrls;
    if (eff.baseUrls.empty() && !trim(account.endpoint).empty())
      eff.baseUrls.push_back(trim(account.endpoint));
  }

  // Effective auth style: key override > provider auth style.
  if (!trim(key.authStyle).empty()) eff.authStyle = trim(key.authStyle);
  else if (!trim(account.authStyle).empty()) eff.authStyle = trim(account.authStyle);
  else eff.authStyle = "bearer";

  // Materialized template view consumed by existing executor/plugin contexts.
  ProviderTemplate mat;
  mat.id = eff.primaryTemplateId;
  mat.name = eff.primaryTemplateName;
  auto pit = templates.find(eff.primaryTemplateId);
  if (pit != templates.end()) {
    mat.createdAt = pit->second.createdAt;
    mat.updatedAt = pit->second.updatedAt;
    mat.configVersion = pit->second.configVersion;
  }
  mat.baseUrl = eff.baseUrls.empty() ? "" : eff.baseUrls.front();
  mat.authStyle = eff.authStyle;
  mat.nonsecretHeadersJson = dumpJson(eff.config["headers"]);
  mat.capabilitiesJson = dumpJson(eff.config["capabilities"]);
  mat.modelMappingJson = dumpJson(eff.modelMapping);
  mat.configJson = dumpJson(eff.config);
  if (!eff.protocols.empty()) {
    std::string first = eff.protocols.front();
    Protocol wire;
    if (parseProtocolChoice(first, wire)) mat.protocol = protocolName(wire);
    else mat.protocol = first;
  }
  eff.materializedTemplate = mat;
  (void)cfg;
  return eff;
}

std::shared_ptr<ProviderCatalogSnapshot> buildSnapshot(SqliteDb& db, const Config& cfg,
                                                       const Json::Value& globalConfig) {
  auto snap = std::make_shared<ProviderCatalogSnapshot>();
  snap->globalConfig = globalConfig;
  ProviderStore store(db);
  auto templates = store.listTemplates();
  for (const auto& t : templates) {
    snap->templates[t.id] = templateConfigView(t);
  }
  const ProviderTemplate* defaultTpl = nullptr;
  auto dit = snap->templates.find("default");
  if (dit != snap->templates.end()) defaultTpl = &dit->second;
  snap->accounts = store.listAccounts();
  auto keys = store.listAllKeys();
  for (const auto& key : keys) {
    const ProviderAccount* acct = nullptr;
    for (const auto& a : snap->accounts) {
      if (a.id == key.accountId) {
        acct = &a;
        break;
      }
    }
    if (!acct) continue;
    snap->keys[key.id] =
        materializeConfig(cfg, defaultTpl, snap->templates, globalConfig, *acct, key);
  }
  return snap;
}

} // namespace

Json::Value deepMergeJson(const Json::Value& base, const Json::Value& overlay) {
  if (base.isObject() && overlay.isObject()) {
    Json::Value out = base;
    for (const auto& name : overlay.getMemberNames()) {
      if (out.isMember(name) && out[name].isObject() && overlay[name].isObject()) {
        out[name] = deepMergeJson(out[name], overlay[name]);
      } else {
        out[name] = overlay[name];
      }
    }
    return out;
  }
  return overlay;
}

std::string canonicalProtocolChoice(const std::string& raw) {
  std::string s = toLower(trim(raw));
  if (s == "openai_chat" || s == "chat" || s == "chat_completions") return "chat";
  if (s == "openai_responses" || s == "responses") return "responses";
  if (s == "anthropic_messages" || s == "messages") return "messages";
  return trim(raw);
}

bool isBuiltinProtocolChoice(const std::string& choice) {
  return choice == "chat" || choice == "responses" || choice == "messages";
}

bool parseProtocolChoice(const std::string& choice, Protocol& wire) {
  std::string c = canonicalProtocolChoice(choice);
  if (c == "chat") {
    wire = Protocol::OpenAIChat;
    return true;
  }
  if (c == "responses") {
    wire = Protocol::OpenAIResponses;
    return true;
  }
  if (c == "messages") {
    wire = Protocol::AnthropicMessages;
    return true;
  }
  return false;
}

std::string protocolChoiceForWire(Protocol p) {
  switch (p) {
    case Protocol::OpenAIChat:
      return "chat";
    case Protocol::OpenAIResponses:
      return "responses";
    case Protocol::AnthropicMessages:
      return "messages";
  }
  return "chat";
}

std::string protocolWireNameForChoice(const std::string& choice) {
  Protocol wire;
  if (parseProtocolChoice(choice, wire)) return protocolName(wire);
  return choice;
}

std::string protocolChoiceFromWireName(const std::string& name) {
  return canonicalProtocolChoice(name);
}

std::vector<ModelEntry> parseModelEntriesJson(const Json::Value& j) {
  std::vector<ModelEntry> out;
  if (!j.isArray()) return out;
  for (const auto& item : j) {
    ModelEntry e;
    if (item.isString()) {
      e.name = trim(item.asString());
    } else if (item.isObject()) {
      auto pick = [&](std::initializer_list<const char*> keys) -> std::string {
        for (const char* k : keys) {
          if (item.isMember(k) && item[k].isString()) {
            std::string s = trim(item[k].asString());
            if (!s.empty()) return s;
          }
        }
        return std::string();
      };
      e.name = pick({"name", "model", "id", "alias"});
      e.upstream = pick({"upstream", "upstream_model", "target", "to"});
      if (e.name.empty() && item.size() == 1) {
        const auto names = item.getMemberNames();
        if (!names.empty() && item[names[0]].isString()) {
          e.name = trim(names[0]);
          e.upstream = trim(item[names[0]].asString());
        }
      }
    }
    if (e.name.empty()) continue;
    bool exists = false;
    for (const auto& existing : out) {
      if (existing.name == e.name) {
        exists = true;
        break;
      }
    }
    if (!exists) out.push_back(std::move(e));
  }
  return out;
}

Json::Value modelEntriesToJson(const std::vector<ModelEntry>& entries) {
  Json::Value arr(Json::arrayValue);
  for (const auto& e : entries) {
    if (e.upstream.empty()) {
      arr.append(e.name);
    } else {
      Json::Value obj(Json::objectValue);
      obj["name"] = e.name;
      obj["upstream"] = e.upstream;
      arr.append(obj);
    }
  }
  return arr;
}

std::string normalizeModelsJson(const Json::Value& j, bool* ok) {
  if (ok) *ok = true;
  if (j.isNull()) return "[]";
  if (!j.isArray()) {
    if (ok) *ok = false;
    return "[]";
  }
  for (const auto& item : j) {
    if (!item.isString() && !item.isObject()) {
      if (ok) *ok = false;
      return "[]";
    }
  }
  return dumpJson(modelEntriesToJson(parseModelEntriesJson(j)));
}

bool modelListAllows(const std::vector<ModelEntry>& models, const std::string& requested,
                     const Json::Value& mapping, std::string& upstreamOut) {
  upstreamOut = requested;
  if (mapping.isObject() && mapping.isMember(requested) && mapping[requested].isString() &&
      !mapping[requested].asString().empty()) {
    upstreamOut = mapping[requested].asString();
  }
  if (models.empty()) return true;
  for (const auto& m : models) {
    if (m.name == requested || m.name == upstreamOut) return true;
    if (!m.upstream.empty() && (m.upstream == requested || m.upstream == upstreamOut)) return true;
  }
  return false;
}

Json::Value buildGlobalProviderConfig(const Config& cfg, const CompactionConfig& compaction) {
  Json::Value g(Json::objectValue);
  g["headers"] = Json::Value(Json::objectValue);
  g["capabilities"] = Json::Value(Json::objectValue);
  g["model_mapping"] = Json::Value(Json::objectValue);
  Json::Value timeouts(Json::objectValue);
  timeouts["connect_ms"] = cfg.gateway.connect_timeout_ms;
  timeouts["ttft_ms"] = cfg.gateway.ttft_timeout_ms;
  timeouts["idle_ms"] = cfg.gateway.idle_timeout_ms;
  timeouts["total_ms"] = cfg.gateway.request_timeout_ms;
  g["timeouts"] = timeouts;
  Json::Value retry(Json::objectValue);
  retry["max_attempts"] = cfg.gateway.default_max_attempts;
  retry["backoff_ms"] = cfg.gateway.retry_backoff_ms;
  retry["backoff_multiplier"] = cfg.gateway.retry_backoff_multiplier;
  retry["max_backoff_ms"] = cfg.gateway.retry_max_backoff_ms;
  g["retry"] = retry;
  g["compaction"] = SettingsStore::compactionConfigToJson(compaction);
  Json::Value protocols(Json::arrayValue);
  protocols.append("chat");
  protocols.append("responses");
  protocols.append("messages");
  g["protocols"] = protocols;
  return g;
}

void applyEffectiveCompactionConfig(CompactionConfig& cfg, const Json::Value& effectiveConfig) {
  auto applyObject = [&](const Json::Value& src) {
    if (!src.isObject()) return;
    auto setInt = [&](const char* key, int minVal, int maxVal, int& dst) {
      if (!src.isMember(key)) return;
      const auto& v = src[key];
      if (!v.isIntegral()) return;
      int n = static_cast<int>(v.asInt64());
      if (n < minVal || n > maxVal) return;
      dst = n;
    };
    auto setBool = [&](const char* key, bool& dst) {
      if (src.isMember(key) && src[key].isBool()) dst = src[key].asBool();
    };
    auto setStr = [&](const char* key, std::string& dst) {
      if (src.isMember(key) && src[key].isString()) dst = src[key].asString();
    };
    setInt("max_items", 2, 100000, cfg.max_items);
    setInt("keep_recent_items", 0, 99999, cfg.keep_recent_items);
    if (cfg.keep_recent_items >= cfg.max_items)
      cfg.keep_recent_items = std::max(0, cfg.max_items - 1);
    setBool("native_trigger_enabled", cfg.native_trigger_enabled);
    setBool("compact_endpoint_enabled", cfg.compact_endpoint_enabled);
    setStr("compact_endpoint_path", cfg.compact_endpoint_path);
    setStr("compact_endpoint_provider", cfg.compact_endpoint_provider);
    setBool("summary_enabled", cfg.summary_enabled);
    setStr("summary_model", cfg.summary_model);
    setStr("summary_provider", cfg.summary_provider);
    setStr("summary_prompt", cfg.summary_prompt);
    setInt("summary_max_chars", 16, 1000000, cfg.summary_max_chars);
    setBool("pack_enabled", cfg.pack_enabled);
    setInt("pack_item_max_chars", 16, 1000000, cfg.pack_item_max_chars);
    setInt("pack_total_max_chars", 16, 10000000, cfg.pack_total_max_chars);
    setInt("cache_ttl_hours", 1, 876000, cfg.cache_ttl_hours);
    setInt("summary_timeout_ms", 100, 600000, cfg.summary_timeout_ms);
    setInt("compact_timeout_ms", 100, 600000, cfg.compact_timeout_ms);
    setInt("max_rounds", 1, 64, cfg.max_rounds);
    if (cfg.pack_total_max_chars < cfg.pack_item_max_chars)
      cfg.pack_total_max_chars = cfg.pack_item_max_chars;
  };
  if (effectiveConfig.isObject()) {
    // Legacy capability-layer compaction overrides first, then canonical
    // "compaction" object (last wins).
    if (effectiveConfig["capabilities"].isObject()) {
      applyObject(effectiveConfig["capabilities"]["compaction"]);
    }
    applyObject(effectiveConfig["compaction"]);
  }
}

void bumpProviderCatalogGeneration() {
  gCatalogGeneration.fetch_add(1, std::memory_order_acq_rel);
}

void invalidateProviderCatalogCache(SqliteDb* db) {
  bumpProviderCatalogGeneration();
  std::lock_guard<std::mutex> lock(gCacheMutex);
  if (db) gCache.erase(db);
  else gCache.clear();
}

std::shared_ptr<const ProviderCatalogSnapshot> getProviderCatalog(SqliteDb& db,
                                                                   const Config& cfg) {
  SettingsStore settings(db);
  CompactionConfig defaults = cfg.session.compaction;
  CompactionConfig compaction;
  try {
    compaction = settings.getCompactionConfig(defaults);
  } catch (...) {
    compaction = defaults;
  }
  Json::Value globalConfig = buildGlobalProviderConfig(cfg, compaction);
  const std::string globalSig = dumpJson(globalConfig);
  const uint64_t gen = gCatalogGeneration.load(std::memory_order_acquire);
  {
    std::lock_guard<std::mutex> lock(gCacheMutex);
    auto it = gCache.find(&db);
    if (it != gCache.end() && it->second.generation == gen &&
        it->second.globalSignature == globalSig && it->second.snapshot) {
      return it->second.snapshot;
    }
  }
  auto snap = buildSnapshot(db, cfg, globalConfig);
  {
    std::lock_guard<std::mutex> lock(gCacheMutex);
    auto& entry = gCache[&db];
    entry.generation = gen;
    entry.globalSignature = globalSig;
    entry.snapshot = snap;
  }
  return snap;
}

std::vector<std::string> listVisibleProviderModels(SqliteDb& db, const Config& cfg) {
  ProviderStore providers(db);
  std::vector<std::string> models;
  auto catalog = getProviderCatalog(db, cfg);
  auto allKeys = providers.listAllKeys();
  std::map<std::string, std::vector<ProviderKey>> keysByAccount;
  for (const auto& k : allKeys) keysByAccount[k.accountId].push_back(k);
  auto addModel = [&](const std::string& m) {
    if (!m.empty()) models.push_back(m);
  };
  for (const auto& account : catalog->accounts) {
    if (account.status != "active") continue;
    auto kit = keysByAccount.find(account.id);
    if (kit == keysByAccount.end()) continue;
    for (const auto& key : kit->second) {
      if (key.status != "active") continue;
      auto effIt = catalog->keys.find(key.id);
      if (effIt == catalog->keys.end()) continue;
      const EffectiveProviderConfig& eff = effIt->second;
      if (!eff.models.empty()) {
        for (const auto& m : eff.models) addModel(m.name);
        if (eff.modelMapping.isObject()) {
          for (const auto& alias : eff.modelMapping.getMemberNames()) {
            std::string upstream;
            if (modelListAllows(eff.models, alias, eff.modelMapping, upstream)) addModel(alias);
          }
        }
      } else if (eff.modelMapping.isObject()) {
        for (const auto& name : eff.modelMapping.getMemberNames()) {
          addModel(name);
          if (eff.modelMapping[name].isString()) addModel(eff.modelMapping[name].asString());
        }
      }
    }
  }
  std::sort(models.begin(), models.end());
  models.erase(std::unique(models.begin(), models.end()), models.end());
  return models;
}

bool resolveEffectiveProviderConfig(SqliteDb& db, const Config& cfg,
                                    const std::string& accountId, const std::string& keyId,
                                    EffectiveProviderConfig& out) {
  ProviderStore store(db);
  auto account = store.getAccount(accountId);
  if (!account) return false;
  auto key = store.getKey(keyId);
  if (!key || key->accountId != accountId) return false;
  std::map<std::string, ProviderTemplate> templates;
  for (const auto& t : store.listTemplates()) {
    Json::Value parsed;
    ProviderTemplate tv = t;
    Json::Value c = parseObjectOrEmpty(t.configJson);
    if (t.capabilitiesJson != "{}" || !c.isMember("capabilities"))
      c["capabilities"] = parseObjectOrEmpty(t.capabilitiesJson);
    if (t.modelMappingJson != "{}" || !c.isMember("model_mapping"))
      c["model_mapping"] = parseObjectOrEmpty(t.modelMappingJson);
    if (t.nonsecretHeadersJson != "{}" || !c.isMember("headers"))
      c["headers"] = parseObjectOrEmpty(t.nonsecretHeadersJson);
    ensureObjectMember(c, "headers");
    ensureObjectMember(c, "capabilities");
    ensureObjectMember(c, "model_mapping");
    tv.configJson = dumpJson(c);
    tv.nonsecretHeadersJson = dumpJson(c["headers"]);
    tv.capabilitiesJson = dumpJson(c["capabilities"]);
    tv.modelMappingJson = dumpJson(c["model_mapping"]);
    templates[t.id] = tv;
  }
  SettingsStore settings(db);
  CompactionConfig compaction;
  try {
    compaction = settings.getCompactionConfig(cfg.session.compaction);
  } catch (...) {
    compaction = cfg.session.compaction;
  }
  Json::Value globalConfig = buildGlobalProviderConfig(cfg, compaction);
  out = materializeConfig(cfg, nullptr, templates, globalConfig, *account, *key);
  return true;
}

} // namespace mr
