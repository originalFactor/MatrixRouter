#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <json/json.h>

namespace mr {

// ---------------------------------------------------------------------------
// Basic request/decision types shared by plugins and the unified extension API.
// ---------------------------------------------------------------------------
struct PluginRequestState {
  // extension id -> revision -> JSON snapshot (borrowed by plugins during hooks)
  std::map<std::string, std::map<uint32_t, std::string>> extensions;
  // plugin id -> request-private KV. Guarded by `kvMutex` because a worker job
  // that outlived its hook deadline may still touch it from the worker thread
  // while the executor advances on its own thread.
  std::unordered_map<std::string, std::unordered_map<std::string, std::string>> kv;
  std::shared_ptr<std::mutex> kvMutex = std::make_shared<std::mutex>();

  void setExtension(const std::string& id, uint32_t revision, const std::string& data);
};

struct PluginRequestMeta {
  std::string requestId;
  std::string userId;
  std::string sessionId;
  std::string model;
  std::string protocol;
  std::string traceId;
  std::string metadataJson = "{}";
  bool stream = false;
  uint32_t attemptBudget = 0;
};

struct PluginCandidateView {
  std::string accountId;
  std::string templateId;
  std::string protocol;
  std::string model;
  int32_t priority = 0;
  uint32_t weight = 1;
};

struct PluginHeaderOp {
  bool remove = false;
  std::string name;
  std::string value;
};

// ---------------------------------------------------------------------------
// Unified extension capability set (superset of the legacy ABI v1 bits).
// Names match the strings accepted in plugins.allow[].granted_capabilities.
// ---------------------------------------------------------------------------
struct ExtensionCapabilitySet {
  bool log = false;
  bool metrics = false;
  bool requestKv = false;
  bool candidateSelect = false;
  bool requestHeaderModify = false;
  bool responseObserve = false;
  // Phases 2-4 capabilities.
  bool routeRegister = false;
  bool frontendAssets = false;
  bool middlewareIngress = false;
  bool middlewareProviderSelected = false;
  bool middlewareUpstreamRequest = false;
  bool middlewareResponseChunk = false;
  bool middlewareResponseComplete = false;
  bool providerRegister = false;
  bool providerCustomProtocol = false;
  bool outboundFetch = false;
  bool persistentKv = false;
  bool timers = false;
  bool providerContext = false;
  bool userContext = false;
  bool configSchema = false;
  bool secrets = false;
  bool pluginApi = false;

  // Legacy ABI bits (low 6 bits) mapped onto the named flags.
  uint32_t legacyMask() const;
  uint32_t v2Mask() const;
  bool has(const std::string& name) const;
  static ExtensionCapabilitySet fromMask(uint32_t legacyMask, uint32_t v2Mask);
};

bool isKnownCapabilityName(const std::string& name);
std::optional<std::string> normalizeCapabilityName(const std::string& raw);
std::vector<std::string> capabilityNames(const ExtensionCapabilitySet& set);
Json::Value capabilityNamesToJson(const ExtensionCapabilitySet& set);

// ---------------------------------------------------------------------------
// Extension phases.
// ---------------------------------------------------------------------------
enum class ExtensionPhase {
  IngressRequest,
  ProviderSelected,
  UpstreamRequest,
  ResponseChunk,
  ResponseComplete,
  Log
};

const char* extensionPhaseName(ExtensionPhase phase);
bool isPolicyPhase(ExtensionPhase phase);
// Whether the granted capability set permits the plugin to receive/act in this
// phase. A plugin that exports a hook but was not granted the phase's
// capability is skipped entirely (no payload, no decision).
bool capabilityAllowsPhase(const ExtensionCapabilitySet& caps, ExtensionPhase phase);

struct ExtensionDescriptor {
  std::string id;
  std::string displayName;
  std::string version;
  std::string kind; // "native" | "quickjs"
  ExtensionCapabilitySet requested;
  ExtensionCapabilitySet granted;
  Json::Value configSchema = Json::Value(Json::objectValue);
  std::string failPolicy; // "" = inherit global observation policy
  int priority = 100;
};

struct UpstreamPatch {
  std::optional<std::string> endpoint;
  std::optional<std::string> method;
  std::optional<std::string> body;
  std::map<std::string, std::string> headers; // empty value = remove
};

struct PluginHttpResponse {
  int status = 200;
  std::map<std::string, std::string> headers;
  std::string body;
  std::string contentType = "application/json";
};

struct ChunkPatch {
  bool drop = false;
  std::optional<std::string> delta;
};

// Host context available to extensions during a call. Read-only and
// capability-gated; values are snapshotted by the manager/executor before the
// call so plugins never hold host pointers past the call.
struct ExtensionHostContext {
  std::string requestId;
  uint32_t attemptNo = 0;
  std::string userId;
  std::string username;
  std::string userRole;
  std::string model;
  std::string protocol;
  std::string sessionId;
  bool stream = false;
  // Provider context (nullable parts when not selected yet).
  std::string accountId;
  std::string templateId;
  std::string providerProtocol;
  std::string providerModel;
  std::string endpoint;
  std::string baseUrl;
  // Log context.
  int logLevel = 0;
  std::string logMessage;
};

struct ExtensionDecision {
  bool abort = false;
  std::string errorCode;
  std::string errorMessage;
  std::vector<PluginHeaderOp> headerOps;
  std::optional<Json::Value> requestPatch;        // IngressRequest
  std::optional<uint32_t> selectedCandidate;      // ProviderSelected
  std::optional<UpstreamPatch> upstreamPatch;     // UpstreamRequest
  std::optional<ChunkPatch> chunkPatch;           // ResponseChunk
  std::optional<PluginHttpResponse> shortCircuit; // route/middleware
};

// Borrowed payload valid only during invoke().
struct ExtensionCall {
  PluginRequestState* state = nullptr;
  // Optional owning reference: when set, plugin runtimes must capture this
  // shared_ptr in deferred work so a timed-out call never touches a destroyed
  // state. `state` must alias the same object.
  std::shared_ptr<PluginRequestState> stateRef;
  PluginRequestMeta meta;
  const Json::Value* irRequestJson = nullptr; // IngressRequest / UpstreamRequest
  const std::vector<PluginCandidateView>* candidates = nullptr; // ProviderSelected
  uint32_t selectedIndex = 0;                                   // in/out
  const std::string* deltaType = nullptr; // ResponseChunk
  const std::string* deltaText = nullptr; // ResponseChunk
  uint64_t sequence = 0;
  bool isFinal = false;
  uint32_t attemptNo = 0;
  const Json::Value* responseSummaryJson = nullptr; // ResponseComplete
  int logLevel = 0;
  const std::string* logMessage = nullptr;
  ExtensionHostContext* hostCtx = nullptr;
};

// Result of one plugin invocation including failure classification.
struct ExtensionInvokeResult {
  ExtensionDecision decision;
  bool hookFound = false;
  bool failed = false; // plugin error / timeout / exception
  std::string failureCode;
  std::string failureMessage;
};

class ExtensionProvider {
 public:
  virtual ~ExtensionProvider() = default;
  virtual const ExtensionDescriptor& descriptor() const = 0;
  virtual bool hasHook(ExtensionPhase phase) const = 0;
  virtual ExtensionInvokeResult invoke(ExtensionPhase phase, ExtensionCall& call) = 0;
  virtual void shutdown() = 0;
  // Runtime list JSON (calls/errors/metrics/breaker...).
  virtual Json::Value runtimeJson() const = 0;
};

} // namespace mr
