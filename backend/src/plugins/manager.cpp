#include "matrixrouter/plugins/manager.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <sstream>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <mr/gw_plugin.h>

#include "matrixrouter/audit/store.h"
#include "matrixrouter/core/util.h"

namespace mr {
namespace {

std::string gwToStd(gw_string s) {
  if (!s.data || s.len == 0) return std::string();
  return std::string(s.data, s.len);
}

gw_string stdToGw(const std::string& s) {
  gw_string g;
  g.data = s.data();
  g.len = s.size();
  return g;
}

std::string capabilityNamesText(uint32_t mask) {
  std::vector<std::string> names;
  if (mask & GW_CAP_LOG) names.push_back("log");
  if (mask & GW_CAP_METRICS) names.push_back("metrics");
  if (mask & GW_CAP_REQUEST_KV) names.push_back("request_kv");
  if (mask & GW_CAP_CANDIDATE_SELECT) names.push_back("candidate_select");
  if (mask & GW_CAP_REQUEST_HEADER_MODIFY) names.push_back("request_header_modify");
  if (mask & GW_CAP_RESPONSE_OBSERVE) names.push_back("response_observe");
  return join(names, ",");
}

Json::Value capabilityNamesJson(uint32_t mask) {
  Json::Value arr(Json::arrayValue);
  if (mask & GW_CAP_LOG) arr.append("log");
  if (mask & GW_CAP_METRICS) arr.append("metrics");
  if (mask & GW_CAP_REQUEST_KV) arr.append("request_kv");
  if (mask & GW_CAP_CANDIDATE_SELECT) arr.append("candidate_select");
  if (mask & GW_CAP_REQUEST_HEADER_MODIFY) arr.append("request_header_modify");
  if (mask & GW_CAP_RESPONSE_OBSERVE) arr.append("response_observe");
  return arr;
}

std::string levelName(uint32_t level) {
  switch (level) {
    case GW_LOG_DEBUG:
      return "debug";
    case GW_LOG_INFO:
      return "info";
    case GW_LOG_WARN:
      return "warn";
    case GW_LOG_ERROR:
      return "error";
    default:
      return "info";
  }
}

struct PluginRuntime {
  std::string configId;
  std::string pluginId;
  std::string displayName;
  std::string version;
  std::string path;
  std::string sha256;
  std::string factoryId;
  uint32_t requestedCaps = 0;
  uint32_t grantedCaps = 0;
  std::string failPolicy; // observation fail policy: fail_open | fail_closed
  Json::Value configObj = Json::Value(Json::objectValue);
  std::string configJson = "{}";
  std::function<void(const std::string&)> logFn;

  gw_host_api hostApi{};
  const gw_factory* factory = nullptr;
  gw_plugin_instance* instance = nullptr;
  const gw_plugin_hooks* hooks = nullptr;
  void* libHandle = nullptr;
  bool loaded = false;
  std::string error;
  std::atomic<bool> accepting{true};
  std::string loadedAt;

  mutable std::mutex callMutex;
  uint64_t nextCallId = 0;
  std::unordered_map<uint64_t, int64_t> activeCalls;
  std::atomic<int64_t> hookCalls{0};
  std::atomic<int64_t> hookErrors{0};
  std::atomic<int64_t> slowCalls{0};

