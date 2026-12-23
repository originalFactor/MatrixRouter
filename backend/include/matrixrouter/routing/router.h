#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/core/config.h"
#include "matrixrouter/persistence/db.h"
#include "matrixrouter/protocol/normalized.h"
#include "matrixrouter/provider/store.h"

namespace mr {

struct CapabilitySet {
  bool streaming = true;
  bool tools = true;
  bool jsonMode = true;
  bool jsonSchema = false;
  bool reasoning = false;
  bool vision = false;
  bool websocket = false;
  bool nativeCompaction = false;
  int64_t maxContextTokens = 0;
  std::vector<std::string> models;
};

struct Candidate {
  ProviderTemplate tpl;
  ProviderAccount account;
  ProviderKey key;
  std::string upstreamModel;
  Protocol protocol = Protocol::OpenAIChat;
  bool useWebSocket = false;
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
                               bool allowWsHttpFallback, std::string* reason = nullptr);

 private:
  SqliteDb& db_;
  const Config& cfg_;
  PluginProtocolResolver pluginProtocolResolver_;
};

} // namespace mr
