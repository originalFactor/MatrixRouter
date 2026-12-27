#include "matrixrouter/plugins/manager.h"
#include "matrixrouter/plugins/redact.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <ws2tcpip.h>
#else
#include <dlfcn.h>
#include <netdb.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#endif

#include <mr/gw_plugin.h>
#include <mr/gw_plugin_ext.h>

#include "matrixrouter/audit/store.h"
#include "matrixrouter/core/crypto.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/plugins/loader.h"
#include "matrixrouter/plugins/plugin_store.h"
#include "curl_impersonate_fetch.h"
#include "matrixrouter/plugins/quickjs/runtime.h"
#include "matrixrouter/transport/upstream.h"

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

bool validGwHookResult(const gw_hook_result* result) {
  return result && (result->abi_version >> 16) == GW_ABI_MAJOR &&
         GW_STRUCT_HAS_FIELD(result, gw_hook_result, decision);
}

std::string gwHookErrorCode(const gw_hook_result& result) {
  return GW_STRUCT_HAS_FIELD(&result, gw_hook_result, error_code)
             ? gwToStd(result.error_code)
             : std::string();
}

std::string gwHookErrorMessage(const gw_hook_result& result) {
  return GW_STRUCT_HAS_FIELD(&result, gw_hook_result, error_message)
             ? gwToStd(result.error_message)
             : std::string();
}

std::string gwPhaseErrorCode(const gw_phase_result& result) {
  return GW_STRUCT_HAS_FIELD(&result, gw_phase_result, error_code)
             ? gwToStd(result.error_code)
             : std::string();
}

std::string gwPhaseErrorMessage(const gw_phase_result& result) {
  return GW_STRUCT_HAS_FIELD(&result, gw_phase_result, error_message)
             ? gwToStd(result.error_message)
             : std::string();
}

int64_t monotonicMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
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