  std::mutex metricsMutex;
  std::map<std::string, double> metrics;
};

struct InvocationContext {
  PluginRuntime* plugin = nullptr;
  PluginRequestState* state = nullptr;
  std::string requestId;
  uint32_t attemptNo = 0;
};

thread_local InvocationContext* t_invocation = nullptr;

std::string copyToBuffer(const std::string& value, char* outBuf, size_t* inoutLen) {
  if (!inoutLen) return "invalid";
  size_t required = value.size() + 1;
  if (!outBuf) {
    *inoutLen = required;
    return "too_small";
  }
  if (*inoutLen < required) {
    *inoutLen = required;
    return "too_small";
  }
  std::memcpy(outBuf, value.data(), value.size());
  outBuf[value.size()] = '\0';
  *inoutLen = required;
  return "ok";
}

void hostLog(void* ctx, uint32_t level, const char* message) {
  auto* p = static_cast<PluginRuntime*>(ctx);
  if (!p || !(p->grantedCaps & GW_CAP_LOG)) return;
  std::string msg = message ? sanitizeForLog(message, 1024) : std::string();
  if (p->logFn) {
    p->logFn("plugin[" + p->pluginId + "] " + levelName(level) + ": " + msg);
  }
}

int32_t hostConfigGet(void* ctx, const char* key, char* outBuf, size_t* inoutLen) {
  auto* p = static_cast<PluginRuntime*>(ctx);
  if (!p || !key || !inoutLen) return GW_ERR_INVALID_ARGUMENT;
  if (!p->configObj.isObject() || !p->configObj.isMember(key)) return GW_ERR_NOT_FOUND;
  const Json::Value& v = p->configObj[key];
  if (v.isNull()) return GW_ERR_NOT_FOUND;
  std::string value = v.isString() ? v.asString() : dumpJson(v);
  std::string r = copyToBuffer(value, outBuf, inoutLen);
  if (r == "ok") return GW_OK;
  if (r == "too_small") return GW_ERR_TOO_SMALL;
  return GW_ERR_INVALID_ARGUMENT;
}

PluginRequestState* currentRequestState(PluginRuntime* p) {
  if (!t_invocation || !t_invocation->plugin || t_invocation->plugin != p ||
      !t_invocation->state) {
    return nullptr;
  }
  return t_invocation->state;
}

int32_t hostKvSet(void* ctx, const char* key, const char* value) {
  auto* p = static_cast<PluginRuntime*>(ctx);
  if (!p || !(p->grantedCaps & GW_CAP_REQUEST_KV)) return GW_ERR_DENIED;
  PluginRequestState* state = currentRequestState(p);
  if (!state) return GW_ERR_DENIED;
  if (!key || !*key || std::strlen(key) > 128 || !value) return GW_ERR_INVALID_ARGUMENT;
  size_t valueLen = std::strlen(value);
  if (valueLen > 64 * 1024) return GW_ERR_INVALID_ARGUMENT;
  auto& kv = state->kv[p->pluginId];
  size_t total = valueLen;
  for (const auto& e : kv) {
    if (e.first == key) continue;
    total += e.first.size() + e.second.size();
  }
  if (total > 256 * 1024 || kv.size() > 512) return GW_ERR_INVALID_ARGUMENT;
  kv[key] = std::string(value, valueLen);
  return GW_OK;
}

int32_t hostKvGet(void* ctx, const char* key, char* outBuf, size_t* inoutLen) {
  auto* p = static_cast<PluginRuntime*>(ctx);
  if (!p || !(p->grantedCaps & GW_CAP_REQUEST_KV)) return GW_ERR_DENIED;
  PluginRequestState* state = currentRequestState(p);
  if (!state) return GW_ERR_DENIED;
  if (!key || !inoutLen) return GW_ERR_INVALID_ARGUMENT;
  auto it = state->kv.find(p->pluginId);
  if (it == state->kv.end()) return GW_ERR_NOT_FOUND;
  auto vit = it->second.find(key);
  if (vit == it->second.end()) return GW_ERR_NOT_FOUND;
  std::string r = copyToBuffer(vit->second, outBuf, inoutLen);
  if (r == "ok") return GW_OK;
  if (r == "too_small") return GW_ERR_TOO_SMALL;
  return GW_ERR_INVALID_ARGUMENT;
}

int32_t hostKvDelete(void* ctx, const char* key) {
  auto* p = static_cast<PluginRuntime*>(ctx);
  if (!p || !(p->grantedCaps & GW_CAP_REQUEST_KV)) return GW_ERR_DENIED;
  PluginRequestState* state = currentRequestState(p);
  if (!state) return GW_ERR_DENIED;
  if (!key) return GW_ERR_INVALID_ARGUMENT;
  auto it = state->kv.find(p->pluginId);
  if (it != state->kv.end()) it->second.erase(key);
  return GW_OK;
}

void hostMetricAdd(void* ctx, const char* name, double value, const char* labelsJson) {
  auto* p = static_cast<PluginRuntime*>(ctx);
  if (!p || !(p->grantedCaps & GW_CAP_METRICS) || !name || !*name) return;
  std::string key = sanitizeForLog(name, 128);
  if (labelsJson && *labelsJson && std::strcmp(labelsJson, "{}") != 0) {
    key += "|" + sanitizeForLog(labelsJson, 256);
  }
  std::lock_guard<std::mutex> lock(p->metricsMutex);
  if (p->metrics.size() >= 256 && !p->metrics.count(key)) return;
  p->metrics[key] += value;
}

int32_t hostExtensionGet(void* ctx, const char* extensionId, uint32_t revision,
                         gw_extension_view* outView) {
  auto* p = static_cast<PluginRuntime*>(ctx);
  if (!p || !extensionId || !outView) return GW_ERR_INVALID_ARGUMENT;
  if ((outView->abi_version >> 16) != GW_ABI_MAJOR ||
      outView->struct_size < sizeof(gw_extension_view)) {
    return GW_ERR_INVALID_ARGUMENT;
  }
  PluginRequestState* state = currentRequestState(p);
  if (!state) return GW_ERR_DENIED;
  auto it = state->extensions.find(extensionId);
  if (it == state->extensions.end() || it->second.empty()) return GW_ERR_NOT_FOUND;
  const std::string* data = nullptr;
  uint32_t foundRevision = 0;
  if (revision == 0) {
    auto rit = it->second.rbegin();
    foundRevision = rit->first;
    data = &rit->second;
  } else {
    auto rit = it->second.find(revision);
    if (rit == it->second.end()) return GW_ERR_NOT_FOUND;
    foundRevision = rit->first;
    data = &rit->second;
  }
  outView->abi_version = GW_ABI_VERSION;
  outView->struct_size = static_cast<uint32_t>(sizeof(gw_extension_view));
  outView->revision = foundRevision;
  outView->reserved = 0;
  outView->data.data = data->data();
  outView->data.len = data->size();
  return GW_OK;
}

void* loadLibrary(const std::string& path, std::string& err) {
#if defined(_WIN32)
  HMODULE h = LoadLibraryA(path.c_str());
  if (!h) err = "LoadLibrary failed (error " + std::to_string(GetLastError()) + ")";
  return static_cast<void*>(h);
#else
  void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!h) {
    const char* e = dlerror();
    err = e ? e : "dlopen failed";
  }
  return h;
#endif
}

void unloadLibrary(void* handle) {
  if (!handle) return;
#if defined(_WIN32)
  FreeLibrary(static_cast<HMODULE>(handle));
#else
  dlclose(handle);
#endif
}

gw_entry_fn lookupEntry(void* handle, std::string& err) {
#if defined(_WIN32)
  FARPROC p = GetProcAddress(static_cast<HMODULE>(handle), "gw_entry");
  if (!p) err = "missing gw_entry export";
  return reinterpret_cast<gw_entry_fn>(p);
#else
  dlerror();
  void* p = dlsym(handle, "gw_entry");
  const char* e = dlerror();
  if (e) {
    err = std::string("missing gw_entry export: ") + e;
    return nullptr;
  }
  return reinterpret_cast<gw_entry_fn>(p);
#endif
}

} // namespace

