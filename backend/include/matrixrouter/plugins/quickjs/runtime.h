#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <json/json.h>

#include "matrixrouter/plugins/extension.h"
#include "matrixrouter/plugins/loader.h"

namespace mr {

class PluginKvStore;
class PluginSecretStore;

// Pending async fetch handle shared between the JS runtime and the host fetch
// executor. `resumeFetch` must run on the plugin's JS worker thread.
struct JsFetchHandle {
  virtual ~JsFetchHandle() = default;
  virtual void resume(const Json::Value& result) = 0;
  virtual bool cancelled() const = 0;
  virtual void cancel() = 0;
};

// Host services injected into a QuickJS plugin instance. All JS-facing
// callbacks are invoked on the plugin's dedicated JS worker thread.
struct QuickJsHostServices {
  std::string pluginId;
  ExtensionCapabilitySet granted;
  Json::Value config = Json::Value(Json::objectValue);
  Json::Value configSchema = Json::Value(Json::objectValue);
  Json::Value netAllowlist = Json::Value(Json::arrayValue);
  bool allowPrivate = false;
  // Administrator allow[].secrets: secret(name) may only name entries from
  // this list. Empty means NO secret may be resolved (default deny).
  std::vector<std::string> allowedSecrets;
  struct SecretBinding {
    std::vector<std::string> hosts;   // empty = plugin net_allowlist
    std::vector<std::string> schemes; // empty = http + https
  };
  std::map<std::string, SecretBinding> secretBindings;
  std::string failPolicy;
  int priority = 100;
  std::string displayName;
  std::string packageDigest;

  size_t memoryLimitBytes = 64 * 1024 * 1024;
  size_t maxStackBytes = 1024 * 1024;
  int jsTimeoutMs = 500;
  int loadTimeoutMs = 5000;
  int defaultFetchTimeoutMs = 10000;
  int maxSockets = 8;
  int routeRateLimitPerMinute = 60;
  size_t routeMaxBodyBytes = 1024 * 1024;

  std::function<void(int level, const std::string& msg)> log;
  // Weak references to host stores owned by PluginManager: a runtime whose
  // worker thread was detached (stuck job) can outlive the manager, so these
  // must never dangle. Consumers lock and fail closed when expired.
  std::weak_ptr<PluginKvStore> kv;
  std::weak_ptr<PluginSecretStore> secrets;
  // Starts an asynchronous outbound HTTP fetch. The host performs the network
  // call (on a helper thread) and then calls handle->resume(result) on the JS
  // worker thread. result = {status, headers, body_base64} | {error}.
  // Returns false when the request was rejected before dispatch (error
  // written to errorMessage).
  std::function<void(const std::string& method, const std::string& url,
                     const std::map<std::string, std::string>& headers,
                     const std::string& body, int timeoutMs,
                     std::shared_ptr<JsFetchHandle> handle)>
      fetchHttp;
  // Requests a one-shot timer wakeup from the host (scheduler polls takeDueTimers).
  std::function<void()> notifyTimer;
  // host.* calls; magic: 0 usageSummary, 1 getUser, 2 listProviderAccounts,
  // 3 getProviderAccount, 4 reportCheckin, 5 reportBalance.
  std::function<Json::Value(int magic, const Json::Value& args)> hostCall;
  // timeoutMs is zero when the JS caller omitted options.timeoutMs. The host clamps
  // non-zero values to its configured ceiling before invoking the target plugin.
  std::function<Json::Value(const std::string& pluginId, const std::string& method,
                            const Json::Value& args, int timeoutMs, std::string& errorCode,
                            std::string& errorMessage)> pluginCall;
};

// Single QuickJS plugin instance. JSRuntime is single-threaded: every method
// must be called from the PluginJsWorker thread that owns it.
class PluginJsRuntime : public std::enable_shared_from_this<PluginJsRuntime> {
 public:
  PluginJsRuntime(QuickJsHostServices services, const PluginPackage& pkg);
  ~PluginJsRuntime();

  PluginJsRuntime(const PluginJsRuntime&) = delete;
  PluginJsRuntime& operator=(const PluginJsRuntime&) = delete;

  // Executes the entry module and snapshots lifecycle registrations. Returns
  // false with errorCode/errorMessage on failure.
  bool load(std::string& errorCode, std::string& errorMessage);

  const ExtensionDescriptor& descriptor() const { return descriptor_; }

  bool hasHook(ExtensionPhase phase) const;
  bool hasExport(const std::string& name) const;