bool isAllowedHeaderModification(const std::string& lname) {
  return !isForbiddenHeaderModification(lname);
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

struct PluginSemver {
  int major = 0;
  int minor = 0;
  int patch = 0;
};

std::optional<PluginSemver> parsePluginSemver(const std::string& value) {
  std::stringstream ss(value);
  PluginSemver v;
  char dot1 = 0, dot2 = 0;
  if (!(ss >> v.major >> dot1 >> v.minor >> dot2 >> v.patch) || dot1 != '.' || dot2 != '.') {
    return std::nullopt;
  }
  std::string tail;
  if (ss >> tail || v.major < 0 || v.minor < 0 || v.patch < 0) return std::nullopt;
  return v;
}

int comparePluginSemver(const PluginSemver& a, const PluginSemver& b) {
  if (a.major != b.major) return a.major < b.major ? -1 : 1;
  if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
  if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
  return 0;
}

bool pluginVersionSatisfies(const std::string& version, const std::string& constraint) {
  if (constraint.empty() || constraint == "*" || constraint == "latest") return true;
  auto actual = parsePluginSemver(version);
  if (!actual) return false;
  std::string expression = trim(constraint);
  char op = '=';
  if (expression.rfind(">=", 0) == 0 || expression.rfind("<=", 0) == 0) {
    op = expression[0];
    expression.erase(0, 2);
    auto expected = parsePluginSemver(trim(expression));
    if (!expected) return false;
    int cmp = comparePluginSemver(*actual, *expected);
    return op == '>' ? cmp >= 0 : cmp <= 0;
  }
  if (expression.rfind(">", 0) == 0 || expression.rfind("<", 0) == 0) {
    op = expression[0];
    expression.erase(0, 1);
    auto expected = parsePluginSemver(trim(expression));
    if (!expected) return false;
    int cmp = comparePluginSemver(*actual, *expected);
    return op == '>' ? cmp > 0 : cmp < 0;
  }
  if (expression.rfind("^", 0) == 0 || expression.rfind("~", 0) == 0) {
    op = expression[0];
    auto expected = parsePluginSemver(expression.substr(1));
    if (!expected) return false;
    int cmp = comparePluginSemver(*actual, *expected);
    if (cmp < 0) return false;
    if (op == '~') return actual->major == expected->major && actual->minor == expected->minor;
    if (expected->major > 0) return actual->major == expected->major;
    if (expected->minor > 0) return actual->major == 0 && actual->minor == expected->minor;
    return actual->major == 0 && actual->minor == 0 && actual->patch == expected->patch;
  }
  auto expected = parsePluginSemver(expression);
  return expected && comparePluginSemver(*actual, *expected) == 0;
}

std::string contentTypeFromPath(const std::string& path) {
  std::string ext;
  size_t dot = path.find_last_of('.');
  if (dot != std::string::npos) ext = toLower(path.substr(dot));
  if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
  if (ext == ".js" || ext == ".mjs") return "text/javascript; charset=utf-8";
  if (ext == ".css") return "text/css; charset=utf-8";
  if (ext == ".json") return "application/json";
  if (ext == ".png") return "image/png";
  if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
  if (ext == ".svg") return "image/svg+xml";
  if (ext == ".ico") return "image/x-icon";
  if (ext == ".woff2") return "font/woff2";
  if (ext == ".woff") return "font/woff";
  if (ext == ".txt") return "text/plain; charset=utf-8";
  return "application/octet-stream";
}

// Per-provider circuit breaker.
struct CircuitBreaker {
  mutable std::mutex mutex;
  int64_t openUntilMs = 0;
  std::deque<int64_t> recentErrors;
  std::string reason;

  bool isOpen(int64_t now) const {
    std::lock_guard<std::mutex> lock(mutex);
    return openUntilMs > now;
  }
  void recordError(int errorBudget, int windowSeconds, int breakerSeconds, int64_t now,
                   const std::string& why) {
    std::lock_guard<std::mutex> lock(mutex);
    recentErrors.push_back(now);
    while (!recentErrors.empty() &&
           recentErrors.front() < now - static_cast<int64_t>(windowSeconds) * 1000) {
      recentErrors.pop_front();
    }
    if (static_cast<int>(recentErrors.size()) >= errorBudget) {
      openUntilMs = now + static_cast<int64_t>(breakerSeconds) * 1000;
      reason = why;
      recentErrors.clear();
    }
  }
  void trip(int breakerSeconds, int64_t now, const std::string& why) {
    std::lock_guard<std::mutex> lock(mutex);
    openUntilMs = now + static_cast<int64_t>(breakerSeconds) * 1000;
    reason = why;
  }
  void reset() {
    std::lock_guard<std::mutex> lock(mutex);
    openUntilMs = 0;
    recentErrors.clear();
    reason.clear();
  }
  Json::Value toJson(int64_t now) const {
    std::lock_guard<std::mutex> lock(mutex);
    Json::Value j(Json::objectValue);
    j["open"] = openUntilMs > now;
    j["open_until_ms"] = static_cast<Json::Int64>(openUntilMs);
    j["recent_errors"] = static_cast<int>(recentErrors.size());
    j["reason"] = reason;
    return j;
  }
};

// ---------------------------------------------------------------------------
// Native ABI v1 runtime wrapper.
// ---------------------------------------------------------------------------
struct NativeInvocation {
  PluginRequestState* state = nullptr;
  std::string requestId;
  uint32_t attemptNo = 0;
  ExtensionHostContext* hostCtx = nullptr;
  Json::Value* config = nullptr;
  const std::string* pluginId = nullptr;
  const ExtensionCapabilitySet* granted = nullptr;
  std::function<void(int, const std::string&)>* log = nullptr;
};

thread_local NativeInvocation* t_nativeInvocation = nullptr;

struct NativeRuntime {
  std::string configId;
  std::string pluginId;
  std::string displayName;
  std::string version;
  std::string path;
  std::string sha256;
  std::string factoryId;
  ExtensionCapabilitySet requested;
  ExtensionCapabilitySet granted;
  std::string failPolicy;
  int priority = 100;
  Json::Value configObj = Json::Value(Json::objectValue);
  std::string configJson = "{}";
  std::function<void(const std::string&)> logFn;
  std::mutex metricsMutex;
  std::map<std::string, double> metrics;

  gw_host_api hostApi{};
  gw_host_api_v2 hostApiV2{};
  const gw_factory* factory = nullptr;
  gw_plugin_instance* instance = nullptr;
  const gw_plugin_hooks* hooks = nullptr;
  const gw_hooks_v2* hooksV2 = nullptr;
  const gw_provider_hooks* providerHooks = nullptr;
  std::string providerHooksJson;
  void* libHandle = nullptr;
  bool loaded = false;
  bool accepting = true;
  std::string loadedAt;
  std::string error;
  std::function<Json::Value(const std::string&, const std::string&, const Json::Value&,
                            int timeoutMs, std::string&, std::string&)> pluginCall;
  const gw_plugin_api* pluginApi = nullptr;

  mutable std::mutex callMutex;
  std::unordered_map<uint64_t, int64_t> activeCalls;
  std::atomic<int64_t> hookCalls{0};
  std::atomic<int64_t> hookErrors{0};
  std::atomic<int64_t> slowCalls{0};
};

NativeRuntime* nativeFromCtx(void* ctx) { return static_cast<NativeRuntime*>(ctx); }

void nativeHostLog(void* ctx, uint32_t level, const char* message) {
  auto* p = nativeFromCtx(ctx);
  if (!p) return;
  std::string msg = message ? sanitizeForLog(message, 1024) : std::string();
  if (p->logFn) p->logFn("plugin[" + p->pluginId + "] " + levelName(level) + ": " + msg);
}

int32_t nativeHostConfigGet(void* ctx, const char* key, char* outBuf, size_t* inoutLen) {
  auto* p = nativeFromCtx(ctx);
  if (!p || !key || !inoutLen) return GW_ERR_INVALID_ARGUMENT;
  const Json::Value* cfg = &p->configObj;
  if (t_nativeInvocation && t_nativeInvocation->config) cfg = t_nativeInvocation->config;
  if (!cfg->isObject() || !cfg->isMember(key)) return GW_ERR_NOT_FOUND;
  const Json::Value& v = (*cfg)[key];
  if (v.isNull()) return GW_ERR_NOT_FOUND;
  std::string value = v.isString() ? v.asString() : dumpJson(v);
  std::string r = copyToBuffer(value, outBuf, inoutLen);
  if (r == "ok") return GW_OK;
  if (r == "too_small") return GW_ERR_TOO_SMALL;
  return GW_ERR_INVALID_ARGUMENT;
}

PluginRequestState* nativeCurrentState() {
  return t_nativeInvocation ? t_nativeInvocation->state : nullptr;
}

int32_t nativeHostKvSet(void* ctx, const char* key, const char* value) {
  auto* p = nativeFromCtx(ctx);
  if (!p) return GW_ERR_INVALID_ARGUMENT;
  PluginRequestState* state = nativeCurrentState();
  if (!state) return GW_ERR_DENIED;
  if (!key || !*key || std::strlen(key) > 128 || !value) return GW_ERR_INVALID_ARGUMENT;
  size_t valueLen = std::strlen(value);
  if (valueLen > 64 * 1024) return GW_ERR_INVALID_ARGUMENT;
  std::lock_guard<std::mutex> kvLock(*state->kvMutex);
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

int32_t nativeHostKvGet(void* ctx, const char* key, char* outBuf, size_t* inoutLen) {
  auto* p = nativeFromCtx(ctx);
  if (!p) return GW_ERR_INVALID_ARGUMENT;
  PluginRequestState* state = nativeCurrentState();
  if (!state) return GW_ERR_DENIED;
  if (!key || !inoutLen) return GW_ERR_INVALID_ARGUMENT;
  std::string value;
  {
    std::lock_guard<std::mutex> kvLock(*state->kvMutex);
    auto it = state->kv.find(p->pluginId);
    if (it == state->kv.end()) return GW_ERR_NOT_FOUND;
    auto vit = it->second.find(key);
    if (vit == it->second.end()) return GW_ERR_NOT_FOUND;
    value = vit->second;
  }
  std::string r = copyToBuffer(value, outBuf, inoutLen);
  if (r == "ok") return GW_OK;
  if (r == "too_small") return GW_ERR_TOO_SMALL;
  return GW_ERR_INVALID_ARGUMENT;
}

int32_t nativeHostKvDelete(void* ctx, const char* key) {
  auto* p = nativeFromCtx(ctx);
  if (!p) return GW_ERR_INVALID_ARGUMENT;
  PluginRequestState* state = nativeCurrentState();
  if (!state) return GW_ERR_DENIED;
  if (!key) return GW_ERR_INVALID_ARGUMENT;
  {
    std::lock_guard<std::mutex> kvLock(*state->kvMutex);
    auto it = state->kv.find(p->pluginId);
    if (it != state->kv.end()) it->second.erase(key);
  }
  return GW_OK;
}

void nativeHostMetricAdd(void* ctx, const char* name, double value, const char* labelsJson) {
  auto* p = nativeFromCtx(ctx);
  if (!p || !name || !*name) return;
  std::string key = sanitizeForLog(name, 128);
  if (labelsJson && *labelsJson && std::strcmp(labelsJson, "{}") != 0) {
    key += "|" + sanitizeForLog(labelsJson, 256);
  }
  std::lock_guard<std::mutex> lock(p->metricsMutex);
  if (p->metrics.size() >= 256 && !p->metrics.count(key)) return;
  p->metrics[key] += value;
}

int32_t nativeHostExtensionGet(void* ctx, const char* extensionId, uint32_t revision,
                               gw_extension_view* outView) {
  auto* p = nativeFromCtx(ctx);
  if (!p || !extensionId || !outView) return GW_ERR_INVALID_ARGUMENT;
  if ((outView->abi_version >> 16) != GW_ABI_MAJOR ||
      !GW_STRUCT_HAS_FIELD(outView, gw_extension_view, data)) {
    return GW_ERR_INVALID_ARGUMENT;
  }
  std::string id = extensionId;
  if (id == GW_EXT_HOST_API_V2_ID) {
    outView->abi_version = GW_ABI_VERSION;
    outView->struct_size = static_cast<uint32_t>(sizeof(gw_extension_view));
    outView->revision = 1;
    outView->reserved = 0;
    outView->data.data = reinterpret_cast<const char*>(&p->hostApiV2);
    outView->data.len = sizeof(gw_host_api_v2);
    return GW_OK;
  }
  if (id == GW_EXT_PROVIDER_HOOKS_ID) {
    if (p->providerHooks) {
      outView->abi_version = GW_ABI_VERSION;
      outView->struct_size = static_cast<uint32_t>(sizeof(gw_extension_view));
      outView->revision = 1;
      outView->reserved = 0;
      outView->data.data = reinterpret_cast<const char*>(p->providerHooks);
      outView->data.len = sizeof(gw_provider_hooks);
      return GW_OK;
    }
    if (!p->providerHooksJson.empty()) {
      outView->abi_version = GW_ABI_VERSION;
      outView->struct_size = static_cast<uint32_t>(sizeof(gw_extension_view));
      outView->revision = 1;
      outView->reserved = 0;
      outView->data.data = p->providerHooksJson.data();
      outView->data.len = p->providerHooksJson.size();
      return GW_OK;
    }
    return GW_ERR_NOT_FOUND;
  }
  if (id == GW_EXT_HOOKS_V2_ID) {
    if (!p->hooksV2) return GW_ERR_NOT_FOUND;
    outView->abi_version = GW_ABI_VERSION;
    outView->struct_size = static_cast<uint32_t>(sizeof(gw_extension_view));
    outView->revision = 1;
    outView->reserved = 0;
    outView->data.data = reinterpret_cast<const char*>(p->hooksV2);
    outView->data.len = sizeof(gw_hooks_v2);
    return GW_OK;
  }
  PluginRequestState* state = nativeCurrentState();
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

int32_t nativeHostPluginCall(void* ctx, const char* pluginId, const char* method,
                             const char* argsJson, char* outBuf, size_t* inoutLen) {
  auto* p = nativeFromCtx(ctx);
  if (!p || !p->pluginCall || !pluginId || !method || !inoutLen) {
    return GW_ERR_INVALID_ARGUMENT;
  }
  Json::Value args(Json::nullValue);
  if (argsJson && *argsJson && !tryParseJson(argsJson, args)) return GW_ERR_INVALID_ARGUMENT;
  std::string code, message;
  Json::Value result = p->pluginCall(pluginId, method, args, 0, code, message);
  if (!code.empty()) return code == "plugin_not_found" ? GW_ERR_NOT_FOUND : GW_ERR_INTERNAL;
  std::string encoded = dumpJson(result);
  std::string copied = copyToBuffer(encoded, outBuf, inoutLen);
  if (copied == "ok") return GW_OK;
  if (copied == "too_small") return GW_ERR_TOO_SMALL;
  return GW_ERR_INVALID_ARGUMENT;
}

int nativeV2RegisterExtension(void* ctx, const char* extensionId, uint32_t revision,
                              const void* ops) {
  auto* p = nativeFromCtx(ctx);
  if (!p || !extensionId || !ops) return GW_ERR_INVALID_ARGUMENT;
  (void)revision;
  if (!p->accepting) return GW_ERR_DENIED;
  std::string id = extensionId;
  if (id == GW_EXT_PLUGIN_API_ID) {
    auto* api = static_cast<const gw_plugin_api*>(ops);
    if ((api->abi_version >> 16) != GW_ABI_MAJOR ||
        !GW_STRUCT_HAS_FIELD(api, gw_plugin_api, invoke) || !api->invoke) {
      return GW_ERR_INVALID_ARGUMENT;
    }
    p->pluginApi = api;
    return GW_OK;
  }
  if (id == GW_EXT_HOOKS_V2_ID) {
    auto* hooks = static_cast<const gw_hooks_v2*>(ops);
    if ((hooks->abi_version >> 16) != GW_ABI_MAJOR ||
        !GW_STRUCT_HAS_FIELD(hooks, gw_hooks_v2, invoke_phase) || !hooks->invoke_phase) {
      return GW_ERR_INVALID_ARGUMENT;
    }
    p->hooksV2 = hooks;
    return GW_OK;
  }
  if (id == GW_EXT_PROVIDER_HOOKS_ID) {
    auto* hooks = static_cast<const gw_provider_hooks*>(ops);
    if ((hooks->abi_version >> 16) != GW_ABI_MAJOR ||
        !GW_STRUCT_HAS_FIELD(hooks, gw_provider_hooks, build_request)) {
      return GW_ERR_INVALID_ARGUMENT;
    }
    p->providerHooks = hooks;
    return GW_OK;
  }
  return GW_ERR_INVALID_ARGUMENT;
}

int nativeV2RequestContext(void* ctx, char* outBuf, size_t* inoutLen) {
  auto* p = nativeFromCtx(ctx);
  if (!p || !inoutLen) return GW_ERR_INVALID_ARGUMENT;
  auto* inv = t_nativeInvocation;
  if (!inv || !inv->hostCtx) return GW_ERR_NOT_FOUND;
  Json::Value j(Json::objectValue);
  j["userId"] = inv->hostCtx->userId;
  j["username"] = inv->hostCtx->username;
  j["role"] = inv->hostCtx->userRole;
  Json::Value prov(Json::objectValue);
  prov["accountId"] = inv->hostCtx->accountId;
  prov["templateId"] = inv->hostCtx->templateId;
  prov["protocol"] = inv->hostCtx->providerProtocol;
  prov["model"] = inv->hostCtx->providerModel;
  prov["endpoint"] = redactUrlForPlugin(inv->hostCtx->endpoint);
  prov["baseUrl"] = redactUrlForPlugin(inv->hostCtx->baseUrl);
  j["provider"] = prov;
  j["requestId"] = inv->hostCtx->requestId;
  j["attemptNo"] = static_cast<int>(inv->hostCtx->attemptNo);
  j["model"] = inv->hostCtx->model;
  j["protocol"] = inv->hostCtx->protocol;
  j["stream"] = inv->hostCtx->stream;
  std::string r = copyToBuffer(dumpJson(j), outBuf, inoutLen);
  if (r == "ok") return GW_OK;
  if (r == "too_small") return GW_ERR_TOO_SMALL;
  return GW_ERR_INVALID_ARGUMENT;
}

// True when a textual IP (as produced by the resolver) is in a private,
// loopback, link-local, CGNAT, multicast, unspecified, reserved or
// documentation range. Used to pin/filter resolved endpoints.
bool isPrivateIpv4Octets(unsigned int a, unsigned int b, unsigned int c, unsigned int d) {
  (void)d;
  if (a == 0 || a == 10 || a == 127) return true;
  if (a == 100 && b >= 64 && b <= 127) return true;              // CGNAT
  if (a == 169 && b == 254) return true;                          // link-local
  if (a == 172 && b >= 16 && b <= 31) return true;                // private
  if (a == 192 && b == 168) return true;                          // private
  if (a == 192 && b == 0 && c == 0) return true;                  // 192.0.0.0/24
  if (a == 192 && b == 0 && c == 2) return true;                  // TEST-NET-1
  if (a == 192 && b == 88 && c == 99) return true;                // 6to4 relay anycast
  if (a == 198 && (b == 18 || b == 19)) return true;              // benchmarking
  if (a == 198 && b == 51 && c == 100) return true;               // TEST-NET-2
  if (a == 203 && b == 0 && c == 113) return true;                // TEST-NET-3
  if (a >= 224) return true;                                      // multicast/reserved/broadcast
  return false;
}

// True when `ip` (canonical textual IP produced by the resolver) is in a
// private, loopback, link-local, CGNAT, multicast, unspecified, reserved or
// documentation range. Fails closed: an unparseable value is treated as
// disallowed (never connects to an address the filter could not classify).
bool isPrivateIpString(const std::string& ip) {
  in_addr v4{};
  in6_addr v6{};
  if (inet_pton(AF_INET, ip.c_str(), &v4) == 1) {
    unsigned int x = ntohl(v4.s_addr);
    return isPrivateIpv4Octets((x >> 24) & 0xff, (x >> 16) & 0xff, (x >> 8) & 0xff, x & 0xff);
  }
  if (inet_pton(AF_INET6, ip.c_str(), &v6) == 1) {
    const unsigned char* a = v6.s6_addr;
    auto v4Private = [&](int off) {
      return isPrivateIpv4Octets(a[off], a[off + 1], a[off + 2], a[off + 3]);
    };
    bool allZero = true;
    for (int i = 0; i < 16; ++i) if (a[i] != 0) allZero = false;
    if (allZero) return true; // ::
    if (a[0] == 0 && a[1] == 0 && a[2] == 0 && a[3] == 0 && a[4] == 0 && a[5] == 0 &&
        a[6] == 0 && a[7] == 0 && a[8] == 0 && a[9] == 0 && a[10] == 0 && a[11] == 0 &&
        a[12] == 0 && a[13] == 0 && a[14] == 0 && a[15] == 1) {
      return true; // ::1
    }
    // IPv4-mapped ::ffff:a.b.c.d
    bool mapped = true;
    for (int i = 0; i < 10; ++i) if (a[i] != 0) mapped = false;
    if (mapped && a[10] == 0xff && a[11] == 0xff) return v4Private(12);
    // IPv4-compatible ::a.b.c.d (deprecated but still routed by some stacks)
    if (mapped) return v4Private(12);
    // NAT64 64:ff9b::/96 (well-known prefix)
    if (a[0] == 0x00 && a[1] == 0x64 && a[2] == 0xff && a[3] == 0x9b) return true;
    // 6to4 2002::/16 embeds an IPv4 address in bytes 2..5
    if (a[0] == 0x20 && a[1] == 0x02) return v4Private(2);
    // Teredo 2001:0000::/32 embeds an IPv4 address (obfuscated) in bytes 12..15
    if (a[0] == 0x20 && a[1] == 0x01 && a[2] == 0x00 && a[3] == 0x00) return true;
    // Documentation 2001:db8::/32
    if (a[0] == 0x20 && a[1] == 0x01 && a[2] == 0x0d && a[3] == 0xb8) return true;
    // Discard 100::/64
    if (a[0] == 0x01 && a[1] == 0x00 && a[2] == 0 && a[3] == 0 && a[4] == 0 && a[5] == 0 &&
        a[6] == 0 && a[7] == 0) {
      return true;
    }
    // ULA fc00::/7, link-local fe80::/10, site-local fec0::/10, multicast ff00::/8
    if ((a[0] & 0xfe) == 0xfc) return true;
    if (a[0] == 0xfe && (a[1] & 0xc0) == 0x80) return true;
    if (a[0] == 0xfe && (a[1] & 0xc0) == 0xc0) return true;
    if (a[0] == 0xff) return true;
    return false;
  }
  // Could not parse as an IP (e.g. a zone-scoped literal like fe80::1%3):
  // fail closed rather than allowing an address we cannot classify.
  return true;
}

// ---------------------------------------------------------------------------
// ExtensionProvider: native adapter
// ---------------------------------------------------------------------------
struct NativeExtensionProvider : public ExtensionProvider {
  std::unique_ptr<NativeRuntime> rt;
  std::function<void(const std::string&)> log;
  CircuitBreaker breaker;
  ExtensionDescriptor descInfo;
  int errorBudget = 5;
  int errorWindowSeconds = 60;
  int breakerSeconds = 30;

  const ExtensionDescriptor& descriptor() const override { return descInfo; }

  bool hasHook(ExtensionPhase phase) const override {
    if (!rt || !rt->loaded) return false;
    switch (phase) {
      case ExtensionPhase::IngressRequest:
        return GW_STRUCT_HAS_FIELD(rt->hooks, gw_plugin_hooks, on_request) &&
               rt->hooks->on_request != nullptr;
      case ExtensionPhase::ProviderSelected:
        return GW_STRUCT_HAS_FIELD(rt->hooks, gw_plugin_hooks, on_upstream_select) &&
               rt->hooks->on_upstream_select != nullptr;
      case ExtensionPhase::ResponseChunk:
        return GW_STRUCT_HAS_FIELD(rt->hooks, gw_plugin_hooks, on_response_chunk) &&
               rt->hooks->on_response_chunk != nullptr;
      case ExtensionPhase::Log:
        return GW_STRUCT_HAS_FIELD(rt->hooks, gw_plugin_hooks, on_log) &&
               rt->hooks->on_log != nullptr;
      case ExtensionPhase::UpstreamRequest:
      case ExtensionPhase::ResponseComplete:
        return GW_STRUCT_HAS_FIELD(rt->hooksV2, gw_hooks_v2, invoke_phase) &&
               rt->hooksV2->invoke_phase != nullptr;
    }
    return false;
  }

  ExtensionInvokeResult invoke(ExtensionPhase phase, ExtensionCall& call) override;
  void shutdown() override;
  Json::Value runtimeJson() const override;
};

// ---------------------------------------------------------------------------
// ExtensionProvider: QuickJS adapter
// ---------------------------------------------------------------------------
struct JsExtensionProvider : public ExtensionProvider,
                             public std::enable_shared_from_this<JsExtensionProvider> {
  PluginPackage pkg;
  // `js` is guarded by jsMutex: the manager/worker threads read it while
  // shutdown() resets it on another thread. Access only via jsRuntime() /
  // setJsRuntime().
  mutable std::mutex jsMutex;
  std::shared_ptr<PluginJsRuntime> js;
  std::shared_ptr<PluginJsRuntime> jsRuntime() const {
    std::lock_guard<std::mutex> lock(jsMutex);
    return js;
  }
  void setJsRuntime(std::shared_ptr<PluginJsRuntime> r) {
    std::lock_guard<std::mutex> lock(jsMutex);
    js = std::move(r);
  }
  std::unique_ptr<PluginJsWorker> worker;
  std::unique_ptr<QuickJsHostServices> services;
  std::atomic<bool> loaded{false};
  std::atomic<bool> stopping{false};
  std::string registeredNamespace;
  std::string registeredPath;
  CircuitBreaker breaker;
  std::atomic<uint64_t> calls{0};
  std::atomic<uint64_t> errors{0};
  ExtensionDescriptor descInfo;
  int errorBudget = 5;
  int errorWindowSeconds = 60;
  int breakerSeconds = 30;
  Json::Value lifecycle = Json::Value(Json::objectValue);
  std::mutex lifecycleMutex;

  // Fetch worker thread for blocking HTTP.
  std::thread fetchThread;
  std::mutex fetchMutex;
  std::condition_variable fetchCv;
  struct FetchJob {
    std::string method;
    std::string url;
    std::map<std::string, std::string> headers;
    std::string body;
    int timeoutMs = 10000;
    bool allowPrivate = false;
    std::shared_ptr<JsFetchHandle> handle;
  };
  std::deque<FetchJob> fetchQueue;
  bool fetchStop = false;
  TransportOptions transportOptions;

  explicit JsExtensionProvider(PluginPackage package) : pkg(std::move(package)) {
    worker = std::make_unique<PluginJsWorker>();
    descInfo.id = pkg.id;
    descInfo.displayName = pkg.name;
    descInfo.version = pkg.version;
    descInfo.kind = "quickjs";
    descInfo.requested = pkg.requestedCapabilities;
    descInfo.failPolicy = pkg.failPolicy;
    descInfo.priority = pkg.priority;
    descInfo.configSchema = pkg.configSchema;
  }

  const ExtensionDescriptor& descriptor() const override { return descInfo; }

  void startFetchThread() {
    fetchThread = std::thread([this]() {
      for (;;) {
        FetchJob job;
        {
          std::unique_lock<std::mutex> lock(fetchMutex);
          fetchCv.wait(lock, [this]() { return fetchStop || !fetchQueue.empty(); });
          if (fetchStop && fetchQueue.empty()) break;
          job = std::move(fetchQueue.front());
          fetchQueue.pop_front();
        }
        if (stopping.load()) {
          Json::Value err(Json::objectValue);
          err["error"] = "plugin unloading";
          job.handle->resume(err);
          continue;
        }
        Json::Value result = performHttp(job);
        job.handle->resume(result);
      }
    });
  }

  Json::Value performHttp(const FetchJob& job) {
    return performCurlImpersonateFetch(job.method, job.url, job.headers, job.body,
                                       job.timeoutMs, job.allowPrivate);
  }

  void enqueueFetch(const std::string& method, const std::string& url,
                    const std::map<std::string, std::string>& headers, const std::string& body,
                    int timeoutMs, bool allowPrivate, std::shared_ptr<JsFetchHandle> handle) {
    if (stopping.load()) {
      Json::Value err(Json::objectValue);
      err["error"] = "plugin unloading";
      handle->resume(err);
      return;
    }
    {
      std::lock_guard<std::mutex> lock(fetchMutex);
      if (fetchQueue.size() >= 64) {
        Json::Value err(Json::objectValue);
        err["error"] = "fetch queue full";
        handle->resume(err);
        return;
      }
      fetchQueue.push_back(FetchJob{method, url, headers, body, timeoutMs, allowPrivate,
                                    std::move(handle)});
    }
    fetchCv.notify_one();
  }

  void stopFetchThread() {
    {
      std::lock_guard<std::mutex> lock(fetchMutex);
      fetchStop = true;
    }
    fetchCv.notify_all();
    if (fetchThread.joinable()) fetchThread.join();
  }

  bool hasHook(ExtensionPhase phase) const override {
    auto rt = jsRuntime();
    if (!rt || !loaded.load() || stopping.load()) return false;
    return rt->hasHook(phase);
  }

  ExtensionInvokeResult invoke(ExtensionPhase phase, ExtensionCall& call) override;
  void shutdown() override;
  Json::Value runtimeJson() const override;
  void noteFailure(const std::string& code, const std::string& msg);
  Json::Value lifecycleJson() const {
    std::lock_guard<std::mutex> lock(const_cast<JsExtensionProvider*>(this)->lifecycleMutex);
    return lifecycle;
  }
};

} // namespace

// Public test/exposure wrapper for the resolver-IP classifier used by the
// outbound fetch IP filter and the DNS precheck.
bool isPrivateOrReservedIpText(const std::string& ip) { return isPrivateIpString(ip); }

// ---------------------------------------------------------------------------
// NativeExtensionProvider methods
// ---------------------------------------------------------------------------
ExtensionInvokeResult NativeExtensionProvider::invoke(ExtensionPhase phase,
                                                      ExtensionCall& call) {
  ExtensionInvokeResult out;
  if (!rt || !rt->loaded) return out;
  NativeRuntime& p = *rt;
  int64_t now = monotonicMs();
  if (breaker.isOpen(now)) {
    out.failed = true;
    out.failureCode = "plugin_circuit_open";
    out.failureMessage = "plugin circuit breaker is open";
    return out;
  }
  out.hookFound = true;
  p.hookCalls.fetch_add(1);

  NativeInvocation inv;
  inv.state = call.state;
  inv.requestId = call.meta.requestId;
  inv.attemptNo = call.attemptNo;
  inv.hostCtx = call.hostCtx;
  inv.config = &p.configObj;
  inv.pluginId = &p.pluginId;
  inv.granted = &p.granted;
  NativeInvocation* prevInv = t_nativeInvocation;
  t_nativeInvocation = &inv;
  int64_t startedAt = monotonicMs();

  auto fail = [&](const std::string& code, const std::string& msg) {
    p.hookErrors.fetch_add(1);
    out.failed = true;
    out.failureCode = code;
    out.failureMessage = msg;
    t_nativeInvocation = prevInv;
    return out;
  };

  switch (phase) {
    case ExtensionPhase::IngressRequest: {
      if (!GW_STRUCT_HAS_FIELD(p.hooks, gw_plugin_hooks, on_request) ||
          !p.hooks->on_request) {
        t_nativeInvocation = prevInv;
        out.hookFound = false;
        return out;
      }
      gw_request_info info{};
      info.abi_version = GW_ABI_VERSION;
      info.struct_size = static_cast<uint32_t>(sizeof(gw_request_info));
      info.request_id = stdToGw(call.meta.requestId);
      info.user_id = stdToGw(call.meta.userId);
      info.session_id = stdToGw(call.meta.sessionId);
      info.model = stdToGw(call.meta.model);
      info.client_protocol = stdToGw(call.meta.protocol);
      info.trace_id = stdToGw(call.meta.traceId);
      info.metadata_json = stdToGw(call.meta.metadataJson);
      info.stream = call.meta.stream ? 1u : 0u;
      info.attempt_budget = call.meta.attemptBudget;

      gw_hook_result res{};
      res.abi_version = GW_ABI_VERSION;
      res.struct_size = static_cast<uint32_t>(sizeof(gw_hook_result));
      res.decision = GW_DECISION_CONTINUE;
      int32_t rc = p.hooks->on_request(p.instance, &info, &res);
      if (monotonicMs() - startedAt > 50) p.slowCalls.fetch_add(1);
      if (rc != 0) return fail("plugin_error", "plugin " + p.pluginId + " on_request failed");
      if (!validGwHookResult(&res)) return fail("plugin_error", "invalid on_request result ABI");
      if (res.decision == GW_DECISION_ABORT) {
        out.decision.abort = true;
        out.decision.errorCode = gwHookErrorCode(res);
        if (out.decision.errorCode.empty()) out.decision.errorCode = "request_rejected";
        out.decision.errorMessage = sanitizeForLog(gwHookErrorMessage(res), 300);
        if (out.decision.errorMessage.empty())
          out.decision.errorMessage = "Request rejected by plugin";
      }
      if (GW_STRUCT_HAS_FIELD(&res, gw_hook_result, header_ops) &&
          GW_STRUCT_HAS_FIELD(&res, gw_hook_result, header_op_count) && res.header_ops &&
          res.header_op_count > 0) {
        if (res.header_op_count > 32) {
          return fail("plugin_error", "too many plugin header operations");
        }
        for (uint32_t i = 0; i < res.header_op_count; ++i) {
          const gw_header_op& op = res.header_ops[i];
          if ((op.abi_version >> 16) != GW_ABI_MAJOR ||
              !GW_STRUCT_HAS_FIELD(&op, gw_header_op, value)) {
            return fail("plugin_error", "invalid plugin header op ABI");
          }
          std::string name = trim(gwToStd(op.name));
          std::string lname = toLower(name);
          if (name.empty() || name.size() > 128 ||
              (op.kind != GW_HEADER_SET && op.kind != GW_HEADER_REMOVE)) {
            return fail("plugin_error", "invalid plugin header op");
          }
          if (!isAllowedHeaderModification(lname)) {
            return fail("plugin_forbidden_header",
                        "plugin attempted to modify a forbidden header");
          }
          std::string value = gwToStd(op.value);
          if (!isHeaderFieldName(name) || containsHeaderBreak(gwToStd(op.name)) ||
              containsHeaderBreak(value)) {
            return fail("plugin_forbidden_header", "plugin attempted to set an invalid header");
          }
          PluginHeaderOp hop;
          hop.remove = op.kind == GW_HEADER_REMOVE;
          hop.name = name;
          hop.value = std::move(value);
          if (hop.value.size() > 4096) return fail("plugin_error", "plugin header value too large");
          out.decision.headerOps.push_back(std::move(hop));
        }
      }
      t_nativeInvocation = prevInv;
      return out;
    }
    case ExtensionPhase::ProviderSelected: {
      if (!GW_STRUCT_HAS_FIELD(p.hooks, gw_plugin_hooks, on_upstream_select) ||
          !p.hooks->on_upstream_select) {
        t_nativeInvocation = prevInv;
        out.hookFound = false;
        return out;
      }
      std::vector<gw_candidate> gwCands;
      if (call.candidates) {
        gwCands.reserve(call.candidates->size());
        for (const auto& c : *call.candidates) {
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
      }
      gw_upstream_select_ctx ctx{};
      ctx.abi_version = GW_ABI_VERSION;
      ctx.struct_size = static_cast<uint32_t>(sizeof(gw_upstream_select_ctx));
      ctx.request_id = stdToGw(call.meta.requestId);
      std::string emptyPolicy;
      ctx.policy_id = stdToGw(emptyPolicy);
      ctx.previous_error_category = stdToGw(emptyPolicy);
      ctx.candidates = gwCands.empty() ? nullptr : gwCands.data();
      ctx.candidate_count = static_cast<uint32_t>(gwCands.size());
      ctx.attempt_no = call.attemptNo;
      uint32_t selected = 0xFFFFFFFFu;
      gw_hook_result res{};
      res.abi_version = GW_ABI_VERSION;
      res.struct_size = static_cast<uint32_t>(sizeof(gw_hook_result));
      res.decision = GW_DECISION_CONTINUE;
      int32_t rc = p.hooks->on_upstream_select(p.instance, &ctx, &selected, &res);
      if (rc != 0) {
        return fail("plugin_error", "plugin " + p.pluginId + " on_upstream_select failed");
      }
      if (!validGwHookResult(&res)) {
        return fail("plugin_error", "invalid on_upstream_select result ABI");
      }
      if (res.decision == GW_DECISION_ABORT) {
        out.decision.abort = true;
        out.decision.errorCode = gwHookErrorCode(res);
        if (out.decision.errorCode.empty()) out.decision.errorCode = "upstream_selection_aborted";
        out.decision.errorMessage = sanitizeForLog(gwHookErrorMessage(res), 300);
        if (out.decision.errorMessage.empty())
          out.decision.errorMessage = "Upstream selection rejected by plugin";
      }
      if (selected != 0xFFFFFFFFu) {
        if (!call.candidates || selected >= call.candidates->size()) {
          return fail("plugin_invalid_selection",
                      "plugin selected an out-of-range candidate index");
        }
        out.decision.selectedCandidate = selected;
      }
      t_nativeInvocation = prevInv;
      return out;
    }
    case ExtensionPhase::ResponseChunk: {
      if (!GW_STRUCT_HAS_FIELD(p.hooks, gw_plugin_hooks, on_response_chunk) ||
          !p.hooks->on_response_chunk) {
        t_nativeInvocation = prevInv;
        out.hookFound = false;
        return out;
      }
      gw_response_chunk chunk{};
      chunk.abi_version = GW_ABI_VERSION;
      chunk.struct_size = static_cast<uint32_t>(sizeof(gw_response_chunk));
      chunk.request_id = stdToGw(call.meta.requestId);
      chunk.protocol = stdToGw(call.meta.protocol);
      // Borrowed-view strings must outlive the hook call: materialise the
      // optional values in locals (the ternary would create a temporary).
      std::string deltaType = call.deltaType ? *call.deltaType : std::string();
      std::string deltaText = call.deltaText ? *call.deltaText : std::string();
      chunk.delta_type = stdToGw(deltaType);
      chunk.delta_text = stdToGw(deltaText);
      chunk.sequence = call.sequence;
      chunk.attempt_no = call.attemptNo;
      chunk.is_final = call.isFinal ? 1u : 0u;
      gw_hook_result res{};
      res.abi_version = GW_ABI_VERSION;
      res.struct_size = static_cast<uint32_t>(sizeof(gw_hook_result));
      res.decision = GW_DECISION_CONTINUE;
      int32_t rc = p.hooks->on_response_chunk(p.instance, &chunk, &res);
      if (rc != 0) {
        return fail("plugin_error", "plugin " + p.pluginId + " on_response_chunk failed");
      }
      if (!validGwHookResult(&res)) {
        return fail("plugin_error", "invalid on_response_chunk result ABI");
      }
      if (res.decision == GW_DECISION_ABORT) {
        out.decision.abort = true;
        out.decision.errorCode = gwHookErrorCode(res);
        if (out.decision.errorCode.empty()) out.decision.errorCode = "response_aborted";
        out.decision.errorMessage = sanitizeForLog(gwHookErrorMessage(res), 300);
        if (out.decision.errorMessage.empty())
          out.decision.errorMessage = "Response aborted by plugin";
      }
      t_nativeInvocation = prevInv;
      return out;
    }
    case ExtensionPhase::Log: {
      if (!GW_STRUCT_HAS_FIELD(p.hooks, gw_plugin_hooks, on_log) || !p.hooks->on_log) {
        t_nativeInvocation = prevInv;
        out.hookFound = false;
        return out;
      }
      gw_log_event ev{};
      ev.abi_version = GW_ABI_VERSION;
      ev.struct_size = static_cast<uint32_t>(sizeof(gw_log_event));
      ev.request_id = stdToGw(call.meta.requestId);
      ev.level = static_cast<uint32_t>(call.logLevel);
      std::string logMessage =
          sanitizeForLog(call.logMessage ? *call.logMessage : std::string(), 1024);
      ev.message = stdToGw(logMessage);
      gw_hook_result res{};
      res.abi_version = GW_ABI_VERSION;
      res.struct_size = static_cast<uint32_t>(sizeof(gw_hook_result));
      res.decision = GW_DECISION_CONTINUE;
      int32_t rc = p.hooks->on_log(p.instance, &ev, &res);
      if (rc != 0) p.hookErrors.fetch_add(1);
      t_nativeInvocation = prevInv;
      return out;
    }
    case ExtensionPhase::UpstreamRequest:
    case ExtensionPhase::ResponseComplete: {
      if (!GW_STRUCT_HAS_FIELD(p.hooksV2, gw_hooks_v2, invoke_phase) ||
          !p.hooksV2->invoke_phase) {
        t_nativeInvocation = prevInv;
        out.hookFound = false;
        return out;
      }
      gw_phase_call pc{};
      pc.abi_version = GW_ABI_VERSION;
      pc.struct_size = static_cast<uint32_t>(sizeof(gw_phase_call));
      pc.phase = phase == ExtensionPhase::UpstreamRequest ? GW_PHASE_UPSTREAM_REQUEST
                                                          : GW_PHASE_RESPONSE_COMPLETE;
      pc.attempt_no = call.attemptNo;
      gw_request_info info{};
      info.abi_version = GW_ABI_VERSION;
      info.struct_size = static_cast<uint32_t>(sizeof(gw_request_info));
      info.request_id = stdToGw(call.meta.requestId);
      info.user_id = stdToGw(call.meta.userId);
      info.session_id = stdToGw(call.meta.sessionId);
      info.model = stdToGw(call.meta.model);
      info.client_protocol = stdToGw(call.meta.protocol);
      info.trace_id = stdToGw(call.meta.traceId);
      info.metadata_json = stdToGw(call.meta.metadataJson);
      info.stream = call.meta.stream ? 1u : 0u;
      info.attempt_budget = call.meta.attemptBudget;
      pc.request = &info;
      std::string payloadJson = "{}";
      if (call.irRequestJson && call.irRequestJson->isObject()) {
        payloadJson = dumpJson(*call.irRequestJson);
      } else if (call.responseSummaryJson && call.responseSummaryJson->isObject()) {
        payloadJson = dumpJson(*call.responseSummaryJson);
      }
      pc.payload_json = stdToGw(payloadJson);
      gw_phase_result pr{};
      pr.abi_version = GW_ABI_VERSION;
      pr.struct_size = static_cast<uint32_t>(sizeof(gw_phase_result));
      int32_t rc = p.hooksV2->invoke_phase(p.instance, &pc, &pr);
      if (rc != 0) {
        return fail("plugin_error", "plugin " + p.pluginId + " invoke_phase failed");
      }
      if ((pr.abi_version >> 16) != GW_ABI_MAJOR ||
          !GW_STRUCT_HAS_FIELD(&pr, gw_phase_result, decision)) {
        return fail("plugin_error", "invalid invoke_phase result ABI");
      }
      if (pr.decision == GW_DECISION_ABORT) {
        out.decision.abort = true;
        out.decision.errorCode = gwPhaseErrorCode(pr);
        if (out.decision.errorCode.empty()) out.decision.errorCode = "request_rejected";
        out.decision.errorMessage = sanitizeForLog(gwPhaseErrorMessage(pr), 300);
        if (out.decision.errorMessage.empty())
          out.decision.errorMessage = "Request rejected by plugin";
      }
      if (pr.header_ops && pr.header_op_count > 0) {
        for (uint32_t i = 0; i < pr.header_op_count && i < 32; ++i) {
          const gw_header_op& op = pr.header_ops[i];
          std::string name = trim(gwToStd(op.name));
          if (name.empty() || name.size() > 128) continue;
          if (!isAllowedHeaderModification(toLower(name))) {
            return fail("plugin_forbidden_header",
                        "plugin attempted to modify a forbidden header");
          }
          std::string value = gwToStd(op.value);
          if (containsHeaderBreak(value)) continue;
          PluginHeaderOp hop;
          hop.remove = op.kind == GW_HEADER_REMOVE;
          hop.name = name;
          hop.value = value;
          out.decision.headerOps.push_back(std::move(hop));
        }
      }
      if (pr.short_circuit_status > 0) {
        if (pr.short_circuit_status < 100 || pr.short_circuit_status > 599) {
          return fail("plugin_invalid_response", "short-circuit status out of range");
        }
        PluginHttpResponse resp;
        resp.status = pr.short_circuit_status;
        resp.contentType = gwToStd(pr.short_circuit_content_type);
        if (containsHeaderBreak(resp.contentType)) {
          return fail("plugin_invalid_response", "short-circuit content-type contains CR/LF");
        }
        if (resp.contentType.empty()) resp.contentType = "application/json";
        resp.body = gwToStd(pr.short_circuit_body);
        if (resp.body.size() > 1024 * 1024) {
          return fail("plugin_invalid_response", "short-circuit body too large");
        }
        out.decision.shortCircuit = std::move(resp);
      }
      t_nativeInvocation = prevInv;
      return out;
    }
  }
  t_nativeInvocation = prevInv;
  return out;
}

void NativeExtensionProvider::shutdown() {
  if (!rt) return;
  rt->accepting = false;
  if (rt->instance) {
    if (rt->instance->destroy) rt->instance->destroy(rt->instance);
    rt->instance = nullptr;
  }
  rt->hooks = nullptr;
  rt->hooksV2 = nullptr;
  if (GW_STRUCT_HAS_FIELD(rt->factory, gw_factory, deinit) && rt->factory->deinit) {
    rt->factory->deinit();
  }
  rt->factory = nullptr;
  if (rt->libHandle) {
#if defined(_WIN32)
    FreeLibrary(static_cast<HMODULE>(rt->libHandle));
#else
    dlclose(rt->libHandle);
#endif
    rt->libHandle = nullptr;
  }
  rt->loaded = false;
}

Json::Value NativeExtensionProvider::runtimeJson() const {
  Json::Value j(Json::objectValue);
  if (!rt) return j;
  j["hook_calls"] = static_cast<Json::Int64>(rt->hookCalls.load());
  j["hook_errors"] = static_cast<Json::Int64>(rt->hookErrors.load());
  j["slow_calls"] = static_cast<Json::Int64>(rt->slowCalls.load());
  j["active_calls"] = static_cast<Json::UInt64>(0);
  Json::Value metrics(Json::objectValue);
  {
    std::lock_guard<std::mutex> mlock(rt->metricsMutex);
    for (const auto& kv : rt->metrics) metrics[kv.first] = kv.second;
  }
  j["metrics"] = metrics;
  j["circuit"] = breaker.toJson(monotonicMs());
  return j;
}

// ---------------------------------------------------------------------------
// JsExtensionProvider methods
// ---------------------------------------------------------------------------
void JsExtensionProvider::noteFailure(const std::string& code, const std::string& msg) {
  breaker.recordError(errorBudget, errorWindowSeconds, breakerSeconds, monotonicMs(),
                      code + ": " + msg);
}

// Result box shared between the caller and the worker job: the job writes
// under the mutex and the caller reads after run(); even if the caller timed
// out, the job holds the box by shared_ptr and never touches a freed frame.
template <typename T>
struct ValueBox {
  std::mutex mtx;
  T value;
};

ExtensionInvokeResult JsExtensionProvider::invoke(ExtensionPhase phase, ExtensionCall& call) {
  ExtensionInvokeResult out;
  // Copy the runtime shared_ptr under jsMutex (jsRuntime()) before touching
  // it: shutdown() resets the member from another thread while this hot path
  // runs, so a bare `js` read would be a data race on shared_ptr.
  auto rt = jsRuntime();
  if (!rt || !loaded.load() || stopping.load()) return out;
  int64_t now = monotonicMs();
  if (breaker.isOpen(now)) {
    out.failed = true;
    out.failureCode = "plugin_circuit_open";
    out.failureMessage = "plugin circuit breaker is open";
    return out;
  }
  if (!rt->hasHook(phase)) {
    out.hookFound = false;
    return out;
  }
  calls.fetch_add(1);
  Json::Value payload(Json::objectValue);
  switch (phase) {
    case ExtensionPhase::IngressRequest:
      if (call.irRequestJson && call.irRequestJson->isObject()) payload = *call.irRequestJson;
      break;
    case ExtensionPhase::ProviderSelected: {
      if (call.irRequestJson && call.irRequestJson->isObject()) payload = *call.irRequestJson;
      Json::Value cands(Json::arrayValue);
      if (call.candidates) {
        for (const auto& c : *call.candidates) {
          Json::Value cj(Json::objectValue);
          cj["account_id"] = c.accountId;
          cj["template_id"] = c.templateId;
          cj["protocol"] = c.protocol;
          cj["model"] = c.model;
          cj["priority"] = c.priority;
          cj["weight"] = static_cast<Json::UInt64>(c.weight);
          cands.append(cj);
        }
      }
      payload["candidates"] = cands;
      payload["selected_index"] = static_cast<Json::UInt>(call.selectedIndex);
      break;
    }
    case ExtensionPhase::UpstreamRequest:
      if (call.irRequestJson && call.irRequestJson->isObject()) payload = *call.irRequestJson;
      break;
    case ExtensionPhase::ResponseChunk:
      payload["delta_type"] = call.deltaType ? *call.deltaType : std::string();
      payload["delta_text"] = call.deltaText ? *call.deltaText : std::string();
      payload["sequence"] = static_cast<Json::UInt64>(call.sequence);
      payload["is_final"] = call.isFinal;
      if (call.irRequestJson && call.irRequestJson->isObject()) {
        payload["event"] = *call.irRequestJson;
      }
      break;
    case ExtensionPhase::ResponseComplete:
      if (call.responseSummaryJson && call.responseSummaryJson->isObject())
        payload = *call.responseSummaryJson;
      break;
    case ExtensionPhase::Log:
      payload["level"] = call.logLevel;
      payload["message"] = call.logMessage ? *call.logMessage : std::string();
      break;
  }
  ExtensionHostContext hostCtx;
  if (call.hostCtx) hostCtx = *call.hostCtx;
  hostCtx.requestId = call.meta.requestId;
  hostCtx.attemptNo = call.attemptNo;
  hostCtx.userId = call.meta.userId;
  hostCtx.model = call.meta.model;
  hostCtx.protocol = call.meta.protocol;
  hostCtx.sessionId = call.meta.sessionId;
  hostCtx.stream = call.meta.stream;
  if (call.logMessage) hostCtx.logMessage = *call.logMessage;
  hostCtx.logLevel = call.logLevel;

  auto resultBox = std::make_shared<ValueBox<ExtensionInvokeResult>>();
  auto self = shared_from_this();
  std::shared_ptr<PluginRequestState> reqStateOwner = call.stateRef;
  PluginRequestState* callerState = call.state;
  if (!reqStateOwner && callerState) {
    // Own a copy for the worker job so no raw stack pointer can outlive the
    // caller. The copy's kv is merged back after the wait (bounded: a job that
    // already timed out is cancelled and will not run).
    reqStateOwner = std::make_shared<PluginRequestState>();
    std::lock_guard<std::mutex> lock(*callerState->kvMutex);
    reqStateOwner->kv = callerState->kv;
    reqStateOwner->extensions = callerState->extensions;
  }
  PluginRequestMeta meta = call.meta;
  int timeoutMs = services ? services->jsTimeoutMs : 500;
  auto outcome = worker->runOutcome(
      [self, phase, payload, hostCtx, reqStateOwner, meta, resultBox]() {
        auto rt = self->jsRuntime();
        if (!rt) return;
        ExtensionInvokeResult r = rt->invokePhase(
            phase, payload, hostCtx, reqStateOwner.get(), &meta);
        std::lock_guard<std::mutex> lock(resultBox->mtx);
        resultBox->value = std::move(r);
      },
      timeoutMs,
      [self]() { auto rt = self->jsRuntime(); return rt && rt->awaitingExternal(); },
      [self]() { auto rt = self->jsRuntime(); return rt ? rt->progressHeartbeat() : 0; });
  ExtensionInvokeResult result;
  {
    std::lock_guard<std::mutex> lock(resultBox->mtx);
    result = resultBox->value;
  }
  bool ran = outcome.completed && !outcome.threw;
  if (outcome.threw) {
    // The job threw a C++ exception before writing the result box: the
    // default result (hookFound=false) must never read as "no hook", or a
    // policy hook would be silently skipped. Fail closed.
    out.hookFound = true;
    out.failed = true;
    out.failureCode = "plugin_exception";
    out.failureMessage = "plugin invocation threw a C++ exception";
    errors.fetch_add(1);
    noteFailure(out.failureCode, out.failureMessage);
  } else if (!ran) {
    out.failed = true;
    errors.fetch_add(1);
    if (outcome.queued) {
      // Never started (queue full / worker busy): not the plugin's own
      // failure, so it must not trip the circuit breaker.
      out.failureCode = "plugin_busy";
      out.failureMessage = "plugin worker busy; hook not started";
    } else {
      out.failureCode = "plugin_timeout";
      out.failureMessage = "plugin invocation exceeded worker timeout";
      breaker.trip(breakerSeconds, monotonicMs(), "plugin_timeout");
    }
  } else {
    out = result;
    if (callerState && reqStateOwner.get() != callerState) {
      // Copy-on-call path: fold the plugin's requestKv changes back into the
      // caller's state (only for a completed call; a timed-out job is dropped
      // by the worker claim and never observed here).
      std::lock_guard<std::mutex> copyLock(*reqStateOwner->kvMutex);
      std::lock_guard<std::mutex> callLock(*callerState->kvMutex);
      for (const auto& pluginKv : reqStateOwner->kv) {
        callerState->kv[pluginKv.first] = pluginKv.second;
      }
    }
    if (out.failed) {
      errors.fetch_add(1);
      if (out.failureCode == "plugin_timeout") {
        breaker.trip(breakerSeconds, monotonicMs(), "plugin_timeout");
      } else {
        noteFailure(out.failureCode, out.failureMessage);
      }
    }
  }
  return out;
}

void JsExtensionProvider::shutdown() {
  if (stopping.exchange(true)) return;
  stopFetchThread();
  auto jsPtr = jsRuntime();
  if (jsPtr) {
    // Mark terminal immediately (from any thread): load() refuses from now
    // on, so a shutdown racing a load can never resurrect the runtime. The
    // actual JS free runs on the owning worker thread: either the job below
    // runs it, or the worker-exit hook does when the worker finishes (or is
    // stopped while stuck in JS).
    jsPtr->shutdown();
    if (worker) {
      auto workerPtr = worker.get();
      // Run the owner-thread finalize when the worker is responsive. On
      // timeout the worker is stuck in JS: stop() below discards the queued
      // job; the lambda's shared_ptr release must NOT free JS/Impl from this
      // thread, and it cannot: the runtime's destructor calls shutdown(),
      // which is a no-op from a non-owner thread after the terminal mark.
      workerPtr->runOutcome([jsPtr]() { jsPtr->shutdown(); }, 2000);
    }
    // Drop our reference. If the worker is still stuck in JS the runtime is
    // retained by the worker-exit hook's zombie registry (or by the in-flight
    // job's own capture) until a worker thread frees it.
    setJsRuntime(nullptr);
    if (!jsPtr->finalized()) jsPtr->retainZombie();
  }
  if (worker) worker->stop();
  if (services) services->fetchHttp = nullptr;
  loaded.store(false);
}

Json::Value JsExtensionProvider::runtimeJson() const {
  Json::Value j(Json::objectValue);
  j["hook_calls"] = static_cast<Json::Int64>(calls.load());
  j["hook_errors"] = static_cast<Json::Int64>(errors.load());
  j["slow_calls"] = 0;
  j["active_calls"] = static_cast<Json::UInt64>(0);
  j["circuit"] = breaker.toJson(monotonicMs());
  if (auto rt = jsRuntime()) j["last_error"] = rt->lastError();
  return j;
}

// ---------------------------------------------------------------------------
// PluginManager::Impl
// ---------------------------------------------------------------------------
struct PluginManager::Impl {
  SqliteDb& db;
  Config cfg;
  std::function<void(const std::string&)> log;
  const MasterKey* masterKey = nullptr;
  std::string databasePath;
  mutable std::shared_mutex mutex;
  std::vector<std::unique_ptr<NativeExtensionProvider>> nativeProviders;
  std::vector<std::shared_ptr<JsExtensionProvider>> jsProviders;
  std::vector<ExtensionProvider*> ordered; // sorted view
  std::atomic<bool> stopping{false};
  std::shared_ptr<PluginKvStore> kvStore;
  std::shared_ptr<PluginSecretStore> secretStore;
  std::unique_ptr<PluginConfigStore> configStore;
  std::unique_ptr<PluginTaskStore> taskStore;
  std::map<std::string, PluginRouteInfo> routes;
  std::map<std::string, Json::Value> routesWithHandler;
  std::map<std::string, Json::Value> lifecycleByPlugin;
  std::map<std::string, std::string> namespaceByPlugin;
  std::map<std::string, std::vector<PluginProviderDef>> providersByPlugin;

  bool hasPluginIdLocked(const std::string& id) const {
    for (const auto& p : nativeProviders) if (p->descInfo.id == id) return true;
    for (const auto& p : jsProviders) if (p->descInfo.id == id) return true;
    return false;
  }

  bool persistInstallation(const std::string& id, const std::string& kind,
                           const std::string& path, const std::string& sha) {
    db.execute(
        "INSERT INTO plugin_installation(plugin_id, kind, package_path, sha256, installed_at, enabled) "
        "VALUES(?,?,?,?,?,1) ON CONFLICT(plugin_id) DO UPDATE SET kind=excluded.kind, "
        "package_path=excluded.package_path, sha256=excluded.sha256, enabled=1",
        {SqlValue::text(id), SqlValue::text(kind), SqlValue::text(path), SqlValue::text(sha),
         SqlValue::text(nowIso())});
    return true;
  }

  Json::Value callPluginApi(const std::string& callerId, const std::string& pluginId,
                            const std::string& method, const Json::Value& args, int timeoutMs,
                            std::string& errorCode, std::string& errorMessage) {
    errorCode.clear();
    errorMessage.clear();
    if (callerId == pluginId) {
      errorCode = "plugin_api_denied";
      errorMessage = "a plugin cannot call its own plugin API";
      return Json::Value(Json::nullValue);
    }
    std::shared_lock<std::shared_mutex> lock(mutex);
    JsExtensionProvider* target = findJs(pluginId);
    if (target) {
      auto runtime = target->jsRuntime();
      if (!runtime) {
        errorCode = "plugin_not_loaded";
        errorMessage = "target plugin runtime is not loaded";
        return Json::Value(Json::nullValue);
      }
      lock.unlock();
      int effectiveTimeout = timeoutMs > 0 ? timeoutMs : cfg.plugins.js_timeout_ms;
      effectiveTimeout = std::max(1, std::min(effectiveTimeout, cfg.plugins.plugin_call_max_timeout_ms));
      Json::Value out;
      auto outcome = target->worker->runOutcome([&]() {
        runtime->callExport(method, {args}, out, errorCode, errorMessage, effectiveTimeout);
      }, effectiveTimeout);
      if (!outcome.completed) {
        errorCode = "plugin_timeout";
        errorMessage = "target plugin API timed out";
      }
      return out;
    }
    NativeExtensionProvider* native = nullptr;
    for (auto& p : nativeProviders) {
      if (p->descInfo.id == pluginId) {
        native = p.get();
        break;
      }
    }
    if (!native || !native->rt || !native->rt->pluginApi || !native->rt->instance) {
      errorCode = "plugin_not_found";
      errorMessage = "target plugin API was not found";
      return Json::Value(Json::nullValue);
    }
    lock.unlock();
    std::string encoded = dumpJson(args);
    size_t size = 64 * 1024;
    std::string buffer(size, '\0');
    int32_t status = GW_ERR_INTERNAL;
    int64_t startedAt = monotonicMs();
    native->rt->pluginApi->invoke(native->rt->instance, method.c_str(), encoded.c_str(),
                                  buffer.data(), &size, &status);
    int64_t durationMs = monotonicMs() - startedAt;
    if (durationMs > 50 && native->rt->logFn) {
      native->rt->logFn("plugin[" + native->rt->pluginId + "] slow plugin_call " +
                        std::to_string(durationMs) + "ms");
    }
    if (status != GW_OK) {
      native->rt->hookErrors.fetch_add(1);
      if (native->rt->logFn) {
        native->rt->logFn("plugin[" + native->rt->pluginId + "] plugin_call failed for " +
                          sanitizeForLog(method, 128));
      }
      errorCode = status == GW_ERR_NOT_FOUND ? "api_method_not_found" : "plugin_api_error";
      errorMessage = "native plugin API invocation failed";
      return Json::Value(Json::nullValue);
    }
    if (size > buffer.size()) {
      errorCode = "plugin_api_error";
      errorMessage = "native plugin API result is too large";
      return Json::Value(Json::nullValue);
    }
    Json::Value out;
    if (!tryParseJson(std::string(buffer.data(), size ? size - 1 : 0), out)) {
      errorCode = "plugin_api_error";
      errorMessage = "native plugin API returned invalid JSON";
      return Json::Value(Json::nullValue);
    }
    return out;
  }

  Impl(SqliteDb& d, Config c, std::function<void(const std::string&)> l,
       const MasterKey* mk = nullptr, const std::string& dbPath = "")
      : db(d), cfg(std::move(c)), log(std::move(l)), masterKey(mk), databasePath(dbPath) {
    kvStore = std::make_shared<PluginKvStore>(db, cfg.plugins.kv_max_bytes);
    configStore = std::make_unique<PluginConfigStore>(db);
    taskStore = std::make_unique<PluginTaskStore>(db);
  }
  ~Impl() { shutdown(); }

  void auditPlugin(const std::string& action, const std::string& pluginId,
                   const std::string& detailJson) {
    try {
      AuditStore(db).record("system", "gateway", action, "plugin", pluginId, detailJson);
    } catch (...) {
    }
  }

  void persistPluginState(const std::string& pluginId, const std::string& name,
                          const std::string& version, const std::string& path,
                          const std::string& sha256, const std::string& requestedText,
                          const std::string& grantedText, const std::string& status,
                          const std::string& error, const std::string& loadedAt,
                          const std::string& kind, const std::string& manifestJson) {
    try {
      db.execute(
          "INSERT INTO plugin_state(plugin_id, name, version, library_path, library_sha256, "
          "requested_capabilities, granted_capabilities, status, last_error, loaded_at, "
          "updated_at, kind, manifest_json) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?) "
          "ON CONFLICT(plugin_id) DO UPDATE SET name=excluded.name, version=excluded.version, "
          "library_path=excluded.library_path, library_sha256=excluded.library_sha256, "
          "requested_capabilities=excluded.requested_capabilities, "
          "granted_capabilities=excluded.granted_capabilities, status=excluded.status, "
          "last_error=excluded.last_error, loaded_at=excluded.loaded_at, "
          "updated_at=excluded.updated_at, kind=excluded.kind, "
          "manifest_json=excluded.manifest_json",
          {SqlValue::text(pluginId), SqlValue::text(name), SqlValue::text(version),
           SqlValue::text(path), SqlValue::text(sha256), SqlValue::text(requestedText),
           SqlValue::text(grantedText), SqlValue::text(status),
           error.empty() ? SqlValue::null() : SqlValue::text(error),
           loadedAt.empty() ? SqlValue::null() : SqlValue::text(loadedAt),
           SqlValue::text(nowIso()), SqlValue::text(kind),
           manifestJson.empty() ? SqlValue::null() : SqlValue::text(manifestJson)});
    } catch (const std::exception& e) {
      if (log) log(std::string("plugin state persistence failed: ") + e.what());
    }
  }

  void recordFailure(const std::string& id, const std::string& path, const std::string& sha,
                     const std::string& error, const std::string& action = "plugin_load_failed",
                     const std::string& kind = "native") {
    persistPluginState(id, "", "", path, sha, "", "", "failed", error, "", kind, "");
    Json::Value detail(Json::objectValue);
    detail["path"] = path;
    detail["sha256"] = sha;
    detail["error"] = sanitizeForLog(error, 300);
    auditPlugin(action, id, dumpJson(detail));
    if (log) log("plugin load rejected [" + id + "]: " + error);
  }

  Json::Value effectiveConfig(const std::string& pluginId, const std::string& allowJson) {
    Json::Value out(Json::objectValue);
    Json::Value allow;
    if (!allowJson.empty() && tryParseJson(allowJson, allow) && allow.isObject()) out = allow;
    if (configStore) {
      auto stored = configStore->get(pluginId);
      if (stored) {
        Json::Value s;
        if (tryParseJson(*stored, s) && s.isObject()) {
          for (const auto& k : s.getMemberNames()) out[k] = s[k];
        }
      }
    }
    return out;
  }

  void rebuildOrdered() {
    ordered.clear();
    struct Item {
      ExtensionProvider* p;
      int priority;
      size_t seq;
    };
    std::vector<Item> items;
    size_t seq = 0;
    for (auto& p : nativeProviders) {
      if (p->rt && p->rt->loaded) items.push_back({p.get(), p->descInfo.priority, seq++});
    }
    for (auto& p : jsProviders) {
      if (p->loaded.load()) items.push_back({p.get(), p->descInfo.priority, seq++});
    }
    std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
      if (a.priority != b.priority) return a.priority < b.priority;
      return a.seq < b.seq;
    });
    for (auto& it : items) ordered.push_back(it.p);
  }

  bool unloadLoadedLocked(const std::string& pluginId, std::string& errorMessage) {
    for (auto it = nativeProviders.begin(); it != nativeProviders.end(); ++it) {
      if ((*it)->descriptor().id != pluginId) continue;
      auto& p = *it;
      if (p->rt && p->rt->loaded) {
        persistPluginState(p->descInfo.id, p->descInfo.displayName, p->descInfo.version,
                           p->rt->path, p->rt->sha256, "", "", "unloaded", "", nowIso(),
                           "native", "");
      }
      p->shutdown();
      nativeProviders.erase(it);
      rebuildOrdered();
      auditPlugin("plugin_unloaded", pluginId, "{\"kind\":\"native\"}");
      return true;
    }
    for (auto it = jsProviders.begin(); it != jsProviders.end(); ++it) {
      if ((*it)->descriptor().id != pluginId) continue;
      unregisterLifecycle(pluginId);
      (*it)->shutdown();
      jsProviders.erase(it);
      rebuildOrdered();
      auditPlugin("plugin_unloaded", pluginId, "{\"kind\":\"quickjs\"}");
      return true;
    }
    errorMessage = "plugin not found";
    return false;
  }

  // Registers JS lifecycle entries for a plugin (routes, frontends, providers).
  // Registers a plugin's routes/lifecycle/providers. Validation is complete
  // before any map is mutated (two-phase), so a failed registration leaves no
  // partial state behind.
  bool registerLifecycle(const std::string& pluginId, const std::string& namespaceId,
                         const Json::Value& lifecycle, std::string& error) {
    if (!lifecycle.isObject()) return true;
    std::vector<std::pair<PluginRouteInfo, Json::Value>> pending;
    if (lifecycle.isMember("routes") && lifecycle["routes"].isArray()) {
      for (const auto& r : lifecycle["routes"]) {
        PluginRouteInfo info;
        info.pluginId = pluginId;
        info.namespaceId = namespaceId;
        std::string method = r.isMember("method") ? r["method"].asString() : "GET";
        std::string rawPath = r.isMember("path") ? r["path"].asString() : "";
        if (rawPath.find("..") != std::string::npos) {
          error = "route path must not contain ..";
          return false;
        }
        std::string fullPath;
        if (startsWith(rawPath, "/")) {
          fullPath = rawPath;
        } else {
          fullPath = "/" + namespaceId + "/api/" + rawPath;
        }
        std::string requiredPrefix = "/" + namespaceId + "/api/";
        if (!startsWith(fullPath, requiredPrefix)) {
          error = "route path must live under " + requiredPrefix;
          return false;
        }
        info.method = method;
        info.path = fullPath;
        if (r.isMember("auth") && r["auth"].isString()) info.auth = r["auth"].asString();
        if (info.auth != "admin" && info.auth != "user" && info.auth != "public") {
          error = "route auth must be admin|user|public";
          return false;
        }
        if (r.isMember("rateLimitPerMinute") && r["rateLimitPerMinute"].isNumeric())
          info.rateLimitPerMinute = r["rateLimitPerMinute"].asInt();
        if (r.isMember("maxBodyBytes") && r["maxBodyBytes"].isNumeric())
          info.maxBodyBytes = static_cast<size_t>(r["maxBodyBytes"].asInt64());
        if (info.rateLimitPerMinute <= 0) info.rateLimitPerMinute = cfg.plugins.route_rate_limit_per_minute;
        size_t capBody = cfg.plugins.route_max_body_bytes;
        if (cfg.gateway.max_request_bytes < capBody) capBody = cfg.gateway.max_request_bytes;
        if (info.maxBodyBytes == 0 || info.maxBodyBytes > capBody) info.maxBodyBytes = capBody;
        std::string key = info.method + " " + info.path;
        for (const auto& existing : pending) {
          if (existing.first.method + " " + existing.first.path == key) {
            error = "route conflict: " + key;
            return false;
          }
        }
        auto existingIt = routes.find(key);
        if (existingIt != routes.end() && existingIt->second.pluginId != pluginId) {
          error = "route conflict: " + key;
          return false;
        }
        pending.emplace_back(info, r);
      }
    }
    std::vector<PluginProviderDef> defs;
    if (lifecycle.isMember("providers") && lifecycle["providers"].isArray()) {
      for (const auto& pj : lifecycle["providers"]) {
        PluginProviderDef def;
        def.pluginId = pluginId;
        def.id = pj.isMember("id") ? pj["id"].asString() : pluginId;
        def.displayName = pj.isMember("displayName") ? pj["displayName"].asString() : def.id;
        def.protocol = pj.isMember("protocol") ? pj["protocol"].asString() : "";
        def.endpointTemplate =
            pj.isMember("endpointTemplate") ? pj["endpointTemplate"].asString() : "";
        def.customProtocol = pj.isMember("customProtocol") && pj["customProtocol"].isBool() &&
                             pj["customProtocol"].asBool();
        if (pj.isMember("models")) def.models = pj["models"];
        def.defIndex = pj.isMember("def_index") ? pj["def_index"].asInt() : 0;
        defs.push_back(std::move(def));
      }
    }
    // ---- commit phase: nothing above mutated shared state ------------------
    for (auto& kv : pending) {
      const std::string key = kv.first.method + " " + kv.first.path;
      routes[key] = kv.first;
      routesWithHandler[key] = kv.second;
    }
    lifecycleByPlugin[pluginId] = lifecycle;
    namespaceByPlugin[pluginId] = namespaceId;
    providersByPlugin[pluginId] = std::move(defs);
    return true;
  }

  void unregisterLifecycle(const std::string& pluginId) {
    for (auto it = routes.begin(); it != routes.end();) {
      if (it->second.pluginId == pluginId) {
        routesWithHandler.erase(it->first);
        it = routes.erase(it);
      } else {
        ++it;
      }
    }
    lifecycleByPlugin.erase(pluginId);
    namespaceByPlugin.erase(pluginId);
    providersByPlugin.erase(pluginId);
  }

  std::unique_ptr<NativeExtensionProvider> loadNative(const PluginsConfig::Entry& entry,
                                                      const std::string& configId,
                                                      const std::string& path) {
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
#if defined(_WIN32)
    HMODULE h = LoadLibraryA(path.c_str());
    void* lib = static_cast<void*>(h);
    if (!h) err = "LoadLibrary failed (error " + std::to_string(GetLastError()) + ")";
#else
    void* lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
      const char* e = dlerror();
      err = e ? e : "dlopen failed";
    }
#endif
    if (!lib) {
      recordFailure(configId, path, sha, err);
      return nullptr;
    }
    gw_entry_fn entryFn = nullptr;
#if defined(_WIN32)
    FARPROC p = GetProcAddress(static_cast<HMODULE>(lib), "gw_entry");
    if (!p) err = "missing gw_entry export";
    entryFn = reinterpret_cast<gw_entry_fn>(p);
#else
    dlerror();
    void* p = dlsym(lib, "gw_entry");
    const char* e = dlerror();
    if (e) {
      err = std::string("missing gw_entry export: ") + e;
    } else {
      entryFn = reinterpret_cast<gw_entry_fn>(p);
    }
#endif
    if (!entryFn) {
      if (log) log("load native plugin failed: " + err);
      recordFailure(configId, path, sha, err);
      return nullptr;
    }
    const gw_factory* factory = nullptr;
    int32_t rc = entryFn(entry.factory_id.c_str(), GW_ABI_MAJOR, GW_ABI_MINOR, &factory);
    if (rc != 0 || !factory) {
      recordFailure(configId, path, sha, "gw_entry rejected host ABI or factory id");
      return nullptr;
    }
    if ((factory->abi_version >> 16) != GW_ABI_MAJOR ||
        !GW_STRUCT_HAS_FIELD(factory, gw_factory, get_descriptor) ||
        !GW_STRUCT_HAS_FIELD(factory, gw_factory, create_instance) ||
        !factory->get_descriptor || !factory->create_instance) {
      recordFailure(configId, path, sha, "invalid gw_factory ABI or missing functions");
      return nullptr;
    }
    const gw_plugin_descriptor* desc = factory->get_descriptor();
    if (!desc || (desc->abi_version >> 16) != GW_ABI_MAJOR ||
        !GW_STRUCT_HAS_FIELD(desc, gw_plugin_descriptor, plugin_id)) {
      recordFailure(configId, path, sha, "invalid plugin descriptor");
      return nullptr;
    }
    std::string pluginId = gwToStd(desc->plugin_id);
    if (pluginId.empty() || pluginId.size() > 128) {
      recordFailure(configId, path, sha, "invalid plugin_id");
      return nullptr;
    }
    // Native plugin id must be bound to the administrator's allowlist entry id
    // just like QuickJS packages, so a library cannot claim another plugin's
    // KV/secret/namespace. The "ns:<id>" form must still match the plugin id.
    {
      bool nsForm = startsWith(entry.id, "ns:");
      std::string boundId = nsForm ? entry.id.substr(3) : entry.id;
      if (!startsWith(entry.id, "upload:") && !boundId.empty() && boundId != pluginId) {
        recordFailure(configId, path, sha,
                      "native plugin_id '" + pluginId + "' does not match allowlist id '" +
                          entry.id + "'",
                      "plugin_id_mismatch");
        return nullptr;
      }
    }
    uint32_t requested = GW_STRUCT_HAS_FIELD(desc, gw_plugin_descriptor, requested_capabilities)
                             ? desc->requested_capabilities
                             : 0;
    ExtensionCapabilitySet grantedSet =
        ExtensionCapabilitySet::fromMask(UINT32_MAX, UINT32_MAX);

    auto provider = std::make_unique<NativeExtensionProvider>();
    provider->log = log;
    provider->errorBudget = cfg.plugins.error_budget;
    provider->errorWindowSeconds = cfg.plugins.error_budget_window_seconds;
    provider->breakerSeconds = cfg.plugins.circuit_breaker_seconds;
    provider->rt = std::make_unique<NativeRuntime>();
    NativeRuntime& rt = *provider->rt;
    rt.configId = configId;
    rt.pluginId = pluginId;
    rt.displayName = GW_STRUCT_HAS_FIELD(desc, gw_plugin_descriptor, display_name)
                         ? gwToStd(desc->display_name)
                         : pluginId;
    rt.version = GW_STRUCT_HAS_FIELD(desc, gw_plugin_descriptor, plugin_version)
                     ? gwToStd(desc->plugin_version)
                     : "0.0.0";
    rt.path = path;
    rt.sha256 = sha;
    rt.factoryId = entry.factory_id;
    rt.requested = ExtensionCapabilitySet::fromMask(requested, requested);
    rt.granted = grantedSet;
    rt.failPolicy =
        entry.fail_policy.empty() ? cfg.plugins.observation_fail_policy : entry.fail_policy;
    rt.priority = entry.priority;
    rt.configJson = entry.config_json.empty() ? "{}" : entry.config_json;
    rt.logFn = log;
    rt.libHandle = lib;
    rt.factory = factory;
    rt.configObj = effectiveConfig(pluginId, rt.configJson);
    if (!rt.configObj.isObject()) {
      recordFailure(pluginId, path, sha, "plugin config is not a JSON object");
      return nullptr;
    }

    rt.hostApi.abi_version = GW_ABI_VERSION;
    rt.hostApi.struct_size = static_cast<uint32_t>(sizeof(gw_host_api));
    rt.hostApi.host_ctx = &rt;
    rt.hostApi.log = nativeHostLog;
    rt.hostApi.config_get = nativeHostConfigGet;
    rt.hostApi.kv_set = nativeHostKvSet;
    rt.hostApi.kv_get = nativeHostKvGet;
    rt.hostApi.kv_delete = nativeHostKvDelete;
    rt.hostApi.metric_add = nativeHostMetricAdd;
    rt.hostApi.extension_get = nativeHostExtensionGet;

    rt.hostApiV2.abi_version = GW_ABI_VERSION;
    rt.hostApiV2.struct_size = static_cast<uint32_t>(sizeof(gw_host_api_v2));
    rt.hostApiV2.host_ctx = &rt;
    rt.hostApiV2.config_get = nativeHostConfigGet;
    rt.hostApiV2.register_extension = nativeV2RegisterExtension;
    rt.hostApiV2.request_context = nativeV2RequestContext;
    rt.hostApiV2.plugin_call = nativeHostPluginCall;
    rt.pluginCall = [this, caller = rt.pluginId](const std::string& target,
                                                 const std::string& method,
                                                 const Json::Value& args, int timeoutMs,
                                                 std::string& code, std::string& message) {
      return callPluginApi(caller, target, method, args, timeoutMs, code, message);
    };

    gw_string cfgGw = stdToGw(rt.configJson);
    gw_plugin_instance* inst = nullptr;
    rc = factory->create_instance(&rt.hostApi, &cfgGw, &inst);
    if (rc != 0 || !inst) {
      if (GW_STRUCT_HAS_FIELD(factory, gw_factory, deinit) && factory->deinit) factory->deinit();
      recordFailure(pluginId, path, sha, "create_instance failed");
      return nullptr;
    }
    bool hooksOk = GW_STRUCT_HAS_FIELD(inst, gw_plugin_instance, hooks) && inst->hooks &&
                   (inst->hooks->abi_version >> 16) == GW_ABI_MAJOR &&
                   GW_STRUCT_HAS_FIELD(inst->hooks, gw_plugin_hooks, on_request);
    if ((inst->abi_version >> 16) != GW_ABI_MAJOR ||
        !GW_STRUCT_HAS_FIELD(inst, gw_plugin_instance, destroy) || !inst->destroy ||
        (!hooksOk && !rt.hooksV2)) {
      if (GW_STRUCT_HAS_FIELD(inst, gw_plugin_instance, destroy) && inst->destroy) {
        inst->destroy(inst);
      }
      if (GW_STRUCT_HAS_FIELD(factory, gw_factory, deinit) && factory->deinit) factory->deinit();
      recordFailure(pluginId, path, sha, "invalid plugin instance or hooks ABI");
      return nullptr;
    }
    if ((!hooksOk || !GW_STRUCT_HAS_FIELD(inst->hooks, gw_plugin_hooks, on_request) ||
         !inst->hooks->on_request) && !rt.hooksV2) {
      inst->destroy(inst);
      if (GW_STRUCT_HAS_FIELD(factory, gw_factory, deinit) && factory->deinit) factory->deinit();
      recordFailure(pluginId, path, sha, "required hook on_request is missing");
      return nullptr;
    }
    rt.instance = inst;
    rt.hooks = hooksOk ? inst->hooks : nullptr;
    rt.loaded = true;
    rt.loadedAt = nowIso();
    rt.accepting = true;

    provider->descInfo.id = rt.pluginId;
    provider->descInfo.displayName = rt.displayName;
    provider->descInfo.version = rt.version;
    provider->descInfo.kind = "native";
    provider->descInfo.requested = rt.requested;
    provider->descInfo.granted = rt.granted;
    provider->descInfo.failPolicy = rt.failPolicy;
    provider->descInfo.priority = rt.priority;

    {
      std::unique_lock<std::shared_mutex> lock(mutex);
      Json::Value lifecycle(Json::objectValue);
      lifecycle["path"] = path;
      lifecycleByPlugin[rt.pluginId] = lifecycle;
    }
    Json::Value detail(Json::objectValue);
    detail["path"] = path;
    detail["sha256"] = sha;
    detail["version"] = rt.version;
    auditPlugin("plugin_loaded", rt.pluginId, dumpJson(detail));
    if (log) {
      log("loaded native plugin " + rt.pluginId + " v" + rt.version);
    }
    return provider;
  }

  std::shared_ptr<JsExtensionProvider> loadQuickJs(const PluginsConfig::Entry& entry,
                                                   const std::string& configId,
                                                   const std::string& path, int jsPluginCount) {
    if (jsPluginCount >= cfg.plugins.max_quickjs_plugins) {
      recordFailure(configId, path, "", "max_quickjs_plugins limit reached",
                    "plugin_load_failed", "quickjs");
      return nullptr;
    }
    if (quickjsOrphanRegistryFull()) {
      // Fail closed: a new/updated runtime could not be retained safely if its
      // worker detached while the orphan registry is full.
      recordFailure(configId, path, "",
                    "quickjs orphan registry full; refusing to load plugin",
                    "plugin_load_failed", "quickjs");
      return nullptr;
    }
    PluginPackage pkg;
    std::string errorCode, errorMessage;
    if (!loadPluginPackage(path, pkg, errorCode, errorMessage)) {
      recordFailure(configId, path, "", errorMessage, "plugin_load_failed", "quickjs");
      return nullptr;
    }
    for (const auto& dependency : pkg.dependencies) {
      std::string dependencyVersion;
      {
        std::shared_lock<std::shared_mutex> lock(mutex);
        for (const auto& provider : nativeProviders) {
          if (provider->descInfo.id == dependency.first) {
            dependencyVersion = provider->descInfo.version;
            break;
          }
        }
        if (dependencyVersion.empty()) {
          for (const auto& provider : jsProviders) {
            if (provider->descInfo.id == dependency.first) {
              dependencyVersion = provider->descInfo.version;
              break;
            }
          }
        }
      }
      if (dependencyVersion.empty() ||
          !pluginVersionSatisfies(dependencyVersion, dependency.second)) {
        std::string requirement = dependency.second.empty() ? "any version" : dependency.second;
        recordFailure(pkg.id, path, pkg.sha256,
                      "unsatisfied plugin dependency '" + dependency.first + "' (requires " +
                          requirement + ")",
                      "plugin_dependency_unsatisfied", "quickjs");
        return nullptr;
      }
    }
    // The package id must match the administrator's allowlist entry id. The
    // legacy "ns:<id>" form is only accepted when its id equals the package id
    // (it overrides the route namespace, never the identity binding). This
    // binds the plugin's KV/secret/config/task namespace to the authorized
    // entry.
    {
      bool nsForm = startsWith(entry.id, "ns:");
      std::string boundId = nsForm ? entry.id.substr(3) : entry.id;
      if (boundId != pkg.id) {
        recordFailure(pkg.id, path, pkg.sha256,
                      "package id '" + pkg.id + "' does not match allowlist id '" + entry.id +
                          "'",
                      "plugin_id_mismatch", "quickjs");
        return nullptr;
      }
    }
    if (!entry.sha256.empty() && toLower(entry.sha256) != pkg.sha256) {
      recordFailure(pkg.id, path, pkg.sha256, "sha256 does not match allowlist",
                    "plugin_load_failed", "quickjs");
      return nullptr;
    }
    ExtensionCapabilitySet grantedSet =
        ExtensionCapabilitySet::fromMask(UINT32_MAX, UINT32_MAX);
    Json::Value effective = effectiveConfig(pkg.id, entry.config_json);
    if (pkg.configSchema.isObject() && !pkg.configSchema.empty()) {
      std::string schemaErr;
      if (!validateConfigSchema(pkg.configSchema, effective, schemaErr)) {
        recordFailure(pkg.id, path, pkg.sha256,
                      "config_schema validation failed: " + schemaErr, "plugin_load_failed",
                      "quickjs");
        return nullptr;
      }
    }

    auto provider = std::make_shared<JsExtensionProvider>(pkg);
    provider->errorBudget = cfg.plugins.error_budget;
    provider->errorWindowSeconds = cfg.plugins.error_budget_window_seconds;
    provider->breakerSeconds = cfg.plugins.circuit_breaker_seconds;
    provider->descInfo.granted = grantedSet;
    provider->transportOptions.connectTimeoutMs = cfg.gateway.connect_timeout_ms;
    provider->transportOptions.idleTimeoutMs = cfg.gateway.idle_timeout_ms;
    provider->transportOptions.maxChunkBytes =
        static_cast<int>(cfg.gateway.max_upstream_chunk_bytes);
    provider->transportOptions.caBundlePath = cfg.ca_bundle_path.value_or("");
    provider->transportOptions.insecureSkipTlsVerify = cfg.insecure_skip_tls_verify;

    auto services = std::make_unique<QuickJsHostServices>();
    QuickJsHostServices& svc = *services;
    svc.pluginId = pkg.id;
    svc.granted = grantedSet;
    svc.config = effective;
    svc.configSchema = pkg.configSchema;
    // Network policy comes from the administrator's allowlist entry, never
    // from the package manifest. The manifest list can only narrow it.
    {
      Json::Value adminList(Json::arrayValue);
      for (const auto& h : entry.net_allowlist) adminList.append(h);
      if (!pkg.netAllowlist.isArray() || pkg.netAllowlist.empty()) {
        svc.netAllowlist = adminList;
      } else {
        // True intersection of the administrator allowlist with the manifest
        // allowlist: keep only the narrower of each intersecting pair (the
        // manifest can narrow, never widen).
        auto stripDot = [](std::string p) {
          if (!p.empty() && p[0] == '.') p.erase(0, 1);
          return p;
        };
        Json::Value narrowed(Json::arrayValue);
        for (const auto& a : adminList) {
          if (!a.isString()) continue;
          std::string as = toLower(stripDot(a.asString()));
          for (const auto& m : pkg.netAllowlist) {
            if (!m.isString()) continue;
            std::string ms = toLower(stripDot(m.asString()));
            if (ms.empty()) continue;
            if (ms == "*") {
              narrowed.append(as);
              break;
            }
            if (as == "*") {
              narrowed.append(ms);
              break;
            }
            if (as == ms) {
              narrowed.append(as);
              break;
            }
            if (as.size() > ms.size() && endsWith(as, "." + ms)) {
              narrowed.append(as); // admin is the narrower (subdomain) pattern
              break;
            }
            if (ms.size() > as.size() && endsWith(ms, "." + as)) {
              narrowed.append(ms); // manifest is the narrower pattern
              break;
            }
          }
        }
        svc.netAllowlist = narrowed;
      }
      svc.allowPrivate = true;
    svc.allowedSecrets = entry.secrets;
    for (const auto& spec : entry.secret_specs) {
      QuickJsHostServices::SecretBinding b;
      b.hosts = spec.hosts;
      b.schemes = spec.schemes;
      svc.secretBindings[spec.name] = std::move(b);
    }
    }
    svc.failPolicy = entry.fail_policy.empty()
                         ? (pkg.failPolicy.empty() ? cfg.plugins.observation_fail_policy
                                                   : pkg.failPolicy)
                         : entry.fail_policy;
    svc.priority = entry.priority;
    svc.displayName = pkg.name;
    svc.packageDigest = pkg.sha256;
    svc.memoryLimitBytes = static_cast<size_t>(cfg.plugins.js_memory_mb) * 1024 * 1024;
    svc.maxStackBytes = static_cast<size_t>(cfg.plugins.js_stack_kb) * 1024;
    svc.jsTimeoutMs = cfg.plugins.js_timeout_ms;
    svc.loadTimeoutMs = std::max(5000, cfg.plugins.js_timeout_ms * 10);
    svc.defaultFetchTimeoutMs = cfg.plugins.js_fetch_timeout_ms;
    svc.maxSockets = cfg.plugins.max_sockets_per_plugin;
    svc.routeRateLimitPerMinute = cfg.plugins.route_rate_limit_per_minute;
    svc.routeMaxBodyBytes = cfg.plugins.route_max_body_bytes;
    svc.log = [pluginId = pkg.id, l = log](int level, const std::string& msg) {
      (void)level;
      if (l) l("plugin[" + pluginId + "] js: " + msg);
    };
    svc.kv = kvStore;
    if (masterKey && !secretStore) {
      secretStore = std::make_shared<PluginSecretStore>(db, *masterKey);
    }
    svc.secrets = secretStore;

    std::weak_ptr<JsExtensionProvider> provWeak = provider;
    svc.fetchHttp = [provWeak](const std::string& method, const std::string& url,
                               const std::map<std::string, std::string>& headers,
                               const std::string& body, int timeoutMs,
                               std::shared_ptr<JsFetchHandle> handle) {
      auto prov = provWeak.lock();
      if (!prov) {
        Json::Value err(Json::objectValue);
        err["error"] = "plugin unloading";
        handle->resume(err);
        return;
      }
      prov->enqueueFetch(method, url, headers, body, timeoutMs, true, std::move(handle));
    };
    svc.hostCall = [](int magic, const Json::Value& args) -> Json::Value {
      (void)magic;
      (void)args;
      return Json::Value(Json::nullValue);
    };
    svc.pluginCall = [this, caller = pkg.id](const std::string& target, const std::string& method,
                                             const Json::Value& args, int timeoutMs,
                                             std::string& code, std::string& message) {
      return callPluginApi(caller, target, method, args, timeoutMs, code, message);
    };
    provider->services = std::move(services);

    auto runtime = std::make_shared<PluginJsRuntime>(*provider->services, pkg);
    provider->setJsRuntime(runtime);
    provider->startFetchThread();
    runtime->setWorkerWakeup([provWeak]() {
      // Resume completed fetches on the plugin's own worker thread (JS is only
      // ever executed there). Never blocks the caller. A failed post (queue
      // full / stopping) clears the runtime's wakeupPending flag so the next
      // completion or call end retries the pump.
      if (auto prov = provWeak.lock()) {
        auto rt = prov->jsRuntime();
        if (!rt) return;
        if (!prov->worker->post([rt]() { rt->pumpPendingResumes(); })) {
          rt->wakeupFailed();
        }
      }
    });
    // Worker-exit hook: runs on the worker thread after its in-flight job
    // finished. shutdown() finalizes JS only when this is the owning thread
    // (it is, unless shutdown already ran elsewhere). A runtime still not
    // finalized is retained in the zombie registry for a later sweep.
    std::weak_ptr<JsExtensionProvider> exitWeak = provider;
    provider->worker->start(pkg.id, [exitWeak]() {
      auto prov = exitWeak.lock();
      if (!prov) return;
      auto rt = prov->jsRuntime();
      if (rt) {
        rt->shutdown();
        if (!rt->finalized()) rt->retainZombie();
      }
    });

    struct LoadBox {
      bool ok = false;
      std::string code;
      std::string msg;
    };
    auto loadBox = std::make_shared<ValueBox<LoadBox>>();
    provider->worker->run(
        [provider, loadBox]() {
          LoadBox lb;
          auto rt = provider->jsRuntime();
          if (rt) lb.ok = rt->load(lb.code, lb.msg);
          std::lock_guard<std::mutex> lock(loadBox->mtx);
          loadBox->value = std::move(lb);
        },
        cfg.plugins.js_timeout_ms * 20);
    LoadBox loadResult;
    {
      std::lock_guard<std::mutex> lock(loadBox->mtx);
      loadResult = loadBox->value;
    }
    bool ok = loadResult.ok;
    std::string loadErrCode = loadResult.code, loadErrMsg = loadResult.msg;
    if (!ok) {
      std::string msg = loadErrMsg.empty() ? "quickjs load failed" : loadErrMsg;
      recordFailure(pkg.id, path, pkg.sha256, msg, "plugin_load_failed", "quickjs");
      provider->shutdown();
      return nullptr;
    }
    if (auto rt = provider->jsRuntime()) provider->lifecycle = rt->lifecycleJson();
    // A manifest-declared frontend is honored when the module did not call
    // registerFrontend() itself (manifest-only frontends).
    if (pkg.frontend.isObject() && !pkg.frontend.empty() &&
        (!provider->lifecycle.isMember("frontends") ||
         !provider->lifecycle["frontends"].isArray() ||
         provider->lifecycle["frontends"].empty())) {
      if (grantedSet.frontendAssets) {
        Json::Value fe = pkg.frontend;
        if (!fe.isMember("assetsDir") || !fe["assetsDir"].isString()) {
          fe["assetsDir"] = "web";
        }
        if (!fe.isMember("navLabel") || !fe["navLabel"].isString()) {
          fe["navLabel"] = pkg.name.empty() ? pkg.id : pkg.name;
        }
        if (!fe.isMember("navKey") || !fe["navKey"].isString()) fe["navKey"] = pkg.id;
        Json::Value arr(Json::arrayValue);
        arr.append(fe);
        provider->lifecycle["frontends"] = arr;
      }
    }
    provider->loaded.store(true);
    std::string ns = "p-" + pkg.id;
    if (startsWith(entry.id, "ns:")) ns = pkg.id;
    provider->registeredNamespace = ns;
    provider->registeredPath = path;
    persistPluginState(pkg.id, pkg.name, pkg.version, path, pkg.sha256,
                       "", "", "loaded", "", nowIso(), "quickjs", dumpJson(pkg.manifest));
    Json::Value detail(Json::objectValue);
    detail["path"] = path;
    detail["sha256"] = pkg.sha256;
    detail["version"] = pkg.version;
    auditPlugin("plugin_loaded", pkg.id, dumpJson(detail));
    if (log) {
      log("loaded quickjs plugin " + pkg.id + " v" + pkg.version);
    }
    return provider;
  }

  std::vector<PluginsConfig::Entry> expandedConfiguredEntries() {
    std::vector<PluginsConfig::Entry> out;
    auto isNativeFile = [](const std::filesystem::path& path) {
      std::string ext = toLower(path.extension().string());
      return ext == ".dll" || ext == ".so" || ext == ".dylib";
    };
    const std::filesystem::path builtinRoot = "plugins/builtin";
    bool builtinConfigured = false;
    for (const auto& configured : cfg.plugins.entries) {
      auto configuredPath = std::filesystem::path(configured.path).lexically_normal();
      if (configuredPath == builtinRoot || configuredPath.parent_path() == builtinRoot) {
        builtinConfigured = true;
        break;
      }
    }

    auto appendRoot = [&](const PluginsConfig::Entry& configured) {
      std::error_code ec;
      std::filesystem::path root(configured.path);
      if (!std::filesystem::is_directory(root, ec)) {
        out.push_back(configured);
        return;
      }
      if (std::filesystem::exists(root / "manifest.json", ec)) {
        out.push_back(configured);
        return;
      }
      for (const auto& child : std::filesystem::directory_iterator(
               root, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        PluginsConfig::Entry entry = configured;
        entry.path = child.path().string();
        if (child.is_directory(ec)) {
          if (!std::filesystem::exists(child.path() / "manifest.json", ec)) continue;
          entry.kind = "quickjs";
        } else if (child.is_regular_file(ec)) {
          std::string ext = toLower(child.path().extension().string());
          if (ext == ".zip") entry.kind = "quickjs";
          else if (isNativeFile(child.path())) entry.kind = "native";
          else continue;
        } else {
          continue;
        }
        entry.id.clear();
        if (entry.kind == "quickjs") {
          PluginPackage pkg;
          std::string code, message;
          if (!loadPluginPackage(entry.path, pkg, code, message)) {
            recordFailure(configured.path, entry.path, "", message, "plugin_load_failed", "quickjs");
            continue;
          }
          entry.id = pkg.id;
        }
        out.push_back(std::move(entry));
      }
    };

    if (!builtinConfigured) {
      std::error_code builtinEc;
      if (std::filesystem::is_directory(builtinRoot, builtinEc)) {
        PluginsConfig::Entry builtin;
        builtin.path = builtinRoot.string();
        builtin.kind = "quickjs";
        appendRoot(builtin);
      }
    }
    for (const auto& configured : cfg.plugins.entries) appendRoot(configured);
    return out;
  }

  bool isDisabledPath(const std::string& path) const {
    auto row = db.queryOne(
        "SELECT 1 FROM plugin_installation WHERE package_path = ? AND enabled = 0",
        {SqlValue::text(path)});
    return row.has_value();
  }

  void loadConfigured() {
    if (!cfg.plugins.enabled) {
      if (log) log("plugins disabled by configuration");
      return;
    }
    auto isQuickEntry = [](const PluginsConfig::Entry& entry) {
      std::string path = entry.path;
      std::error_code ec;
      bool isDir = std::filesystem::is_directory(path, ec);
      std::string lower = toLower(path);
      bool isQuick = isDir || endsWith(lower, ".zip") || endsWith(lower, ".js") ||
                     endsWith(lower, ".mjs") || entry.kind == "quickjs";
      if (entry.kind == "native") isQuick = false;
      return isQuick;
    };
    const auto configuredEntries = expandedConfiguredEntries();
    // Load native plugins first (no lock held: loaders lock internally).
    for (const auto& entry : configuredEntries) {
      if (isQuickEntry(entry)) continue;
      if (isDisabledPath(entry.path)) continue;
      std::string path = entry.path;
      std::string configId = entry.id.empty() ? path : entry.id;
      auto prov = loadNative(entry, configId, path);
      if (prov) {
        std::unique_lock<std::shared_mutex> lock(mutex);
        bool dup = false;
        for (const auto& existing : nativeProviders) {
          if (existing->descInfo.id == prov->descInfo.id) dup = true;
        }
        for (const auto& existing : jsProviders) {
          if (existing->descInfo.id == prov->descInfo.id) dup = true;
        }
        if (dup) {
          recordFailure(prov->descInfo.id, path, "", "duplicate plugin id: " + prov->descInfo.id,
                        "plugin_id_mismatch", "native");
          prov->shutdown();
        } else {
          nativeProviders.push_back(std::move(prov));
        }
      }
    }
    int jsCount = 0;
    struct PendingQuickJs {
      PluginsConfig::Entry entry;
      PluginPackage package;
    };
    std::vector<PendingQuickJs> pending;
    for (const auto& entry : configuredEntries) {
      if (!isQuickEntry(entry) || isDisabledPath(entry.path)) continue;
      PluginPackage package;
      std::string code, message;
      if (!loadPluginPackage(entry.path, package, code, message)) {
        recordFailure(entry.id.empty() ? entry.path : entry.id, entry.path, "", message,
                      "plugin_load_failed", "quickjs");
        continue;
      }
      pending.push_back({entry, std::move(package)});
    }
    while (!pending.empty()) {
      bool progress = false;
      for (size_t i = 0; i < pending.size();) {
        bool waitForCandidate = false;
        for (const auto& dependency : pending[i].package.dependencies) {
          for (const auto& candidate : pending) {
            if (candidate.package.id == dependency.first && candidate.package.id != pending[i].package.id) {
              waitForCandidate = true;
              break;
            }
          }
          if (waitForCandidate) break;
        }
        if (waitForCandidate) {
          ++i;
          continue;
        }
        auto item = std::move(pending[i]);
        pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(i));
        std::string path = item.entry.path;
        std::string configId = item.entry.id.empty() ? path : item.entry.id;
        auto prov = loadQuickJs(item.entry, configId, path, jsCount);
        if (prov) {
          std::string commitErr;
          std::unique_lock<std::shared_mutex> commitLock(mutex);
          if (!commitJsProviderLocked(prov, "", commitErr)) {
            recordFailure(prov->descInfo.id, path, prov->pkg.sha256, commitErr,
                          "plugin_load_failed", "quickjs");
            prov->shutdown();
          } else {
            jsCount++;
          }
        }
        progress = true;
      }
      if (!progress) {
        // A cycle or a dependency with no candidate remains. Let the normal
        // dependency check emit one precise failure for each blocked package.
        for (auto& item : pending) {
          std::string path = item.entry.path;
          std::string configId = item.entry.id.empty() ? path : item.entry.id;
          (void)loadQuickJs(item.entry, configId, path, jsCount);
        }
        pending.clear();
      }
    }
    std::unique_lock<std::shared_mutex> lock(mutex);
    rebuildOrdered();
    lock.unlock();

    // Restore packages installed from the admin console. Configuration entries
    // win when an administrator kept the same plugin in both places.
    for (const auto& row : db.query(
             "SELECT plugin_id, kind, package_path, sha256 FROM plugin_installation "
             "WHERE enabled = 1 ORDER BY installed_at ASC")) {
      std::string id = rowText(row, "plugin_id");
      std::string path = rowText(row, "package_path");
      {
        std::shared_lock<std::shared_mutex> check(mutex);
        if (hasPluginIdLocked(id)) continue;
      }
      PluginsConfig::Entry entry;
      entry.id = id;
      entry.path = path;
      entry.kind = rowText(row, "kind");
      entry.sha256 = rowText(row, "sha256");
      if (entry.kind == "quickjs") {
        PluginPackage pkg;
        std::string code, message;
        if (loadPluginPackage(path, pkg, code, message)) {
          entry.net_allowlist.clear();
          if (pkg.netAllowlist.isArray()) {
            for (const auto& host : pkg.netAllowlist) {
              if (host.isString()) entry.net_allowlist.push_back(host.asString());
            }
          }
          entry.allow_private = pkg.allowPrivate;
          if (pkg.failPolicy.size()) entry.fail_policy = pkg.failPolicy;
          if (pkg.hasPriority) entry.priority = pkg.priority;
        }
        { std::shared_lock<std::shared_mutex> check(mutex);
          jsCount = static_cast<int>(jsProviders.size()); }
        auto newProv = loadQuickJs(entry, id, path, jsCount);
        if (newProv) {
          std::unique_lock<std::shared_mutex> commit(mutex);
          std::string error;
          if (commitJsProviderLocked(newProv, "", error)) rebuildOrdered();
          else newProv->shutdown();
        }
      } else {
        auto prov = loadNative(entry, id, path);
        if (prov) {
          std::unique_lock<std::shared_mutex> commit(mutex);
          if (!hasPluginIdLocked(prov->descInfo.id)) {
            nativeProviders.push_back(std::move(prov));
            rebuildOrdered();
          } else {
            prov->shutdown();
          }
        }
      }
    }
  }

  // Commits a freshly loaded JS provider into the registry. Caller must hold
  // the manager mutex exclusively. `replaceId` (empty for a fresh load) moves
  // the provider into an existing slot after atomically replacing that
  // plugin's lifecycle registration; on any failure the old registration is
  // restored.
  bool commitJsProviderLocked(const std::shared_ptr<JsExtensionProvider>& prov,
                              const std::string& replaceId, std::string& error) {
    if (stopping.load()) {
      error = "manager is shutting down";
      return false;
    }
    const std::string id = prov->descInfo.id;
    const std::string ns = prov->registeredNamespace.empty() ? ("p-" + id)
                                                             : prov->registeredNamespace;
    if (replaceId.empty()) {
      for (const auto& existing : jsProviders) {
        if (existing->descInfo.id == id) {
          error = "duplicate plugin id: " + id;
          return false;
        }
      }
      for (const auto& existing : nativeProviders) {
        if (existing->descInfo.id == id) {
          error = "duplicate plugin id: " + id;
          return false;
        }
      }
      if (!registerLifecycle(id, ns, prov->lifecycle, error)) return false;
      lifecycleByPlugin[id]["path"] = prov->registeredPath;
      jsProviders.push_back(prov);
      rebuildOrdered();
      return true;
    }
    // Replace an existing plugin's registration in place.
    auto it = std::find_if(jsProviders.begin(), jsProviders.end(),
                           [&](const auto& p) { return p->descInfo.id == replaceId; });
    if (it == jsProviders.end()) {
      error = "plugin not found";
      return false;
    }
    // Snapshot old registration for rollback.
    const std::string oldNs = namespaceByPlugin.count(replaceId)
                                  ? namespaceByPlugin[replaceId]
                                  : ("p-" + replaceId);
    Json::Value oldLifecycle = lifecycleByPlugin.count(replaceId) ? lifecycleByPlugin[replaceId]
                                                                  : Json::Value(Json::objectValue);
    std::vector<std::pair<std::string, PluginRouteInfo>> oldRoutes;
    for (const auto& kv : routes) {
      if (kv.second.pluginId == replaceId) oldRoutes.push_back(kv);
    }
    std::vector<PluginProviderDef> oldDefs;
    if (providersByPlugin.count(replaceId)) oldDefs = providersByPlugin[replaceId];
    unregisterLifecycle(replaceId);
    if (!registerLifecycle(replaceId, ns, prov->lifecycle, error)) {
      // Roll back: restore old routes/providers/lifecycle.
      if (!oldLifecycle.empty()) {
        std::string ignore;
        registerLifecycle(replaceId, oldNs, oldLifecycle, ignore);
        for (const auto& kv : oldRoutes) {
          routes[kv.first] = kv.second;
          // routesWithHandler is keyed the same; restore handler entry too.
        }
        lifecycleByPlugin[replaceId] = oldLifecycle;
        providersByPlugin[replaceId] = oldDefs;
      }
      return false;
    }
    lifecycleByPlugin[replaceId]["path"] = prov->registeredPath;
    *it = prov;
    rebuildOrdered();
    return true;
  }

  void shutdown() {
    if (stopping.exchange(true)) return;
    std::unique_lock<std::shared_mutex> lock(mutex);
    for (auto& p : jsProviders) {
      if (p->loaded.load()) {
        persistPluginState(p->descInfo.id, p->descInfo.displayName, p->descInfo.version,
                           p->pkg.rootPath, p->pkg.sha256, "", "", "unloaded", "", nowIso(),
                           "quickjs", dumpJson(p->pkg.manifest));
      }
      p->shutdown();
    }
    for (auto& p : nativeProviders) {
      if (p->rt && p->rt->loaded) {
        persistPluginState(p->rt->pluginId, p->rt->displayName, p->rt->version, p->rt->path,
                           p->rt->sha256, "", "", "unloaded", "", p->rt->loadedAt, "native",
                           "");
      }
      p->shutdown();
    }
    jsProviders.clear();
    nativeProviders.clear();
    ordered.clear();
    routes.clear();
    routesWithHandler.clear();
    lifecycleByPlugin.clear();
    providersByPlugin.clear();
  }

  JsExtensionProvider* findJs(const std::string& pluginId) {
    for (auto& p : jsProviders) {
      if (p->descInfo.id == pluginId) return p.get();
    }
    return nullptr;
  }
  ExtensionProvider* findAny(const std::string& pluginId) {
    for (auto& p : nativeProviders) {
      if (p->descInfo.id == pluginId) return p.get();
    }
    for (auto& p : jsProviders) {
      if (p->descInfo.id == pluginId) return p.get();
    }
    return nullptr;
  }
};