void PluginRequestState::setExtension(const std::string& id, uint32_t revision,
                                      const std::string& data) {
  extensions[id][revision] = data;
}

struct PluginManager::Impl {
  SqliteDb& db;
  Config cfg;
  std::function<void(const std::string&)> log;
  mutable std::shared_mutex mutex;
  std::vector<std::unique_ptr<PluginRuntime>> plugins;
  std::atomic<bool> stopping{false};

  Impl(SqliteDb& d, Config c, std::function<void(const std::string&)> l)
      : db(d), cfg(std::move(c)), log(std::move(l)) {}

  ~Impl() { shutdown(); }

  void persistPluginState(const std::string& pluginId, const std::string& name,
                          const std::string& version, const std::string& path,
                          const std::string& sha256, uint32_t requested, uint32_t granted,
                          const std::string& status, const std::string& error,
                          const std::string& loadedAt) {
    try {
      db.execute(
          "INSERT INTO plugin_state(plugin_id, name, version, library_path, library_sha256, "
          "requested_capabilities, granted_capabilities, status, last_error, loaded_at, "
          "updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?) "
          "ON CONFLICT(plugin_id) DO UPDATE SET name=excluded.name, version=excluded.version, "
          "library_path=excluded.library_path, library_sha256=excluded.library_sha256, "
          "requested_capabilities=excluded.requested_capabilities, "
          "granted_capabilities=excluded.granted_capabilities, status=excluded.status, "
          "last_error=excluded.last_error, loaded_at=excluded.loaded_at, "
          "updated_at=excluded.updated_at",
          {SqlValue::text(pluginId), SqlValue::text(name), SqlValue::text(version),
           SqlValue::text(path), SqlValue::text(sha256), SqlValue::integer(requested),
           SqlValue::integer(granted), SqlValue::text(status),
           error.empty() ? SqlValue::null() : SqlValue::text(error),
           loadedAt.empty() ? SqlValue::null() : SqlValue::text(loadedAt),
           SqlValue::text(nowIso())});
    } catch (const std::exception& e) {
      if (log) log(std::string("plugin state persistence failed: ") + e.what());
    }
  }

  void auditPlugin(const std::string& action, const std::string& pluginId,
                   const std::string& detailJson) {
    try {
      AuditStore(db).record("system", "gateway", action, "plugin", pluginId, detailJson);
    } catch (...) {
    }
  }

  void recordFailure(const std::string& id, const std::string& path, const std::string& sha,
                     const std::string& error, const std::string& action = "plugin_load_failed") {
    persistPluginState(id, "", "", path, sha, 0, 0, "failed", error, "");
    Json::Value detail(Json::objectValue);
    detail["path"] = path;
    detail["sha256"] = sha;
    detail["error"] = sanitizeForLog(error, 300);
    auditPlugin(action, id, dumpJson(detail));
    if (log) log("plugin load rejected [" + id + "]: " + error);
  }