  // Invokes a phase hook. `payload` becomes the JS hook argument (plus ctx).
  // `dsState` (optional) carries the request-private KV state used by requestKv.
  ExtensionInvokeResult invokePhase(ExtensionPhase phase, const Json::Value& payload,
                                    const ExtensionHostContext& hostCtx,
                                    PluginRequestState* dsState = nullptr,
                                    const PluginRequestMeta* dsMeta = nullptr);

  // Sets the ctx snapshot exposed through ctx() during the next call (used by
  // plugin tasks and route handlers).
  void setTaskContext(const Json::Value& ctxJson);
  void resetTaskContext();
  // Drops all opaque secret handles issued by this runtime (end of task /
  // unload).
  void clearSecretTokens();
  // Replaces the plugin config seen by config().
  void updateConfig(const Json::Value& config);

  // Calls a module export (named export or `default` object member). Resolved
  // JS values are converted to JSON.
  bool callExport(const std::string& name, const std::vector<Json::Value>& args,
                  Json::Value& outJson, std::string& errorCode, std::string& errorMessage,
                  int timeoutMs);
  // Like callExport, but if `authSecret` is non-empty the first object argument
  // gets `auth_value` set to an opaque, host-registered secret handle (bound to
  // this runtime and cleared by clearSecretTokens()/shutdown). JS cannot read
  // or forge it; only fetch() resolves it.
  // `authSecretHosts` binds the auth handle to those hosts (empty = plugin
  // net_allowlist); `authSecretSchemes` similarly (empty = https, or any
  // scheme with allow_private).
  bool callExportWithSecret(const std::string& name, const std::vector<Json::Value>& args,
                            const std::string& authSecret, Json::Value& outJson,
                            std::string& errorCode, std::string& errorMessage, int timeoutMs,
                            std::vector<std::string> authSecretHosts = {},
                            std::vector<std::string> authSecretSchemes = {},
                            const Json::Value& credentials = Json::nullValue,
                            const Json::Value& nonSecretCredentials = Json::nullValue);

  // Invokes a lifecycle-registered route handler by index.
  bool invokeRoute(int handlerIndex, const Json::Value& requestArg, Json::Value& outJson,
                   std::string& errorCode, std::string& errorMessage);

  // Invokes a provider definition member: def index + member name (e.g.
  // "transform" / "checkin" / "balance" / "buildRequest" / "parseChunk").
  bool invokeProviderDef(int defIndex, const std::string& member,
                         const std::vector<Json::Value>& args, Json::Value& outJson,
                         std::string& errorCode, std::string& errorMessage, int timeoutMs);

  // Runs a registered timer callback by id. Returns false when it overlapped a
  // previous still-running invocation (timer_overlap).
  bool invokeTimer(uint64_t timerId, std::string& errorMessage);
  struct DueTimer {
    uint64_t id = 0;
    int64_t intervalMs = 0;
  };
  std::vector<DueTimer> takeDueTimers(int64_t nowMs);

  Json::Value lifecycleJson() const;
  void setWorkerWakeup(std::function<void()> wakeup);
  // Worker-thread entry point: resolves completed fetches that belong to no
  // in-flight call (fire-and-forget continuations) under a js_timeout deadline.
  // Fetches belonging to the currently awaited call are left alone: they are
  // resumed by settleCallResult with the call's own request context restored.
  void pumpPendingResumes();
  // Heartbeat: non-zero monotonically increasing value each time JS code is
  // observed to make progress (script entry / pending-job yield). The worker
  // uses it to tell a busy script from an idle one waiting on a pending job.
  uint64_t progressHeartbeat() const;
  // True while a call is blocked awaiting an external event (pending fetch).
  bool awaitingExternal() const;
  // Frees the JS runtime. Safe to call from the worker thread; when called
  // from another thread it only requests shutdown (the worker thread frees
  // JS). Once shutdown() has been requested (from any thread) the runtime is
  // terminal: load() is refused and the worker loop frees JS on its way out.
  // Any thread may call shutdown(): the implementation retains the runtime
  // in a process-level zombie registry until the owning worker thread runs
  // its final release; nothing is freed from a non-owner thread.
  void shutdown();
  // True only on the pinned JS owner thread (never true for arbitrary threads
  // before load() pins an owner).
  bool onJsThread() const;
  // True once the owning thread has freed JS (shutdown ran on its owner).
  bool finalized() const;
  // True when the current thread is this runtime's pinned JS owner thread.
  // The zombie reaper only finalizes runtimes owned by the exiting worker.
  bool ownedByCurrentThread() const;
  // True when this zombie was retained before the current worker-exit pass
  // (i.e. its owner loop has already exited on this thread). Set when a
  // worker-exit hook sees an already-retained runtime at the start of its exit.
  bool reapableOnCurrentThread() const;
  void markReapable();
  // Retains this runtime in the process-level zombie registry until a worker
  // thread (or process exit) frees it. Used when shutdown could not run on
  // the owner in time; avoids freeing QuickJS from a non-owner thread.
  void retainZombie();
  // Called when a wakeup post failed (worker queue full/stopping): clears the
  // coalescing flag so the next completion/call end retries the pump.
  void wakeupFailed();
  // Host retry hook for the wakeup-failed case: polled by the timer sweep. If
  // a wakeup failed and work is still pending, re-arms the coalescing flag and
  // re-schedules the pump (bounded backoff, never stranded until reload).
  void retryWakeupIfPending();
  // True while a wakeup retry is armed (for tests/metrics).
  bool wakeupRetryPending() const;