// ---------------------------------------------------------------------------
// PluginManager: lifecycle
// ---------------------------------------------------------------------------
PluginManager::PluginManager(SqliteDb& db, Config cfg, std::function<void(const std::string&)> log,
                             const MasterKey* masterKey, const std::string& databasePath)
    : impl_(std::make_unique<Impl>(db, std::move(cfg), std::move(log), masterKey, databasePath)) {}

PluginManager::~PluginManager() {
  if (impl_) impl_->shutdown();
}

void PluginManager::loadConfigured() { impl_->loadConfigured(); }

bool PluginManager::installUploadedPackage(const std::string& sourcePath,
                                           const std::string& fileName, Json::Value& result,
                                           std::string& errorCode,
                                           std::string& errorMessage) {
  errorCode.clear();
  errorMessage.clear();
  result = Json::Value(Json::objectValue);
  if (!impl_->cfg.plugins.enabled) {
    errorCode = "plugins_disabled";
    errorMessage = "Plugins are disabled by configuration";
    return false;
  }
  namespace fs = std::filesystem;
  std::error_code ec;
  auto size = fs::file_size(sourcePath, ec);
  if (ec || size == 0 || size > 64ULL * 1024 * 1024) {
    errorCode = "invalid_package";
    errorMessage = "Plugin package is missing or exceeds 64 MiB";
    return false;
  }
  std::string lower = toLower(fileName);
  bool quickjs = endsWith(lower, ".zip");
  bool native = endsWith(lower, ".dll") || endsWith(lower, ".so") || endsWith(lower, ".dylib");
  if (!quickjs && !native) {
    errorCode = "invalid_package";
    errorMessage = "Upload a QuickJS .zip package or a native plugin library";
    return false;
  }
  fs::path root = fs::path(impl_->databasePath).parent_path() / "plugins";
  fs::create_directories(root, ec);
  if (ec) {
    errorCode = "install_failed";
    errorMessage = "Cannot create the plugin installation directory";
    return false;
  }
  std::string bytes;
  { std::ifstream in(sourcePath, std::ios::binary); std::stringstream ss; ss << in.rdbuf(); bytes = ss.str(); }
  std::string sha = sha256Hex(bytes);
  std::string id;
  std::string finalKind = quickjs ? "quickjs" : "native";
  fs::path finalPath;
  PluginPackage pkg;
  if (quickjs) {
    std::string code, message;
    if (!loadPluginPackage(sourcePath, pkg, code, message)) {
      errorCode = code.empty() ? "invalid_package" : code;
      errorMessage = message;
      return false;
    }
    id = pkg.id;
    sha = pkg.sha256;
    finalPath = root / (id + ".zip");
  } else {
    id = "upload:" + newId();
    finalPath = root / (newId() + fs::path(fileName).extension().string());
  }
  {
    std::shared_lock<std::shared_mutex> lock(impl_->mutex);
    if (!id.empty() && !startsWith(id, "upload:") && impl_->hasPluginIdLocked(id)) {
      errorCode = "duplicate_plugin";
      errorMessage = "A plugin with this id is already loaded";
      return false;
    }
  }
  fs::copy_file(sourcePath, finalPath, fs::copy_options::overwrite_existing, ec);
  if (ec) {
    errorCode = "install_failed";
    errorMessage = "Cannot store the uploaded plugin package";
    return false;
  }
  PluginsConfig::Entry entry;
  entry.id = quickjs ? pkg.id : id;
  entry.path = finalPath.string();
  entry.kind = finalKind;
  entry.sha256 = quickjs ? pkg.sha256 : sha;
  if (quickjs) {
    for (const auto& host : pkg.netAllowlist) if (host.isString()) entry.net_allowlist.push_back(host.asString());
    entry.allow_private = pkg.allowPrivate;
    entry.fail_policy = pkg.failPolicy;
    if (pkg.hasPriority) entry.priority = pkg.priority;
  }
  if (quickjs) {
    auto prov = impl_->loadQuickJs(entry, pkg.id, entry.path,
                                   static_cast<int>(impl_->jsProviders.size()));
    if (!prov) {
      fs::remove(finalPath, ec);
      errorCode = "plugin_load_failed";
      errorMessage = "QuickJS plugin failed to load";
      return false;
    }
    std::unique_lock<std::shared_mutex> lock(impl_->mutex);
    std::string commitError;
    if (!impl_->commitJsProviderLocked(prov, "", commitError)) {
      lock.unlock(); prov->shutdown(); fs::remove(finalPath, ec);
      errorCode = "plugin_load_failed"; errorMessage = commitError; return false;
    }
    impl_->rebuildOrdered();
  } else {
    auto prov = impl_->loadNative(entry, id, entry.path);
    if (!prov) {
      fs::remove(finalPath, ec);
      errorCode = "plugin_load_failed";
      errorMessage = "Native plugin failed to load";
      return false;
    }
    id = prov->descInfo.id;
    std::unique_lock<std::shared_mutex> lock(impl_->mutex);
    if (impl_->hasPluginIdLocked(id)) {
      lock.unlock(); prov->shutdown(); fs::remove(finalPath, ec);
      errorCode = "duplicate_plugin"; errorMessage = "A plugin with this id is already loaded"; return false;
    }
    impl_->nativeProviders.push_back(std::move(prov));
    impl_->rebuildOrdered();
  }
  impl_->persistInstallation(id, finalKind, finalPath.string(), quickjs ? pkg.sha256 : sha);
  impl_->auditPlugin("plugin_installed", id, "{\"kind\":\"" + finalKind + "\"}");
  result["id"] = id;
  result["kind"] = finalKind;
  result["path"] = finalPath.string();
  result["sha256"] = quickjs ? pkg.sha256 : sha;
  return true;
}