  std::unique_ptr<PluginRuntime> loadOne(const PluginsConfig::Entry& entry) {
    std::string path = entry.path;
    std::string configId = entry.id.empty() ? path : entry.id;
    std::string sha;
    try {
      std::ifstream in(path, std::ios::binary);
      if (!in) {
        recordFailure(configId, path, "", "cannot open plugin library");
        return nullptr;
      }
      std::stringstream ss;
      ss << in.rdbuf();
      sha = sha256Hex(ss.str());
    } catch (const std::exception& e) {
      recordFailure(configId, path, "", e.what());
      return nullptr;
    }
    if (!entry.sha256.empty() && toLower(entry.sha256) != sha) {
      recordFailure(configId, path, sha, "sha256 does not match allowlist");
      return nullptr;
    }

    std::string err;
    void* lib = loadLibrary(path, err);
    if (!lib) {
      recordFailure(configId, path, sha, err);
      return nullptr;
    }
    gw_entry_fn entryFn = lookupEntry(lib, err);
    if (!entryFn) {
      unloadLibrary(lib);
      recordFailure(configId, path, sha, err);
      return nullptr;
    }
    const gw_factory* factory = nullptr;
    int32_t rc = entryFn(entry.factory_id.c_str(), GW_ABI_MAJOR, GW_ABI_MINOR, &factory);
    if (rc != 0 || !factory) {
      unloadLibrary(lib);
      recordFailure(configId, path, sha, "gw_entry rejected host ABI or factory id");
      return nullptr;
    }
    if ((factory->abi_version >> 16) != GW_ABI_MAJOR ||
        factory->struct_size < sizeof(gw_factory) || !factory->get_descriptor ||
        !factory->create_instance) {
      unloadLibrary(lib);
      recordFailure(configId, path, sha, "invalid gw_factory ABI or missing functions");
      return nullptr;
    }
    const gw_plugin_descriptor* desc = factory->get_descriptor();
    if (!desc || (desc->abi_version >> 16) != GW_ABI_MAJOR ||
        desc->struct_size < sizeof(gw_plugin_descriptor)) {
      unloadLibrary(lib);
      recordFailure(configId, path, sha, "invalid plugin descriptor");
      return nullptr;
    }
    std::string pluginId = gwToStd(desc->plugin_id);
    if (pluginId.empty() || pluginId.size() > 128) {
      unloadLibrary(lib);
      recordFailure(configId, path, sha, "invalid plugin_id");
      return nullptr;
    }
    uint32_t requested = desc->requested_capabilities;
    if ((requested & ~entry.granted_capabilities) != 0) {
      std::string detail = "requested capabilities (" + capabilityNamesText(requested) +
                           ") exceed granted (" + capabilityNamesText(entry.granted_capabilities) +
                           ")";
      unloadLibrary(lib);
      recordFailure(pluginId, path, sha, detail, "plugin_capability_denied");
      return nullptr;
    }

    auto rt = std::make_unique<PluginRuntime>();
    rt->configId = configId;
    rt->pluginId = pluginId;
    rt->displayName = gwToStd(desc->display_name);
    rt->version = gwToStd(desc->plugin_version);
    rt->path = path;
    rt->sha256 = sha;
    rt->factoryId = entry.factory_id;
    rt->requestedCaps = requested;
    rt->grantedCaps = entry.granted_capabilities;
    rt->failPolicy = entry.fail_policy.empty() ? cfg.plugins.observation_fail_policy
                                               : entry.fail_policy;
    rt->configJson = entry.config_json.empty() ? "{}" : entry.config_json;
    rt->logFn = log;
    rt->libHandle = lib;
    rt->factory = factory;
    Json::Value cfgObj;
    if (!tryParseJson(rt->configJson, cfgObj) || !cfgObj.isObject()) {
      unloadLibrary(lib);
      recordFailure(pluginId, path, sha, "plugin config is not a JSON object");
      return nullptr;
    }
    rt->configObj = cfgObj;

    rt->hostApi.abi_version = GW_ABI_VERSION;
    rt->hostApi.struct_size = static_cast<uint32_t>(sizeof(gw_host_api));
    rt->hostApi.host_ctx = rt.get();
    rt->hostApi.log = hostLog;
    rt->hostApi.config_get = hostConfigGet;
    rt->hostApi.kv_set = hostKvSet;
    rt->hostApi.kv_get = hostKvGet;
    rt->hostApi.kv_delete = hostKvDelete;
    rt->hostApi.metric_add = hostMetricAdd;
    rt->hostApi.extension_get = hostExtensionGet;

    gw_string cfgGw = stdToGw(rt->configJson);
    gw_plugin_instance* inst = nullptr;
    rc = factory->create_instance(&rt->hostApi, &cfgGw, &inst);
    if (rc != 0 || !inst) {
      if (factory->deinit) factory->deinit();
      unloadLibrary(lib);
      recordFailure(pluginId, path, sha, "create_instance failed");
      return nullptr;
    }
    if ((inst->abi_version >> 16) != GW_ABI_MAJOR ||
        inst->struct_size < sizeof(gw_plugin_instance) || !inst->hooks || !inst->destroy ||
        (inst->hooks->abi_version >> 16) != GW_ABI_MAJOR ||
        inst->hooks->struct_size < sizeof(gw_plugin_hooks)) {
      if (inst->destroy) inst->destroy(inst);
      if (factory->deinit) factory->deinit();
      unloadLibrary(lib);
      recordFailure(pluginId, path, sha, "invalid plugin instance or hooks ABI");
      return nullptr;
    }
    if (!inst->hooks->on_request) {
      inst->destroy(inst);
      if (factory->deinit) factory->deinit();
      unloadLibrary(lib);
      recordFailure(pluginId, path, sha, "required hook on_request is missing");
      return nullptr;
    }
    rt->instance = inst;
    rt->hooks = inst->hooks;
    rt->loaded = true;
    rt->loadedAt = nowIso();

    persistPluginState(rt->pluginId, rt->displayName, rt->version, path, sha, requested,
                       rt->grantedCaps, "loaded", "", rt->loadedAt);
    Json::Value detail(Json::objectValue);
    detail["path"] = path;
    detail["sha256"] = sha;
    detail["version"] = rt->version;
    detail["granted_capabilities"] = capabilityNamesText(rt->grantedCaps);
    auditPlugin("plugin_loaded", rt->pluginId, dumpJson(detail));
    if (log) {
      log("loaded plugin " + rt->pluginId + " v" + rt->version + " caps=" +
          capabilityNamesText(rt->grantedCaps));
    }
    return rt;
  }

