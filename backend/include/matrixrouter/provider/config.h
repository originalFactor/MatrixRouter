#pragma once

#include <condition_variable>
#include <cstdint>
#include <map>
#include <functional>
#include <mutex>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/core/config.h"
#include "matrixrouter/persistence/db.h"
#include "matrixrouter/provider/store.h"
#include "matrixrouter/protocol/normalized.h"

namespace mr {

// ---------------------------------------------------------------------------
// Layered provider configuration
//
// Merge order: global < templates (selected order) < provider < key.
// Objects merge recursively, arrays and scalars replace.
// ---------------------------------------------------------------------------
Json::Value deepMergeJson(const Json::Value& base, const Json::Value& overlay);

struct ModelEntry {
  std::string name;     // client-visible model name (or alias)
  std::string upstream; // optional explicit upstream model override
};

// Built-in protocol choices are canonicalized to chat/responses/messages.
// Plugin-registered protocol ids are preserved verbatim.
std::string canonicalProtocolChoice(const std::string& raw);
bool isBuiltinProtocolChoice(const std::string& choice);
bool parseProtocolChoice(const std::string& choice, Protocol& wire);
std::string protocolChoiceForWire(Protocol p);
std::string protocolWireNameForChoice(const std::string& choice);
std::string protocolChoiceFromWireName(const std::string& name);

std::vector<ModelEntry> parseModelEntriesJson(const Json::Value& j);
Json::Value modelEntriesToJson(const std::vector<ModelEntry>& entries);
std::string normalizeModelsJson(const Json::Value& j, bool* ok = nullptr);

// Resolve the client alias before checking the upstream model list.
bool modelListAllows(const std::vector<ModelEntry>& models, const std::string& requested,
                     const Json::Value& mapping, std::string& upstreamOut);

struct ModelDiscoveryCache {
  std::mutex mutex;
  std::condition_variable cv;
  int64_t expiresAt = 0;
  bool discovering = false;
  std::vector<ModelEntry> models;
};

// Materialized effective configuration for one provider account + key.
// Built once per config generation (cached) and copied into candidates.
struct EffectiveProviderConfig {
  std::string accountId;
  std::string keyId;
  std::string primaryTemplateId;
  std::string primaryTemplateName;
  std::vector<std::string> templateIds;
  ProviderTemplate materializedTemplate;
  Json::Value config = Json::Value(Json::objectValue);
  Json::Value modelMapping = Json::Value(Json::objectValue);
  std::set<std::string> hiddenModels;
  std::vector<std::string> protocols; // ordered effective protocol choices
  std::vector<ModelEntry> models;
  std::shared_ptr<ModelDiscoveryCache> discovery;
  std::vector<std::string> baseUrls;  // ordered effective base URLs
  std::string authStyle = "bearer";
};

using ModelDiscovery = std::function<std::vector<ModelEntry>(
    const EffectiveProviderConfig&, const ProviderKey&)>;

struct ProviderCatalogSnapshot {
  std::map<std::string, ProviderTemplate> templates;
  std::vector<ProviderAccount> accounts;
  std::map<std::string, EffectiveProviderConfig> keys; // keyed by key id
  Json::Value globalConfig = Json::Value(Json::objectValue);
};

// Cache generation is bumped on provider/template/key/settings mutations.
void bumpProviderCatalogGeneration();
void invalidateProviderCatalogCache(SqliteDb* db = nullptr);
std::shared_ptr<const ProviderCatalogSnapshot> getProviderCatalog(SqliteDb& db,
                                                                   const Config& cfg);

// Builds the effective configuration for one account/key without using or
// populating the process-wide cache (used by migration/tests). Returns false
// if the account/key does not exist.
bool resolveEffectiveProviderConfig(SqliteDb& db, const Config& cfg,
                                    const std::string& accountId, const std::string& keyId,
                                    EffectiveProviderConfig& out);

// Global layer built from Config + runtime compaction settings.
Json::Value buildGlobalProviderConfig(const Config& cfg, const CompactionConfig& compaction);

// Aggregates client-visible model ids across active providers' active keys
// (deduplicated and sorted), respecting per-key effective model lists.
std::vector<std::string> listVisibleProviderModels(
    SqliteDb& db, const Config& cfg, const ModelDiscovery& discover = {});
std::vector<std::string> listVisibleProviderModels(
    SqliteDb& db, const Config& cfg, const ModelDiscovery& discover,
    bool includeProviderModels, bool includeAggregateModels);

// Applies full compaction configuration from a merged effective config JSON
// (global < templates < provider < key) on top of `cfg`.
void applyEffectiveCompactionConfig(CompactionConfig& cfg, const Json::Value& effectiveConfig);

} // namespace mr
