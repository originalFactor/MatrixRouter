#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/core/config.h"
#include "matrixrouter/persistence/db.h"
#include "matrixrouter/protocol/normalized.h"
#include "matrixrouter/provider/config.h"
#include "matrixrouter/provider/store.h"

namespace mr {

// Routing-relevant template capabilities. Upstream feature switches
// (streaming/tools/json_mode/json_schema/reasoning/vision/websocket/
// native_compaction) are intentionally not modeled here: requests are passed
// through the IR and the gateway adapts/learns from upstream rejections.
struct CapabilitySet {
  int64_t maxContextTokens = 0; // informational only; never gates routing
  std::vector<std::string> models;
};

struct Candidate {
  // Materialized effective template layer (headers/caps/mapping/config).
  ProviderTemplate tpl;
  ProviderAccount account;
  ProviderKey key;
  std::string upstreamModel;
  // Wire protocol used for encode/decode and capability gating.
  Protocol protocol = Protocol::OpenAIChat;
  // Effective outbound protocol choice id ("chat"/"responses"/"messages" or a
  // plugin-registered protocol id).
  std::string protocolId;
  Protocol inboundProtocol = Protocol::OpenAIChat;
  bool directProtocol = false;
  // Ordered compatible outbound choices for this key (primary first).
  std::vector<std::string> protocolChoices;
  std::vector<Protocol> protocolWires;
  size_t protocolChoiceIndex = 0;
  std::vector<std::string> baseUrls;
  size_t baseUrlIndex = 0;
  std::string authStyle = "bearer";
  bool useWebSocket = false;
  // Per-request adaptive fallback state (not part of routing identity).
  bool forceHttp = false;
  bool forceNonStream = false;
};

struct RouteSelection {
  RoutingPolicy policy;
  bool hasExplicitPolicy = false;
  std::vector<Candidate> candidates;
};

class Router {
 public:
  Router(SqliteDb& db, const Config& cfg);

  // Optional provider-protocol resolver (phase 4): returns the wire protocol
  // and models for a plugin-registered protocol id. Set by the executor via
  // setPluginProtocolResolver() before selectCandidates().
  using PluginProtocolResolver = std::function<bool(const std::string& protocolId,
                                                    Protocol& wireProtocol,
                                                    std::vector<std::string>& models,
                                                    std::string& endpointTemplate)>;
  void setPluginProtocolResolver(PluginProtocolResolver resolver) {
    pluginProtocolResolver_ = std::move(resolver);
  }

  RouteSelection selectCandidates(const std::string& userId, const IRRequest& req,
                                  bool wsClient);

  static Json::Value parseCapabilitiesJson(const std::string& json);
  static CapabilitySet capabilitiesFromJson(const Json::Value& caps);
  static ProviderTemplate resolveTemplate(const ProviderTemplate& t,
                                          const ProviderTemplate* defaultTpl);
  static bool templateSupports(const Json::Value& caps, const IRRequest& req,
                               Protocol targetProto, bool wsClient,
                               bool allowWsHttpFallback, std::string* reason = nullptr,
                               const Json::Value* modelMapping = nullptr);

 private:
  SqliteDb& db_;
  const Config& cfg_;
  PluginProtocolResolver pluginProtocolResolver_;
};

} // namespace mr