  void loadConfigured() {
    if (!cfg.plugins.enabled) {
      if (log) log("plugins disabled by configuration");
      return;
    }
    std::unique_lock<std::shared_mutex> lock(mutex);
    for (const auto& entry : cfg.plugins.entries) {
      auto rt = loadOne(entry);
      if (rt) plugins.push_back(std::move(rt));
    }
  }

  void shutdown() {
    if (stopping.exchange(true)) return;
    std::unique_lock<std::shared_mutex> lock(mutex);
    for (auto& rt : plugins) {
      rt->accepting.store(false);
      if (rt->instance) {
        if (rt->instance->destroy) rt->instance->destroy(rt->instance);
        rt->instance = nullptr;
      }
      rt->hooks = nullptr;
      if (rt->factory && rt->factory->deinit) rt->factory->deinit();
      rt->factory = nullptr;
      if (rt->libHandle) {
        unloadLibrary(rt->libHandle);
        rt->libHandle = nullptr;
      }
      if (rt->loaded) {
        persistPluginState(rt->pluginId, rt->displayName, rt->version, rt->path, rt->sha256,
                           rt->requestedCaps, rt->grantedCaps, "unloaded", "", rt->loadedAt);
      }
      rt->loaded = false;
    }
    plugins.clear();
  }
};

PluginManager::PluginManager(SqliteDb& db, Config cfg,
                             std::function<void(const std::string&)> log)
    : impl_(std::make_unique<Impl>(db, std::move(cfg), std::move(log))) {}

PluginManager::~PluginManager() {
  if (impl_) impl_->shutdown();
}

void PluginManager::loadConfigured() { impl_->loadConfigured(); }

void PluginManager::shutdown() { impl_->shutdown(); }

bool PluginManager::hasPlugins() const {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  for (const auto& p : impl_->plugins) {
    if (p->loaded) return true;
  }
  return false;
}

namespace {

bool hasStuckCall(PluginRuntime& p, int timeoutMs) {
  std::lock_guard<std::mutex> lock(p.callMutex);
  int64_t now = nowMs();
  for (const auto& kv : p.activeCalls) {
    if (now - kv.second > timeoutMs) return true;
  }
  return false;
}

uint64_t beginCall(PluginRuntime& p) {
  std::lock_guard<std::mutex> lock(p.callMutex);
  uint64_t id = ++p.nextCallId;
  p.activeCalls[id] = nowMs();
  return id;
}

int64_t endCall(PluginRuntime& p, uint64_t id) {
  std::lock_guard<std::mutex> lock(p.callMutex);
  int64_t start = nowMs();
  auto it = p.activeCalls.find(id);
  if (it != p.activeCalls.end()) {
    start = it->second;
    p.activeCalls.erase(it);
  }
  return nowMs() - start;
}

bool isHeaderFieldName(const std::string& name) {
  if (name.empty() || name.size() > 128) return false;
  for (unsigned char c : name) {
    if (c <= 0x20 || c >= 0x7f || c == ':' || c == '(' || c == ')' || c == ',' ||
        c == '/' || c == ';' || c == '<' || c == '=' || c == '>' || c == '?' ||
        c == '@' || c == '[' || c == '\\' || c == ']' || c == '{' || c == '}' ||
        c == '"') {
      return false;
    }
  }
  return true;
}

bool containsHeaderBreak(const std::string& s) {
  for (char c : s) {
    if (c == '\r' || c == '\n' || c == '\0') return true;
  }
  return false;
}

void applyPolicyFailure(PluginRuntime& p, bool policyHook, const std::string& code,
                        const std::string& message, PluginDecision& decision,
                        const std::function<void(const std::string&)>& log) {
  bool failClosed = policyHook || p.failPolicy == "fail_closed";
  if (failClosed) {
    decision.abort = true;
    if (decision.errorCode.empty()) decision.errorCode = code;
    if (decision.errorMessage.empty()) decision.errorMessage = message;
  } else if (log) {
    log("plugin " + p.pluginId + " observation hook error ignored (fail_open): " + message);
  }
}

void recordSlow(PluginRuntime& p, const char* hookName, int64_t durationMs, int slowWarnMs,
                const std::function<void(const std::string&)>& log) {
  p.hookCalls.fetch_add(1);
  if (durationMs > slowWarnMs) {
    p.slowCalls.fetch_add(1);
    if (log) {
      log("slow plugin hook: plugin=" + p.pluginId + " hook=" + hookName + " duration_ms=" +
          std::to_string(durationMs) + " threshold_ms=" + std::to_string(slowWarnMs));
    }
  }
}

} // namespace

