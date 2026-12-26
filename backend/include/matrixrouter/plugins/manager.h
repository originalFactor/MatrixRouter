#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <json/json.h>

#include "matrixrouter/core/config.h"
#include "matrixrouter/persistence/db.h"
#include "matrixrouter/plugins/extension.h"

namespace mr {

class MasterKey;

struct PluginDecision {
  bool abort = false;
  std::string errorCode;
  std::string errorMessage;
  std::vector<PluginHeaderOp> headerOps;
  // Extended decision fields (phases 2-4).
  std::optional<Json::Value> requestPatch;
  std::optional<uint32_t> selectedCandidate;
  std::optional<UpstreamPatch> upstreamPatch;
  std::optional<ChunkPatch> chunkPatch;
  std::optional<PluginHttpResponse> shortCircuit;
};

// A registered plugin HTTP route (/<ns>/api/...).
struct PluginRouteInfo {
  std::string pluginId;
  std::string namespaceId;
  std::string method;
  std::string path; // full path including /<ns>/api prefix
  std::string auth = "admin"; // admin | user | public
  int rateLimitPerMinute = 60;
  size_t maxBodyBytes = 1024 * 1024;
  int timeoutMs = 500;
};

struct PluginRouteRequest {
  std::string method;
  std::string path;
  std::string query;
  std::map<std::string, std::string> headers;
  std::string body;
  std::string userId;
  std::string username;
  std::string role;
  bool authenticated = false;
  bool isAdmin = false;
};

struct PluginRouteResult {
  bool handled = false;
  int status = 200;
  std::string contentType = "application/json";
  std::map<std::string, std::string> headers;
  std::string body;
  std::string errorCode;
  std::string errorMessage;
};

// A registered plugin provider (phase 4).
struct PluginProviderDef {
  std::string pluginId;
  std::string id;
  std::string displayName;
  std::string protocol;
  std::string endpointTemplate;
  bool customProtocol = false;
  Json::Value models = Json::Value(Json::arrayValue);
  int defIndex = 0;
};

struct PluginTaskContext {
  std::string pluginId;
  std::string taskId;
  std::string taskType;
  std::string accountId;
  std::string providerKeyId;
  Json::Value credentials;
  std::string providerKey; // decrypted provider API key for this task (never logged)
  std::string authStyle;
  Json::Value requestSnapshot = Json::Value(Json::objectValue);
};

struct PluginTaskOutcome {
  bool ok = false;
  bool retryable = false;
  int httpStatus = 0;
  Json::Value result = Json::Value(Json::objectValue);
  std::string error;
};

// True when a textual IP (canonical resolver output) is in a private,
// loopback, link-local, CGNAT, multicast, unspecified, reserved or
// documentation range. Unparseable values fail closed (return true).
bool isPrivateOrReservedIpText(const std::string& ip);

class PluginManager {
 public:
  PluginManager(SqliteDb& db, Config cfg, std::function<void(const std::string&)> log,
                const MasterKey* masterKey = nullptr, const std::string& databasePath = "");
  ~PluginManager();

  PluginManager(const PluginManager&) = delete;
  PluginManager& operator=(const PluginManager&) = delete;

  void loadConfigured();
  void shutdown();

  bool hasPlugins() const;
  // True when any extension provider responds to the phase (fast path gate).
  bool hasPhaseHooks(ExtensionPhase phase) const;

  // Legacy hook entry points (kept for executor call sites).
  PluginDecision onRequest(std::shared_ptr<PluginRequestState> state, const PluginRequestMeta& meta);
  PluginDecision onUpstreamSelect(std::shared_ptr<PluginRequestState> state, const std::string& requestId,
                                  const std::string& policyId,
                                  const std::string& previousErrorCategory,
                                  const std::vector<PluginCandidateView>& candidates,
                                  uint32_t attemptNo, uint32_t& inOutSelectedIndex);
  PluginDecision onResponseChunk(std::shared_ptr<PluginRequestState> state, const std::string& requestId,
                                 const std::string& protocol, const std::string& deltaType,
                                 const std::string& deltaText, uint64_t sequence,
                                 uint32_t attemptNo, bool isFinal);
  void onLog(std::shared_ptr<PluginRequestState> state, const std::string& requestId, int level,
             const std::string& message);

