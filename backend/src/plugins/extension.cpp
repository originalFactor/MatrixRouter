#include "matrixrouter/plugins/extension.h"

#include <algorithm>
#include <cctype>

#include "matrixrouter/core/util.h"

namespace mr {

void PluginRequestState::setExtension(const std::string& id, uint32_t revision,
                                      const std::string& data) {
  extensions[id][revision] = data;
}

namespace {

struct CapabilityEntry {
  const char* name;
  int legacyBit; // >=0 => ABI v1 bit index
  bool ExtensionCapabilitySet::*field;
};

const CapabilityEntry* capabilityTable(size_t& count) {
  static const CapabilityEntry kTable[] = {
      {"log", 0, &ExtensionCapabilitySet::log},
      {"metrics", 1, &ExtensionCapabilitySet::metrics},
      {"request_kv", 2, &ExtensionCapabilitySet::requestKv},
      {"candidate_select", 3, &ExtensionCapabilitySet::candidateSelect},
      {"request_header_modify", 4, &ExtensionCapabilitySet::requestHeaderModify},
      {"response_observe", 5, &ExtensionCapabilitySet::responseObserve},
      {"middleware_ingress", -1, &ExtensionCapabilitySet::middlewareIngress},
      {"middleware_provider_selected", -1, &ExtensionCapabilitySet::middlewareProviderSelected},
      {"middleware_upstream_request", -1, &ExtensionCapabilitySet::middlewareUpstreamRequest},
      {"middleware_response_chunk", -1, &ExtensionCapabilitySet::middlewareResponseChunk},
      {"middleware_response_complete", -1, &ExtensionCapabilitySet::middlewareResponseComplete},
      {"route_register", -1, &ExtensionCapabilitySet::routeRegister},
      {"frontend_assets", -1, &ExtensionCapabilitySet::frontendAssets},
      {"provider_register", -1, &ExtensionCapabilitySet::providerRegister},
      {"provider_custom_protocol", -1, &ExtensionCapabilitySet::providerCustomProtocol},
      {"outbound_fetch", -1, &ExtensionCapabilitySet::outboundFetch},
      {"persistent_kv", -1, &ExtensionCapabilitySet::persistentKv},
      {"timers", -1, &ExtensionCapabilitySet::timers},
      {"config_schema", -1, &ExtensionCapabilitySet::configSchema},
      {"secrets", -1, &ExtensionCapabilitySet::secrets},
      {"provider_context", -1, &ExtensionCapabilitySet::providerContext},
      {"user_context", -1, &ExtensionCapabilitySet::userContext},
      {"plugin_api", -1, &ExtensionCapabilitySet::pluginApi},
  };
  count = sizeof(kTable) / sizeof(kTable[0]);
  return kTable;
}

} // namespace

std::optional<std::string> normalizeCapabilityName(const std::string& raw) {
  std::string s = toLower(trim(raw));
  if (s.empty()) return std::nullopt;
  // Legacy aliases accepted for compatibility with earlier configs.
  if (s == "kv") return std::string("request_kv");
  if (s == "header_modify") return std::string("request_header_modify");
  if (s == "observe") return std::string("response_observe");
  size_t count = 0;
  const CapabilityEntry* table = capabilityTable(count);
  for (size_t i = 0; i < count; ++i) {
    if (s == table[i].name) return std::string(table[i].name);
  }
  return std::nullopt;
}

bool isKnownCapabilityName(const std::string& name) {
  return normalizeCapabilityName(name).has_value();
}

uint32_t ExtensionCapabilitySet::legacyMask() const {
  uint32_t mask = 0;
  if (log) mask |= 1u << 0;
  if (metrics) mask |= 1u << 1;
  if (requestKv) mask |= 1u << 2;
  if (candidateSelect) mask |= 1u << 3;
  if (requestHeaderModify) mask |= 1u << 4;
  if (responseObserve) mask |= 1u << 5;
  // Middleware response-chunk capability also satisfies legacy observation.
  if (middlewareResponseChunk) mask |= 1u << 5;
  return mask;
}

uint32_t ExtensionCapabilitySet::v2Mask() const {
  uint32_t mask = legacyMask();
  if (middlewareIngress) mask |= 1u << 6;
  if (middlewareProviderSelected) mask |= 1u << 7;
  if (middlewareUpstreamRequest) mask |= 1u << 8;
  if (middlewareResponseChunk) mask |= 1u << 9;
  if (middlewareResponseComplete) mask |= 1u << 10;
  if (routeRegister) mask |= 1u << 11;
  if (frontendAssets) mask |= 1u << 12;
  if (providerRegister) mask |= 1u << 13;
  if (providerCustomProtocol) mask |= 1u << 14;
  if (outboundFetch) mask |= 1u << 15;
  if (persistentKv) mask |= 1u << 16;
  if (timers) mask |= 1u << 17;
  if (configSchema) mask |= 1u << 18;
  if (secrets) mask |= 1u << 19;
  if (providerContext) mask |= 1u << 20;
  if (userContext) mask |= 1u << 21;
  if (pluginApi) mask |= 1u << 22;
  return mask;
}

ExtensionCapabilitySet ExtensionCapabilitySet::fromMask(uint32_t legacyMask, uint32_t v2Mask) {
  ExtensionCapabilitySet s;
  s.log = (legacyMask & (1u << 0)) != 0;
  s.metrics = (legacyMask & (1u << 1)) != 0;
  s.requestKv = (legacyMask & (1u << 2)) != 0;
  s.candidateSelect = (legacyMask & (1u << 3)) != 0;
  s.requestHeaderModify = (legacyMask & (1u << 4)) != 0;
  s.responseObserve = (legacyMask & (1u << 5)) != 0;
  s.middlewareIngress = (v2Mask & (1u << 6)) != 0;
  s.middlewareProviderSelected = (v2Mask & (1u << 7)) != 0;
  s.middlewareUpstreamRequest = (v2Mask & (1u << 8)) != 0;
  s.middlewareResponseChunk = (v2Mask & (1u << 9)) != 0;
  s.middlewareResponseComplete = (v2Mask & (1u << 10)) != 0;
  s.routeRegister = (v2Mask & (1u << 11)) != 0;
  s.frontendAssets = (v2Mask & (1u << 12)) != 0;
  s.providerRegister = (v2Mask & (1u << 13)) != 0;
  s.providerCustomProtocol = (v2Mask & (1u << 14)) != 0;
  s.outboundFetch = (v2Mask & (1u << 15)) != 0;
  s.persistentKv = (v2Mask & (1u << 16)) != 0;
  s.timers = (v2Mask & (1u << 17)) != 0;
  s.configSchema = (v2Mask & (1u << 18)) != 0;
  s.secrets = (v2Mask & (1u << 19)) != 0;
  s.providerContext = (v2Mask & (1u << 20)) != 0;
  s.userContext = (v2Mask & (1u << 21)) != 0;
  s.pluginApi = (v2Mask & (1u << 22)) != 0;
  return s;
}

bool ExtensionCapabilitySet::has(const std::string& name) const {
  auto norm = normalizeCapabilityName(name);
  if (!norm) return false;
  size_t count = 0;
  const CapabilityEntry* table = capabilityTable(count);
  for (size_t i = 0; i < count; ++i) {
    if (*norm == table[i].name) return (this->*table[i].field);
  }
  return false;
}

std::vector<std::string> capabilityNames(const ExtensionCapabilitySet& set) {
  std::vector<std::string> out;
  size_t count = 0;
  const CapabilityEntry* table = capabilityTable(count);
  for (size_t i = 0; i < count; ++i) {
    if (set.*table[i].field) out.push_back(table[i].name);
  }
  return out;
}

Json::Value capabilityNamesToJson(const ExtensionCapabilitySet& set) {
  Json::Value arr(Json::arrayValue);
  for (const auto& name : capabilityNames(set)) arr.append(name);
  return arr;
}

const char* extensionPhaseName(ExtensionPhase phase) {
  switch (phase) {
    case ExtensionPhase::IngressRequest:
      return "ingress_request";
    case ExtensionPhase::ProviderSelected:
      return "provider_selected";
    case ExtensionPhase::UpstreamRequest:
      return "upstream_request";
    case ExtensionPhase::ResponseChunk:
      return "response_chunk";
    case ExtensionPhase::ResponseComplete:
      return "response_complete";
    case ExtensionPhase::Log:
      return "log";
  }
  return "unknown";
}

bool capabilityAllowsPhase(const ExtensionCapabilitySet& caps, ExtensionPhase phase) {
  switch (phase) {
    case ExtensionPhase::IngressRequest:
      return caps.middlewareIngress || caps.requestHeaderModify;
    case ExtensionPhase::ProviderSelected:
      return caps.middlewareProviderSelected || caps.candidateSelect;
    case ExtensionPhase::UpstreamRequest:
      return caps.middlewareUpstreamRequest;
    case ExtensionPhase::ResponseChunk:
      return caps.middlewareResponseChunk || caps.responseObserve;
    case ExtensionPhase::ResponseComplete:
      return caps.middlewareResponseComplete || caps.responseObserve;
    case ExtensionPhase::Log:
      return caps.log;
  }
  return false;
}

bool isPolicyPhase(ExtensionPhase phase) {
  switch (phase) {
    case ExtensionPhase::IngressRequest:
    case ExtensionPhase::ProviderSelected:
    case ExtensionPhase::UpstreamRequest:
    case ExtensionPhase::ResponseChunk:
      return true;
    case ExtensionPhase::ResponseComplete:
    case ExtensionPhase::Log:
      return false;
  }
  return true;
}

} // namespace mr