PluginDecision PluginManager::onRequest(PluginRequestState& state, const PluginRequestMeta& meta) {
  PluginDecision decision;
  if (impl_->stopping.load()) return decision;
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  if (impl_->stopping.load()) return decision;
  const int slowWarn = impl_->cfg.plugins.slow_hook_warn_ms;
  const int timeoutMs = impl_->cfg.plugins.timeout_ms;

  for (auto& rt : impl_->plugins) {
    if (!rt->loaded || !rt->hooks) continue;
    PluginRuntime& p = *rt;
    if (!p.accepting.load() || hasStuckCall(p, timeoutMs)) {
      applyPolicyFailure(p, true, "plugin_timeout", "plugin is unavailable or timed out",
                         decision, impl_->log);
      return decision;
    }
    gw_request_info info{};
    info.abi_version = GW_ABI_VERSION;
    info.struct_size = static_cast<uint32_t>(sizeof(gw_request_info));
    info.request_id = stdToGw(meta.requestId);
    info.user_id = stdToGw(meta.userId);
    info.session_id = stdToGw(meta.sessionId);
    info.model = stdToGw(meta.model);
    info.client_protocol = stdToGw(meta.protocol);
    info.trace_id = stdToGw(meta.traceId);
    info.metadata_json = stdToGw(meta.metadataJson);
    info.stream = meta.stream ? 1u : 0u;
    info.attempt_budget = meta.attemptBudget;

    gw_hook_result res{};
    res.abi_version = GW_ABI_VERSION;
    res.struct_size = static_cast<uint32_t>(sizeof(gw_hook_result));
    res.decision = GW_DECISION_CONTINUE;

    uint64_t callId = beginCall(p);
    InvocationContext ctx{&p, &state, meta.requestId, 0};
    t_invocation = &ctx;
    int32_t rc = p.hooks->on_request(p.instance, &info, &res);
    t_invocation = nullptr;
    int64_t duration = endCall(p, callId);
    recordSlow(p, "on_request", duration, slowWarn, impl_->log);

    if (rc != 0) {
      p.hookErrors.fetch_add(1);
      applyPolicyFailure(p, true, "plugin_error",
                         "plugin " + p.pluginId + " on_request failed", decision, impl_->log);
      return decision;
    }
    if (res.decision == GW_DECISION_ABORT) {
      decision.abort = true;
      decision.errorCode = gwToStd(res.error_code);
      if (decision.errorCode.empty()) decision.errorCode = "request_rejected";
      decision.errorMessage = sanitizeForLog(gwToStd(res.error_message), 300);
      if (decision.errorMessage.empty()) decision.errorMessage = "Request rejected by plugin";
      return decision;
    }
    if (res.header_ops && res.header_op_count > 0) {
      if (!(p.grantedCaps & GW_CAP_REQUEST_HEADER_MODIFY)) {
        applyPolicyFailure(p, true, "plugin_capability_denied",
                           "plugin attempted header modification without capability", decision,
                           impl_->log);
        return decision;
      }
      if (res.header_op_count > 32) {
        applyPolicyFailure(p, true, "plugin_error", "too many plugin header operations",
                           decision, impl_->log);
        return decision;
      }
      for (uint32_t i = 0; i < res.header_op_count; ++i) {
        const gw_header_op& op = res.header_ops[i];
        if ((op.abi_version >> 16) != GW_ABI_MAJOR || op.struct_size < sizeof(gw_header_op)) {
          applyPolicyFailure(p, true, "plugin_error", "invalid plugin header op ABI",
                             decision, impl_->log);
          return decision;
        }
        std::string name = trim(gwToStd(op.name));
        std::string lname = toLower(name);
        if (name.empty() || name.size() > 128 ||
            (op.kind != GW_HEADER_SET && op.kind != GW_HEADER_REMOVE)) {
          applyPolicyFailure(p, true, "plugin_error", "invalid plugin header op", decision,
                             impl_->log);
          return decision;
        }
        if (lname == "authorization" || lname == "x-api-key" || lname == "host" ||
            lname == "content-length" || lname == "connection" ||
            lname == "transfer-encoding" || lname == "cookie" ||
            lname == "proxy-authorization") {
          applyPolicyFailure(p, true, "plugin_forbidden_header",
                             "plugin attempted to modify a forbidden header", decision,
                             impl_->log);
          return decision;
        }
        std::string value = gwToStd(op.value);
        if (!isHeaderFieldName(name) || containsHeaderBreak(gwToStd(op.name)) ||
            containsHeaderBreak(value)) {
          applyPolicyFailure(p, true, "plugin_forbidden_header",
                             "plugin attempted to set an invalid header", decision,
                             impl_->log);
          return decision;
        }
        PluginHeaderOp hop;
        hop.remove = op.kind == GW_HEADER_REMOVE;
        hop.name = name;
        hop.value = std::move(value);
        if (hop.value.size() > 4096) {
          applyPolicyFailure(p, true, "plugin_error", "plugin header value too large", decision,
                             impl_->log);
          return decision;
        }
        decision.headerOps.push_back(std::move(hop));
      }
    }
  }
  return decision;
}