  uint64_t calls() const { return calls_.load(); }
  uint64_t errors() const { return errors_.load(); }
  std::string lastError() const {
    std::lock_guard<std::mutex> lock(errorMutex_);
    return lastError_;
  }
  void setLastError(const std::string& msg) {
    std::lock_guard<std::mutex> lock(errorMutex_);
    lastError_ = msg;
  }

  // Implementation detail shared with the translation unit's anonymous helpers.
  struct Impl;

 private:
  void initJs();
  std::shared_ptr<Impl> impl_;
  ExtensionDescriptor descriptor_;
  std::atomic<uint64_t> calls_{0};
  std::atomic<uint64_t> errors_{0};
  mutable std::mutex errorMutex_;
  std::string lastError_;
  friend struct PluginJsRuntimeImplAccess;
};

// Test/diagnostic introspection of the process-level orphan registry.
// `quickjsOrphanRegistryFull()` is true when new loads/reloads must fail
// closed because a detached runtime could no longer be retained safely.
size_t quickjsOrphanCount();
bool quickjsOrphanRegistryFull();
void quickjsResetOrphanRegistryForTest();

// ---------------------------------------------------------------------------
// Dedicated single-thread executor for one QuickJS runtime.
// ---------------------------------------------------------------------------
class PluginJsWorker {
 public:
  PluginJsWorker();
  ~PluginJsWorker();

  PluginJsWorker(const PluginJsWorker&) = delete;
  PluginJsWorker& operator=(const PluginJsWorker&) = delete;

  // start() takes the plugin id and an optional worker-exit hook invoked on
  // the worker thread just before it exits (after stop() was requested and
  // the in-flight job finished). The hook must not throw. start()/stop() are
  // serialized by an internal control mutex; start() after stop() is refused.
  void start(const std::string& pluginId,
             std::function<void()> onWorkerExit = nullptr);
  void stop();

  // Runs fn on the worker thread and waits up to timeoutMs. Returns false on
  // timeout (the caller treats it as a plugin_timeout failure).
  // Result of a run() attempt. `queued` means the job was discarded before it
  // started (queue full, stop, or an earlier job still running): the caller
  // must treat this as "busy/not started", not as the plugin's own failure.
  struct RunOutcome {
    bool completed = false; // fn finished (it may still have failed internally)
    bool queued = false;    // never started (queue full / worker stopping)
    bool timedOut = false;  // started but exceeded the wait deadline
    bool threw = false;     // fn threw a C++ exception (result box unwritten)
  };
  bool run(const std::function<void()>& fn, int timeoutMs,
           std::function<bool()> yieldable = nullptr,
           std::function<uint64_t()> progress = nullptr);
  RunOutcome runOutcome(const std::function<void()>& fn, int timeoutMs,
                        std::function<bool()> yieldable = nullptr,
                        std::function<uint64_t()> progress = nullptr);

  // Posts an asynchronous job (does not wait). Used for timer callbacks.
  // Returns false when the job was NOT enqueued (stopped or queue full) so
  // coalescing callers can clear their pending flag and retry.
  bool post(std::function<void()> fn);
  // True when `thread` is this worker's thread (false when not started).
  bool isThread(std::thread::id thread) const;

  bool isCurrentThread() const;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

} // namespace mr