void PluginManager::shutdown() { impl_->shutdown(); }

bool PluginManager::hasPlugins() const {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  return !impl_->ordered.empty();
}

bool PluginManager::hasPhaseHooks(ExtensionPhase phase) const {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  for (auto* p : impl_->ordered) {
    if (p->hasHook(phase)) return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Phase invocation (unified)
// ---------------------------------------------------------------------------
PluginDecision PluginManager::invokePhase(ExtensionPhase phase,
                                          std::shared_ptr<PluginRequestState> state,
                                          const PluginRequestMeta& meta,
                                          const ExtensionHostContext& hostCtx,
                                          const Json::Value* payload,
                                          const std::vector<PluginCandidateView>* candidates,
                                          uint32_t* inOutSelectedIndex) {
  PluginDecision decision;
  if (impl_->stopping.load()) return decision;
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  if (impl_->stopping.load()) return decision;
  const bool policyPhase = isPolicyPhase(phase);

  for (auto* prov : impl_->ordered) {
    if (!prov->hasHook(phase)) continue;
    ExtensionCall call;
    call.state = state.get();
    call.stateRef = state;
    call.meta = meta;
    call.hostCtx = const_cast<ExtensionHostContext*>(&hostCtx);
    call.irRequestJson = payload;
    call.candidates = candidates;
    if (inOutSelectedIndex) call.selectedIndex = *inOutSelectedIndex;
    switch (phase) {
      case ExtensionPhase::ProviderSelected:
        call.attemptNo = meta.attemptBudget > 0 ? 0 : 0;
        break;
      default:
        break;
    }
    ExtensionInvokeResult r = prov->invoke(phase, call);

    // Fail policy: policy phases fail closed; observation phases follow the
    // plugin's fail_policy.
    if (r.failed) {
      // A policy phase must fail closed whenever the hook did not produce a
      // verdict, including when the worker was too busy to start it: otherwise
      // flooding a plugin's queue would silently bypass a fail_closed policy
      // plugin. Observation phases follow the plugin's fail_policy.
      bool failClosed = policyPhase || prov->descriptor().failPolicy == "fail_closed";
      if (failClosed) {
        decision.abort = true;
        decision.errorCode = r.failureCode.empty() ? "plugin_error" : r.failureCode;
        decision.errorMessage =
            r.failureMessage.empty() ? "Plugin hook failed" : r.failureMessage;
        return decision;
      }
      if (impl_->log) {
        impl_->log("plugin " + prov->descriptor().id +
                   " observation hook error ignored (fail_open): " + r.failureMessage);
      }
      continue;
    }
    if (r.decision.abort) {
      decision.abort = true;
      decision.errorCode = r.decision.errorCode.empty() ? "request_rejected"
                                                        : r.decision.errorCode;
      decision.errorMessage = r.decision.errorMessage.empty() ? "Request rejected by plugin"
                                                              : r.decision.errorMessage;
      return decision;
    }
    // Validate and merge header ops from plugins.
    for (auto& hop : r.decision.headerOps) {
      std::string lname = toLower(hop.name);
      if (!isAllowedHeaderModification(lname) || !isHeaderFieldName(hop.name) ||
          containsHeaderBreak(hop.name) || containsHeaderBreak(hop.value)) {
        decision.abort = true;
        decision.errorCode = "plugin_forbidden_header";
        decision.errorMessage = "plugin attempted to modify a forbidden header";
        return decision;
      }
      if (hop.value.size() > 4096) {
        decision.abort = true;
        decision.errorCode = "plugin_error";
        decision.errorMessage = "plugin header value too large";
        return decision;
      }
      decision.headerOps.push_back(std::move(hop));
    }
    if (r.decision.selectedCandidate) {
      uint32_t idx = *r.decision.selectedCandidate;
      if (candidates && idx >= candidates->size()) {
        decision.abort = true;
        decision.errorCode = "plugin_invalid_selection";
        decision.errorMessage = "plugin selected an out-of-range candidate index";
        return decision;
      }
      if (inOutSelectedIndex) *inOutSelectedIndex = idx;
      decision.selectedCandidate = idx;
    }
    if (r.decision.upstreamPatch) {
      // Copy header validation into upstream patch.
      UpstreamPatch patched = *r.decision.upstreamPatch;
      bool bad = false;
      for (const auto& kv : patched.headers) {
        if (!isAllowedHeaderModification(toLower(kv.first)) || !isHeaderFieldName(kv.first) ||
            containsHeaderBreak(kv.first) || containsHeaderBreak(kv.second)) {
          bad = true;
          break;
        }
        if (kv.second.size() > 4096) {
          bad = true;
          break;
        }
      }
      if (bad) {
        decision.abort = true;
        decision.errorCode = "plugin_forbidden_header";
        decision.errorMessage = "plugin attempted to modify a forbidden header";
        return decision;
      }
      decision.upstreamPatch = std::move(patched);
    }
    if (r.decision.chunkPatch) decision.chunkPatch = r.decision.chunkPatch;
    if (r.decision.shortCircuit) decision.shortCircuit = r.decision.shortCircuit;
  }
  return decision;
}

PluginDecision PluginManager::onRequest(std::shared_ptr<PluginRequestState> state, const PluginRequestMeta& meta) {
  ExtensionHostContext hostCtx;
  hostCtx.requestId = meta.requestId;
  hostCtx.userId = meta.userId;
  hostCtx.model = meta.model;
  hostCtx.protocol = meta.protocol;
  hostCtx.sessionId = meta.sessionId;
  hostCtx.stream = meta.stream;
  return invokePhase(ExtensionPhase::IngressRequest, state, meta, hostCtx);
}

PluginDecision PluginManager::onUpstreamSelect(
    std::shared_ptr<PluginRequestState> state, const std::string& requestId, const std::string& policyId,
    const std::string& previousErrorCategory, const std::vector<PluginCandidateView>& candidates,
    uint32_t attemptNo, uint32_t& inOutSelectedIndex) {
  (void)policyId;
  (void)previousErrorCategory;
  ExtensionHostContext hostCtx;
  hostCtx.requestId = requestId;
  hostCtx.attemptNo = attemptNo;
  PluginRequestMeta meta;
  meta.requestId = requestId;
  meta.attemptBudget = attemptNo;
  // Candidate list JSON payload for JS plugins.
  Json::Value payload(Json::objectValue);
  payload["requestId"] = requestId;
  payload["policyId"] = policyId;
  payload["previousErrorCategory"] = previousErrorCategory;
  payload["attemptNo"] = static_cast<int>(attemptNo);
  Json::Value cands(Json::arrayValue);
  for (const auto& c : candidates) {
    Json::Value cj(Json::objectValue);
    cj["account_id"] = c.accountId;
    cj["template_id"] = c.templateId;
    cj["protocol"] = c.protocol;
    cj["model"] = c.model;
    cj["priority"] = c.priority;
    cj["weight"] = static_cast<Json::UInt64>(c.weight);
    cands.append(cj);
  }
  payload["candidates"] = cands;
  payload["selected_index"] = static_cast<Json::UInt>(inOutSelectedIndex);
  PluginDecision d = invokePhase(ExtensionPhase::ProviderSelected, state, meta, hostCtx, &payload,
                                 &candidates, &inOutSelectedIndex);
  return d;
}

PluginDecision PluginManager::onResponseChunk(std::shared_ptr<PluginRequestState> state,
                                              const std::string& requestId,
                                              const std::string& protocol,
                                              const std::string& deltaType,
                                              const std::string& deltaText, uint64_t sequence,
                                              uint32_t attemptNo, bool isFinal) {
  PluginDecision decision;
  if (impl_->stopping.load()) return decision;
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  if (impl_->stopping.load()) return decision;
  ExtensionHostContext hostCtx;
  hostCtx.requestId = requestId;
  hostCtx.attemptNo = attemptNo;
  hostCtx.protocol = protocol;
  PluginRequestMeta meta;
  meta.requestId = requestId;
  meta.protocol = protocol;
  for (auto* prov : impl_->ordered) {
    if (!prov->hasHook(ExtensionPhase::ResponseChunk)) continue;
    ExtensionCall call;
    call.state = state.get();
    call.stateRef = state;
    call.meta = meta;
    call.hostCtx = &hostCtx;
    call.deltaType = &deltaType;
    call.deltaText = &deltaText;
    call.sequence = sequence;
    call.isFinal = isFinal;
    call.attemptNo = attemptNo;
    ExtensionInvokeResult r = prov->invoke(ExtensionPhase::ResponseChunk, call);
    if (r.failed) {
      // Response chunk observation errors follow the plugin fail_policy.
      bool failClosed = prov->descriptor().failPolicy == "fail_closed";
      if (failClosed) {
        decision.abort = true;
        decision.errorCode = r.failureCode.empty() ? "plugin_error" : r.failureCode;
        decision.errorMessage =
            r.failureMessage.empty() ? "Plugin hook failed" : r.failureMessage;
        return decision;
      }
      if (impl_->log) {
        impl_->log("plugin " + prov->descriptor().id +
                   " observation hook error ignored (fail_open): " + r.failureMessage);
      }
      continue;
    }
    if (r.decision.abort) {
      decision.abort = true;
      decision.errorCode = r.decision.errorCode.empty() ? "response_aborted"
                                                        : r.decision.errorCode;
      decision.errorMessage = r.decision.errorMessage.empty() ? "Response aborted by plugin"
                                                              : r.decision.errorMessage;
      return decision;
    }
    if (r.decision.chunkPatch) {
      if (!decision.chunkPatch) {
        decision.chunkPatch = r.decision.chunkPatch;
      } else {
        if (r.decision.chunkPatch->drop) decision.chunkPatch->drop = true;
        if (r.decision.chunkPatch->delta) decision.chunkPatch->delta = r.decision.chunkPatch->delta;
      }
    }
  }
  return decision;
}

void PluginManager::onLog(std::shared_ptr<PluginRequestState> state, const std::string& requestId, int level,
                          const std::string& message) {
  if (impl_->stopping.load()) return;
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  ExtensionHostContext hostCtx;
  hostCtx.requestId = requestId;
  hostCtx.logLevel = level;
  hostCtx.logMessage = sanitizeForLog(message, 1024);
  PluginRequestMeta meta;
  meta.requestId = requestId;
  for (auto* prov : impl_->ordered) {
    if (!prov->hasHook(ExtensionPhase::Log)) continue;
    ExtensionCall call;
    call.state = state.get();
    call.stateRef = state;
    call.meta = meta;
    call.hostCtx = &hostCtx;
    call.logLevel = level;
    call.logMessage = &hostCtx.logMessage;
    prov->invoke(ExtensionPhase::Log, call);
  }
}

Json::Value PluginManager::listPluginsJson() const {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  Json::Value arr(Json::arrayValue);
  std::set<std::string> installedIds;
  std::map<std::string, bool> managedById;
  for (const auto& row : impl_->db.query("SELECT plugin_id FROM plugin_installation")) {
    installedIds.insert(rowText(row, "plugin_id"));
  }
  for (const auto& row : impl_->db.query("SELECT plugin_id, managed FROM plugin_installation")) {
    managedById[rowText(row, "plugin_id")] = rowInt(row, "managed", 1) != 0;
  }
  for (auto* p : impl_->ordered) {
    const ExtensionDescriptor& d = p->descriptor();
    Json::Value j = p->runtimeJson();
    j["id"] = d.id;
    j["display_name"] = d.displayName;
    j["version"] = d.version;
    j["kind"] = d.kind;
    j["status"] = "loaded";
    j["fail_policy"] = d.failPolicy;
    j["priority"] = d.priority;
    j["config_schema"] = d.configSchema;
    j["loaded_at"] = nowIso();
    j["error"] = "";
    {
      auto git = impl_->lifecycleByPlugin.find(d.id);
      if (git != impl_->lifecycleByPlugin.end() && git->second.isMember("path") &&
          git->second["path"].isString()) {
        j["path"] = git->second["path"].asString();
      }
    }
    // hook names registered
    Json::Value hooks(Json::arrayValue);
    for (ExtensionPhase ph : {ExtensionPhase::IngressRequest, ExtensionPhase::ProviderSelected,
                              ExtensionPhase::UpstreamRequest, ExtensionPhase::ResponseChunk,
                              ExtensionPhase::ResponseComplete, ExtensionPhase::Log}) {
      if (p->hasHook(ph)) hooks.append(extensionPhaseName(ph));
    }
    j["hooks_registered"] = hooks;
    Json::Value routesArr(Json::arrayValue);
    Json::Value providersArr(Json::arrayValue);
    Json::Value frontendsArr(Json::arrayValue);
    for (const auto& kv : impl_->routes) {
      if (kv.second.pluginId == d.id) {
        Json::Value rj(Json::objectValue);
        rj["method"] = kv.second.method;
        rj["path"] = kv.second.path;
        rj["auth"] = kv.second.auth;
        routesArr.append(rj);
      }
    }
    for (const auto& kv : impl_->providersByPlugin) {
      if (kv.first != d.id) continue;
      for (const auto& def : kv.second) {
        Json::Value pj(Json::objectValue);
        pj["id"] = def.id;
        pj["displayName"] = def.displayName;
        pj["protocol"] = def.protocol;
        pj["customProtocol"] = def.customProtocol;
        providersArr.append(pj);
      }
    }
    auto lit = impl_->lifecycleByPlugin.find(d.id);
    if (lit != impl_->lifecycleByPlugin.end() && lit->second.isMember("frontends") &&
        lit->second["frontends"].isArray()) {
      frontendsArr = lit->second["frontends"];
    }
    j["routes"] = routesArr;
    j["providers"] = providersArr;
    j["frontend"] = frontendsArr;
    if (lit != impl_->lifecycleByPlugin.end() && lit->second.isMember("paths")) {
      j["path"] = lit->second["paths"];
    }
    j["installed"] = installedIds.count(d.id) != 0 && managedById[d.id];
    j["managed"] = managedById.count(d.id) == 0 || managedById[d.id];
    j["enabled"] = true;
    arr.append(j);
  }
  std::set<std::string> loadedIds;
  for (const auto& item : arr) loadedIds.insert(item["id"].asString());
  for (const auto& row : impl_->db.query(
           "SELECT i.plugin_id, i.kind, i.package_path, i.enabled, i.managed, "
           "COALESCE(s.name, i.plugin_id) AS name, COALESCE(s.version, '') AS version "
           "FROM plugin_installation i LEFT JOIN plugin_state s ON s.plugin_id = i.plugin_id "
           "ORDER BY i.installed_at ASC")) {
    std::string id = rowText(row, "plugin_id");
    if (loadedIds.count(id)) continue;
    Json::Value j(Json::objectValue);
    j["id"] = id;
    j["display_name"] = rowText(row, "name", id);
    j["version"] = rowText(row, "version");
    j["kind"] = rowText(row, "kind");
    j["path"] = rowText(row, "package_path");
    j["status"] = rowInt(row, "enabled", 0) != 0 ? "unloaded" : "disabled";
    j["installed"] = rowInt(row, "managed", 1) != 0;
    j["managed"] = rowInt(row, "managed", 1) != 0;
    j["enabled"] = rowInt(row, "enabled", 0) != 0;
    j["fail_policy"] = "";
    j["hooks_registered"] = Json::Value(Json::arrayValue);
    j["circuit"] = Json::Value(Json::objectValue);
    j["hook_calls"] = 0;
    j["hook_errors"] = 0;
    j["slow_calls"] = 0;
    arr.append(j);
  }
  return arr;
}

bool PluginManager::reloadPlugin(const std::string& pluginId, std::string& errorMessage) {
  errorMessage.clear();
  // Find the existing provider and config entry without holding the manager
  // lock during load: loadQuickJs() and registerLifecycle() take the same
  // non-recursive shared_mutex, so holding it here would self-deadlock.
  const PluginsConfig::Entry* entry = nullptr;
  {
    std::shared_lock<std::shared_mutex> lock(impl_->mutex);
    bool isJs = false;
    for (const auto& p : impl_->jsProviders) {
      if (p->descInfo.id == pluginId) {
        isJs = true;
        break;
      }
    }
    if (!isJs) {
      for (const auto& p : impl_->nativeProviders) {
        if (p->descInfo.id == pluginId) {
          errorMessage = "native plugins cannot be hot reloaded (decision #11)";
          return false;
        }
      }
      errorMessage = "plugin not found";
      return false;
    }
    for (const auto& e : impl_->cfg.plugins.entries) {
      std::string allowId = e.id.empty() ? e.path : e.id;
      if (allowId == pluginId) {
        entry = &e;
        break;
      }
    }
    if (!entry) {
      for (const auto& e : impl_->cfg.plugins.entries) {
        PluginPackage probe;
        std::string code, msg;
        if (loadPluginPackage(e.path, probe, code, msg) && probe.id == pluginId) {
          entry = &e;
          break;
        }
      }
    }
    if (!entry) {
      errorMessage = "plugin is not configured in plugins.allow";
      return false;
    }
  }
  PluginsConfig::Entry entryCopy = *entry;
  // Count JS providers including the one being replaced (reload keeps the
  // same slot, so a plugin at the limit can still be reloaded).
  int jsCount = 0;
  {
    std::shared_lock<std::shared_mutex> lock(impl_->mutex);
    jsCount = static_cast<int>(impl_->jsProviders.size()) - 1;
  }
  std::shared_ptr<JsExtensionProvider> replacement =
      impl_->loadQuickJs(entryCopy, entryCopy.id.empty() ? entryCopy.path : entryCopy.id,
                         entryCopy.path, jsCount);
  if (!replacement) {
    errorMessage = "reload failed; previous instance kept";
    return false;
  }
  std::shared_ptr<JsExtensionProvider> old;
  std::string regError;
  {
    std::unique_lock<std::shared_mutex> lock(impl_->mutex);
    if (impl_->stopping.load()) {
      lock.unlock();
      replacement->shutdown();
      errorMessage = "manager is shutting down";
      return false;
    }
    for (auto it = impl_->jsProviders.begin(); it != impl_->jsProviders.end(); ++it) {
      if ((*it)->descInfo.id != pluginId) continue;
      old = *it;
      if (!impl_->commitJsProviderLocked(replacement, pluginId, regError)) {
        lock.unlock();
        replacement->shutdown();
        errorMessage = regError;
        return false;
      }
      impl_->auditPlugin("plugin_reloaded", pluginId, "{}");
      break;
    }
    if (!old) {
      lock.unlock();
      replacement->shutdown();
      errorMessage = "plugin not found";
      return false;
    }
  }
  if (old) old->shutdown();
  return true;
}

bool PluginManager::unloadPlugin(const std::string& pluginId, std::string& errorMessage) {
  errorMessage.clear();
  auto installation = impl_->db.queryOne(
      "SELECT managed FROM plugin_installation WHERE plugin_id = ?",
      {SqlValue::text(pluginId)});
  if (installation && rowInt(*installation, "managed", 1) != 0) {
    return removePlugin(pluginId, errorMessage);
  }
  std::unique_lock<std::shared_mutex> lock(impl_->mutex);
  return impl_->unloadLoadedLocked(pluginId, errorMessage);
}

bool PluginManager::setPluginEnabled(const std::string& pluginId, bool enabled,
                                     std::string& errorMessage) {
  errorMessage.clear();
  bool createdState = false;
  auto row = impl_->db.queryOne(
      "SELECT plugin_id, enabled, managed FROM plugin_installation WHERE plugin_id = ?",
      {SqlValue::text(pluginId)});
  if (!row) {
    auto state = impl_->db.queryOne(
        "SELECT kind, library_path, library_sha256 FROM plugin_state WHERE plugin_id = ?",
        {SqlValue::text(pluginId)});
    if (!state) {
      errorMessage = "plugin not found";
      return false;
    }
    impl_->db.execute(
        "INSERT INTO plugin_installation(plugin_id, kind, package_path, sha256, installed_at, enabled, managed) "
        "VALUES(?,?,?,?,?,0,0)",
        {SqlValue::text(pluginId), SqlValue::text(rowText(*state, "kind", "native")),
         SqlValue::text(rowText(*state, "library_path")),
         SqlValue::text(rowText(*state, "library_sha256")), SqlValue::text(nowIso())});
    row = impl_->db.queryOne(
        "SELECT plugin_id, enabled, managed FROM plugin_installation WHERE plugin_id = ?",
        {SqlValue::text(pluginId)});
    createdState = true;
  }
  bool current = rowInt(*row, "enabled", 0) != 0;
  if (!createdState && current == enabled) return true;
  if (!enabled) {
    std::unique_lock<std::shared_mutex> lock(impl_->mutex);
    std::string unloadError;
    if (!impl_->unloadLoadedLocked(pluginId, unloadError) && unloadError != "plugin not found") {
      errorMessage = unloadError;
      return false;
    }
    impl_->db.execute("UPDATE plugin_installation SET enabled = 0 WHERE plugin_id = ?",
                      {SqlValue::text(pluginId)});
    impl_->auditPlugin("plugin_disabled", pluginId, "{}");
    return true;
  }
  impl_->db.execute("UPDATE plugin_installation SET enabled = 1 WHERE plugin_id = ?",
                    {SqlValue::text(pluginId)});
  impl_->loadConfigured();
  {
    std::shared_lock<std::shared_mutex> lock(impl_->mutex);
    if (!impl_->hasPluginIdLocked(pluginId)) {
      impl_->db.execute("UPDATE plugin_installation SET enabled = 0 WHERE plugin_id = ?",
                        {SqlValue::text(pluginId)});
      errorMessage = "plugin failed to load";
      return false;
    }
  }
  impl_->auditPlugin("plugin_enabled", pluginId, "{}");
  return true;
}

bool PluginManager::removePlugin(const std::string& pluginId, std::string& errorMessage) {
  errorMessage.clear();
  auto row = impl_->db.queryOne(
      "SELECT package_path, managed FROM plugin_installation WHERE plugin_id = ?",
      {SqlValue::text(pluginId)});
  if (!row) {
    errorMessage = "plugin is not an installed package";
    return false;
  }
  if (rowInt(*row, "managed", 1) == 0) {
    errorMessage = "configuration plugins cannot be deleted from the plugin manager";
    return false;
  }
  std::string path = rowText(*row, "package_path");
  {
    std::unique_lock<std::shared_mutex> lock(impl_->mutex);
    std::string unloadError;
    if (!impl_->unloadLoadedLocked(pluginId, unloadError) && unloadError != "plugin not found") {
      errorMessage = unloadError;
      return false;
    }
  }
  impl_->db.execute("DELETE FROM plugin_installation WHERE plugin_id = ?",
                    {SqlValue::text(pluginId)});
  std::error_code ec;
  if (!path.empty()) std::filesystem::remove(path, ec);
  impl_->auditPlugin("plugin_removed", pluginId, "{}");
  return true;
}

bool PluginManager::resetCircuit(const std::string& pluginId, std::string& errorMessage) {
  errorMessage.clear();
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  for (auto& p : impl_->nativeProviders) {
    if (p->descInfo.id == pluginId) {
      p->breaker.reset();
      return true;
    }
  }
  for (auto& p : impl_->jsProviders) {
    if (p->descInfo.id == pluginId) {
      p->breaker.reset();
      return true;
    }
  }
  errorMessage = "plugin not found";
  return false;
}

bool PluginManager::updatePluginConfig(const std::string& pluginId, const Json::Value& config,
                                       std::string& errorMessage) {
  errorMessage.clear();
  std::unique_lock<std::shared_mutex> lock(impl_->mutex);
  for (auto& p : impl_->jsProviders) {
    if (p->descInfo.id != pluginId) continue;
    if (!config.isObject()) {
      errorMessage = "config must be a JSON object";
      return false;
    }
    std::string err;
    if (p->descInfo.configSchema.isObject() && !p->descInfo.configSchema.empty() &&
        !validateConfigSchema(p->descInfo.configSchema, config, err)) {
      errorMessage = "config_schema validation failed: " + err;
      return false;
    }
    if (!impl_->configStore) {
      errorMessage = "config store unavailable";
      return false;
    }
    impl_->configStore->set(pluginId, dumpJson(config));
    // Apply to the live runtime via worker.
    std::shared_ptr<JsExtensionProvider> prov = p;
    prov->worker->run([prov, config]() {
      if (prov->services) prov->services->config = config;
      auto rt = prov->jsRuntime();
      if (rt) rt->updateConfig(config);
    }, impl_->cfg.plugins.js_timeout_ms * 4);
    impl_->auditPlugin("plugin_config_updated", pluginId, "{}");
    return true;
  }
  errorMessage = "plugin not found or not a quickjs plugin";
  return false;
}

Json::Value PluginManager::pluginConfig(const std::string& pluginId) const {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  for (const auto& p : impl_->jsProviders) {
    if (p->descInfo.id == pluginId && p->services) return p->services->config;
  }
  return Json::Value(Json::objectValue);
}

std::vector<PluginRouteInfo> PluginManager::listRoutes() const {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  std::vector<PluginRouteInfo> out;
  out.reserve(impl_->routes.size());
  for (const auto& kv : impl_->routes) out.push_back(kv.second);
  return out;
}

PluginRouteResult PluginManager::dispatchRoute(const PluginRouteRequest& request) {
  PluginRouteResult result;
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  std::string key = request.method + " " + request.path;
  auto it = impl_->routes.find(key);
  if (it == impl_->routes.end()) return result;
  result.handled = true;
  const PluginRouteInfo& info = it->second;
  auto handlerIt = impl_->routesWithHandler.find(key);
  std::shared_ptr<JsExtensionProvider> prov;
  for (auto& p : impl_->jsProviders) {
    if (p->descInfo.id == info.pluginId) {
      prov = p;
      break;
    }
  }
  if (!prov) {
    result.handled = false;
    return result;
  }
  if (impl_->stopping.load() || prov->stopping.load()) {
    result.status = 503;
    result.body = dumpJson(Json::Value(Json::objectValue));
    result.errorCode = "plugin_unloading";
    return result;
  }
  int handlerIndex = 0;
  if (handlerIt != impl_->routesWithHandler.end() && handlerIt->second.isMember("handler_index")) {
    handlerIndex = handlerIt->second["handler_index"].asInt();
  }
  Json::Value reqArg(Json::objectValue);
  reqArg["method"] = request.method;
  reqArg["path"] = request.path;
  // Shared redaction (redact.h): nested/encoded URLs, semicolons and
  // credential-bearing parameter names all go through one implementation.
  reqArg["query"] = redactQueryStringCredentials(request.query);
  Json::Value hdrs(Json::objectValue);
  for (const auto& kv : request.headers) {
    std::string ln = toLower(kv.first);
    // Never hand credential-bearing headers to the plugin handler: uses the
    // same shared heuristic as the upstream hook payload / header deny-list.
    // Session *identifiers* (session_id / x-session-id) are not credentials and
    // stay visible; session tokens/cookies/secrets are dropped.
    if (isSecretName(ln)) continue;
    // A header value may itself carry a credential-bearing URL (e.g.
    // Referer/X-Forwarded-*); redact those too.
    hdrs[kv.first] = redactUrlForPlugin(kv.second);
  }
  reqArg["headers"] = hdrs;
  reqArg["body"] = request.body;
  if (request.authenticated) {
    Json::Value uj(Json::objectValue);
    uj["id"] = request.userId;
    uj["username"] = request.username;
    uj["role"] = request.role;
    reqArg["user"] = uj;
  }
  struct RouteBox {
    bool ok = false;
    Json::Value out;
    std::string errCode;
    std::string errMsg;
  };
  auto box = std::make_shared<ValueBox<RouteBox>>();
  int routeTimeout = impl_->cfg.plugins.js_timeout_ms;
  bool ran = prov->worker->run(
      [prov, handlerIndex, reqArg, box]() {
        auto rt = prov->jsRuntime();
        if (!rt) return;
        RouteBox rb;
        rb.ok = rt->invokeRoute(handlerIndex, reqArg, rb.out, rb.errCode, rb.errMsg);
        std::lock_guard<std::mutex> lock(box->mtx);
        box->value = std::move(rb);
      },
      routeTimeout);
  RouteBox routeResult;
  {
    std::lock_guard<std::mutex> boxLock(box->mtx);
    routeResult = box->value;
  }
  bool ok = routeResult.ok;
  const Json::Value& out = routeResult.out;
  const std::string& errCode = routeResult.errCode;
  const std::string& errMsg = routeResult.errMsg;
  if (!ran || !ok) {
    result.status = 500;
    result.errorCode = errCode.empty() ? "plugin_timeout" : errCode;
    result.errorMessage = errMsg.empty() ? "plugin route handler failed" : errMsg;
    result.body = dumpJson(Json::Value(Json::objectValue));
    return result;
  }
  if (out.isObject()) {
    result.status = out.isMember("status") && out["status"].isNumeric()
                        ? out["status"].asInt()
                        : 200;
    if (out.isMember("body")) {
      result.body = out["body"].isString() ? out["body"].asString() : dumpJson(out["body"]);
    }
    if (out.isMember("contentType") && out["contentType"].isString())
      result.contentType = out["contentType"].asString();
    if (out.isMember("headers") && out["headers"].isObject()) {
      for (const auto& name : out["headers"].getMemberNames()) {
        std::string ln = toLower(name);
        // Header names are validated as RFC 7230 field names (no CR/LF/colon/
        // control chars) so a name cannot inject a second header.
        if (!isHeaderFieldName(name) || containsHeaderBreak(name)) continue;
        // Only ordinary response headers may be set by a plugin (shared
        // deny-list with the JS shortCircuit path: framing/cookie/security
        // headers are never plugin-settable).
        if (isForbiddenResponseHeader(ln)) continue;
        if (result.headers.size() >= 64) continue;
        std::string value = out["headers"][name].isString()
                                ? out["headers"][name].asString()
                                : dumpJson(out["headers"][name]);
        if (containsHeaderBreak(value) || value.size() > 4096) continue;
        // Case-insensitive duplicate: the plugin cannot smuggle a second header
        // with a different casing.
        bool dup = false;
        for (const auto& existing : result.headers) {
          if (toLower(existing.first) == ln) dup = true;
        }
        if (dup) continue;
        result.headers[name] = value;
      }
    }
  }
  if (result.status < 100 || result.status > 599) {
    result.status = 500;
    result.errorCode = "plugin_invalid_status";
    result.errorMessage = "plugin route returned an invalid status";
    result.body = dumpJson(Json::Value(Json::objectValue));
    return result;
  }
  if (result.contentType.find('\r') != std::string::npos ||
      result.contentType.find('\n') != std::string::npos) {
    result.contentType = "application/json";
  }
  if (result.body.size() > impl_->cfg.plugins.route_max_response_bytes) {
    result.status = 413;
    result.errorCode = "response_too_large";
    result.errorMessage = "plugin route response exceeds route_max_response_bytes";
    result.body = dumpJson(Json::Value(Json::objectValue));
    return result;
  }
  return result;
}

Json::Value PluginManager::listFrontendsJson() const {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  Json::Value arr(Json::arrayValue);
  for (const auto& kv : impl_->lifecycleByPlugin) {
    if (!kv.second.isMember("frontends") || !kv.second["frontends"].isArray()) continue;
    for (const auto& f : kv.second["frontends"]) {
      Json::Value j(Json::objectValue);
      j["plugin_id"] = kv.first;
      j["navLabel"] = f.isMember("navLabel") ? f["navLabel"].asString() : kv.first;
      j["navKey"] = f.isMember("navKey") ? f["navKey"].asString() : kv.first;
      j["icon"] = f.isMember("icon") ? f["icon"].asString() : "Puzzle";
      j["entry_path"] = "/plugins/" + kv.first + "/index.html";
      arr.append(j);
    }
  }
  return arr;
}

bool PluginManager::readFrontendAsset(const std::string& pluginId, const std::string& assetPath,
                                      std::string& content, std::string& contentType,
                                      bool& isEntry) {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  for (auto& p : impl_->jsProviders) {
    if (p->descInfo.id != pluginId) continue;
    if (!p->lifecycle.isMember("frontends") || !p->lifecycle["frontends"].isArray() ||
        p->lifecycle["frontends"].empty()) {
      return false;
    }
    std::string assetsDir = "web";
    if (p->lifecycle["frontends"][0].isMember("assetsDir") &&
        p->lifecycle["frontends"][0]["assetsDir"].isString()) {
      assetsDir = p->lifecycle["frontends"][0]["assetsDir"].asString();
    }
    while (!assetsDir.empty() && assetsDir.back() == '/') assetsDir.pop_back();
    if (assetsDir.empty() || assetsDir.find("..") != std::string::npos) return false;
    std::string rel = assetPath;
    if (startsWith(rel, "/")) rel = rel.substr(1);
    if (rel.empty()) rel = "index.html";
    // Only files inside the declared assetsDir are servable: package code and
    // manifest must never be exposed (no root fallback, no traversal).
    if (rel.find("..") != std::string::npos || rel.find('\\') != std::string::npos) return false;
    if (rel.find('/') != std::string::npos && !startsWith(rel, assetsDir + "/")) {
      rel = assetsDir + "/" + rel;
    }
    std::string candidate = assetsDir + "/" + (startsWith(rel, assetsDir + "/")
                                                   ? rel.substr(assetsDir.size() + 1)
                                                   : rel);
    auto it = p->pkg.files.find(candidate);
    if (it == p->pkg.files.end()) return false;
    content = it->second;
    contentType = contentTypeFromPath(candidate);
    isEntry = (candidate == assetsDir + "/index.html");
    return true;
  }
  return false;
}

std::vector<PluginProviderDef> PluginManager::listProviderDefs() const {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  std::vector<PluginProviderDef> out;
  for (const auto& kv : impl_->providersByPlugin) {
    for (const auto& def : kv.second) out.push_back(def);
  }
  return out;
}

bool PluginManager::hasProviderProtocol(const std::string& protocol) const {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  // Only the provider definition's own (namespaced) id resolves, matching
  // the executor's lookup. The wire protocol name in `protocol` is not a
  // provider id alias.
  for (const auto& kv : impl_->providersByPlugin) {
    for (const auto& def : kv.second) {
      if (def.id == protocol) return true;
    }
  }
  return false;
}

bool PluginManager::invokeProviderDefFn(const std::string& pluginId, int defIndex,
                                        const std::string& member,
                                        const std::vector<Json::Value>& args, Json::Value& out,
                                        std::string& errorCode, std::string& errorMessage) {
  errorCode.clear();
  errorMessage.clear();
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  for (auto& p : impl_->jsProviders) {
    if (p->descInfo.id != pluginId) continue;
    int timeout = impl_->cfg.plugins.js_timeout_ms * 10;
    struct DefBox {
      bool ok = false;
      Json::Value out;
      std::string errorCode;
      std::string errorMessage;
    };
    auto box = std::make_shared<ValueBox<DefBox>>();
    std::shared_ptr<JsExtensionProvider> prov = p;
    bool ran = prov->worker->run(
        [prov, defIndex, member, args, box, timeout]() {
          auto rt = prov->jsRuntime();
          if (!rt) return;
          DefBox db;
          db.ok = rt->invokeProviderDef(defIndex, member, args, db.out, db.errorCode,
                                        db.errorMessage, timeout);
          std::lock_guard<std::mutex> lock(box->mtx);
          box->value = std::move(db);
        },
        timeout);
    DefBox defResult;
    {
      std::lock_guard<std::mutex> boxLock(box->mtx);
      defResult = box->value;
    }
    out = defResult.out;
    bool ok = defResult.ok;
    errorCode = defResult.errorCode;
    errorMessage = defResult.errorMessage;
    if (!ran) {
      errorCode = "plugin_timeout";
      errorMessage = "plugin provider hook exceeded worker timeout";
      return false;
    }
    return ok;
  }
  errorCode = "plugin_not_found";
  errorMessage = "plugin not found";
  return false;
}

PluginTaskOutcome PluginManager::runPluginTask(const PluginTaskContext& ctx) {
  PluginTaskOutcome outcome;
  if (ctx.taskType == "telegram") {
    outcome.error = "telegram_task_removed";
    return outcome;
  }
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  std::shared_ptr<JsExtensionProvider> prov;
  for (auto& p : impl_->jsProviders) {
    if (p->descInfo.id == ctx.pluginId) {
      prov = p;
      break;
    }
  }
  if (!prov) {
    outcome.error = "plugin_task_unavailable";
    return outcome;
  }
  if (!prov->loaded.load()) {
    outcome.error = "plugin_task_unavailable";
    return outcome;
  }
  if (prov->stopping.load()) {
    outcome.error = "plugin_unloading";
    return outcome;
  }
  Json::Value arg(Json::objectValue);
  arg["plugin_id"] = prov->descriptor().id;
  arg["task_id"] = ctx.taskId;
  arg["task_type"] = ctx.taskType;
  arg["account_id"] = ctx.accountId;
  arg["provider_key_id"] = ctx.providerKeyId;
  arg["auth_style"] = ctx.authStyle.empty() ? "bearer" : ctx.authStyle;
  arg["request"] = ctx.requestSnapshot;
  // The provider API key is exposed to the plugin only as an opaque secret
  // reference; fetch() resolves it into the outbound header without the
  // plaintext ever entering a JS variable.
  // The provider key is exposed only as an opaque token issued by the runtime;
  // JS cannot forge a reference to it or to any other secret.
  int timeoutMs = impl_->cfg.plugins.js_timeout_ms * 20;
  std::string authValue;
  if (!ctx.providerKey.empty()) {
    authValue = (ctx.authStyle == "x-api-key") ? ctx.providerKey
                                                : ("Bearer " + ctx.providerKey);
  }
  // The provider key handle is bound to the task's configured target hosts
  // (the check-in/balance URL and the template base URL): the key cannot be
  // forwarded to any other host in the plugin's net_allowlist.
  std::vector<std::string> authHosts;
  // True when the URL's authority carries an explicit `:port` (as opposed to
  // parseHttpUrl filling the scheme default). Used to bind host:port so the
  // provider key cannot be redirected to another service on the same host.
  auto hasExplicitPort = [](const std::string& url) {
    size_t sep = url.find("://");
    if (sep == std::string::npos) return false;
    size_t pos = sep + 3;
    size_t slash = url.find('/', pos);
    std::string authority = slash == std::string::npos ? url.substr(pos) : url.substr(pos, slash - pos);
    if (authority.empty()) return false;
    if (authority.front() == '[') {
      size_t close = authority.find(']');
      return close != std::string::npos && close + 1 < authority.size() && authority[close + 1] == ':';
    }
    return authority.rfind(':') != std::string::npos;
  };
  auto addAuthHost = [&](const Json::Value& snapshot) {
    if (!snapshot.isObject()) return;
    for (const char* key : {"url", "template_base_url"}) {
      if (!snapshot.isMember(key) || !snapshot[key].isString()) continue;
      std::string scheme, host, path, err;
      int port = 0;
      const std::string url = snapshot[key].asString();
      if (parseHttpUrl(url, scheme, host, port, path, err) && !host.empty()) {
        std::string bind = host;
        if (ctx.credentials.isObject() || hasExplicitPort(url))
          bind = host + ":" + std::to_string(port);
        if (std::find(authHosts.begin(), authHosts.end(), bind) == authHosts.end()) {
          authHosts.push_back(bind);
        }
      }
    }
  };
  addAuthHost(ctx.requestSnapshot);
  // Fail closed: a task whose snapshot exposes no parseable target host must
  // not let the provider key travel anywhere in the plugin allowlist.
  if (authHosts.empty() && (!authValue.empty() || !ctx.credentials.empty())) {
    // Sentinel that can never match a real host (the '*' host is rejected by
    // the binding matcher below, and this name is not a valid host).
    authHosts.push_back("__auth_host_required__");
  }
  // NOTE (review9): the binding set is derived ONLY from destination URLs.
  // A `Host` header in the account snapshot is a virtual-host request header,
  // not a destination grant: trusting it let a low-privilege snapshot author
  // add `Host: evil.com` / `Host: *` and bypass the binding. Do not append it.
  struct TaskBox {
    bool ok = false;
    Json::Value out;
    std::string errCode;
    std::string errMsg;
  };
  auto box = std::make_shared<ValueBox<TaskBox>>();
  std::string taskType = ctx.taskType;
  Json::Value taskArg = arg;
  Json::Value nonSecretCredentials(Json::objectValue);
  const auto taskForms = prov->lifecycleJson()["task_forms"][ctx.taskType];
  if (taskForms.isArray() && ctx.credentials.isObject()) {
    for (const auto& field : taskForms) {
      if (field.isObject() && field["secret"].isBool() && !field["secret"].asBool()) {
        const auto name = jsonString(field, "name");
        if (!name.empty() && ctx.credentials[name].isString())
          nonSecretCredentials[name] = ctx.credentials[name];
      }
    }
  }
  bool ran = prov->worker->run(
      [prov, authValue, taskArg, taskType, timeoutMs, box, authHosts,
       credentials = ctx.credentials, nonSecretCredentials]() {
        Json::Value arg = taskArg;
        auto rt = prov->jsRuntime();
        if (!rt) return;
        TaskBox tb;
        if (rt->hasExport("onPluginTask")) {
          tb.ok = rt->callExportWithSecret("onPluginTask", {arg}, authValue, tb.out,
                                           tb.errCode, tb.errMsg, timeoutMs, authHosts, {}, credentials,
                                           nonSecretCredentials);
        } else if (rt->hasExport(taskType)) {
          tb.ok = rt->callExportWithSecret(taskType, {arg, prov->lifecycleJson()},
                                           authValue, tb.out, tb.errCode, tb.errMsg,
                                           timeoutMs, authHosts, {}, credentials,
                                           nonSecretCredentials);
        } else {
          tb.errCode = "plugin_task_unavailable";
          tb.errMsg = "plugin does not export onPluginTask or checkin/balance";
        }
        rt->clearSecretTokens();
        std::lock_guard<std::mutex> lock(box->mtx);
        box->value = std::move(tb);
      },
      timeoutMs + 1000);
  TaskBox taskResult;
  {
    std::lock_guard<std::mutex> boxLock(box->mtx);
    taskResult = box->value;
  }
  bool ok = taskResult.ok;
  Json::Value out = taskResult.out;
  std::string errCode = taskResult.errCode;
  std::string errMsg = taskResult.errMsg;
  if (!ran) {
    outcome.error = "plugin_timeout";
    outcome.retryable = true;
    return outcome;
  }
  if (!ok) {
    outcome.error = errCode + ": " + errMsg;
    outcome.retryable = (errCode == "plugin_timeout" || errCode == "plugin_error");
    return outcome;
  }
  if (out.isObject()) {
    outcome.ok = out.isMember("ok") && out["ok"].isBool() ? out["ok"].asBool() : true;
    outcome.retryable = out.isMember("retryable") && out["retryable"].isBool()
                            ? out["retryable"].asBool()
                            : false;
    outcome.httpStatus = out.isMember("httpStatus") && out["httpStatus"].isNumeric()
                             ? out["httpStatus"].asInt()
                             : 0;
    outcome.result = out.isMember("result") ? out["result"] : out;
    if (out.isMember("error")) {
      outcome.error = out["error"].isString() ? out["error"].asString() : dumpJson(out["error"]);
    }
  } else {
    outcome.ok = true;
  }
  return outcome;
}

std::string PluginManager::taskPluginId(const std::string& taskType) const {
  const auto ids = taskForms()[taskType].getMemberNames();
  return ids.size() == 1 ? ids.front() : std::string();
}

Json::Value PluginManager::taskForms() const {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  Json::Value forms(Json::objectValue);
  for (const auto& p : impl_->jsProviders) {
    auto rt = p->jsRuntime();
    if (!p->loaded.load() || p->stopping.load() || !rt) continue;
    for (const char* type : {"checkin", "balance"}) {
      if (!rt->hasExport("onPluginTask") && !rt->hasExport(type)) continue;
      Json::Value entry(Json::objectValue);
      entry["name"] = p->descInfo.displayName;
      const auto& taskForms = p->lifecycle["task_forms"];
      if (!taskForms.isObject() || !taskForms[type].isArray() || taskForms[type].size() > 32) continue;
      const auto& fields = taskForms[type];
      std::set<std::string> names;
      bool valid = true;
      for (const auto& field : fields) {
        const auto name = field.isObject() ? jsonString(field, "name") : "";
        const auto fieldType = field.isObject() && field.isMember("type") && field["type"].isString()
                                   ? field["type"].asString()
                                   : "string";
        if (name.empty() || name.size() > 64 || name == "__proto__" ||
            name == "constructor" || name == "prototype" ||
            name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos ||
            !names.insert(name).second || jsonString(field, "label").empty() ||
            (fieldType != "string" && fieldType != "enum") ||
            (field.isMember("placeholder") && !field["placeholder"].isString()) ||
            (field.isMember("required") && !field["required"].isBool()) ||
            (fieldType == "enum" &&
             (!field.isMember("options") || !field["options"].isArray() ||
              field["options"].empty() || field["options"].size() > 128))) {
          valid = false;
          break;
        }
        if (fieldType == "enum") {
          std::set<std::string> options;
          for (const auto& option : field["options"]) {
            std::string value;
            if (option.isString()) value = option.asString();
            else if (option.isObject() && option["value"].isString())
              value = option["value"].asString();
            if (value.empty() || value.size() > 128 || !options.insert(value).second) {
              valid = false;
              break;
            }
          }
          if (!valid) break;
        }
      }
      if (!valid) continue;
      entry["fields"] = fields;
      forms[type][p->descInfo.id] = entry;
    }
  }
  return forms;
}

bool PluginManager::hasTaskHandler(const std::string& taskType) const {
  return !taskForms()[taskType].empty();
}

void PluginManager::runDueTimers() {
  std::shared_lock<std::shared_mutex> lock(impl_->mutex);
  if (impl_->stopping.load()) return;
  int64_t now = monotonicMs();
  for (auto& p : impl_->jsProviders) {
    if (!p->loaded.load() || !p->jsRuntime()) continue;
    // Wakeup retry: a completion whose wakeup post failed (worker queue full
    // or momentarily stopping) left pendingResumes stranded; the timer sweep
    // re-schedules the pump once the worker can accept work again.
    if (auto rt = p->jsRuntime()) rt->retryWakeupIfPending();
    std::shared_ptr<JsExtensionProvider> prov = p;
    auto dueBox =
        std::make_shared<ValueBox<std::vector<PluginJsRuntime::DueTimer>>>();
    prov->worker->run([prov, now, dueBox]() {
      auto rt = prov->jsRuntime();
      if (!rt) return;
      auto timers = rt->takeDueTimers(now);
      std::lock_guard<std::mutex> lock(dueBox->mtx);
      dueBox->value = std::move(timers);
    }, 50);
    std::vector<PluginJsRuntime::DueTimer> due;
    {
      std::lock_guard<std::mutex> boxLock(dueBox->mtx);
      due = dueBox->value;
    }
    int timerTimeout = impl_->cfg.plugins.js_timeout_ms + 500;
    for (const auto& t : due) {
      auto errBox = std::make_shared<ValueBox<std::string>>();
      prov->worker->run([prov, t, errBox]() {
        auto rt = prov->jsRuntime();
        if (!rt) return;
        std::string err;
        rt->invokeTimer(t.id, err);
        std::lock_guard<std::mutex> lock(errBox->mtx);
        errBox->value = err;
      }, timerTimeout);
      std::string err;
      {
        std::lock_guard<std::mutex> boxLock(errBox->mtx);
        err = errBox->value;
      }
      if (err == "timer_overlap" && impl_->log) {
        impl_->log("plugin timer_overlap skipped: plugin=" + prov->descInfo.id);
      }
    }
  }
}

} // namespace mr