PluginDecision PluginManager::onUpstreamSelect(
    PluginRequestState& state, const std::string& requestId, const std::string& policyId,
    const std::string& previousErrorCategory, const std::vector<PluginCandidateView>& candidates,
    uint32_t attemptNo, uint32_t& inOutSelectedIndex) {
  PluginDecision decision;
  if (impl_->stopping.load()) return decision;
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  const int slowWarn = impl_->cfg.plugins.slow_hook_warn_ms;
  const int timeoutMs = impl_->cfg.plugins.timeout_ms;

  std::vector<gw_candidate> gwCands;
  gwCands.reserve(candidates.size());
  for (const auto& c : candidates) {
    gw_candidate g{};
    g.abi_version = GW_ABI_VERSION;
    g.struct_size = static_cast<uint32_t>(sizeof(gw_candidate));
    g.account_id = stdToGw(c.accountId);
    g.template_id = stdToGw(c.templateId);
    g.protocol = stdToGw(c.protocol);
    g.model = stdToGw(c.model);
    g.priority = c.priority;
    g.weight = c.weight;
    gwCands.push_back(g);
  }

  for (auto& rt : impl_->plugins) {
    if (!rt->loaded || !rt->hooks) continue;
    PluginRuntime& p = *rt;
    if (!(p.grantedCaps & GW_CAP_CANDIDATE_SELECT)) continue;
    if (!p.hooks->on_upstream_select) continue;
    if (!p.accepting.load() || hasStuckCall(p, timeoutMs)) {
      applyPolicyFailure(p, true, "plugin_timeout", "plugin is unavailable or timed out",
                         decision, impl_->log);
      return decision;
    }
    gw_upstream_select_ctx ctx{};
    ctx.abi_version = GW_ABI_VERSION;
    ctx.struct_size = static_cast<uint32_t>(sizeof(gw_upstream_select_ctx));
    ctx.request_id = stdToGw(requestId);
    ctx.policy_id = stdToGw(policyId);
    ctx.previous_error_category = stdToGw(previousErrorCategory);
    ctx.candidates = gwCands.empty() ? nullptr : gwCands.data();
    ctx.candidate_count = static_cast<uint32_t>(gwCands.size());
    ctx.attempt_no = attemptNo;

    uint32_t selected = 0xFFFFFFFFu;
    gw_hook_result res{};
    res.abi_version = GW_ABI_VERSION;
    res.struct_size = static_cast<uint32_t>(sizeof(gw_hook_result));
    res.decision = GW_DECISION_CONTINUE;

    uint64_t callId = beginCall(p);
    InvocationContext ictx{&p, &state, requestId, attemptNo};
    t_invocation = &ictx;
    int32_t rc = p.hooks->on_upstream_select(p.instance, &ctx, &selected, &res);
    t_invocation = nullptr;
    int64_t duration = endCall(p, callId);
    recordSlow(p, "on_upstream_select", duration, slowWarn, impl_->log);

    if (rc != 0) {
      p.hookErrors.fetch_add(1);
      applyPolicyFailure(p, true, "plugin_error",
                         "plugin " + p.pluginId + " on_upstream_select failed", decision,
                         impl_->log);
      return decision;
    }
    if (res.decision == GW_DECISION_ABORT) {
      decision.abort = true;
      decision.errorCode = gwToStd(res.error_code);
      if (decision.errorCode.empty()) decision.errorCode = "upstream_selection_aborted";
      decision.errorMessage = sanitizeForLog(gwToStd(res.error_message), 300);
      if (decision.errorMessage.empty()) {
        decision.errorMessage = "Upstream selection rejected by plugin";
      }
      return decision;
    }
    if (selected != 0xFFFFFFFFu) {
      if (selected >= candidates.size()) {
        applyPolicyFailure(p, true, "plugin_invalid_selection",
                           "plugin selected an out-of-range candidate index", decision,
                           impl_->log);
        return decision;
      }
      inOutSelectedIndex = selected;
    }
  }
  return decision;
}