  // Extended unified phase invocation (phase 3). The state is passed by
  // shared_ptr so deferred (timed-out) worker work can never touch a destroyed
  // request state.
  PluginDecision invokePhase(ExtensionPhase phase, std::shared_ptr<PluginRequestState> state,
                             const PluginRequestMeta& meta, const ExtensionHostContext& hostCtx,
                             const Json::Value* payload = nullptr,
                             const std::vector<PluginCandidateView>* candidates = nullptr,
                             uint32_t* inOutSelectedIndex = nullptr);

  // ---- Admin / management ------------------------------------------------
  Json::Value listPluginsJson() const;
  // Reloads a QuickJS plugin or unloads either plugin kind by id. Native
  // plugins still cannot be reloaded at runtime. Returns false with message on error.
  bool reloadPlugin(const std::string& pluginId, std::string& errorMessage);
  bool unloadPlugin(const std::string& pluginId, std::string& errorMessage);
  bool setPluginEnabled(const std::string& pluginId, bool enabled, std::string& errorMessage);
  bool removePlugin(const std::string& pluginId, std::string& errorMessage);
  bool resetCircuit(const std::string& pluginId, std::string& errorMessage);
  // Merges the stored plugin_config with allow[] config and applies it to a
  // loaded QuickJS plugin (config_schema validated beforehand).
  bool updatePluginConfig(const std::string& pluginId, const Json::Value& config,
                          std::string& errorMessage);
  Json::Value pluginConfig(const std::string& pluginId) const;
  // Installs an administrator-uploaded native DLL or QuickJS ZIP and activates
  // it in the current process. The installed package is restored on startup.
  bool installUploadedPackage(const std::string& sourcePath, const std::string& fileName,
                              Json::Value& result, std::string& errorCode,
                              std::string& errorMessage);

  // ---- Plugin routes (phase 2) -------------------------------------------
  std::vector<PluginRouteInfo> listRoutes() const;
  // Dispatches a matching route. Returns handled=false when no route matches.
  PluginRouteResult dispatchRoute(const PluginRouteRequest& request);

  // ---- Plugin frontends (phase 2) ----------------------------------------
  Json::Value listFrontendsJson() const;
  // Reads a static frontend asset from any plugin package. Returns false when
  // not found.
  bool readFrontendAsset(const std::string& pluginId, const std::string& assetPath,
                         std::string& content, std::string& contentType, bool& isEntry);

  // ---- Plugin providers (phase 4) ----------------------------------------
  std::vector<PluginProviderDef> listProviderDefs() const;
  bool hasProviderProtocol(const std::string& protocol) const;
  // Invokes a provider definition function (e.g. transform/checkin/balance or
  // buildRequest/parseChunk). Returns false with errorCode/errorMessage.
  bool invokeProviderDefFn(const std::string& pluginId, int defIndex, const std::string& member,
                           const std::vector<Json::Value>& args, Json::Value& out,
                           std::string& errorCode, std::string& errorMessage);

  // ---- Plugin tasks (phase 1, replaces sidecar) --------------------------
  // Runs a plugin task on the plugin's JS worker thread; returns the outcome.
  PluginTaskOutcome runPluginTask(const PluginTaskContext& ctx);
  // Loaded handlers by task type and plugin ID, including registered fields.
  Json::Value taskForms() const;
  // Returns true when some loaded plugin can handle plugin tasks (exports
  // onPluginTask) or explicitly handles the task type.
  bool hasTaskHandler(const std::string& taskType) const;
  // Returns the id of the single loaded plugin that can handle `taskType`, or
  // an empty string when none or more than one plugin qualifies (the caller
  // must then require an explicit plugin id).
  std::string taskPluginId(const std::string& taskType) const;

  // ---- Timers ------------------------------------------------------------
  // Runs due timer callbacks for all loaded JS plugins (called from scheduler).
  void runDueTimers();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace mr
