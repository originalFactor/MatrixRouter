#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <json/json.h>

#include "matrixrouter/core/config.h"
#include "matrixrouter/persistence/db.h"

namespace mr {

struct PluginRequestState {
  // extension id -> revision -> JSON snapshot (borrowed by plugins during hooks)
  std::map<std::string, std::map<uint32_t, std::string>> extensions;
  // plugin id -> request-private KV
  std::unordered_map<std::string, std::unordered_map<std::string, std::string>> kv;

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

struct PluginDecision {
  bool abort = false;
  std::string errorCode;
  std::string errorMessage;
  std::vector<PluginHeaderOp> headerOps;
};

class PluginManager {
 public:
  PluginManager(SqliteDb& db, Config cfg, std::function<void(const std::string&)> log);
  ~PluginManager();

  PluginManager(const PluginManager&) = delete;
  PluginManager& operator=(const PluginManager&) = delete;

  void loadConfigured();
  void shutdown();

  bool hasPlugins() const;

  PluginDecision onRequest(PluginRequestState& state, const PluginRequestMeta& meta);
  PluginDecision onUpstreamSelect(PluginRequestState& state, const std::string& requestId,
                                  const std::string& policyId,
                                  const std::string& previousErrorCategory,
                                  const std::vector<PluginCandidateView>& candidates,
                                  uint32_t attemptNo, uint32_t& inOutSelectedIndex);
  PluginDecision onResponseChunk(PluginRequestState& state, const std::string& requestId,
                                 const std::string& protocol, const std::string& deltaType,
                                 const std::string& deltaText, uint64_t sequence,
                                 uint32_t attemptNo, bool isFinal);
  void onLog(PluginRequestState& state, const std::string& requestId, int level,
             const std::string& message);

  Json::Value listPluginsJson() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace mr