PluginDecision PluginManager::onResponseChunk(PluginRequestState& state,
                                              const std::string& requestId,
                                              const std::string& protocol,
                                              const std::string& deltaType,
                                              const std::string& deltaText, uint64_t sequence,
                                              uint32_t attemptNo, bool isFinal) {
  PluginDecision decision;
  if (impl_->stopping.load()) return decision;
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  const int slowWarn = impl_->cfg.plugins.slow_hook_warn_ms;
  const int timeoutMs = impl_->cfg.plugins.timeout_ms;

  for (auto& rt : impl_->plugins) {
    if (!rt->loaded || !rt->hooks || !rt->hooks->on_response_chunk) continue;
    PluginRuntime& p = *rt;
    if (!(p.grantedCaps & GW_CAP_RESPONSE_OBSERVE)) continue;
    if (hasStuckCall(p, timeoutMs)) {
      applyPolicyFailure(p, false, "plugin_timeout", "plugin observation hook timed out",
                         decision, impl_->log);
      if (decision.abort) return decision;
      continue;
    }
    gw_response_chunk chunk{};
    chunk.abi_version = GW_ABI_VERSION;
    chunk.struct_size = static_cast<uint32_t>(sizeof(gw_response_chunk));
    chunk.request_id = stdToGw(requestId);
    chunk.protocol = stdToGw(protocol);
    chunk.delta_type = stdToGw(deltaType);
    chunk.delta_text = stdToGw(deltaText);
    chunk.sequence = sequence;
    chunk.attempt_no = attemptNo;
    chunk.is_final = isFinal ? 1u : 0u;

    gw_hook_result res{};
    res.abi_version = GW_ABI_VERSION;
    res.struct_size = static_cast<uint32_t>(sizeof(gw_hook_result));
    res.decision = GW_DECISION_CONTINUE;

    uint64_t callId = beginCall(p);
    InvocationContext ictx{&p, &state, requestId, attemptNo};
    t_invocation = &ictx;
    int32_t rc = p.hooks->on_response_chunk(p.instance, &chunk, &res);
    t_invocation = nullptr;
    int64_t duration = endCall(p, callId);
    recordSlow(p, "on_response_chunk", duration, slowWarn, impl_->log);

    if (rc != 0) {
      p.hookErrors.fetch_add(1);
      applyPolicyFailure(p, false, "plugin_error",
                         "plugin " + p.pluginId + " on_response_chunk failed", decision,
                         impl_->log);
      if (decision.abort) return decision;
      continue;
    }
    if (res.decision == GW_DECISION_ABORT) {
      decision.abort = true;
      decision.errorCode = gwToStd(res.error_code);
      if (decision.errorCode.empty()) decision.errorCode = "response_aborted";
      decision.errorMessage = sanitizeForLog(gwToStd(res.error_message), 300);
      if (decision.errorMessage.empty()) decision.errorMessage = "Response aborted by plugin";
      return decision;
    }
  }
  return decision;
}

void PluginManager::onLog(PluginRequestState& state, const std::string& requestId, int level,
                          const std::string& message) {
  if (impl_->stopping.load()) return;
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  for (auto& rt : impl_->plugins) {
    if (!rt->loaded || !rt->hooks || !rt->hooks->on_log) continue;
    PluginRuntime& p = *rt;
    if (hasStuckCall(p, impl_->cfg.plugins.timeout_ms)) continue;
    gw_log_event ev{};
    ev.abi_version = GW_ABI_VERSION;
    ev.struct_size = static_cast<uint32_t>(sizeof(gw_log_event));
    ev.request_id = stdToGw(requestId);
    ev.level = static_cast<uint32_t>(std::max(0, std::min(level, 3)));
    ev.message = stdToGw(sanitizeForLog(message, 1024));
    gw_hook_result res{};
    res.abi_version = GW_ABI_VERSION;
    res.struct_size = static_cast<uint32_t>(sizeof(gw_hook_result));
    res.decision = GW_DECISION_CONTINUE;
    uint64_t callId = beginCall(p);
    InvocationContext ictx{&p, &state, requestId, 0};
    t_invocation = &ictx;
    int32_t rc = p.hooks->on_log(p.instance, &ev, &res);
    t_invocation = nullptr;
    int64_t duration = endCall(p, callId);
    recordSlow(p, "on_log", duration, impl_->cfg.plugins.slow_hook_warn_ms, impl_->log);
    if (rc != 0) p.hookErrors.fetch_add(1);
  }
}

Json::Value PluginManager::listPluginsJson() const {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  Json::Value arr(Json::arrayValue);
  for (const auto& rt : impl_->plugins) {
    Json::Value j(Json::objectValue);
    j["id"] = rt->pluginId;
    j["display_name"] = rt->displayName;
    j["version"] = rt->version;
    j["path"] = rt->path;
    j["sha256"] = rt->sha256;
    j["status"] = rt->loaded ? "loaded" : "failed";
    j["requested_capabilities"] = capabilityNamesJson(rt->requestedCaps);
    j["granted_capabilities"] = capabilityNamesJson(rt->grantedCaps);
    j["fail_policy"] = rt->failPolicy;
    j["loaded_at"] = rt->loadedAt;
    j["error"] = rt->error;
    j["hook_calls"] = static_cast<Json::Int64>(rt->hookCalls.load());
    j["hook_errors"] = static_cast<Json::Int64>(rt->hookErrors.load());
    j["slow_calls"] = static_cast<Json::Int64>(rt->slowCalls.load());
    size_t active = 0;
    {
      std::lock_guard<std::mutex> clock(rt->callMutex);
      active = rt->activeCalls.size();
    }
    j["active_calls"] = static_cast<Json::UInt64>(active);
    Json::Value metrics(Json::objectValue);
    {
      std::lock_guard<std::mutex> mlock(rt->metricsMutex);
      for (const auto& kv : rt->metrics) metrics[kv.first] = kv.second;
    }
    j["metrics"] = metrics;
    arr.append(j);
  }
  return arr;
}

} // namespace mr
