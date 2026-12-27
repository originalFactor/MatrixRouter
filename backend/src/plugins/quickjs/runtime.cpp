// QuickJS plugin runtime: one JSRuntime + JSContext per plugin, a
// "matrixrouter" native module, JSON/JS conversion, interrupt/memory limits.
// Every JS API runs on the plugin's dedicated PluginJsWorker thread.
//
// Async fetch design: fetch() validates capability + allowlist synchronously,
// returns a pending Promise, and hands the blocking HTTP request to the host's
// fetchHttp callback. The host invokes `resumeFetch` (on the JS worker thread)
// after the network call completes; `resumeFetch` resolves/rejects the promise
// and drains pending jobs. Timer callbacks run through `invokeTimer` on the
// same thread. This keeps the worker responsive while network I/O is pending.

#include "matrixrouter/plugins/quickjs/runtime.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <shared_mutex>
#include <set>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <array>
#include <vector>
#include <cctype>
#include <ctime>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <limits>
#include <stdexcept>

#include <quickjs.h>
#include <openssl/core_names.h>
#include <openssl/decoder.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <zlib.h>
#include <boost/asio.hpp>
#include "matrixrouter/plugins/redact.h"

#include "matrixrouter/core/util.h"
#include "matrixrouter/plugins/plugin_store.h"
#include "matrixrouter/transport/upstream.h"

namespace mr {
namespace {

template <typename T, void (*FreeFn)(T*)>
struct OpenSslDeleter {
  void operator()(T* p) const noexcept { FreeFn(p); }
};

// BIO_free returns int; normalize it to the void deleter signature.
template <typename T>
void bioFreeVoid(T* p) {
  BIO_free(p);
}

using PkeyPtr = std::unique_ptr<EVP_PKEY, OpenSslDeleter<EVP_PKEY, EVP_PKEY_free>>;
using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, OpenSslDeleter<EVP_PKEY_CTX, EVP_PKEY_CTX_free>>;
using CipherCtxPtr =
    std::unique_ptr<EVP_CIPHER_CTX, OpenSslDeleter<EVP_CIPHER_CTX, EVP_CIPHER_CTX_free>>;
using MdCtxPtr = std::unique_ptr<EVP_MD_CTX, OpenSslDeleter<EVP_MD_CTX, EVP_MD_CTX_free>>;
using BioPtr = std::unique_ptr<BIO, OpenSslDeleter<BIO, bioFreeVoid<BIO>>>;
using DecoderCtxPtr =
    std::unique_ptr<OSSL_DECODER_CTX, OpenSslDeleter<OSSL_DECODER_CTX, OSSL_DECODER_CTX_free>>;
using BnPtr = std::unique_ptr<BIGNUM, OpenSslDeleter<BIGNUM, BN_free>>;
using ParamPtr = std::unique_ptr<OSSL_PARAM, OpenSslDeleter<OSSL_PARAM, OSSL_PARAM_free>>;
using ParamBldPtr =
    std::unique_ptr<OSSL_PARAM_BLD, OpenSslDeleter<OSSL_PARAM_BLD, OSSL_PARAM_BLD_free>>;

std::string toUpperLocal(std::string s) {
  for (char& c : s) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  }
  return s;
}

int64_t monotonicMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

class CryptoThreadPool {
 public:
  static CryptoThreadPool& instance() {
    static auto* pool = new CryptoThreadPool();
    return *pool;
  }

  bool submit(std::function<void()> job) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (jobs_.size() >= 64) return false;
    jobs_.push_back(std::move(job));
    condition_.notify_one();
    return true;
  }

 private:
  CryptoThreadPool() {
    for (int i = 0; i < 2; ++i) {
      std::thread([this]() {
        for (;;) {
          std::function<void()> job;
          {
            std::unique_lock<std::mutex> lock(mutex_);
            condition_.wait(lock, [&]() { return !jobs_.empty(); });
            job = std::move(jobs_.front());
            jobs_.pop_front();
          }
          try {
            job();
          } catch (...) {
          }
        }
      }).detach();
    }
  }

  std::mutex mutex_;
  std::condition_variable condition_;
  std::deque<std::function<void()>> jobs_;
};

// Consumes and frees a pending JS exception (no-op when none is pending).
// Every error exit that is not propagating JS_EXCEPTION to a caller that
// explicitly retrieves it must use this so the next operation starts clean.
void clearPendingException(JSContext* ctx) {
  if (!ctx) return;
  if (!JS_HasException(ctx)) return;
  JSValue exc = JS_GetException(ctx);
  JS_FreeValue(ctx, exc);
}

std::string jsToStd(JSContext* ctx, JSValueConst v) {
  if (JS_IsUndefined(v) || JS_IsNull(v)) return std::string();
  const char* s = JS_ToCString(ctx, v);
  if (!s) {
    clearPendingException(ctx);
    return std::string();
  }
  std::string out(s);
  JS_FreeCString(ctx, s);
  return out;
}

std::string errorToString(JSContext* ctx, JSValueConst exc) {
  if (JS_IsUndefined(exc) || JS_IsNull(exc)) return "unknown error";
  if (!JS_IsObject(exc)) {
    const char* s = JS_ToCString(ctx, exc);
    std::string out = s ? s : "script error";
    if (s) JS_FreeCString(ctx, s);
    return out;
  }
  JSValue nameV = JS_GetPropertyStr(ctx, exc, "name");
  JSValue msgV = JS_GetPropertyStr(ctx, exc, "message");
  JSValue codeV = JS_GetPropertyStr(ctx, exc, "code");
  std::string name = jsToStd(ctx, nameV);
  std::string msg = jsToStd(ctx, msgV);
  std::string code = jsToStd(ctx, codeV);
  JS_FreeValue(ctx, nameV);
  JS_FreeValue(ctx, msgV);
  JS_FreeValue(ctx, codeV);
  std::string out;
  if (!name.empty()) out += name;
  if (!code.empty()) out += "[" + code + "]";
  if (!msg.empty()) {
    if (!out.empty()) out += ": ";
    out += msg;
  }
  if (out.empty()) out = "script error";
  return out;
}

double jsNumber(JSContext* ctx, JSValueConst v, double def = 0.0) {
  if (!JS_IsNumber(v)) return def;
  double d = def;
  if (JS_ToFloat64(ctx, &d, v) != 0) return def;
  return d;
}

int64_t jsInt(JSContext* ctx, JSValueConst v, int64_t def = 0) {
  if (!JS_IsNumber(v)) return def;
  int64_t i = def;
  if (JS_ToInt64(ctx, &i, v) != 0) return def;
  return i;
}

bool jsBool(JSContext* ctx, JSValueConst v) { return JS_ToBool(ctx, v) > 0; }

JSValue jsonToJs(JSContext* ctx, const Json::Value& v, int depth = 0) {
  if (depth > 64) return JS_UNDEFINED;
  switch (v.type()) {
    case Json::nullValue:
      return JS_NULL;
    case Json::booleanValue:
      return JS_NewBool(ctx, v.asBool());
    case Json::intValue:
      return JS_NewInt64(ctx, static_cast<int64_t>(v.asInt()));
    case Json::uintValue:
      return JS_NewInt64(ctx, static_cast<int64_t>(v.asUInt()));
    case Json::realValue:
      return JS_NewFloat64(ctx, v.asDouble());
    case Json::stringValue: {
      const std::string& s = v.asString();
      return JS_NewStringLen(ctx, s.data(), s.size());
    }
    case Json::arrayValue: {
      JSValue arr = JS_NewArray(ctx);
      for (Json::ArrayIndex i = 0; i < v.size(); ++i) {
        JS_SetPropertyUint32(ctx, arr, i, jsonToJs(ctx, v[i], depth + 1));
      }
      return arr;
    }
    case Json::objectValue: {
      JSValue obj = JS_NewObject(ctx);
      for (const auto& name : v.getMemberNames()) {
        JS_SetPropertyStr(ctx, obj, name.c_str(), jsonToJs(ctx, v[name], depth + 1));
      }
      return obj;
    }
  }
  return JS_UNDEFINED;
}

// Copies string / ArrayBuffer / TypedArray bytes out of a JS value.
bool bytesOfJsValue(JSContext* ctx, JSValueConst v, std::string& out) {
  if (JS_IsString(v)) {
    out = jsToStd(ctx, v);
    return true;
  }
  if (JS_IsArrayBuffer(v)) {
    size_t len = 0;
    uint8_t* data = JS_GetArrayBuffer(ctx, &len, v);
    out.assign(data ? reinterpret_cast<char*>(data) : "", data ? len : 0);
    return true;
  }
  if (JS_IsObject(v)) {
    JSValue ab = JS_GetTypedArrayBuffer(ctx, v, nullptr, nullptr, nullptr);
    if (!JS_IsException(ab)) {
      size_t len = 0;
      uint8_t* data = JS_GetArrayBuffer(ctx, &len, ab);
      out.assign(data ? reinterpret_cast<char*>(data) : "", data ? len : 0);
      JS_FreeValue(ctx, ab);
      return true;
    }
    JSValue exc = JS_GetException(ctx);
    JS_FreeValue(ctx, exc);
  }
  return false;
}

// Returns true when the value is a typed array (not a plain ArrayBuffer).
bool isTypedArray(JSContext* ctx, JSValueConst v) {
  if (!JS_IsObject(v) || JS_IsArrayBuffer(v)) return false;
  JSValue ab = JS_GetTypedArrayBuffer(ctx, v, nullptr, nullptr, nullptr);
  if (JS_IsException(ab)) {
    JSValue exc = JS_GetException(ctx);
    JS_FreeValue(ctx, exc);
    return false;
  }
  JS_FreeValue(ctx, ab);
  return true;
}

Json::Value jsToJson(JSContext* ctx, JSValueConst v, int depth = 0) {
  if (depth > 64) return Json::Value(Json::nullValue);
  if (JS_IsUndefined(v) || JS_IsNull(v)) return Json::Value(Json::nullValue);
  if (JS_IsBool(v)) return Json::Value(jsBool(ctx, v));
  if (JS_IsNumber(v)) {
    double d = 0;
    if (JS_ToFloat64(ctx, &d, v) != 0) return Json::Value(Json::nullValue);
    if (std::isfinite(d) && d == static_cast<double>(static_cast<int64_t>(d))) {
      return Json::Value(static_cast<int64_t>(d));
    }
    return Json::Value(d);
  }
  if (JS_IsString(v)) return Json::Value(jsToStd(ctx, v));
  if (JS_IsArray(v)) {
    Json::Value arr(Json::arrayValue);
    int64_t len = 0;
    if (JS_GetLength(ctx, v, &len) == 0 && len > 0 && len < 1000000) {
      for (int64_t i = 0; i < len; ++i) {
        JSValue item = JS_GetPropertyUint32(ctx, v, static_cast<uint32_t>(i));
        arr.append(jsToJson(ctx, item, depth + 1));
        JS_FreeValue(ctx, item);
      }
    }
    return arr;
  }
  if (isTypedArray(ctx, v) || JS_IsArrayBuffer(v)) {
    std::string raw;
    bytesOfJsValue(ctx, v, raw);
    Json::Value o(Json::objectValue);
    o["__bytes_b64"] = base64Encode(raw);
    return o;
  }
  if (JS_IsObject(v)) {
    Json::Value obj(Json::objectValue);
    JSPropertyEnum* tab = nullptr;
    uint32_t len = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &len, v, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
      for (uint32_t i = 0; i < len && i < 4096; ++i) {
        const char* key = JS_AtomToCString(ctx, tab[i].atom);
        if (!key) continue;
        JSValue val = JS_GetProperty(ctx, v, tab[i].atom);
        if (!JS_IsException(val)) obj[key] = jsToJson(ctx, val, depth + 1);
        else clearPendingException(ctx);
        JS_FreeValue(ctx, val);
        JS_FreeCString(ctx, key);
      }
      JS_FreePropertyEnum(ctx, tab, len);
    } else {
      clearPendingException(ctx);
    }
    return obj;
  }
  return Json::Value(Json::nullValue);
}

JSValue throwCodedError(JSContext* ctx, const std::string& code, const std::string& message) {
  JSValue err = JS_NewError(ctx);
  JS_SetPropertyStr(ctx, err, "message", JS_NewString(ctx, message.c_str()));
  JS_SetPropertyStr(ctx, err, "code", JS_NewString(ctx, code.c_str()));
  return JS_Throw(ctx, err);
}

JSValue makeResolvedPromise(JSContext* ctx, JSValueConst value) {
  JSValue resolving[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  if (JS_IsException(promise)) return promise;
  JSValue r = JS_Call(ctx, resolving[0], JS_UNDEFINED, 1, &value);
  JS_FreeValue(ctx, r);
  JS_FreeValue(ctx, resolving[0]);
  JS_FreeValue(ctx, resolving[1]);
  JSContext* pctx = nullptr;
  for (int i = 0; i < 64; ++i) {
    if (JS_PromiseState(ctx, promise) != JS_PROMISE_PENDING) break;
    if (JS_ExecutePendingJob(JS_GetRuntime(ctx), &pctx) <= 0) break;
  }
  return promise;
}

} // namespace

// ---------------------------------------------------------------------------
// Runtime state.
// ---------------------------------------------------------------------------
struct JsTimerState {
  uint64_t id = 0;
  int64_t dueMs = 0;
  int64_t intervalMs = 0;
  bool oneShot = false;
  bool cancelled = false;
  bool running = false;
  std::string cronExpr; // 5-field cron for cron() timers
  JSValue callback = JS_UNDEFINED;
};

// ---- 5-field cron (min hour dom month dow), UTC -------------------------
struct CronSpec {
  std::array<bool, 60> mins{};
  std::array<bool, 24> hours{};
  std::array<bool, 32> dom{};
  std::array<bool, 13> month{};
  std::array<bool, 7> dow{};
  bool domRestricted = false;
  bool dowRestricted = false;
};

bool parseCronField(const std::string& field, int lo, int hi, std::vector<int>& out) {
  if (field.empty()) return false;
  for (const auto& part : [&]() {
         std::vector<std::string> v;
         size_t pos = 0;
         while (pos <= field.size()) {
           size_t comma = field.find(',', pos);
           if (comma == std::string::npos) comma = field.size();
           v.push_back(field.substr(pos, comma - pos));
           pos = comma + 1;
         }
         return v;
       }()) {
    int step = 1;
    std::string base = part;
    size_t slash = part.find('/');
    if (slash != std::string::npos) {
      base = part.substr(0, slash);
      std::string stepStr = part.substr(slash + 1);
      if (stepStr.empty() || stepStr.size() > 6) return false;
      int sv = 0;
      for (char c : stepStr) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        sv = sv * 10 + (c - '0');
        if (sv > 1000000) return false;
      }
      step = sv;
      if (step <= 0) return false;
    }
    int a = lo, b = hi;
    auto parseCronInt = [](const std::string& str, int& out) -> bool {
      if (str.empty() || str.size() > 6) return false;
      int v = 0;
      for (char c : str) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        v = v * 10 + (c - '0');
      }
      out = v;
      return true;
    };
    if (base != "*") {
      size_t dash = base.find('-');
      if (dash == std::string::npos) {
        if (!parseCronInt(base, a)) return false;
        b = a;
      } else {
        if (!parseCronInt(base.substr(0, dash), a)) return false;
        if (!parseCronInt(base.substr(dash + 1), b)) return false;
        if (base.find('-', dash + 1) != std::string::npos) return false;
      }
    }
    if (a < lo || b > hi || a > b) return false;
    for (int v = a; v <= b; v += step) out.push_back(v);
  }
  return !out.empty();
}

bool parseCron(const std::string& expr, CronSpec& spec) {
  std::vector<std::string> fields;
  size_t pos = 0;
  while (pos < expr.size()) {
    while (pos < expr.size() && std::isspace(static_cast<unsigned char>(expr[pos]))) ++pos;
    if (pos >= expr.size()) break;
    size_t end = pos;
    while (end < expr.size() && !std::isspace(static_cast<unsigned char>(expr[end]))) ++end;
    fields.push_back(expr.substr(pos, end - pos));
    pos = end;
  }
  if (fields.size() != 5) return false;
  std::vector<int> vals;
  if (!parseCronField(fields[0], 0, 59, vals)) return false;
  for (int v : vals) spec.mins[v] = true;
  vals.clear();
  if (!parseCronField(fields[1], 0, 23, vals)) return false;
  for (int v : vals) spec.hours[v] = true;
  vals.clear();
  // A field is unrestricted when it is "*" or matches every value in its
  // range (e.g. "*/1"). "*/n" with n>1 genuinely restricts the dom/dow OR
  // rule (so `0 0 */2 * 1` means every 2nd day OR Monday); `0 0 */1 * 1` is
  // dom-unrestricted, i.e. every Monday.
  spec.domRestricted = fields[2] != "*" && fields[2] != "*/1";
  if (!parseCronField(fields[2], 1, 31, vals)) return false;
  for (int v : vals) spec.dom[v] = true;
  vals.clear();
  if (!parseCronField(fields[3], 1, 12, vals)) return false;
  for (int v : vals) spec.month[v] = true;
  vals.clear();
  spec.dowRestricted = fields[4] != "*" && fields[4] != "*/1";
  if (!parseCronField(fields[4], 0, 7, vals)) return false;
  for (int v : vals) spec.dow[v % 7] = true; // 7 == Sunday
  return true;
}

// Next matching UTC minute strictly after `nowMs` (epoch ms).
int64_t nextCronMs(const CronSpec& spec, int64_t nowMs) {
  // Convert to UTC tm via time_t.
  int64_t minute = nowMs / 60000;
  // Start from the next minute boundary (cron fires at minute start).
  minute = (nowMs % 60000 == 0) ? minute + 1 : minute + 1;
  // Search up to 8 years ahead (covers leap-day schedules).
  for (int64_t iter = 0; iter < 8LL * 366 * 24 * 60; ++iter, ++minute) {
    std::time_t secs = static_cast<std::time_t>(minute * 60);
    std::tm tmv{};
#ifdef _WIN32
    gmtime_s(&tmv, &secs);
#else
    gmtime_r(&secs, &tmv);
#endif
    int mo = tmv.tm_mon + 1;
    if (!spec.month[mo]) continue;
    if (!spec.hours[tmv.tm_hour]) continue;
    if (!spec.mins[tmv.tm_min]) continue;
    bool domOk = spec.dom[tmv.tm_mday];
    bool dowOk = spec.dow[tmv.tm_wday];
    bool dayMatch;
    if (spec.domRestricted && spec.dowRestricted) dayMatch = domOk || dowOk;
    else if (spec.domRestricted) dayMatch = domOk;
    else if (spec.dowRestricted) dayMatch = dowOk;
    else dayMatch = true;
    if (!dayMatch) continue;
    return minute * 60000;
  }
  return 0;
}

struct JsFetchState : public JsFetchHandle {
  uint64_t id = 0;
  JSValue resolve = JS_UNDEFINED;
  JSValue reject = JS_UNDEFINED;
  std::atomic<bool> done{false};
  std::atomic<bool> isCancelled{false};
  // The promise object JS holds for this fetch (duplicated) and the id of the
  // call that created it (used to resume only the owning call's fetches).
  JSValue promiseObj = JS_UNDEFINED;
  uint64_t ownerCall = 0;
  std::function<void(const Json::Value&)> resumeFn; // set by runtime; posts to worker
  void resume(const Json::Value& result) override;
  bool cancelled() const override { return isCancelled.load(); }
  void cancel() override { isCancelled.store(true); }
};

struct JsSocketState;
struct JsConnectState {
  JSValue resolve = JS_UNDEFINED;
  JSValue reject = JS_UNDEFINED;
  std::atomic<bool> done{false};
  std::weak_ptr<PluginJsRuntime::Impl> owner;
};
struct JsSocketEvent {
  std::shared_ptr<JsSocketState> socket;
  std::shared_ptr<JsConnectState> connect;
  std::string data;
  std::string error;
  bool eof = false;
};
struct JsSocketState : public std::enable_shared_from_this<JsSocketState> {
  std::weak_ptr<PluginJsRuntime::Impl> owner;
  std::shared_ptr<boost::asio::io_context> io;
  std::shared_ptr<boost::asio::ip::tcp::socket> socket;
  std::atomic<bool> closed{false};
  std::atomic<bool> readerStarted{false};
  std::atomic<bool> closeNotified{false};
  std::atomic<size_t> pendingBytes{0};
  std::atomic<size_t> pendingWriteBytes{0};
  std::mutex writeMutex;
  uint64_t generation = 0;
  size_t bufferedBytes = 0;
  std::mutex pauseMutex;
  std::condition_variable pauseCondition;
  std::deque<std::string> buffered;
  JSValue readResolve = JS_UNDEFINED;
  JSValue readReject = JS_UNDEFINED;
  JSValue onData = JS_UNDEFINED;
  JSValue onError = JS_UNDEFINED;
  JSValue onClose = JS_UNDEFINED;
  void closeNative() {
    const bool wasClosed = closed.exchange(true);
    if (!wasClosed && socket) {
      boost::system::error_code ec;
      socket->cancel(ec);
      socket->close(ec);
    }
    pauseCondition.notify_all();
  }
  ~JsSocketState() { closeNative(); }
};

struct PluginJsRuntime::Impl : public std::enable_shared_from_this<PluginJsRuntime::Impl> {
  QuickJsHostServices services;
  PluginPackage pkg;
  JSRuntime* rt = nullptr;
  JSContext* ctx = nullptr;
  JSModuleDef* entryModule = nullptr;
  JSValue moduleNs = JS_UNDEFINED;
  bool loaded = false;
  // Set once JSRuntime creation succeeded (owner thread). Atomic so the
  // destructor on a non-owner thread never reads the non-atomic rt pointer
  // concurrently with freeJsOnOwnerThread().
  std::atomic<bool> jsCreated{false};
  // Lifecycle state machine: Unpinned -> Pinned (load/pin on worker thread) ->
  // ShuttingDown (shutdown requested from any thread) -> Finalized (JS freed on
  // the owner thread). Illegal transitions are rejected under lifeMutex; the
  // owner id is written together with the Unpinned->Pinned edge so shutdown
  // and load cannot race between pinning and checking state.
  enum class LifeState { Unpinned, Pinned, ShuttingDown, Finalized };
  mutable std::mutex lifeMutex;
  LifeState lifeState = LifeState::Unpinned;
  bool ownerSet = false;
  std::thread::id ownerThread{};
  bool ownerIsCurrentThread() const {
    std::lock_guard<std::mutex> lock(lifeMutex);
    return ownerSet && ownerThread == std::this_thread::get_id();
  }
  // Terminal state: once shutdown() has been requested (from any thread) the
  // runtime never loads again and the owning worker thread frees JS on its
  // way out. Kept as the same field name the code already reads.
  std::atomic<bool> shuttingDown{false};
  // Set once the owning worker thread has freed JS (shutdown() idempotence).
  std::atomic<bool> ownerFinalized{false};
  // True while the owner thread is executing freeJsOnOwnerThread(). Blocks the
  // destructor from resetting Impl mid-free; finalizedFlag is only set AFTER
  // all QuickJS frees are done.
  std::atomic<bool> finalizing{false};
  // True once JS has actually been freed on the owner thread (set last).
  std::atomic<bool> finalizedFlag{false};
  // True once this runtime was handed to the zombie registry.
  std::atomic<bool> zombieRetained{false};
  // True once a later worker-exit on the same thread may finalize it.
  std::atomic<bool> reapableFlag{false};
  // Thread-safe snapshots taken on the worker after load(): caller threads
  // never touch JSContext to discover hooks or exports.
  mutable std::shared_mutex hookMutex;
  std::set<int> hookPhases;
  std::set<std::string> exportNames;
  std::atomic<bool> timedOut{false};
  std::atomic<int64_t> deadlineMs{0};
  // Shared deadline of a fire-and-forget pump batch (0 = no batch active).
  std::atomic<int64_t> pumpDeadlineMs{0};
  // Snapshot refresh bookkeeping (worker thread only).
  std::atomic<bool> mutatedInCall{false};
  std::atomic<bool> policyInCall{false};
  int snapshotFailures = 0;
  int64_t lastSnapshotMs = 0;
  int64_t lastSnapshotFailureLogMs = 0;
  // Circuit half-open bookkeeping: while the failure circuit is open refresh
  // is skipped; after kSnapshotCooldownMs one probe attempt runs (half-open).
  // A successful probe closes the circuit; a failed probe re-opens it.
  int64_t snapshotCircuitOpenedMs = 0;
  static constexpr int kSnapshotMaxConsecutiveFailures = 5;
  static constexpr int64_t kSnapshotCooldownMs = 5000;
  // Set while the snapshot refresh circuit is open or half-open (worker
  // thread). Caller threads read it via hasHook() for the conservative
  // direction (keep policy hooks visible while the snapshot may be stale).
  std::atomic<bool> snapshotDegraded{false};
  bool loading = false;
  bool inTimer = false;
  std::vector<std::unique_ptr<JsTimerState>> timers;
  uint64_t nextTimerId = 1;
  std::unique_ptr<std::vector<JSValue>> routeHandlers;
  std::unique_ptr<std::vector<JSValue>> providerDefs;
  Json::Value lifecycle = Json::Value(Json::objectValue);
  std::function<void()> wakeup;
  std::mutex fetchMutex;
  std::vector<std::shared_ptr<JsFetchState>> fetches;
  uint64_t nextFetchId = 1;
  std::mutex socketMutex;
  std::vector<std::shared_ptr<JsSocketState>> sockets;
  std::vector<std::shared_ptr<JsConnectState>> pendingConnects;
  std::mutex socketEventMutex;
  std::vector<JsSocketEvent> pendingSocketEvents;
  uint64_t socketGeneration = 1;
  PluginRequestState* activeState = nullptr; // borrowed during hook only
  PluginRequestMeta activeMeta;
  bool hasActiveState = false;
  Json::Value explicitCtxHost; // explicit ctx snapshot provided by the caller
  bool hasExplicitHost = false;
  // Opaque secret handles: a JS object created here is registered by its
  // identity (JSObject pointer) in `secretRefs`; JS never sees any token or
  // property, so a forged/cloned/serialized object cannot resolve. Entries are
  // dropped when the token set is cleared (task end / unload).
  struct SecretRef {
    JSValue obj = JS_UNDEFINED;
    std::string plain;
    std::string name; // secret name in the store (reused across secret() calls)
    std::vector<std::string> allowedHosts;   // empty = plugin net_allowlist
    std::vector<std::string> allowedSchemes; // empty = http/https
    // Derived bindings (task auth_value from URL hosts) are exact: a host is
    // bound literally (host or host:port), never interpreted as a pattern
    // ("*", ".com", ".example.com" do NOT widen it) and such pattern-shaped
    // entries fail closed.
    bool exactHosts = false;
  };
  std::vector<SecretRef> secretRefs;
  std::unordered_map<void*, size_t> secretRefIndex;
  std::unordered_map<std::string, size_t> secretNameIndex;
  static constexpr size_t kMaxSecretRefs = 256;
  // Returns an existing handle for the same secret name when one is live
  // (identical binding), otherwise creates a new one. Secret handles are
  // therefore a bounded per-name cache, not a per-call growing table: repeated
  // secret("x") calls share one handle and never exhaust the cap.
  JSValue getOrNewNamedSecretRef(JSContext* ctx, const std::string& name, const std::string& plain,
                                 std::vector<std::string> hosts = {},
                                 std::vector<std::string> schemes = {}) {
    auto nit = secretNameIndex.find(name);
    if (nit != secretNameIndex.end() && nit->second < secretRefs.size()) {
      const auto& existing = secretRefs[nit->second];
      if (existing.allowedHosts == hosts && existing.allowedSchemes == schemes &&
          existing.plain == plain) {
        return JS_DupValue(ctx, existing.obj);
      }
    }
    JSValue obj = newSecretRef(ctx, plain, std::move(hosts), std::move(schemes));
    if (JS_IsException(obj)) return obj;
    if (!secretRefs.empty()) secretRefs.back().name = name;
    secretNameIndex[name] = secretRefs.size() - 1;
    return obj;
  }
  JSValue newSecretRef(JSContext* ctx, std::string plain,
                       std::vector<std::string> hosts = {},
                       std::vector<std::string> schemes = {}, bool exactHosts = false) {
    // Bounded: a script cannot grow the host handle table without limit.
    if (secretRefs.size() >= kMaxSecretRefs) return JS_EXCEPTION;
    JSValue obj = JS_NewObject(ctx);
    if (JS_IsException(obj)) return obj;
    // Freeze so JS cannot attach properties or replace the identity.
    JS_FreezeObject(ctx, obj);
    size_t idx = secretRefs.size();
    SecretRef ref;
    ref.obj = JS_DupValue(ctx, obj);
    ref.plain = std::move(plain);
    ref.allowedHosts = std::move(hosts);
    ref.allowedSchemes = std::move(schemes);
    ref.exactHosts = exactHosts;
    secretRefs.push_back(std::move(ref));
    secretRefIndex[JS_VALUE_GET_PTR(obj)] = idx;
    return obj;
  }
  void clearSecretRefs() {
    for (auto& r : secretRefs) {
      if (ctx && !JS_IsUndefined(r.obj)) JS_FreeValue(ctx, r.obj);
    }
    secretRefs.clear();
    secretRefIndex.clear();
    secretNameIndex.clear();
  }
  std::string randomToken();
  std::atomic<bool> wakeupPending{false};
  std::atomic<uint64_t> progress{0};
  std::atomic<bool> awaitingExternal{false};
  std::atomic<uint64_t> callSeq{0};
  std::atomic<uint64_t> activeCall{0};
  // Timeout budget of the current top-level call (set by beginCall).
  int callTimeoutMs = 0;
  // True while a top-level JS call (hook/export/route/timer/provider callback)
  // is running. Cleared when the call ends: fetches that belong to the finished
  // call (fire-and-forget, Promise.race losers, late completions) are then
  // resumed by the fire-and-forget pump instead of being stranded forever.
  std::atomic<bool> inCall{false};
  // Request context saved around an in-flight call so resumes performed inside
  // settleCallResult run under that call's context.
  PluginRequestState* savedState = nullptr;
  bool savedHasExplicitHost = false;
  Json::Value savedExplicitHost;
  std::mutex resumeMutex;
  std::vector<std::pair<std::shared_ptr<JsFetchState>, Json::Value>> pendingResumes;

  void scheduleWakeup() {
    if (shuttingDown.load()) return;
    bool trigger = false;
    {
      std::lock_guard<std::mutex> lock(resumeMutex);
      trigger = !pendingResumes.empty();
    }
    if (!trigger) {
      std::lock_guard<std::mutex> lock(socketEventMutex);
      trigger = !pendingSocketEvents.empty();
    }
    if (trigger) trigger = !wakeupPending.exchange(true);
    if (!trigger) return;
    if (wakeup) {
      wakeup();
      return;
    }
    // No wakeup installed yet: leave the flag set so the first installed
    // wakeup picks the backlog up.
  }

  void enqueueSocketEvent(JsSocketEvent event) {
    {
      std::lock_guard<std::mutex> lock(socketEventMutex);
      pendingSocketEvents.push_back(std::move(event));
    }
    scheduleWakeup();
  }

  // Armed when a wakeup post failed; the host timer sweep polls
  // retryWakeupIfPending() and re-schedules the pump once the worker queue
  // has room (bounded: one retry per poll). Also consulted by
  // wakeupRetryPending() for tests/metrics.
  std::atomic<bool> retryArmed{false};
  std::atomic<int> wakeupRetryCount{0};
  // Called by the wakeup hook when the worker queue is full / worker stopped.
  // Clears the coalescing flag so the next completion / call end can re-arm
  // it, and marks a retry as pending so the timer sweep re-schedules the pump
  // even when no new completion arrives.
  void onWakeupFailed() {
    wakeupPending.store(false);
    if (shuttingDown.load()) return;
    if (!wakeup) return;
    retryArmed.store(true);
    wakeupRetryCount.fetch_add(1);
  }

  void enqueueResume(std::shared_ptr<JsFetchState> fs, const Json::Value& result) {
    {
      std::lock_guard<std::mutex> lock(resumeMutex);
      pendingResumes.emplace_back(std::move(fs), result);
    }
    scheduleWakeup();
  }
};

// Process-level zombie registry: runtimes whose shutdown was requested while
// the owning worker was stuck in JS. The worker-exit hook moves them here;
// the next worker exit (or process exit) frees them on whichever worker thread
// runs the sweep, so a stuck caller never frees QuickJS/Impl from a thread
// that does not own them. Registries are intentionally immortal (heap-
// allocated) so process-exit static destruction never races detached workers.
std::mutex& zombieMutex() {
  static std::mutex* m = new std::mutex();
  return *m;
}
std::vector<std::shared_ptr<PluginJsRuntime>>& zombieList() {
  static std::vector<std::shared_ptr<PluginJsRuntime>>* v =
      new std::vector<std::shared_ptr<PluginJsRuntime>>();
  return *v;
}
constexpr size_t kMaxZombieZombies = 64;
bool addZombie(const std::shared_ptr<PluginJsRuntime>& rt) {
  if (!rt) return false;
  std::lock_guard<std::mutex> lock(zombieMutex());
  auto& list = zombieList();
  // Drop entries that already finalized (owner was reaped on another path).
  for (auto it = list.begin(); it != list.end();) {
    if (!*it || (it->get() != rt.get() && (*it)->finalized() && (*it).use_count() == 1)) {
      it = list.erase(it);
    } else {
      ++it;
    }
  }
  if (list.size() >= kMaxZombieZombies) return false;
  list.push_back(rt);
  return true;
}
static void freeJsOnOwnerThread(PluginJsRuntime::Impl* impl);
// Orphan registry: Impl objects whose PluginJsRuntime wrapper was destroyed
// before JS was finalized (worker exited without its exit hook, or the last
// shared_ptr was dropped off-thread). Orphans are a true-leak keepalive: once
// registered they are NEVER destroyed from a non-owner thread and there is no
// time-based force reap (a timer cannot prove the owner stopped using JS). The
// only reap path is sweepZombiesOwnedByCurrentThread() when the owner worker
// thread exits and its thread id matches the recorded owner.
std::mutex& orphanMutex() {
  static std::mutex* m = new std::mutex();
  return *m;
}
struct OrphanEntry {
  std::shared_ptr<PluginJsRuntime::Impl> impl;
  std::thread::id owner;
  bool ownerSet = false;
};
std::vector<OrphanEntry>& orphanList() {
  static std::vector<OrphanEntry>* v = new std::vector<OrphanEntry>();
  return *v;
}
// Retain rejected runtimes (cap reached) must still never be freed from a
// non-owner thread. They are quarantined here (not in the capped registry)
// and loads/reloads are refused once the registry is full (overflow flag), so
// this list cannot grow under continued operation.
std::vector<std::shared_ptr<PluginJsRuntime::Impl>>& orphanOverflowSink() {
  static std::vector<std::shared_ptr<PluginJsRuntime::Impl>>* v =
      new std::vector<std::shared_ptr<PluginJsRuntime::Impl>>();
  return *v;
}
std::atomic<bool>& orphanOverflowFlag() {
  static std::atomic<bool>* f = new std::atomic<bool>(false);
  return *f;
}
constexpr size_t kMaxOrphanZombies = 16;

void finalizeImplOnCurrentThread(PluginJsRuntime::Impl* impl) {
  if (!impl) return;
  if (!impl->rt || impl->finalizedFlag.load() || impl->finalizing.load()) return;
  freeJsOnOwnerThread(impl);
}

bool retainOrphan(const std::shared_ptr<PluginJsRuntime::Impl>& impl) {
  if (!impl) return true;
  bool ownerCurrent = false;
  bool ownerSet = false;
  std::thread::id owner{};
  {
    std::lock_guard<std::mutex> lock(impl->lifeMutex);
    ownerSet = impl->ownerSet;
    owner = impl->ownerThread;
    ownerCurrent = ownerSet && owner == std::this_thread::get_id();
  }
  // Owner thread is still here and not already finalizing on this thread:
  // free JS right now, nothing to retain. If finalizing is already in
  // progress (re-entrant last-reference drop on the owner thread), the free
  // loop still owns Impl, so retain it for the later owner-exit sweep.
  if (ownerCurrent && !impl->finalizing.load()) {
    finalizeImplOnCurrentThread(impl.get());
    return true;
  }
  bool accepted = false;
  {
    std::lock_guard<std::mutex> lock(orphanMutex());
    auto& list = orphanList();
    bool already = false;
    for (const auto& e : list) {
      if (e.impl.get() == impl.get()) {
        already = true;
        break;
      }
    }
    if (already) return true;
    if (list.size() < kMaxOrphanZombies) {
      OrphanEntry e;
      e.impl = impl;
      e.ownerSet = ownerSet;
      e.owner = owner;
      list.push_back(std::move(e));
      accepted = true;
    }
  }
  if (!accepted) {
    // Cap is a hard limit: do not push to the registry. The caller keeps the
    // Impl alive (quarantine) instead of freeing QuickJS off-thread and marks
    // the process fail-closed for future loads/reloads.
    orphanOverflowFlag().store(true);
    {
      std::lock_guard<std::mutex> lock(orphanMutex());
      orphanOverflowSink().push_back(impl);
    }
    if (impl->services.log) {
      impl->services.log(3,
          "quickjs orphan registry full; retain rejected (failing closed for new plugin loads)");
    }
  }
  return accepted;
}

// Sweeps the registry on a worker thread: a zombie is only finalized here
// (its JS objects were created on its own worker thread; QuickJS does not
// assert affinity, and every job on that thread has finished). There is only
// ONE reap path for zombies: the worker exit marks entries owned by this
// thread reapable, then this sweep finalizes them. No age-based force reap
// (a time threshold cannot prove the owner stopped using JS).
void sweepZombiesOwnedByCurrentThread() {
  std::vector<std::shared_ptr<PluginJsRuntime>> reap;
  {
    std::lock_guard<std::mutex> lock(zombieMutex());
    auto& all = zombieList();
    std::vector<std::shared_ptr<PluginJsRuntime>> keep;
    for (auto& z : all) {
      // Owned by the current thread AND not retained by the hook of this very
      // exit (those were just pushed and are reaped on a later exit).
      bool sameOwner = z && z->ownedByCurrentThread();
      bool reapable = sameOwner && z->reapableOnCurrentThread();
      if (reapable) reap.push_back(z);
      else keep.push_back(z);
    }
    all.swap(keep);
  }
  for (auto& rt : reap) {
    if (rt && !rt->finalized()) rt->shutdown();
  }
  // Orphan registry: finalize entries owned by this thread (the original
  // owner worker loop is exiting here; wrapper was destroyed early).
  std::vector<std::shared_ptr<PluginJsRuntime::Impl>> orphans;
  {
    std::lock_guard<std::mutex> lock(orphanMutex());
    auto& list = orphanList();
    std::vector<OrphanEntry> keep;
    for (auto& e : list) {
      if (e.ownerSet && e.owner == std::this_thread::get_id()) orphans.push_back(e.impl);
      else keep.push_back(std::move(e));
    }
    list.swap(keep);
  }
  for (auto& impl : orphans) finalizeImplOnCurrentThread(impl.get());
}

size_t quickjsOrphanCount() {
  std::lock_guard<std::mutex> lock(orphanMutex());
  return orphanList().size();
}

bool quickjsOrphanRegistryFull() {
  std::lock_guard<std::mutex> lock(orphanMutex());
  return orphanList().size() >= kMaxOrphanZombies || orphanOverflowFlag().load();
}

void quickjsResetOrphanRegistryForTest() {
  // Only call after the owner worker threads are stopped/joined. The retained
  // Impls are destroyed here by the test thread (no JS is running).
  std::vector<std::shared_ptr<PluginJsRuntime::Impl>> toDrop;
  {
    std::lock_guard<std::mutex> lock(orphanMutex());
    auto& list = orphanList();
    for (auto& e : list) toDrop.push_back(std::move(e.impl));
    list.clear();
    auto& sink = orphanOverflowSink();
    for (auto& impl : sink) toDrop.push_back(std::move(impl));
    sink.clear();
    orphanOverflowFlag().store(false);
  }
  toDrop.clear();
}

static bool snapshotExports(PluginJsRuntime::Impl* impl);

namespace {

PluginJsRuntime::Impl* implOf(JSContext* ctx) {
  return static_cast<PluginJsRuntime::Impl*>(JS_GetRuntimeOpaque(JS_GetRuntime(ctx)));
}

int interruptHandler(JSContext* ctx, void* opaque) {
  (void)ctx;
  auto* impl = static_cast<PluginJsRuntime::Impl*>(opaque);
  if (!impl) return 0;
  if (impl->timedOut.load() || impl->shuttingDown.load()) return 1;
  int64_t deadline = impl->deadlineMs.load();
  if (deadline > 0 && monotonicMs() > deadline) {
    impl->timedOut.store(true);
    return 1;
  }
  return 0;
}

void rejectionTracker(JSContext* ctx, JSValueConst promise, JSValueConst reason, bool isHandled,
                      void* opaque) {
  (void)promise;
  if (isHandled) return;
  auto* impl = static_cast<PluginJsRuntime::Impl*>(opaque);
  if (!impl) return;
  std::string msg = errorToString(ctx, reason);
  if (impl->services.log) {
    impl->services.log(2, "unhandled promise rejection: " + sanitizeForLog(msg, 300));
  }
}

bool drainJobs(PluginJsRuntime::Impl* impl) {
  for (int i = 0; i < 10000; ++i) {
    JSContext* pctx = nullptr;
    int r = JS_ExecutePendingJob(impl->rt, &pctx);
    if (r == 0) return true;
    impl->progress.fetch_add(1);
    if (r < 0) {
      JSValue exc = JS_GetException(pctx ? pctx : impl->ctx);
      std::string msg = errorToString(impl->ctx, exc);
      JS_FreeValue(impl->ctx, exc);
      if (impl->services.log) {
        impl->services.log(2, "promise job error: " + sanitizeForLog(msg, 300));
      }
    }
    if (impl->timedOut.load()) return false;
  }
  // More than 10000 pending jobs: treat as a runaway microtask chain.
  return false;
}

int64_t beginDeadline(PluginJsRuntime::Impl* impl, int timeoutMs) {
  int64_t prev = impl->deadlineMs.load();
  impl->timedOut.store(false);
  if (timeoutMs > 0) impl->deadlineMs.store(monotonicMs() + timeoutMs);
  return prev;
}

// Marks the start of a new top-level JS call: fetches created during it are
// owned by (and only resumed by) this call id. Resuming a fetch continuation
// must NOT start a new call id (chained `await fetch(); await fetch();` stays
// in the same call), so resumeFetch uses beginDeadline, not beginCall.
int64_t beginCall(PluginJsRuntime::Impl* impl, int timeoutMs) {
  impl->activeCall.store(impl->callSeq.fetch_add(1) + 1);
  impl->inCall.store(true);
  impl->callTimeoutMs = timeoutMs;
  return beginDeadline(impl, timeoutMs);
}

// Marks the end of a top-level JS call started by beginCall(): no call is in
// progress any more, so fetches owned by that call can be resumed as
// fire-and-forget continuations. Re-snapshots hook/export membership when the
// call could have mutated the module namespace (a write happened or the hook
// returned a policy decision) and the failure budget allows it. A failed or
// timed-out refresh keeps the previous snapshot (never downgrades to an empty
// hook set, which would silently fail open).
void endCall(PluginJsRuntime::Impl* impl) {
  impl->inCall.store(false);
  impl->activeCall.store(0);
  if (!impl || !impl->ctx || !impl->loaded || JS_IsUndefined(impl->moduleNs) ||
      impl->shuttingDown.load()) {
    return;
  }
  bool mutated = impl->mutatedInCall.load();
  bool policyCall = impl->policyInCall.load();
  impl->mutatedInCall.store(false);
  impl->policyInCall.store(false);
  // Breaker states: closed (refresh normally) -> open after
  // kSnapshotMaxConsecutiveFailures consecutive failures (skip refreshes, keep
  // previous snapshot, mark degraded) -> half-open after kSnapshotCooldownMs
  // (ONE probe refresh MUST actually run): success closes the breaker and
  // clears degraded, failure re-opens for another cooldown window.
  // degraded is only set when the breaker is actually open: a few transient
  // failures keep the normal snapshot answer instead of forcing every policy
  // hook to run.
  int64_t now = monotonicMs();
  bool probe = false;
  if (impl->snapshotFailures >= PluginJsRuntime::Impl::kSnapshotMaxConsecutiveFailures) {
    int64_t openedAt = impl->snapshotCircuitOpenedMs;
    if (openedAt <= 0) {
      // Defensive: an open breaker always carries a timestamp; start the
      // cooldown now instead of treating openedAt=0 as "always elapsed".
      impl->snapshotCircuitOpenedMs = now;
      openedAt = now;
    }
    if (now - openedAt < PluginJsRuntime::Impl::kSnapshotCooldownMs) {
      // Open: skip refresh. Log once per window.
      if (now - impl->lastSnapshotFailureLogMs >= 60000) {
        impl->lastSnapshotFailureLogMs = now;
        if (impl->services.log) {
          impl->services.log(2, "hook snapshot refresh circuit open; keeping previous snapshot");
        }
      }
      impl->snapshotDegraded.store(true);
      return;
    }
    // Cooldown elapsed: half-open probe (runs even when no mutation/policy
    // hint was recorded, otherwise a timer-only workload would never probe).
    probe = true;
    impl->snapshotDegraded.store(true);
    if (impl->services.log) {
      impl->services.log(2, "hook snapshot refresh circuit half-open; probing");
    }
  } else {
    // Cheap path: no mutation hint and the last refresh was recent -> skip
    // the JS property enumeration entirely (streaming chunk hooks run per
    // chunk and must not burn jsTimeout on getters).
    bool due = mutated || policyCall || (now - impl->lastSnapshotMs) >= 1000;
    if (!due) return;
  }
  // Bound the refresh with an independent short deadline (not the call's
  // budget): a slow getter must not burn the worker for jsTimeout per call.
  int64_t savedDeadline = impl->deadlineMs.load();
  bool savedTimedOut = impl->timedOut.load();
  impl->timedOut.store(false);
  int refreshBudget = std::max(25, std::min(100, impl->services.jsTimeoutMs / 5));
  impl->deadlineMs.store(now + refreshBudget);
  bool ok = snapshotExports(impl);
  bool timedOut = impl->timedOut.load();
  impl->deadlineMs.store(savedDeadline);
  impl->timedOut.store(savedTimedOut);
  // A failed refresh must not leave timedOut set for the next call.
  impl->timedOut.store(false);
  if (ok && !timedOut) {
    impl->snapshotFailures = 0;
    impl->snapshotCircuitOpenedMs = 0;
    impl->lastSnapshotMs = monotonicMs();
    impl->snapshotDegraded.store(false);
  } else {
    // Keep the previous snapshot untouched (fail closed: hooks stay visible).
    impl->snapshotFailures++;
    if (impl->snapshotFailures >= PluginJsRuntime::Impl::kSnapshotMaxConsecutiveFailures) {
      // Breaker is open (first open or re-open after a failed probe).
      impl->snapshotDegraded.store(true);
      impl->snapshotCircuitOpenedMs = monotonicMs();
      if (probe || impl->snapshotFailures ==
                       PluginJsRuntime::Impl::kSnapshotMaxConsecutiveFailures) {
        if (impl->services.log) {
          impl->services.log(2, probe ? "hook snapshot refresh probe failed; circuit re-opened"
                                      : "hook snapshot refresh failed; circuit open, keeping previous snapshot");
        }
      }
    } else if (impl->snapshotFailures == 1) {
      if (impl->services.log) {
        impl->services.log(2, "hook snapshot refresh failed; keeping previous snapshot");
      }
    }
  }
}

// A top-level call ended: wake the worker so completed fire-and-forget fetches
// are resumed promptly even when no further call ever arrives.
void notifyAfterCall(PluginJsRuntime::Impl* impl) {
  if (!impl) return;
  impl->scheduleWakeup();
}

// RAII for a top-level call: clears the in-call state on every return path
// (including timeouts/errors) and wakes the worker so nothing completed during
// the call stays stranded when the call ends.
struct CallScope {
  PluginJsRuntime::Impl* impl = nullptr;
  explicit CallScope(PluginJsRuntime::Impl* i) : impl(i) {}
  ~CallScope() {
    if (!impl) return;
    endCall(impl);
    notifyAfterCall(impl);
  }
  CallScope(const CallScope&) = delete;
  CallScope& operator=(const CallScope&) = delete;
};

void endDeadline(PluginJsRuntime::Impl* impl, int64_t prev) {
  impl->deadlineMs.store(prev);
  impl->timedOut.store(false);
}

bool isPrivateIpv4(unsigned int a, unsigned int b, unsigned int c, unsigned int d);
bool inetAton(const std::string& s, unsigned int& out);
bool inetPton6(const std::string& s, unsigned char out[16]);

// True when `host` is an IP literal (or localhost) in a private, loopback,
// link-local, CGNAT, multicast, unspecified, reserved or documentation range.
// Non-standard IPv4 forms (decimal, octal, hex, short forms like "127.1") are
// canonicalised before the range checks.
bool isPrivateHostLiteral(const std::string& host) {
  std::string h = toLower(host);
  if (!h.empty() && h.back() == '.') h.pop_back();
  if (h == "localhost" || endsWith(h, ".localhost")) return true;
  std::string bare = h;
  if (bare.size() >= 2 && bare.front() == '[' && bare.back() == ']') {
    bare = bare.substr(1, bare.size() - 2);
  }
  // IPv6 literal
  if (bare.find(':') != std::string::npos) {
    // IPv4-mapped/compatible forms like ::ffff:127.0.0.1
    auto pos = bare.rfind(':');
    if (pos != std::string::npos) {
      std::string tail = bare.substr(pos + 1);
      if (tail.find('.') != std::string::npos) {
        if (isPrivateHostLiteral(tail)) return true;
      }
    }
    if (bare == "::1" || bare == "::") return true;
    unsigned char addr[16];
    if (inetPton6(bare, addr)) {
      if ((addr[0] == 0xfe && (addr[1] & 0xc0) == 0x80) || // fe80::/10
          (addr[0] & 0xfe) == 0xfc) {                       // fc00::/7
        return true;
      }
      bool v4mapped = true;
      for (int i = 0; i < 10; ++i) if (addr[i] != 0) v4mapped = false;
      if (v4mapped && addr[10] == 0xff && addr[11] == 0xff) {
        return isPrivateIpv4(addr[12], addr[13], addr[14], addr[15]);
      }
    }
    return false;
  }
  // IPv4 literal: inet_aton-style parsing (accepts decimal/octal/hex and
  // short forms) so "2130706433", "0x7f000001", "0177.0.0.1" all canonicalise.
  unsigned int ip = 0;
  if (inetAton(bare, ip)) {
    return isPrivateIpv4((ip >> 24) & 0xff, (ip >> 16) & 0xff, (ip >> 8) & 0xff, ip & 0xff);
  }
  return false;
}

bool isPrivateIpv4(unsigned int a, unsigned int b, unsigned int c, unsigned int d) {
  (void)c;
  (void)d;
  if (a == 0 || a == 10 || a == 127) return true;
  if (a == 100 && b >= 64 && b <= 127) return true;
  if (a == 169 && b == 254) return true;
  if (a == 172 && b >= 16 && b <= 31) return true;
  if (a == 192 && b == 168) return true;
  if (a == 192 && b == 0 && c == 0) return true;   // 192.0.0.0/24
  if (a == 192 && b == 0 && c == 2) return true;   // TEST-NET-1
  if (a == 198 && (b == 18 || b == 19)) return true; // benchmarking
  if (a == 198 && b == 51 && c == 100) return true;
  if (a == 203 && b == 0 && c == 113) return true;
  if (a >= 224) return true; // multicast + reserved + broadcast
  return false;
}

// Minimal inet_aton-compatible parser (no network access).
bool inetAton(const std::string& s, unsigned int& out) {
  if (s.empty()) return false;
  std::vector<std::string> parts;
  size_t start = 0;
  while (true) {
    size_t dot = s.find('.', start);
    parts.push_back(s.substr(start, dot == std::string::npos ? std::string::npos : dot - start));
    if (dot == std::string::npos) break;
    start = dot + 1;
  }
  if (parts.empty() || parts.size() > 4) return false;
  unsigned int vals[4] = {0, 0, 0, 0};
  for (size_t i = 0; i < parts.size(); ++i) {
    const std::string& part = parts[i];
    if (part.empty()) return false;
    char* end = nullptr;
    unsigned long v = 0;
    if (part.size() > 1 && part[0] == '0' && (part[1] == 'x' || part[1] == 'X')) {
      v = std::strtoul(part.c_str() + 2, &end, 16);
      if (end == part.c_str() + 2) return false;
    } else if (part.size() > 1 && part[0] == '0') {
      v = std::strtoul(part.c_str() + 1, &end, 8);
      if (end == part.c_str() + 1) return false;
    } else {
      v = std::strtoul(part.c_str(), &end, 10);
    }
    if (!end || *end != '\0') return false;
    if (i + 1 < parts.size()) {
      if (v > 255) return false;
      vals[i] = static_cast<unsigned int>(v);
    } else {
      // Last part may be larger: "a.b.c.d" only allows <=255 here because
      // parts.size()==4; shorter forms pack the remaining bytes.
      size_t remaining = parts.size();
      unsigned long maxv = remaining == 4 ? 255UL : (remaining == 3 ? 0xffffffUL : (remaining == 2 ? 0xffffUL : 0xffffffffUL));
      if (v > maxv) return false;
      vals[3] = static_cast<unsigned int>(v);
    }
  }
  switch (parts.size()) {
    case 1: out = vals[3]; break;
    case 2: out = (vals[0] << 24) | vals[3]; break;
    case 3: out = (vals[0] << 24) | (vals[1] << 16) | vals[3]; break;
    case 4: out = (vals[0] << 24) | (vals[1] << 16) | (vals[2] << 8) | vals[3]; break;
    default: return false;
  }
  return true;
}

bool inetPton6(const std::string& s, unsigned char out[16]) {
  // Lightweight parser sufficient for range checks; accepts "::" compression
  // and a trailing IPv4 form.
  std::string input = s;
  // Handle embedded IPv4 tail.
  unsigned int v4 = 0;
  size_t lastColon = input.rfind(':');
  if (lastColon != std::string::npos) {
    std::string tail = input.substr(lastColon + 1);
    if (tail.find('.') != std::string::npos) {
      if (!inetAton(tail, v4)) return false;
      char buf[16];
      std::snprintf(buf, sizeof(buf), "%x:%x", (v4 >> 16) & 0xffff, v4 & 0xffff);
      input = input.substr(0, lastColon + 1) + buf;
    }
  }
  std::vector<unsigned int> groups;
  size_t dbl = input.find("::");
  auto parsePart = [&](const std::string& part) -> bool {
    if (part.empty()) return true;
    size_t st = 0;
    while (true) {
      size_t colon = part.find(':', st);
      std::string g = part.substr(st, colon == std::string::npos ? std::string::npos : colon - st);
      if (g.empty()) return false;
      char* end = nullptr;
      unsigned long v = std::strtoul(g.c_str(), &end, 16);
      if (!end || *end != '\0' || v > 0xffff) return false;
      groups.push_back(static_cast<unsigned int>(v));
      if (colon == std::string::npos) break;
      st = colon + 1;
    }
    return true;
  };
  if (dbl != std::string::npos) {
    std::string head = input.substr(0, dbl);
    std::string tail = input.substr(dbl + 2);
    std::vector<unsigned int> hg, tg;
    if (!head.empty()) {
      size_t st = 0;
      while (true) {
        size_t colon = head.find(':', st);
        std::string g = head.substr(st, colon == std::string::npos ? std::string::npos : colon - st);
        if (g.empty()) return false;
        char* end = nullptr;
        unsigned long v = std::strtoul(g.c_str(), &end, 16);
        if (!end || *end != '\0' || v > 0xffff) return false;
        hg.push_back(static_cast<unsigned int>(v));
        if (colon == std::string::npos) break;
        st = colon + 1;
      }
    }
    if (!tail.empty()) {
      size_t st = 0;
      while (true) {
        size_t colon = tail.find(':', st);
        std::string g = tail.substr(st, colon == std::string::npos ? std::string::npos : colon - st);
        if (g.empty()) return false;
        char* end = nullptr;
        unsigned long v = std::strtoul(g.c_str(), &end, 16);
        if (!end || *end != '\0' || v > 0xffff) return false;
        tg.push_back(static_cast<unsigned int>(v));
        if (colon == std::string::npos) break;
        st = colon + 1;
      }
    }
    if (hg.size() + tg.size() > 8) return false;
    groups = hg;
    for (size_t i = 0; i < 8 - hg.size() - tg.size(); ++i) groups.push_back(0);
    groups.insert(groups.end(), tg.begin(), tg.end());
  } else {
    if (!parsePart(input)) return false;
  }
  if (groups.size() != 8) return false;
  for (int i = 0; i < 8; ++i) {
    out[i * 2] = static_cast<unsigned char>((groups[i] >> 8) & 0xff);
    out[i * 2 + 1] = static_cast<unsigned char>(groups[i] & 0xff);
  }
  return true;
}

bool hostAllowed(const std::string& host, const Json::Value& allowlist) {
  std::string h = toLower(host);
  if (!allowlist.isArray() || allowlist.empty()) return false;
  for (const auto& item : allowlist) {
    if (!item.isString()) continue;
    std::string pat = toLower(item.asString());
    if (pat == "*") return true;
    if (!pat.empty() && pat[0] == '.') {
      if (h.size() >= pat.size() && h.compare(h.size() - pat.size(), pat.size(), pat) == 0)
        return true;
      if (h == pat.substr(1)) return true;
    } else if (h == pat) {
      return true;
    } else if (h.size() > pat.size() &&
               h.compare(h.size() - pat.size() - 1, pat.size() + 1, "." + pat) == 0) {
      return true;
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// module function implementations
// ---------------------------------------------------------------------------
JSValue cryptoBytesArg(JSContext* ctx, JSValueConst value, std::string& out) {
  if (!bytesOfJsValue(ctx, value, out)) {
    return throwCodedError(ctx, "invalid_argument", "crypto input must be bytes");
  }
  return JS_UNDEFINED;
}

JSValue cryptoDigestFn(JSContext* ctx, int argc, JSValueConst* argv, const EVP_MD* md) {
  if (argc < 1) return throwCodedError(ctx, "invalid_argument", "digest input is required");
  std::string input;
  JSValue err = cryptoBytesArg(ctx, argv[0], input);
  if (!JS_IsUndefined(err)) return err;
  EVP_MD_CTX* c = EVP_MD_CTX_new();
  unsigned char output[EVP_MAX_MD_SIZE];
  unsigned int outputLen = 0;
  bool ok = c && EVP_DigestInit_ex(c, md, nullptr) == 1 &&
            EVP_DigestUpdate(c, input.data(), input.size()) == 1 &&
            EVP_DigestFinal_ex(c, output, &outputLen) == 1;
  if (c) EVP_MD_CTX_free(c);
  if (!ok) return throwCodedError(ctx, "crypto_error", "digest failed");
  return JS_NewUint8ArrayCopy(ctx, output, outputLen);
}

JSValue jsRandomBytesFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  int64_t n = argc > 0 ? jsInt(ctx, argv[0], -1) : -1;
  if (n < 0 || n > 1024 * 1024) {
    return throwCodedError(ctx, "invalid_argument", "randomBytes length must be 0..1048576");
  }
  std::vector<unsigned char> out(static_cast<size_t>(n));
  if (n > 0 && RAND_bytes(out.data(), static_cast<int>(n)) != 1) {
    return throwCodedError(ctx, "crypto_error", "randomBytes failed");
  }
  return JS_NewUint8ArrayCopy(ctx, out.data(), out.size());
}

JSValue jsSha1Fn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  return cryptoDigestFn(ctx, argc, argv, EVP_sha1());
}
JSValue jsMd5Fn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  return cryptoDigestFn(ctx, argc, argv, EVP_md5());
}
JSValue jsSha256Fn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  return cryptoDigestFn(ctx, argc, argv, EVP_sha256());
}
JSValue jsSha384Fn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  return cryptoDigestFn(ctx, argc, argv, EVP_sha384());
}
JSValue jsSha512Fn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  return cryptoDigestFn(ctx, argc, argv, EVP_sha512());
}

JSValue cryptoHmacFn(JSContext* ctx, int argc, JSValueConst* argv, const EVP_MD* md) {
  if (argc < 2) return throwCodedError(ctx, "invalid_argument", "HMAC requires key and data");
  std::string key, data;
  JSValue err = cryptoBytesArg(ctx, argv[0], key);
  if (!JS_IsUndefined(err)) return err;
  err = cryptoBytesArg(ctx, argv[1], data);
  if (!JS_IsUndefined(err)) return err;
  const int mdSize = EVP_MD_get_size(md);
  if (mdSize <= 0 || mdSize > EVP_MAX_MD_SIZE) {
    return throwCodedError(ctx, "crypto_error", "HMAC failed");
  }
  PkeyPtr macKey(EVP_PKEY_new_mac_key(EVP_PKEY_HMAC, nullptr,
                                      reinterpret_cast<const unsigned char*>(key.data()),
                                      static_cast<int>(key.size())));
  MdCtxPtr mdCtx(EVP_MD_CTX_new());
  unsigned char output[EVP_MAX_MD_SIZE];
  size_t outputLen = sizeof(output);
  const bool ok = macKey && mdCtx &&
                  EVP_DigestSignInit(mdCtx.get(), nullptr, md, nullptr, macKey.get()) == 1 &&
                  EVP_DigestSignUpdate(mdCtx.get(), data.data(), data.size()) == 1 &&
                  EVP_DigestSignFinal(mdCtx.get(), output, &outputLen) == 1;
  if (!ok) return throwCodedError(ctx, "crypto_error", "HMAC failed");
  return JS_NewUint8ArrayCopy(ctx, output, outputLen);
}
JSValue jsHmacSha1Fn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  return cryptoHmacFn(ctx, argc, argv, EVP_sha1());
}
JSValue jsHmacSha256Fn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  return cryptoHmacFn(ctx, argc, argv, EVP_sha256());
}
JSValue jsHmacSha512Fn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  return cryptoHmacFn(ctx, argc, argv, EVP_sha512());
}

// Runs one block through an EVP block cipher context that was initialised with
// padding disabled; output is always exactly one block.
bool aesEncryptBlock(EVP_CIPHER_CTX* cipherCtx, const unsigned char* block, unsigned char* out) {
  int outLen = 0;
  return EVP_EncryptUpdate(cipherCtx, out, &outLen, block, 16) == 1 && outLen == 16;
}

// Picks the AES-ECB cipher matching a 16/24/32-byte key.
const EVP_CIPHER* aesEcbCipherFor(size_t keyBytes) {
  switch (keyBytes) {
    case 16:
      return EVP_aes_128_ecb();
    case 24:
      return EVP_aes_192_ecb();
    case 32:
      return EVP_aes_256_ecb();
    default:
      return nullptr;
  }
}

JSValue jsAesCtrFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (argc < 3) return throwCodedError(ctx, "invalid_argument", "AES-CTR requires data, key, iv");
  std::string data, key, iv;
  JSValue err = cryptoBytesArg(ctx, argv[0], data);
  if (!JS_IsUndefined(err)) return err;
  err = cryptoBytesArg(ctx, argv[1], key);
  if (!JS_IsUndefined(err)) return err;
  err = cryptoBytesArg(ctx, argv[2], iv);
  if (!JS_IsUndefined(err)) return err;
  if ((key.size() != 16 && key.size() != 24 && key.size() != 32) || iv.size() != 16) {
    return throwCodedError(ctx, "invalid_argument", "AES-CTR requires a 16, 24, or 32-byte key and 16-byte iv");
  }
  CipherCtxPtr cipherCtx(EVP_CIPHER_CTX_new());
  if (!cipherCtx ||
      EVP_EncryptInit_ex2(cipherCtx.get(), aesEcbCipherFor(key.size()), nullptr, nullptr, nullptr) != 1 ||
      EVP_CIPHER_CTX_set_padding(cipherCtx.get(), 0) != 1 ||
      EVP_EncryptInit_ex2(cipherCtx.get(), nullptr, reinterpret_cast<const unsigned char*>(key.data()),
                          nullptr, nullptr) != 1) {
    return throwCodedError(ctx, "crypto_error", "AES key setup failed");
  }
  std::vector<unsigned char> out(data.size());
  std::array<unsigned char, 16> counter{};
  std::memcpy(counter.data(), iv.data(), counter.size());
  for (size_t off = 0; off < data.size();) {
    unsigned char stream[16];
    if (!aesEncryptBlock(cipherCtx.get(), counter.data(), stream)) {
      return throwCodedError(ctx, "crypto_error", "AES encryption failed");
    }
    const size_t count = std::min<size_t>(16, data.size() - off);
    for (size_t i = 0; i < count; ++i) {
      out[off + i] = static_cast<unsigned char>(data[off + i]) ^ stream[i];
    }
    off += count;
    for (int i = 15; i >= 0; --i) {
      if (++counter[static_cast<size_t>(i)] != 0) break;
    }
  }
  return JS_NewUint8ArrayCopy(ctx, out.data(), out.size());
}

JSValue jsAesIgeFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, bool decrypt) {
  if (argc < 3) return throwCodedError(ctx, "invalid_argument", "AES-IGE requires data, key, iv");
  std::string data, key, iv;
  JSValue err = cryptoBytesArg(ctx, argv[0], data);
  if (!JS_IsUndefined(err)) return err;
  err = cryptoBytesArg(ctx, argv[1], key);
  if (!JS_IsUndefined(err)) return err;
  err = cryptoBytesArg(ctx, argv[2], iv);
  if (!JS_IsUndefined(err)) return err;
  if (key.size() != 32 || iv.size() != 32 || data.size() % 16 != 0) {
    return throwCodedError(ctx, "invalid_argument", "AES-IGE requires a 32-byte key/iv and block-aligned data");
  }
  CipherCtxPtr cipherCtx(EVP_CIPHER_CTX_new());
  const int cipherDir = decrypt ? 0 : 1;
  if (!cipherCtx ||
      EVP_CipherInit_ex2(cipherCtx.get(), EVP_aes_256_ecb(), nullptr, nullptr, cipherDir,
                         nullptr) != 1 ||
      EVP_CIPHER_CTX_set_padding(cipherCtx.get(), 0) != 1 ||
      EVP_CipherInit_ex2(cipherCtx.get(), nullptr,
                         reinterpret_cast<const unsigned char*>(key.data()), nullptr, cipherDir,
                         nullptr) != 1) {
    return throwCodedError(ctx, "crypto_error", "AES key setup failed");
  }
  std::vector<unsigned char> out(data.size());
  unsigned char ivLocal[32];
  std::memcpy(ivLocal, iv.data(), sizeof(ivLocal));
  const unsigned char* in = reinterpret_cast<const unsigned char*>(data.data());
  for (size_t off = 0; off < data.size(); off += 16) {
    unsigned char block[16];
    for (size_t i = 0; i < 16; ++i) block[i] = in[off + i] ^ ivLocal[i];
    unsigned char crypt[16];
    int outLen = 0;
    const bool blockOk =
        (decrypt ? EVP_DecryptUpdate(cipherCtx.get(), crypt, &outLen, block, 16)
                 : EVP_EncryptUpdate(cipherCtx.get(), crypt, &outLen, block, 16)) == 1 &&
        outLen == 16;
    if (!blockOk) {
      return throwCodedError(ctx, "crypto_error", "AES encryption failed");
    }
    for (size_t i = 0; i < 16; ++i) out[off + i] = crypt[i] ^ ivLocal[16 + i];
    if (decrypt) {
      std::memcpy(ivLocal, in + off, 16);
      std::memcpy(ivLocal + 16, out.data() + off, 16);
    } else {
      std::memcpy(ivLocal, out.data() + off, 16);
      std::memcpy(ivLocal + 16, in + off, 16);
    }
  }
  return JS_NewUint8ArrayCopy(ctx, out.data(), out.size());
}

JSValue jsAesIgeEncryptFn(JSContext* ctx, JSValueConst thisV, int argc, JSValueConst* argv) {
  return jsAesIgeFn(ctx, thisV, argc, argv, false);
}
JSValue jsAesIgeDecryptFn(JSContext* ctx, JSValueConst thisV, int argc, JSValueConst* argv) {
  return jsAesIgeFn(ctx, thisV, argc, argv, true);
}

JSValue jsPbkdf2Sha512Fn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (argc < 3) return throwCodedError(ctx, "invalid_argument", "pbkdf2Sha512 requires password, salt, iterations");
  std::string password, salt;
  JSValue err = cryptoBytesArg(ctx, argv[0], password);
  if (!JS_IsUndefined(err)) return err;
  err = cryptoBytesArg(ctx, argv[1], salt);
  if (!JS_IsUndefined(err)) return err;
  int64_t iterations = jsInt(ctx, argv[2], -1);
  int64_t keyLength = argc > 3 ? jsInt(ctx, argv[3], 64) : 64;
  if (iterations < 1 || iterations > 10000000 || keyLength < 1 || keyLength > 1024) {
    return throwCodedError(ctx, "invalid_argument", "invalid PBKDF2 parameters");
  }

  JSValue resolving[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  auto fs = std::make_shared<JsFetchState>();
  fs->resolve = resolving[0];
  fs->reject = resolving[1];
  fs->promiseObj = JS_DupValue(ctx, promise);
  fs->ownerCall = impl->activeCall.load();
  {
    std::lock_guard<std::mutex> lock(impl->fetchMutex);
    fs->id = impl->nextFetchId++;
    impl->fetches.push_back(fs);
  }
  std::weak_ptr<PluginJsRuntime::Impl> weakOwner = impl->weak_from_this();
  std::weak_ptr<JsFetchState> weakFetch = fs;
  fs->resumeFn = [weakOwner, weakFetch](const Json::Value& result) {
    if (auto owner = weakOwner.lock()) {
      if (auto fetch = weakFetch.lock()) {
        if (!owner->shuttingDown.load()) owner->enqueueResume(fetch, result);
      }
    }
  };
  const bool submitted = CryptoThreadPool::instance().submit(
      [fs, password = std::move(password), salt = std::move(salt), iterations, keyLength]() {
        Json::Value result(Json::objectValue);
        std::vector<unsigned char> output(static_cast<size_t>(keyLength));
        const int rc = PKCS5_PBKDF2_HMAC(
            password.data(), static_cast<int>(password.size()),
            reinterpret_cast<const unsigned char*>(salt.data()), static_cast<int>(salt.size()),
            static_cast<int>(iterations), EVP_sha512(), static_cast<int>(output.size()),
            output.data());
        if (rc != 1) {
          result["error"] = "PBKDF2 failed";
        } else {
          result["__bytes_b64"] = base64Encode(output.data(), output.size());
        }
        fs->resume(result);
      });
  if (!submitted) {
    {
      std::lock_guard<std::mutex> lock(impl->fetchMutex);
      for (auto it = impl->fetches.begin(); it != impl->fetches.end(); ++it) {
        if (it->get() == fs.get()) {
          impl->fetches.erase(it);
          break;
        }
      }
    }
    JS_FreeValue(ctx, fs->resolve);
    JS_FreeValue(ctx, fs->reject);
    JS_FreeValue(ctx, fs->promiseObj);
    fs->resolve = JS_UNDEFINED;
    fs->reject = JS_UNDEFINED;
    fs->promiseObj = JS_UNDEFINED;
    return throwCodedError(ctx, "resource_exhausted", "PBKDF2 queue is full");
  }
  return promise;
}

PkeyPtr rsaPublicKeyFromPem(const std::string& pem) {
  if (pem.empty()) return nullptr;
  BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
  if (!bio) return nullptr;
  // Accept SubjectPublicKeyInfo ("BEGIN PUBLIC KEY") and PKCS#1 RSAPublicKey
  // ("BEGIN RSA PUBLIC KEY") through the provider-backed decoder.
  for (const char* inputStruct : {"SubjectPublicKeyInfo", "RSAPublicKey"}) {
    EVP_PKEY* raw = nullptr;
    DecoderCtxPtr ctx(OSSL_DECODER_CTX_new_for_pkey(&raw, "PEM", inputStruct, "RSA",
                                                    EVP_PKEY_PUBLIC_KEY, nullptr, nullptr));
    if (!ctx) continue;
    const int rc = OSSL_DECODER_from_bio(ctx.get(), bio.get());
    if (rc == 1 && raw) return PkeyPtr(raw);
    if (raw) EVP_PKEY_free(raw);
    BIO_reset(bio.get());
  }
  return nullptr;
}

PkeyPtr rsaPublicKeyFromModulusExponent(const std::string& modulus, const std::string& exponent) {
  BnPtr n(BN_bin2bn(reinterpret_cast<const unsigned char*>(modulus.data()),
                    static_cast<int>(modulus.size()), nullptr));
  BnPtr e(BN_bin2bn(reinterpret_cast<const unsigned char*>(exponent.data()),
                    static_cast<int>(exponent.size()), nullptr));
  if (!n || !e) return nullptr;
  ParamBldPtr bld(OSSL_PARAM_BLD_new());
  if (!bld) return nullptr;
  if (OSSL_PARAM_BLD_push_BN(bld.get(), OSSL_PKEY_PARAM_RSA_N, n.get()) != 1 ||
      OSSL_PARAM_BLD_push_BN(bld.get(), OSSL_PKEY_PARAM_RSA_E, e.get()) != 1) {
    return nullptr;
  }
  ParamPtr params(OSSL_PARAM_BLD_to_param(bld.get()));
  if (!params) return nullptr;
  PkeyCtxPtr keyCtx(EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr));
  if (!keyCtx || EVP_PKEY_fromdata_init(keyCtx.get()) != 1) return nullptr;
  EVP_PKEY* raw = nullptr;
  if (EVP_PKEY_fromdata(keyCtx.get(), &raw, EVP_PKEY_PUBLIC_KEY, params.get()) != 1 || !raw) {
    return nullptr;
  }
  return PkeyPtr(raw);
}

PkeyPtr rsaPublicKeyFromArg(JSContext* ctx, JSValueConst value) {
  if (JS_IsObject(value) && !JS_IsNull(value)) {
    JSValue mv = JS_GetPropertyStr(ctx, value, "modulus");
    JSValue ev = JS_GetPropertyStr(ctx, value, "exponent");
    std::string modulus, exponent;
    const bool ok = bytesOfJsValue(ctx, mv, modulus) && bytesOfJsValue(ctx, ev, exponent);
    JS_FreeValue(ctx, mv);
    JS_FreeValue(ctx, ev);
    if (ok && !modulus.empty() && !exponent.empty()) {
      return rsaPublicKeyFromModulusExponent(modulus, exponent);
    }
    return nullptr;
  }
  return rsaPublicKeyFromPem(jsToStd(ctx, value));
}

JSValue jsRsaEncryptFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (argc < 2) return throwCodedError(ctx, "invalid_argument", "rsaEncrypt requires data and PEM key");
  std::string data;
  JSValue err = cryptoBytesArg(ctx, argv[0], data);
  if (!JS_IsUndefined(err)) return err;
  PkeyPtr pkey = rsaPublicKeyFromArg(ctx, argv[1]);
  /* The Telegram key format is an RSA public modulus/exponent pair. */
  if (!pkey) return throwCodedError(ctx, "invalid_argument", "invalid RSA public key");
  const int keySize = EVP_PKEY_get_size(pkey.get());
  const int max = keySize - RSA_PKCS1_PADDING_SIZE;
  if (keySize <= 0 || static_cast<int>(data.size()) > max) {
    return throwCodedError(ctx, "invalid_argument", "RSA input is too large");
  }
  PkeyCtxPtr pctx(EVP_PKEY_CTX_new_from_pkey(nullptr, pkey.get(), nullptr));
  if (!pctx) return throwCodedError(ctx, "crypto_error", "RSA encryption failed");
  std::vector<unsigned char> out(static_cast<size_t>(keySize));
  size_t outLen = out.size();
  if (EVP_PKEY_encrypt_init(pctx.get()) != 1 ||
      EVP_PKEY_CTX_set_rsa_padding(pctx.get(), RSA_PKCS1_PADDING) != 1 ||
      EVP_PKEY_encrypt(pctx.get(), out.data(), &outLen,
                       reinterpret_cast<const unsigned char*>(data.data()), data.size()) != 1) {
    return throwCodedError(ctx, "crypto_error", "RSA encryption failed");
  }
  return JS_NewUint8ArrayCopy(ctx, out.data(), outLen);
}

JSValue jsRsaPublicKeyFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (argc < 1) return throwCodedError(ctx, "invalid_argument", "rsaPublicKey requires a PEM key");
  const std::string pem = jsToStd(ctx, argv[0]);
  PkeyPtr pkey = rsaPublicKeyFromPem(pem);
  if (!pkey) return throwCodedError(ctx, "invalid_argument", "invalid RSA public key");
  BIGNUM* modulus = nullptr;
  BIGNUM* exponent = nullptr;
  if (EVP_PKEY_get_bn_param(pkey.get(), OSSL_PKEY_PARAM_RSA_N, &modulus) != 1 ||
      EVP_PKEY_get_bn_param(pkey.get(), OSSL_PKEY_PARAM_RSA_E, &exponent) != 1 ||
      !modulus || !exponent) {
    BN_free(modulus);
    BN_free(exponent);
    return throwCodedError(ctx, "invalid_argument", "RSA public key has no modulus or exponent");
  }
  BnPtr modulusPtr(modulus);
  BnPtr exponentPtr(exponent);
  std::vector<unsigned char> n(static_cast<size_t>(BN_num_bytes(modulusPtr.get())));
  std::vector<unsigned char> e(static_cast<size_t>(BN_num_bytes(exponentPtr.get())));
  BN_bn2bin(modulusPtr.get(), n.data());
  BN_bn2bin(exponentPtr.get(), e.data());
  JSValue result = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, result, "modulus", JS_NewUint8ArrayCopy(ctx, n.data(), n.size()));
  JS_SetPropertyStr(ctx, result, "exponent", JS_NewUint8ArrayCopy(ctx, e.data(), e.size()));
  return result;
}

JSValue jsGzipFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, bool ungzip) {
  if (argc < 1) return throwCodedError(ctx, "invalid_argument", "gzip input is required");
  std::string input;
  JSValue err = cryptoBytesArg(ctx, argv[0], input);
  if (!JS_IsUndefined(err)) return err;
  if (input.size() > 16 * 1024 * 1024) return throwCodedError(ctx, "invalid_argument", "gzip input is too large");
  if (!ungzip) {
    uLongf bound = compressBound(static_cast<uLong>(input.size()));
    std::vector<unsigned char> out(static_cast<size_t>(bound) + 18);
    z_stream z{};
    if (deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
      return throwCodedError(ctx, "crypto_error", "gzip initialization failed");
    }
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    z.avail_in = static_cast<uInt>(input.size());
    z.next_out = out.data();
    z.avail_out = static_cast<uInt>(out.size());
    int rc = deflate(&z, Z_FINISH);
    deflateEnd(&z);
    if (rc != Z_STREAM_END) return throwCodedError(ctx, "crypto_error", "gzip failed");
    out.resize(z.total_out);
    return JS_NewUint8ArrayCopy(ctx, out.data(), out.size());
  }
  std::vector<unsigned char> out(std::max<size_t>(1024, input.size() * 2));
  for (;;) {
    z_stream z{};
    if (inflateInit2(&z, 15 + 16) != Z_OK) return throwCodedError(ctx, "crypto_error", "gunzip initialization failed");
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    z.avail_in = static_cast<uInt>(input.size());
    z.next_out = out.data();
    z.avail_out = static_cast<uInt>(out.size());
    int rc = inflate(&z, Z_FINISH);
    size_t produced = z.total_out;
    inflateEnd(&z);
    if (rc == Z_STREAM_END) {
      out.resize(produced);
      return JS_NewUint8ArrayCopy(ctx, out.data(), out.size());
    }
    if (rc == Z_BUF_ERROR && out.size() < 16 * 1024 * 1024) {
      out.resize(std::min<size_t>(out.size() * 2, 16 * 1024 * 1024));
      continue;
    }
    return throwCodedError(ctx, "crypto_error", "gunzip failed or output is too large");
  }
}
JSValue jsGzipFn(JSContext* ctx, JSValueConst thisV, int argc, JSValueConst* argv) {
  return jsGzipFn(ctx, thisV, argc, argv, false);
}
JSValue jsGunzipFn(JSContext* ctx, JSValueConst thisV, int argc, JSValueConst* argv) {
  return jsGzipFn(ctx, thisV, argc, argv, true);
}

static JSClassID kJsSocketClassId = 0;

JsSocketState* socketFromThis(JSContext* ctx, JSValueConst thisV) {
  if (!JS_IsObject(thisV) || kJsSocketClassId == 0) return nullptr;
  return static_cast<JsSocketState*>(JS_GetOpaque2(ctx, thisV, kJsSocketClassId));
}

void startSocketReader(const std::shared_ptr<JsSocketState>& state) {
  if (!state || state->readerStarted.exchange(true)) return;
  constexpr size_t kSocketBufferLimit = 1024 * 1024;
  std::thread([state]() {
    std::array<char, 16384> buffer{};
    while (!state->closed.load()) {
      size_t available = 0;
      {
        std::unique_lock<std::mutex> lock(state->pauseMutex);
        state->pauseCondition.wait(lock, [&]() {
          return state->closed.load() || state->pendingBytes.load() < kSocketBufferLimit;
        });
        if (state->closed.load()) return;
        available = kSocketBufferLimit - state->pendingBytes.load();
      }
      boost::system::error_code ec;
      size_t n = state->socket->read_some(
          boost::asio::buffer(buffer, std::min(buffer.size(), available)), ec);
      if (n > 0) {
        state->pendingBytes.fetch_add(n);
        if (auto owner = state->owner.lock()) {
          owner->enqueueSocketEvent({state, nullptr, std::string(buffer.data(), n), {}, false});
        }
      }
      if (ec) {
        state->closed.store(true);
        if (auto owner = state->owner.lock()) {
          owner->enqueueSocketEvent({state, nullptr, {},
                                     ec == boost::asio::error::eof ? std::string() : ec.message(),
                                     true});
        }
        return;
      }
    }
  }).detach();
}

JSValue jsSocketCloseFn(JSContext* ctx, JSValueConst thisV, int, JSValueConst*) {
  auto* state = socketFromThis(ctx, thisV);
  if (!state) return throwCodedError(ctx, "invalid_socket", "invalid socket");
  state->closeNative();
  if (!state->closeNotified.exchange(true) && !JS_IsUndefined(state->onClose)) {
    JSValue r = JS_Call(ctx, state->onClose, JS_UNDEFINED, 0, nullptr);
    JS_FreeValue(ctx, r);
  }
  return JS_UNDEFINED;
}

JSValue jsSocketWriteFn(JSContext* ctx, JSValueConst thisV, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  auto* state = socketFromThis(ctx, thisV);
  if (!impl || !state) return throwCodedError(ctx, "invalid_socket", "invalid socket");
  if (argc < 1) return throwCodedError(ctx, "invalid_argument", "write data is required");
  std::string data;
  if (!bytesOfJsValue(ctx, argv[0], data) || data.size() > 1024 * 1024) {
    return throwCodedError(ctx, "invalid_argument", "write data must be at most 1 MiB of bytes");
  }
  if (state->closed.load()) return throwCodedError(ctx, "socket_closed", "socket is closed");
  if (state->pendingWriteBytes.fetch_add(data.size()) + data.size() > 1024 * 1024) {
    state->pendingWriteBytes.fetch_sub(data.size());
    return throwCodedError(ctx, "backpressure", "socket write buffer is full");
  }
  JSValue resolving[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  auto fs = std::make_shared<JsFetchState>();
  fs->resolve = resolving[0];
  fs->reject = resolving[1];
  fs->promiseObj = JS_DupValue(ctx, promise);
  fs->ownerCall = impl->activeCall.load();
  {
    std::lock_guard<std::mutex> lock(impl->fetchMutex);
    fs->id = impl->nextFetchId++;
    impl->fetches.push_back(fs);
  }
  std::weak_ptr<PluginJsRuntime::Impl> weakOwner = impl->weak_from_this();
  std::weak_ptr<JsFetchState> weakFetch = fs;
  fs->resumeFn = [weakOwner, weakFetch](const Json::Value& result) {
    if (auto owner = weakOwner.lock()) {
      if (auto fetch = weakFetch.lock()) {
        if (!owner->shuttingDown.load()) owner->enqueueResume(fetch, result);
      }
    }
  };
  auto sharedState = state->shared_from_this();
  auto socket = sharedState->socket;
  std::thread([sharedState, socket, data = std::move(data), fs]() {
    std::lock_guard<std::mutex> lock(sharedState->writeMutex);
    boost::system::error_code ec;
    boost::asio::write(*socket, boost::asio::buffer(data), ec);
    sharedState->pendingWriteBytes.fetch_sub(data.size());
    Json::Value result(Json::objectValue);
    if (ec) {
      result["error"] = ec.message();
      sharedState->closeNative();
      if (auto owner = sharedState->owner.lock()) {
        owner->enqueueSocketEvent({sharedState, nullptr, {}, ec.message(), true});
      }
    } else {
      result["__write_ok"] = true;
    }
    fs->resume(result);
  }).detach();
  return promise;
}

JSValue jsSocketReadFn(JSContext* ctx, JSValueConst thisV, int, JSValueConst*) {
  auto* state = socketFromThis(ctx, thisV);
  if (!state) return throwCodedError(ctx, "invalid_socket", "invalid socket");
  JSValue resolving[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  if (!state->buffered.empty()) {
    std::string data = std::move(state->buffered.front());
    state->buffered.pop_front();
    state->bufferedBytes -= data.size();
    state->pendingBytes.fetch_sub(data.size());
    state->pauseCondition.notify_all();
    JSValue value = JS_NewUint8ArrayCopy(ctx, reinterpret_cast<const uint8_t*>(data.data()), data.size());
    JSValue r = JS_Call(ctx, resolving[0], JS_UNDEFINED, 1, &value);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, value);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    return promise;
  }
  if (state->closed.load()) {
    JSValue value = JS_NULL;
    JSValue r = JS_Call(ctx, resolving[0], JS_UNDEFINED, 1, &value);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    return promise;
  }
  if (!JS_IsUndefined(state->readResolve)) {
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    JS_FreeValue(ctx, promise);
    return throwCodedError(ctx, "invalid_state", "only one pending read is allowed");
  }
  state->readResolve = resolving[0];
  state->readReject = resolving[1];
  return promise;
}

JSValue jsSocketOnDataFn(JSContext* ctx, JSValueConst thisV, int argc, JSValueConst* argv) {
  auto* state = socketFromThis(ctx, thisV);
  if (!state) return throwCodedError(ctx, "invalid_socket", "invalid socket");
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return throwCodedError(ctx, "invalid_argument", "onData callback is required");
  }
  if (!JS_IsUndefined(state->onData)) JS_FreeValue(ctx, state->onData);
  state->onData = JS_DupValue(ctx, argv[0]);
  return JS_UNDEFINED;
}

JSValue jsSocketOnErrorFn(JSContext* ctx, JSValueConst thisV, int argc, JSValueConst* argv) {
  auto* state = socketFromThis(ctx, thisV);
  if (!state || argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return throwCodedError(ctx, "invalid_argument", "onError callback is required");
  }
  if (!JS_IsUndefined(state->onError)) JS_FreeValue(ctx, state->onError);
  state->onError = JS_DupValue(ctx, argv[0]);
  return JS_UNDEFINED;
}

JSValue jsSocketOnCloseFn(JSContext* ctx, JSValueConst thisV, int argc, JSValueConst* argv) {
  auto* state = socketFromThis(ctx, thisV);
  if (!state || argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return throwCodedError(ctx, "invalid_argument", "onClose callback is required");
  }
  if (!JS_IsUndefined(state->onClose)) JS_FreeValue(ctx, state->onClose);
  state->onClose = JS_DupValue(ctx, argv[0]);
  return JS_UNDEFINED;
}

JSValue makeSocketObject(JSContext* ctx, const std::shared_ptr<JsSocketState>& state) {
  JSValue obj = JS_NewObjectClass(ctx, kJsSocketClassId);
  if (JS_IsException(obj)) return obj;
  JS_SetOpaque(obj, state.get());
  JS_SetPropertyStr(ctx, obj, "write", JS_NewCFunction(ctx, jsSocketWriteFn, "write", 1));
  JS_SetPropertyStr(ctx, obj, "read", JS_NewCFunction(ctx, jsSocketReadFn, "read", 0));
  JS_SetPropertyStr(ctx, obj, "onData", JS_NewCFunction(ctx, jsSocketOnDataFn, "onData", 1));
  JS_SetPropertyStr(ctx, obj, "onError", JS_NewCFunction(ctx, jsSocketOnErrorFn, "onError", 1));
  JS_SetPropertyStr(ctx, obj, "onClose", JS_NewCFunction(ctx, jsSocketOnCloseFn, "onClose", 1));
  JS_SetPropertyStr(ctx, obj, "close", JS_NewCFunction(ctx, jsSocketCloseFn, "close", 0));
  return obj;
}

JSValue jsNetConnectFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (argc < 1 || !JS_IsObject(argv[0])) {
    return throwCodedError(ctx, "invalid_argument", "net.connect requires an options object");
  }
  JSValue hv = JS_GetPropertyStr(ctx, argv[0], "host");
  JSValue pv = JS_GetPropertyStr(ctx, argv[0], "port");
  std::string host = jsToStd(ctx, hv);
  int port = static_cast<int>(jsInt(ctx, pv, -1));
  JS_FreeValue(ctx, hv);
  JS_FreeValue(ctx, pv);
  if (host.empty() || host.size() > 253 || port < 1 || port > 65535 ||
      !hostAllowed(host, impl->services.netAllowlist) ||
      (!impl->services.allowPrivate && isPrivateHostLiteral(host))) {
    return throwCodedError(ctx, "network_denied", "socket target is not allowed");
  }
  int timeoutMs = impl->services.defaultFetchTimeoutMs;
  JSValue tv = JS_GetPropertyStr(ctx, argv[0], "timeoutMs");
  if (JS_IsNumber(tv)) timeoutMs = static_cast<int>(jsInt(ctx, tv, timeoutMs));
  JS_FreeValue(ctx, tv);
  timeoutMs = std::max(1, std::min(timeoutMs, 120000));
  std::string proxyHost;
  int proxyPort = 0;
  std::string proxyType;
  JSValue proxy = JS_GetPropertyStr(ctx, argv[0], "proxy");
  if (JS_IsObject(proxy) && !JS_IsNull(proxy)) {
    JSValue pHv = JS_GetPropertyStr(ctx, proxy, "host");
    JSValue pPv = JS_GetPropertyStr(ctx, proxy, "port");
    JSValue pTv = JS_GetPropertyStr(ctx, proxy, "type");
    proxyHost = jsToStd(ctx, pHv);
    proxyPort = static_cast<int>(jsInt(ctx, pPv, -1));
    proxyType = toLower(jsToStd(ctx, pTv));
    JS_FreeValue(ctx, pHv); JS_FreeValue(ctx, pPv); JS_FreeValue(ctx, pTv);
  }
  JS_FreeValue(ctx, proxy);
  if (!proxyHost.empty() && (proxyPort < 1 || proxyPort > 65535 ||
      (proxyType != "http" && proxyType != "http_connect" &&
       proxyType != "socks5" && proxyType != "mtproxy") ||
      !hostAllowed(proxyHost, impl->services.netAllowlist) ||
      (!impl->services.allowPrivate && isPrivateHostLiteral(proxyHost)))) {
    return throwCodedError(ctx, "network_denied", "socket proxy is not allowed");
  }
  {
    std::lock_guard<std::mutex> lock(impl->socketMutex);
    if (static_cast<int>(impl->sockets.size() + impl->pendingConnects.size()) >=
        impl->services.maxSockets) {
      return throwCodedError(ctx, "resource_exhausted", "plugin socket limit reached");
    }
  }
  JSValue resolving[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  auto connect = std::make_shared<JsConnectState>();
  connect->resolve = resolving[0]; connect->reject = resolving[1]; connect->owner = impl->weak_from_this();
  {
    std::lock_guard<std::mutex> lock(impl->socketMutex);
    impl->pendingConnects.push_back(connect);
  }
  auto weakOwner = impl->weak_from_this();
  std::thread([connect, weakOwner, host, port, proxyHost, proxyPort, proxyType, timeoutMs]() {
    try {
      auto started = std::chrono::steady_clock::now();
      auto expired = [&]() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - started)
                   .count() >= timeoutMs;
      };
      std::shared_ptr<boost::asio::ip::tcp::socket> socket;
      auto io = std::make_shared<boost::asio::io_context>();
      socket = std::make_shared<boost::asio::ip::tcp::socket>(*io);
      boost::asio::ip::tcp::resolver resolver(*io);
      boost::system::error_code ec;
      if (expired()) throw std::runtime_error("socket connect timeout");
      auto results = resolver.resolve(proxyHost.empty() ? host : proxyHost,
                                      std::to_string(proxyHost.empty() ? port : proxyPort), ec);
      if (ec) throw std::runtime_error(ec.message());
      if (expired()) throw std::runtime_error("socket connect timeout");
      boost::asio::connect(*socket, results, ec);
      if (ec) throw std::runtime_error(ec.message());
      if (expired()) throw std::runtime_error("socket connect timeout");
      if (!proxyHost.empty() && (proxyType == "http" || proxyType == "http_connect")) {
        std::string request = "CONNECT " + host + ":" + std::to_string(port) +
                              " HTTP/1.1\r\nHost: " + host + ":" + std::to_string(port) +
                              "\r\nConnection: keep-alive\r\n\r\n";
        boost::asio::write(*socket, boost::asio::buffer(request), ec);
        if (ec) throw std::runtime_error(ec.message());
        std::string head; std::array<char, 1024> b{};
        while (head.find("\r\n\r\n") == std::string::npos && head.size() < 65536) {
          if (expired()) throw std::runtime_error("socket proxy handshake timeout");
          size_t n = socket->read_some(boost::asio::buffer(b), ec);
          if (ec) throw std::runtime_error(ec.message());
          head.append(b.data(), n);
        }
        if (head.size() >= 65536 || head.find(" 200 ") == std::string::npos) {
          throw std::runtime_error("proxy CONNECT rejected");
        }
      }
      if (auto owner = weakOwner.lock()) {
        auto state = std::make_shared<JsSocketState>();
        state->owner = weakOwner; state->io = io; state->socket = socket;
        state->generation = owner->socketGeneration;
        owner->enqueueSocketEvent({state, connect, {}, {}, false});
      }
    } catch (const std::exception& e) {
      if (auto owner = weakOwner.lock()) owner->enqueueSocketEvent({nullptr, connect, {}, e.what(), true});
    }
  }).detach();
  return promise;
}

void pumpSocketEvents(PluginJsRuntime::Impl* impl) {
  std::vector<JsSocketEvent> events;
  {
    std::lock_guard<std::mutex> lock(impl->socketEventMutex);
    events.swap(impl->pendingSocketEvents);
  }
  JSContext* ctx = impl->ctx;
  for (auto& event : events) {
    if (event.connect) {
      auto connect = event.connect;
      if (connect->done.exchange(true)) continue;
      if (event.socket && event.error.empty() && event.socket->generation == impl->socketGeneration && !impl->shuttingDown.load()) {
        {
          std::lock_guard<std::mutex> lock(impl->socketMutex);
          impl->sockets.push_back(event.socket);
        }
        startSocketReader(event.socket);
        JSValue obj = makeSocketObject(ctx, event.socket);
        JSValue r = JS_Call(ctx, connect->resolve, JS_UNDEFINED, 1, &obj);
        JS_FreeValue(ctx, r); JS_FreeValue(ctx, obj);
      } else {
        JSValue e = JS_NewError(ctx);
        JS_SetPropertyStr(ctx, e, "message", JS_NewString(ctx, event.error.empty() ? "socket closed" : event.error.c_str()));
        JS_SetPropertyStr(ctx, e, "code", JS_NewString(ctx, "socket_error"));
        JSValue r = JS_Call(ctx, connect->reject, JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, r); JS_FreeValue(ctx, e);
      }
      JS_FreeValue(ctx, connect->resolve); JS_FreeValue(ctx, connect->reject);
      connect->resolve = JS_UNDEFINED; connect->reject = JS_UNDEFINED;
      {
        std::lock_guard<std::mutex> lock(impl->socketMutex);
        for (auto it = impl->pendingConnects.begin(); it != impl->pendingConnects.end(); ++it) {
          if (it->get() == connect.get()) {
            impl->pendingConnects.erase(it);
            break;
          }
        }
      }
      continue;
    }
    auto state = event.socket;
    if (!state || state->generation != impl->socketGeneration) continue;
    if (!event.data.empty()) {
      if (!JS_IsUndefined(state->readResolve)) {
        JSValue value = JS_NewUint8ArrayCopy(ctx, reinterpret_cast<const uint8_t*>(event.data.data()), event.data.size());
        JSValue r = JS_Call(ctx, state->readResolve, JS_UNDEFINED, 1, &value);
        JS_FreeValue(ctx, r); JS_FreeValue(ctx, value);
        JS_FreeValue(ctx, state->readResolve); JS_FreeValue(ctx, state->readReject);
        state->readResolve = JS_UNDEFINED; state->readReject = JS_UNDEFINED;
        state->pendingBytes.fetch_sub(event.data.size());
        state->pauseCondition.notify_all();
      } else if (!JS_IsUndefined(state->onData)) {
        JSValue value = JS_NewUint8ArrayCopy(ctx, reinterpret_cast<const uint8_t*>(event.data.data()), event.data.size());
        JSValue r = JS_Call(ctx, state->onData, JS_UNDEFINED, 1, &value);
        JS_FreeValue(ctx, r); JS_FreeValue(ctx, value);
        state->pendingBytes.fetch_sub(event.data.size());
        state->pauseCondition.notify_all();
      } else {
        state->bufferedBytes += event.data.size();
        state->buffered.push_back(std::move(event.data));
      }
    }
    if (event.eof) {
      state->closed.store(true);
      if (!state->closeNotified.exchange(true)) {
        if (!event.error.empty() && !JS_IsUndefined(state->onError)) {
          JSValue e = JS_NewError(ctx);
          JS_SetPropertyStr(ctx, e, "message", JS_NewString(ctx, event.error.c_str()));
          JSValue r = JS_Call(ctx, state->onError, JS_UNDEFINED, 1, &e);
          JS_FreeValue(ctx, r); JS_FreeValue(ctx, e);
        }
        if (!JS_IsUndefined(state->onClose)) {
          JSValue r = JS_Call(ctx, state->onClose, JS_UNDEFINED, 0, nullptr);
          JS_FreeValue(ctx, r);
        }
      }
      if (!JS_IsUndefined(state->readResolve)) {
        JSValue value = JS_NULL;
        JSValue r = JS_Call(ctx, state->readResolve, JS_UNDEFINED, 1, &value);
        JS_FreeValue(ctx, r); JS_FreeValue(ctx, state->readResolve); JS_FreeValue(ctx, state->readReject);
        state->readResolve = JS_UNDEFINED; state->readReject = JS_UNDEFINED;
      }
    }
  }
}

JSValue jsLogFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int magic) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  std::string msg;
  for (int i = 0; i < argc; ++i) {
    if (i > 0) msg += " ";
    msg += jsToStd(ctx, argv[i]);
  }
  if (impl->services.log) impl->services.log(magic, sanitizeForLog(msg, 1024));
  return JS_UNDEFINED;
}

JSValue jsMetricFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  std::string name = argc > 0 ? jsToStd(ctx, argv[0]) : std::string();
  double value = argc > 1 ? jsNumber(ctx, argv[1]) : 1.0;
  if (impl->services.log) {
    impl->services.log(0, "metric " + sanitizeForLog(name, 128) + "=" + std::to_string(value));
  }
  return JS_UNDEFINED;
}

JSValue jsConfigFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (argc == 0) return jsonToJs(ctx, impl->services.config);
  std::string key = jsToStd(ctx, argv[0]);
  if (!impl->services.config.isObject() || !impl->services.config.isMember(key)) {
    return JS_UNDEFINED;
  }
  return jsonToJs(ctx, impl->services.config[key]);
}

JSValue jsSecretFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  std::string name = argc > 0 ? jsToStd(ctx, argv[0]) : std::string();
  bool found = false;
  std::string plain;
  if (auto secrets = impl->services.secrets.lock()) {
    secrets->resolve(impl->services.pluginId, name, plain, found);
  }
  if (!found) {
    return throwCodedError(ctx, "secret_not_found", "secret not found: " + name);
  }
  std::vector<std::string> hosts, schemes;
  auto bit = impl->services.secretBindings.find(name);
  if (bit != impl->services.secretBindings.end()) {
    hosts = bit->second.hosts;
    schemes = bit->second.schemes;
  }
  JSValue ref =
      impl->getOrNewNamedSecretRef(ctx, name, plain, std::move(hosts), std::move(schemes));
  if (JS_IsException(ref)) {
    JSValue old = JS_GetException(ctx);
    JS_FreeValue(ctx, old);
    return throwCodedError(ctx, "resource_exhausted", "too many open secret handles");
  }
  return ref;
}

// Resolves a secret reference object to its plaintext (only used internally
// when copying header values for fetch).
struct SecretBindingView {
  std::vector<std::string> hosts;
  std::vector<std::string> schemes;
  // True for a secret that may only go to the given hosts/schemes; a binding
  // with empty hosts means "the plugin net_allowlist" and empty schemes means
  // "https only (or any scheme with allow_private)".
  bool requireHttpsByDefault = true;
  // Derived bindings (task auth_value): exact host match only; no pattern
  // interpretation, and pattern-shaped entries fail closed.
  bool exactHosts = false;
};

bool resolveSecretRef(JSContext* ctx, PluginJsRuntime::Impl* impl, JSValueConst val,
                      std::string& out, std::string& errCode, std::string& errMsg,
                      std::vector<SecretBindingView>* outBindings = nullptr) {
  (void)ctx;
  if (!JS_IsObject(val) || JS_IsNull(val)) return false;
  // Only an object created and registered by this runtime is a secret handle.
  // A plain/forged/cloned object with any property shape is rejected.
  auto it = impl->secretRefIndex.find(JS_VALUE_GET_PTR(val));
  if (it == impl->secretRefIndex.end()) {
    errCode = "secret_not_found";
    errMsg = "secret reference not resolved";
    return true;
  }
  const auto& ref = impl->secretRefs[it->second];
  out = ref.plain;
  if (outBindings) {
    SecretBindingView b;
    b.hosts = ref.allowedHosts;
    b.schemes = ref.allowedSchemes;
    b.exactHosts = ref.exactHosts;
    outBindings->push_back(std::move(b));
  }
  return true;
}

JSValue jsFetchFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  std::string url = argc > 0 ? jsToStd(ctx, argv[0]) : std::string();
  if (url.empty()) return throwCodedError(ctx, "invalid_argument", "fetch url is required");
  std::string method = "GET";
  std::map<std::string, std::string> headers;
  std::string body;
  // Binding of every secret handle referenced by this request. Each handle is
  // validated independently against the fetch target (intersection, not
  // union: A bound to a.com and B bound to b.com cannot both be sent to
  // b.com, and B's http grant cannot relax A's https-only default).
  std::vector<SecretBindingView> secretBindings;
  int timeoutMs = impl->services.defaultFetchTimeoutMs;
  if (argc > 1 && JS_IsObject(argv[1]) && !JS_IsNull(argv[1])) {
    JSValue mv = JS_GetPropertyStr(ctx, argv[1], "method");
    if (!JS_IsUndefined(mv)) method = toUpperLocal(jsToStd(ctx, mv));
    JS_FreeValue(ctx, mv);
    JSValue tv = JS_GetPropertyStr(ctx, argv[1], "timeoutMs");
    if (JS_IsNumber(tv)) timeoutMs = static_cast<int>(jsInt(ctx, tv, timeoutMs));
    JS_FreeValue(ctx, tv);
    JSValue hv = JS_GetPropertyStr(ctx, argv[1], "headers");
    if (JS_IsObject(hv) && !JS_IsNull(hv)) {
      JSPropertyEnum* tab = nullptr;
      uint32_t len = 0;
      if (JS_GetOwnPropertyNames(ctx, &tab, &len, hv, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) ==
          0) {
        for (uint32_t i = 0; i < len && i < 64; ++i) {
          const char* keyCStr = JS_AtomToCString(ctx, tab[i].atom);
          if (!keyCStr) continue;
          std::string key(keyCStr);
          JS_FreeCString(ctx, keyCStr);
          JSValue val = JS_GetProperty(ctx, hv, tab[i].atom);
          std::string value;
          std::string errCode, errMsg;
          bool wasRef = false;
          if (JS_IsObject(val) && !JS_IsNull(val)) {
            std::string secretValue;
            std::vector<SecretBindingView> sb;
            wasRef = resolveSecretRef(ctx, impl, val, secretValue, errCode, errMsg, &sb);
            if (wasRef) {
              value = secretValue;
              if (errCode != "secret_not_found") {
                for (auto& b : sb) secretBindings.push_back(std::move(b));
              }
            }
          }
          if (wasRef && errCode == "secret_not_found") {
            JS_FreeValue(ctx, val);
            JS_FreePropertyEnum(ctx, tab, len);
            JS_FreeValue(ctx, hv);
            return throwCodedError(ctx, errCode, errMsg);
          }
          if (!wasRef) value = jsToStd(ctx, val);
          JS_FreeValue(ctx, val);
          headers[key] = value;
        }
        JS_FreePropertyEnum(ctx, tab, len);
      }
    }
    JS_FreeValue(ctx, hv);
    JSValue bv = JS_GetPropertyStr(ctx, argv[1], "body");
    if (!JS_IsUndefined(bv) && !JS_IsNull(bv)) {
      if (JS_IsObject(bv) && !JS_IsNull(bv)) {
        std::string errCode, errMsg;
        std::string secretValue;
        std::vector<SecretBindingView> sb;
        if (resolveSecretRef(ctx, impl, bv, secretValue, errCode, errMsg, &sb)) {
          if (errCode == "secret_not_found") {
            JS_FreeValue(ctx, bv);
            return throwCodedError(ctx, errCode, errMsg);
          }
          body = secretValue;
          for (auto& b : sb) secretBindings.push_back(std::move(b));
        } else if (!bytesOfJsValue(ctx, bv, body)) {
          body = dumpJson(jsToJson(ctx, bv));
        }
      } else if (!bytesOfJsValue(ctx, bv, body)) {
        body = dumpJson(jsToJson(ctx, bv));
      }
    }
    JS_FreeValue(ctx, bv);
  }

  std::string scheme, host, path, err;
  int port = 0;
  if (!parseHttpUrl(url, scheme, host, port, path, err)) {
    return throwCodedError(ctx, "invalid_url", "invalid fetch url: " + err);
  }
  if (scheme != "http" && scheme != "https") {
    return throwCodedError(ctx, "invalid_url", "fetch url must be http(s)");
  }
  for (const auto& h : headers) {
    if (!isValidHeaderField(h.first, h.second)) {
      return throwCodedError(ctx, "invalid_argument", "invalid outbound header");
    }
  }
  if (!impl->services.fetchHttp) {
    return throwCodedError(ctx, "fetch_unavailable", "fetch is unavailable");
  }
  JSValue resolving[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  auto fs = std::make_shared<JsFetchState>();
  fs->resolve = resolving[0];
  fs->reject = resolving[1];
  fs->promiseObj = JS_DupValue(ctx, promise);
  fs->ownerCall = impl->activeCall.load();
  {
    std::lock_guard<std::mutex> lock(impl->fetchMutex);
    fs->id = impl->nextFetchId++;
    impl->fetches.push_back(fs);
  }
  // Capture a weak reference to Impl (not a raw pointer): a detached fetch
  // thread completing after the runtime was orphaned/finalized must drop the
  // result instead of dereferencing freed Impl memory.
  std::weak_ptr<PluginJsRuntime::Impl> weakOwner = impl->weak_from_this();
  std::weak_ptr<JsFetchState> weakFetch = fs;
  fs->resumeFn = [weakOwner, weakFetch](const Json::Value& result) {
    // Runs on the host fetch thread: marshal completion onto the JS thread via
    // the runtime owner callback.
    if (auto owner = weakOwner.lock()) {
      if (auto fetch = weakFetch.lock()) {
        if (owner->shuttingDown.load()) return;
        owner->enqueueResume(fetch, result);
      }
    }
  };
  // Clamp the fetch timeout to the active call deadline (hook phases have
  // js_timeout_ms; awaiting fetch inside a hook cannot outlive the hook) and to
  // a hard ceiling so a fire-and-forget fetch cannot occupy the fetch thread
  // indefinitely.
  int64_t d = impl->deadlineMs.load();
  if (d > 0) {
    // Always clamp to the remaining call deadline, even when it is already
    // past: a fetch started after the deadline must not get a fresh full
    // timeout (it would outlive the call it belongs to).
    int64_t remaining = d - monotonicMs();
    if (remaining < 50) remaining = 50;
    timeoutMs = static_cast<int>(std::min<int64_t>(timeoutMs, remaining));
  }
  if (timeoutMs <= 0) timeoutMs = 100;
  timeoutMs = std::min(timeoutMs, 120000);

  impl->services.fetchHttp(method, url, headers, body, timeoutMs,
                           std::static_pointer_cast<JsFetchHandle>(fs));
  return promise;
}

// Called by the host (on the JS worker thread via PluginJsWorker::post) when an
// async fetch completes. Resolves or rejects the pending promise.
void resumeFetch(PluginJsRuntime::Impl* impl, std::shared_ptr<JsFetchState> fs,
                 const Json::Value& res, bool reclaimed = false) {
  if (!impl || !impl->ctx) return;
  if (!reclaimed && fs->done.exchange(true)) return;
  // A completion requeued by the pump (out of batch budget) is already
  // claimed (`done` is true); the pump calls us with reclaimed=true so the
  // promise still settles instead of being dropped forever.
  JSContext* ctx = impl->ctx;
  // Continuation rounds get the call's configured budget (not the small
  // hook js_timeout), so a chained `await fetch(); await fetch();` in a task
  // or provider call is not cut off at 500ms per hop. Outside an active call
  // (fire-and-forget pump, ended call), only the small js_timeout applies: a
  // stale callTimeoutMs from an earlier task must not grant long budgets.
  int64_t roundBudget = impl->services.jsTimeoutMs;
  if (impl->inCall.load() && impl->callTimeoutMs > roundBudget) {
    roundBudget = std::min<int64_t>(impl->callTimeoutMs, 20000);
  }
  // Inside a fire-and-forget pump batch the batch deadline caps every resume:
  // a fresh per-resume budget would make the batch cap (8) a multiplier.
  int64_t pumpDeadline = impl->pumpDeadlineMs.load();
  if (pumpDeadline > 0) {
    int64_t remaining = pumpDeadline - monotonicMs();
    if (remaining <= 0) {
      // Out of batch budget: put the fetch back for the next pump rather than
      // running it past the batch deadline. Keep the done claim so a racing
      // duplicate resume of the same handle cannot enqueue it twice; the
      // queue holds the only remaining reference to this completion. The
      // pump passes reclaimed=true on the next attempt so it is resumed (not
      // silently dropped by the done check).
      {
        std::lock_guard<std::mutex> lock(impl->resumeMutex);
        impl->pendingResumes.emplace_back(fs, res);
      }
      return;
    }
    if (remaining < roundBudget) roundBudget = remaining;
  }
  int64_t prev = beginDeadline(impl, static_cast<int>(roundBudget));
  if (res.isObject() && res.isMember("__bytes_b64") && res["__bytes_b64"].isString()) {
    try {
      const std::string bytes = base64Decode(res["__bytes_b64"].asString());
      JSValue value = JS_NewUint8ArrayCopy(
          ctx, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
      JSValue r = JS_Call(ctx, fs->resolve, JS_UNDEFINED, 1, &value);
      JS_FreeValue(ctx, r);
      JS_FreeValue(ctx, value);
    } catch (...) {
      JSValue e = JS_NewError(ctx);
      JS_SetPropertyStr(ctx, e, "message", JS_NewString(ctx, "invalid crypto result"));
      JS_SetPropertyStr(ctx, e, "code", JS_NewString(ctx, "crypto_error"));
      JSValue r = JS_Call(ctx, fs->reject, JS_UNDEFINED, 1, &e);
      JS_FreeValue(ctx, r);
      JS_FreeValue(ctx, e);
    }
  } else if (res.isObject() && res.isMember("__write_ok")) {
    JSValue value = JS_UNDEFINED;
    JSValue r = JS_Call(ctx, fs->resolve, JS_UNDEFINED, 1, &value);
    JS_FreeValue(ctx, r);
  } else if (res.isObject() && res.isMember("error")) {
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "message", JS_NewString(ctx, res["error"].asString().c_str()));
    JS_SetPropertyStr(ctx, e, "code", JS_NewString(ctx, "fetch_error"));
    JSValue r = JS_Call(ctx, fs->reject, JS_UNDEFINED, 1, &e);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, e);
  } else {
    JSValue obj = JS_NewObject(ctx);
    int status = res.isMember("status") ? res["status"].asInt() : 0;
    JS_SetPropertyStr(ctx, obj, "status", JS_NewInt32(ctx, status));
    JS_SetPropertyStr(ctx, obj, "ok", JS_NewBool(ctx, status >= 200 && status < 300));
    JS_SetPropertyStr(ctx, obj, "headers", jsonToJs(ctx, res["headers"]));
    std::string bodyText;
    if (res.isMember("body_base64") && res["body_base64"].isString()) {
      try {
        bodyText = base64Decode(res["body_base64"].asString());
      } catch (...) {
        bodyText.clear();
      }
    }
    JS_SetPropertyStr(ctx, obj, "body", JS_NewStringLen(ctx, bodyText.data(), bodyText.size()));
    JS_SetPropertyStr(ctx, obj, "text",
                      JS_NewCFunction(
                          ctx,
                          [](JSContext* c2, JSValueConst thisV, int, JSValueConst*) -> JSValue {
                            JSValue b = JS_GetPropertyStr(c2, thisV, "body");
                            std::string s = jsToStd(c2, b);
                            JS_FreeValue(c2, b);
                            return JS_NewStringLen(c2, s.data(), s.size());
                          },
                          "text", 0));
    JS_SetPropertyStr(ctx, obj, "json",
                      JS_NewCFunction(
                          ctx,
                          [](JSContext* c2, JSValueConst thisV, int, JSValueConst*) -> JSValue {
                            JSValue b = JS_GetPropertyStr(c2, thisV, "body");
                            std::string s = jsToStd(c2, b);
                            JS_FreeValue(c2, b);
                            JSValue parsed = JS_ParseJSON(c2, s.c_str(), s.size(), "<fetch-json>");
                            if (JS_IsException(parsed)) {
                              JSValue exc = JS_GetException(c2);
                              JS_FreeValue(c2, exc);
                              return throwCodedError(c2, "invalid_json",
                                                     "response body is not valid JSON");
                            }
                            return parsed;
                          },
                          "json", 0));
    JS_SetPropertyStr(ctx, obj, "bytes",
                      JS_NewCFunction(
                          ctx,
                          [](JSContext* c2, JSValueConst thisV, int, JSValueConst*) -> JSValue {
                            JSValue b = JS_GetPropertyStr(c2, thisV, "body");
                            std::string s = jsToStd(c2, b);
                            JS_FreeValue(c2, b);
                            return JS_NewUint8ArrayCopy(
                                c2, reinterpret_cast<const uint8_t*>(s.data()), s.size());
                          },
                          "bytes", 0));
    JSValue r = JS_Call(ctx, fs->resolve, JS_UNDEFINED, 1, &obj);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, obj);
  }
  drainJobs(impl);
  // Release promise callbacks and drop the fetch state from the live list so
  // fire-and-forget fetches do not accumulate forever.
  JS_FreeValue(ctx, fs->resolve);
  JS_FreeValue(ctx, fs->reject);
  fs->resolve = JS_UNDEFINED;
  fs->reject = JS_UNDEFINED;
  if (!JS_IsUndefined(fs->promiseObj)) {
    JS_FreeValue(ctx, fs->promiseObj);
    fs->promiseObj = JS_UNDEFINED;
  }
  {
    std::lock_guard<std::mutex> lock(impl->fetchMutex);
    for (auto it = impl->fetches.begin(); it != impl->fetches.end(); ++it) {
      if (it->get() == fs.get()) {
        impl->fetches.erase(it);
        break;
      }
    }
  }
  endDeadline(impl, prev);
  // If a hook was waiting on this fetch, its timeout deadline has already
  // expired while pending; the continued job execution is bounded by this
  // call's deadline.
}


JSValue jsSetTimerFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int mode) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return throwCodedError(ctx, "invalid_argument", "callback must be a function");
  }
  int64_t delay = argc > 1 ? jsInt(ctx, argv[1], 1000) : 1000;
  if (delay < 1) delay = 1;
  auto t = std::make_unique<JsTimerState>();
  t->id = impl->nextTimerId++;
  t->dueMs = monotonicMs() + delay;
  t->intervalMs = mode == 1 ? delay : 0;
  t->oneShot = mode != 1;
  t->callback = JS_DupValue(ctx, argv[0]);
  uint64_t id = t->id;
  impl->timers.push_back(std::move(t));
  return JS_NewInt64(ctx, static_cast<int64_t>(id));
}

JSValue jsClearTimerFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (argc < 1) return JS_UNDEFINED;
  int64_t id = jsInt(ctx, argv[0], -1);
  for (auto& t : impl->timers) {
    if (t->id == static_cast<uint64_t>(id)) {
      t->cancelled = true;
      if (!t->running) {
        JS_FreeValue(ctx, t->callback);
        t->callback = JS_UNDEFINED;
      }
    }
  }
  return JS_UNDEFINED;
}

JSValue jsCronFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (argc < 2 || !JS_IsFunction(ctx, argv[1])) {
    return throwCodedError(ctx, "invalid_argument", "cron(expr, callback) requires a callback");
  }
  std::string expr = jsToStd(ctx, argv[0]);
  CronSpec spec;
  if (!parseCron(expr, spec)) {
    return throwCodedError(ctx, "invalid_argument", "cron(expr, cb): expected 5 cron fields");
  }
  int64_t wallNow = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
  int64_t nextWall = nextCronMs(spec, wallNow);
  if (nextWall <= 0) {
    return throwCodedError(ctx, "invalid_argument", "cron(expr, cb): no upcoming match");
  }
  int64_t delayMs = std::max<int64_t>(1, nextWall - wallNow);
  auto t = std::make_unique<JsTimerState>();
  t->id = impl->nextTimerId++;
  t->dueMs = monotonicMs() + delayMs;
  t->intervalMs = delayMs;
  t->cronExpr = expr;
  t->callback = JS_DupValue(ctx, argv[1]);
  uint64_t id = t->id;
  impl->timers.push_back(std::move(t));
  return JS_NewInt64(ctx, static_cast<int64_t>(id));
}

JSValue jsRegisterRouteFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (!impl->loading) {
    return throwCodedError(ctx, "lifecycle_error",
                           "registerRoute can only be called during module load");
  }
  // registerRoute(method, path, handler) or
  // registerRoute(method, path, {auth, rateLimitPerMinute, maxBodyBytes}, handler)
  int handlerIndex = argc >= 4 ? 3 : 2;
  if (argc < handlerIndex + 1 || !JS_IsFunction(ctx, argv[handlerIndex])) {
    return throwCodedError(ctx, "invalid_argument",
                           "registerRoute(method, path, [options,] handler) requires a handler");
  }
  std::string method = toUpperLocal(jsToStd(ctx, argv[0]));
  std::string path = jsToStd(ctx, argv[1]);
  if (method != "GET" && method != "POST" && method != "PUT" && method != "DELETE" &&
      method != "PATCH") {
    return throwCodedError(ctx, "invalid_argument", "unsupported HTTP method");
  }
  std::string auth = "admin";
  int rateLimitPerMinute = impl->services.routeRateLimitPerMinute;
  size_t maxBodyBytes = impl->services.routeMaxBodyBytes;
  if (argc >= 4 && JS_IsObject(argv[2]) && !JS_IsNull(argv[2])) {
    JSValue av = JS_GetPropertyStr(ctx, argv[2], "auth");
    if (!JS_IsUndefined(av)) auth = jsToStd(ctx, av);
    JS_FreeValue(ctx, av);
    JSValue rv = JS_GetPropertyStr(ctx, argv[2], "rateLimitPerMinute");
    if (JS_IsNumber(rv)) rateLimitPerMinute = static_cast<int>(jsInt(ctx, rv, rateLimitPerMinute));
    JS_FreeValue(ctx, rv);
    JSValue bv = JS_GetPropertyStr(ctx, argv[2], "maxBodyBytes");
    if (JS_IsNumber(bv)) {
      int64_t v = static_cast<int64_t>(jsInt(ctx, bv, static_cast<int>(maxBodyBytes)));
      if (v > 0 && v <= 16 * 1024 * 1024) maxBodyBytes = static_cast<size_t>(v);
    }
    JS_FreeValue(ctx, bv);
  }
  if (auth != "admin" && auth != "user" && auth != "public") {
    return throwCodedError(ctx, "invalid_argument", "route auth must be admin|user|public");
  }
  if (!impl->routeHandlers) impl->routeHandlers = std::make_unique<std::vector<JSValue>>();
  impl->routeHandlers->push_back(JS_DupValue(ctx, argv[handlerIndex]));
  Json::Value entry(Json::objectValue);
  entry["method"] = method;
  entry["path"] = path;
  entry["handler_index"] = static_cast<int>(impl->routeHandlers->size() - 1);
  entry["auth"] = auth;
  entry["rateLimitPerMinute"] = rateLimitPerMinute;
  entry["maxBodyBytes"] = static_cast<Json::UInt64>(maxBodyBytes);
  if (!impl->lifecycle["routes"].isArray())
    impl->lifecycle["routes"] = Json::Value(Json::arrayValue);
  impl->lifecycle["routes"].append(entry);
  return JS_UNDEFINED;
}

JSValue jsRegisterFrontendFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (!impl->loading) {
    return throwCodedError(ctx, "lifecycle_error",
                           "registerFrontend can only be called during module load");
  }
  Json::Value entry = argc > 0 ? jsToJson(ctx, argv[0]) : Json::Value(Json::objectValue);
  if (!impl->lifecycle["frontends"].isArray())
    impl->lifecycle["frontends"] = Json::Value(Json::arrayValue);
  impl->lifecycle["frontends"].append(entry);
  return JS_UNDEFINED;
}

JSValue jsDefineProviderFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (!impl->loading) {
    return throwCodedError(ctx, "lifecycle_error",
                           "defineProvider can only be called during module load");
  }
  if (argc < 1 || !JS_IsObject(argv[0])) {
    return throwCodedError(ctx, "invalid_argument", "defineProvider(definition) requires object");
  }
  Json::Value def(Json::objectValue);
  auto copyString = [&](const char* key) {
    JSValue v = JS_GetPropertyStr(ctx, argv[0], key);
    if (!JS_IsUndefined(v)) def[key] = jsToStd(ctx, v);
    JS_FreeValue(ctx, v);
  };
  copyString("id");
  copyString("displayName");
  copyString("protocol");
  copyString("endpointTemplate");
  {
    std::string defId = def.isMember("id") ? def["id"].asString() : std::string();
    if (defId.empty()) {
      return throwCodedError(ctx, "invalid_argument", "defineProvider requires a non-empty id");
    }
    // Reserved/built-in protocol ids cannot be claimed by a plugin, and the
    // id is namespaced under the plugin id to prevent cross-plugin hijack.
    std::string lowerId = defId;
    for (char& c : lowerId) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lowerId == "openai_chat" || lowerId == "openai_responses" ||
        lowerId == "anthropic_messages" || lowerId == "chat" || lowerId == "responses" ||
        lowerId == "anthropic") {
      return throwCodedError(ctx, "reserved_protocol",
                             "provider id '" + defId + "' is reserved for a built-in protocol");
    }
    const std::string prefix = impl->services.pluginId + ".";
    // The plugin-chosen part must not contain dots: "<pluginId>.<id>" would
    // otherwise be ambiguous between plugin "a" (id "b.c") and plugin "a.b"
    // (id "c"), letting one plugin shadow another's provider definition.
    std::string local = startsWith(defId, prefix) ? defId.substr(prefix.size()) : defId;
    if (local.empty() || local.find('.') != std::string::npos) {
      return throwCodedError(ctx, "invalid_argument",
                             "provider id must be a single segment without dots");
    }
    for (unsigned char ch : local) {
      if (!(std::isalnum(ch) || ch == '_' || ch == '-')) {
        return throwCodedError(ctx, "invalid_argument", "invalid provider id character");
      }
    }
    defId = prefix + local;
    def["id"] = defId;
    // Reject duplicate provider definitions within the same plugin.
    if (impl->lifecycle.isMember("providers") && impl->lifecycle["providers"].isArray()) {
      for (const auto& existing : impl->lifecycle["providers"]) {
        if (existing.isObject() && existing.isMember("id") && existing["id"].isString() &&
            existing["id"].asString() == defId) {
          return throwCodedError(ctx, "invalid_argument", "provider id already defined");
        }
      }
    }
  }
  JSValue custom = JS_GetPropertyStr(ctx, argv[0], "customProtocol");
  if (JS_IsBool(custom)) def["customProtocol"] = jsBool(ctx, custom);
  JS_FreeValue(ctx, custom);
  JSValue models = JS_GetPropertyStr(ctx, argv[0], "models");
  if (JS_IsArray(models)) def["models"] = jsToJson(ctx, models);
  JS_FreeValue(ctx, models);
  if (!impl->providerDefs) impl->providerDefs = std::make_unique<std::vector<JSValue>>();
  impl->providerDefs->push_back(JS_DupValue(ctx, argv[0]));
  def["def_index"] = static_cast<int>(impl->providerDefs->size() - 1);
  if (!impl->lifecycle["providers"].isArray())
    impl->lifecycle["providers"] = Json::Value(Json::arrayValue);
  impl->lifecycle["providers"].append(def);
  return JS_UNDEFINED;
}

JSValue jsRegisterTaskFormFn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (!impl->loading) {
    return throwCodedError(ctx, "lifecycle_error",
                           "registerTaskForm can only be called during module load");
  }
  if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsArray(argv[1])) {
    return throwCodedError(ctx, "invalid_argument",
                           "registerTaskForm(type, fields) requires a task type and fields array");
  }
  std::string type = jsToStd(ctx, argv[0]);
  if (type != "checkin" && type != "balance") {
    return throwCodedError(ctx, "invalid_argument",
                           "registerTaskForm type must be checkin or balance");
  }
  if (!impl->lifecycle["task_forms"].isObject()) {
    impl->lifecycle["task_forms"] = Json::Value(Json::objectValue);
  }
  if (impl->lifecycle["task_forms"].isMember(type)) {
    return throwCodedError(ctx, "invalid_argument", "task form already registered");
  }
  impl->lifecycle["task_forms"][type] = jsToJson(ctx, argv[1]);
  return JS_UNDEFINED;
}

JSValue jsReqKvGet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (!impl->activeState) return JS_NULL;
  std::string key = argc > 0 ? jsToStd(ctx, argv[0]) : std::string();
  std::string value;
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(*impl->activeState->kvMutex);
    auto& kv = impl->activeState->kv[impl->services.pluginId];
    auto it = kv.find(key);
    if (it != kv.end()) {
      value = it->second;
      found = true;
    }
  }
  if (!found) return JS_NULL;
  return JS_NewStringLen(ctx, value.data(), value.size());
}

JSValue jsReqKvSet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (!impl->activeState) {
    return throwCodedError(ctx, "lifecycle_error", "requestKv requires an active request");
  }
  std::string key = argc > 0 ? jsToStd(ctx, argv[0]) : std::string();
  std::string value = argc > 1 ? jsToStd(ctx, argv[1]) : std::string();
  if (key.empty() || key.size() > 128 || value.size() > 64 * 1024) {
    return throwCodedError(ctx, "invalid_argument", "requestKv key/value too large");
  }
  {
    std::lock_guard<std::mutex> lock(*impl->activeState->kvMutex);
    auto& map = impl->activeState->kv[impl->services.pluginId];
    constexpr size_t kMaxEntries = 256;
    constexpr size_t kMaxTotalBytes = 256 * 1024;
    size_t total = 0;
    for (const auto& kvp : map) {
      if (kvp.first == key) continue;
      total += kvp.first.size() + kvp.second.size();
    }
    total += key.size() + value.size();
    if (map.size() >= kMaxEntries && map.find(key) == map.end()) {
      return throwCodedError(ctx, "quota_exceeded", "requestKv entry limit reached");
    }
    if (total > kMaxTotalBytes) {
      return throwCodedError(ctx, "quota_exceeded", "requestKv size limit reached");
    }
    map[key] = value;
  }
  return JS_UNDEFINED;
}

JSValue jsReqKvDelete(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (!impl->activeState) return JS_UNDEFINED;
  std::string key = argc > 0 ? jsToStd(ctx, argv[0]) : std::string();
  {
    std::lock_guard<std::mutex> lock(*impl->activeState->kvMutex);
    impl->activeState->kv[impl->services.pluginId].erase(key);
  }
  return JS_UNDEFINED;
}

JSValue jsKvGet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  auto kv = impl->services.kv.lock();
  if (!kv) return JS_NULL;
  std::string key = argc > 0 ? jsToStd(ctx, argv[0]) : std::string();
  std::string out;
  auto r = kv->get(impl->services.pluginId, key, out);
  if (r == PluginKvStore::Result::Invalid) {
    return throwCodedError(ctx, "invalid_argument", "invalid kv key");
  }
  if (r != PluginKvStore::Result::Ok) return JS_NULL;
  return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue jsKvSet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  auto kv = impl->services.kv.lock();
  if (!kv) return JS_UNDEFINED;
  std::string key = argc > 0 ? jsToStd(ctx, argv[0]) : std::string();
  std::string value = argc > 1 ? jsToStd(ctx, argv[1]) : std::string();
  auto r = kv->set(impl->services.pluginId, key, value);
  if (r == PluginKvStore::Result::TooLarge) {
    return throwCodedError(ctx, "invalid_argument", "kv value too large");
  }
  if (r == PluginKvStore::Result::QuotaExceeded) {
    return throwCodedError(ctx, "kv_quota_exceeded", "plugin kv quota exceeded");
  }
  if (r != PluginKvStore::Result::Ok) {
    return throwCodedError(ctx, "invalid_argument", "invalid kv key");
  }
  return JS_UNDEFINED;
}

JSValue jsKvDelete(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  auto kv = impl->services.kv.lock();
  if (!kv) return JS_UNDEFINED;
  std::string key = argc > 0 ? jsToStd(ctx, argv[0]) : std::string();
  kv->erase(impl->services.pluginId, key);
  return JS_UNDEFINED;
}

JSValue jsKvList(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  JSValue arr = JS_NewArray(ctx);
  auto kv = impl->services.kv.lock();
  if (!kv) return arr;
  std::string prefix = argc > 0 ? jsToStd(ctx, argv[0]) : std::string();
  std::vector<std::string> keys;
  kv->list(impl->services.pluginId, prefix, keys);
  for (size_t i = 0; i < keys.size(); ++i) {
    JS_SetPropertyUint32(ctx, arr, static_cast<uint32_t>(i),
                         JS_NewStringLen(ctx, keys[i].data(), keys[i].size()));
  }
  return arr;
}

// Internal helper: returns the ctx snapshot object as JSON.
Json::Value currentCtxJson(PluginJsRuntime::Impl* impl) {
  Json::Value ctxJson(Json::objectValue);
  if (impl->hasExplicitHost && impl->explicitCtxHost.isObject()) {
    ctxJson = impl->explicitCtxHost;
  }
  if (impl->activeState) {
    const PluginRequestMeta& m = impl->activeMeta;
    ctxJson["requestId"] = m.requestId;
    ctxJson["model"] = m.model;
    ctxJson["protocol"] = m.protocol;
    ctxJson["stream"] = m.stream;
    if (!m.sessionId.empty()) ctxJson["sessionId"] = m.sessionId;
    if (!m.userId.empty()) ctxJson["userId"] = m.userId;
  }
  return ctxJson;
}

JSValue jsCtxSnapshotFn(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  return jsonToJs(ctx, currentCtxJson(impl));
}

// host.* async calls: magic selects the call.
JSValue jsHostCall(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int magic) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  Json::Value args(Json::arrayValue);
  for (int i = 0; i < argc; ++i) args.append(jsToJson(ctx, argv[i]));
  Json::Value res = Json::Value(Json::nullValue);
  if (impl->services.hostCall) res = impl->services.hostCall(magic, args);
  JSValue v = jsonToJs(ctx, res);
  JSValue p = makeResolvedPromise(ctx, v);
  JS_FreeValue(ctx, v);
  return p;
}

JSValue jsPluginCall(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* impl = implOf(ctx);
  if (!impl) return JS_UNDEFINED;
  if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsString(argv[1])) {
    return throwCodedError(ctx, "invalid_argument", "plugin.call requires plugin id and method");
  }
  const char* target = JS_ToCString(ctx, argv[0]);
  const char* method = JS_ToCString(ctx, argv[1]);
  Json::Value args = argc >= 3 ? jsToJson(ctx, argv[2]) : Json::Value(Json::nullValue);
  int timeoutMs = 0;
  if (argc >= 4 && JS_IsObject(argv[3]) && !JS_IsNull(argv[3])) {
    JSValue tv = JS_GetPropertyStr(ctx, argv[3], "timeoutMs");
    if (JS_IsNumber(tv)) timeoutMs = static_cast<int>(jsInt(ctx, tv, 0));
    JS_FreeValue(ctx, tv);
  }
  std::string code, message;
  Json::Value result = impl->services.pluginCall
                           ? impl->services.pluginCall(target ? target : "", method ? method : "",
                                                       args, timeoutMs, code, message)
                           : Json::Value(Json::nullValue);
  if (target) JS_FreeCString(ctx, target);
  if (method) JS_FreeCString(ctx, method);
  if (!code.empty()) return throwCodedError(ctx, code, message);
  return jsonToJs(ctx, result);
}

// A deliberately small Node-compatible surface for plugin bundles. It keeps
// binary and crypto-heavy packages portable without exposing filesystem,
// process, or arbitrary network primitives.
const char kNodeCompatBootstrap[] = R"MRNODE(
(function (root) {
  function utf8Encode(value) {
    var text = String(value);
    if (typeof TextEncoder === "function") return new TextEncoder().encode(text);
    var escaped = unescape(encodeURIComponent(text));
    var out = new Uint8Array(escaped.length);
    for (var i = 0; i < escaped.length; ++i) out[i] = escaped.charCodeAt(i);
    return out;
  }

  function utf8Decode(value) {
    if (typeof TextDecoder === "function") return new TextDecoder("utf-8").decode(value);
    var escaped = "";
    for (var i = 0; i < value.length; ++i) escaped += String.fromCharCode(value[i]);
    try { return decodeURIComponent(escape(escaped)); } catch (_) { return escaped; }
  }

  var base64Chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  function base64Encode(value) {
    var out = "";
    for (var i = 0; i < value.length; i += 3) {
      var a = value[i];
      var b = i + 1 < value.length ? value[i + 1] : 0;
      var c = i + 2 < value.length ? value[i + 2] : 0;
      out += base64Chars[a >> 2];
      out += base64Chars[((a & 3) << 4) | (b >> 4)];
      out += i + 1 < value.length ? base64Chars[((b & 15) << 2) | (c >> 6)] : "=";
      out += i + 2 < value.length ? base64Chars[c & 63] : "=";
    }
    return out;
  }

  function base64Decode(value) {
    var text = String(value).replace(/[^A-Za-z0-9+/=_-]/g, "").replace(/-/g, "+").replace(/_/g, "/");
    while (text.length % 4) text += "=";
    var out = [];
    for (var i = 0; i < text.length; i += 4) {
      var a = base64Chars.indexOf(text[i]);
      var b = base64Chars.indexOf(text[i + 1]);
      var c = text[i + 2] === "=" ? 0 : base64Chars.indexOf(text[i + 2]);
      var d = text[i + 3] === "=" ? 0 : base64Chars.indexOf(text[i + 3]);
      if (a < 0 || b < 0 || c < 0 || d < 0) throw new TypeError("Invalid base64 string");
      out.push((a << 2) | (b >> 4));
      if (text[i + 2] !== "=") out.push(((b & 15) << 4) | (c >> 2));
      if (text[i + 3] !== "=") out.push(((c & 3) << 6) | d);
    }
    return new Uint8Array(out);
  }

  function hexDecode(value) {
    var text = String(value);
    if ((text.length & 1) !== 0 || !/^[0-9a-f]*$/i.test(text)) throw new TypeError("Invalid hex string");
    var out = new Uint8Array(text.length / 2);
    for (var i = 0; i < out.length; ++i) out[i] = parseInt(text.slice(i * 2, i * 2 + 2), 16);
    return out;
  }

  function toBytes(value, encoding) {
    if (typeof value === "string") {
      var name = String(encoding || "utf8").toLowerCase();
      if (name === "utf8" || name === "utf-8") return utf8Encode(value);
      if (name === "hex") return hexDecode(value);
      if (name === "base64" || name === "base64url") return base64Decode(value);
      if (name === "latin1" || name === "binary" || name === "ascii") {
        var out = new Uint8Array(value.length);
        for (var i = 0; i < value.length; ++i) out[i] = value.charCodeAt(i) & 255;
        return out;
      }
      throw new TypeError("Unknown encoding: " + name);
    }
    if (value instanceof ArrayBuffer) {
      var offset = encoding === undefined ? 0 : Number(encoding);
      var length = arguments.length > 2 && arguments[2] !== undefined
        ? Number(arguments[2]) : value.byteLength - offset;
      return new Uint8Array(value, offset, length);
    }
    if (ArrayBuffer.isView(value)) return new Uint8Array(value.buffer, value.byteOffset, value.byteLength);
    if (Array.isArray(value)) return new Uint8Array(value);
    if (value && value.type === "Buffer" && Array.isArray(value.data)) return new Uint8Array(value.data);
    throw new TypeError("The value must be a string, ArrayBuffer, TypedArray, or array");
  }

  function wrap(value) {
    var out = new Uint8Array(value.length);
    out.set(value);
    Object.setPrototypeOf(out, Buffer.prototype);
    return out;
  }

  function Buffer(value, encoding, length) {
    return Buffer.from(value, encoding, length);
  }
  Buffer.prototype = Object.create(Uint8Array.prototype);
  Buffer.prototype.constructor = Buffer;
  Object.setPrototypeOf(Buffer, Uint8Array);
  Buffer.from = function (value, encoding, length) { return wrap(toBytes(value, encoding, length)); };
  Buffer.alloc = function (size, fill, encoding) {
    size = Number(size);
    if (!Number.isInteger(size) || size < 0 || size > 2147483647) throw new RangeError("Invalid buffer size");
    var out = wrap(new Uint8Array(size));
    if (fill !== undefined) out.fill(typeof fill === "string" ? Buffer.from(fill, encoding)[0] : Number(fill) & 255);
    return out;
  };
  Buffer.allocUnsafe = Buffer.alloc;
  Buffer.isBuffer = function (value) { return value instanceof Buffer; };
  Buffer.byteLength = function (value, encoding) {
    if (typeof value !== "string") return Buffer.from(value).byteLength;
    return toBytes(value, encoding).byteLength;
  };
  Buffer.concat = function (list, length) {
    if (!Array.isArray(list)) throw new TypeError("The list argument must be an array");
    var total = length === undefined ? 0 : Number(length);
    if (length === undefined) for (var i = 0; i < list.length; ++i) total += Buffer.from(list[i]).length;
    var out = Buffer.alloc(total);
    var offset = 0;
    for (var j = 0; j < list.length && offset < total; ++j) {
      var item = Buffer.from(list[j]);
      var count = Math.min(item.length, total - offset);
      out.set(item.subarray(0, count), offset);
      offset += count;
    }
    return out;
  };
  Buffer.compare = function (left, right) {
    left = Buffer.from(left); right = Buffer.from(right);
    var count = Math.min(left.length, right.length);
    for (var i = 0; i < count; ++i) if (left[i] !== right[i]) return left[i] < right[i] ? -1 : 1;
    return left.length === right.length ? 0 : (left.length < right.length ? -1 : 1);
  };
  Buffer.prototype.toString = function (encoding, start, end) {
    encoding = String(encoding || "utf8").toLowerCase();
    start = start === undefined ? 0 : Math.max(0, Number(start));
    end = end === undefined ? this.length : Math.min(this.length, Number(end));
    var view = this.subarray(start, end);
    if (encoding === "hex") {
      var hex = "";
      for (var i = 0; i < view.length; ++i) hex += (view[i] < 16 ? "0" : "") + view[i].toString(16);
      return hex;
    }
    if (encoding === "base64" || encoding === "base64url") {
      var encoded = base64Encode(view);
      return encoding === "base64url" ? encoded.replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/, "") : encoded;
    }
    if (encoding === "latin1" || encoding === "binary" || encoding === "ascii") {
      var text = "";
      for (var j = 0; j < view.length; ++j) text += String.fromCharCode(view[j]);
      return text;
    }
    if (encoding !== "utf8" && encoding !== "utf-8") throw new TypeError("Unknown encoding: " + encoding);
    return utf8Decode(view);
  };
  Buffer.prototype.equals = function (other) { return Buffer.compare(this, other) === 0; };
  Buffer.prototype.compare = function (other) { return Buffer.compare(this, other); };
  Buffer.prototype.slice = function (start, end) { return Buffer.from(this.subarray(start, end)); };
  Buffer.prototype.toJSON = function () { return { type: "Buffer", data: Array.prototype.slice.call(this) }; };
  Buffer.prototype.write = function (value, offset, length, encoding) {
    offset = offset === undefined ? 0 : Number(offset);
    length = length === undefined ? this.length - offset : Number(length);
    var input = Buffer.from(value, encoding);
    var count = Math.min(length, input.length, this.length - offset);
    this.set(input.subarray(0, count), offset);
    return count;
  };

  if (typeof root.Buffer !== "function") root.Buffer = Buffer;
  if (typeof root.global === "undefined") root.global = root;
  if (typeof root.process === "undefined") {
    root.process = {
      env: Object.create(null),
      platform: "quickjs",
      version: "v0.0.0-matrixrouter",
      versions: { node: "0.0.0" },
      cwd: function () { return "."; },
      nextTick: function (fn) {
        if (typeof fn !== "function") throw new TypeError("callback must be a function");
        Promise.resolve().then(fn);
      }
    };
  }
})(globalThis);
)MRNODE";

const char kNodeCryptoShim[] = R"MRNODE(
import { Buffer } from "node:buffer";
import { crypto as hostCrypto } from "matrixrouter";

function algorithmName(value) {
  return String(value).toLowerCase().replace(/-/g, "");
}
function inputBytes(value, encoding) {
  return typeof value === "string" ? Buffer.from(value, encoding) : Buffer.from(value);
}
function outputBytes(value, encoding) {
  const result = Buffer.from(value);
  return encoding ? result.toString(encoding) : result;
}
const digestFns = {
  md5: hostCrypto.md5,
  sha1: hostCrypto.sha1,
  sha224: undefined,
  sha256: hostCrypto.sha256,
  sha384: hostCrypto.sha384,
  sha512: hostCrypto.sha512,
};
const hmacFns = {
  md5: undefined,
  sha1: hostCrypto.hmacSha1,
  sha224: undefined,
  sha256: hostCrypto.hmacSha256,
  sha384: undefined,
  sha512: hostCrypto.hmacSha512,
};
function requireAlgorithm(table, value, kind) {
  const fn = table[algorithmName(value)];
  if (typeof fn !== "function") throw new Error("Unsupported " + kind + " algorithm: " + value);
  return fn;
}
function createHash(algorithm) {
  const fn = requireAlgorithm(digestFns, algorithm, "digest");
  let chunks = [];
  let finished = false;
  const hash = {
    update(value, encoding) {
      if (finished) throw new Error("Digest already called");
      chunks.push(inputBytes(value, encoding));
      return hash;
    },
    digest(encoding) {
      if (finished) throw new Error("Digest already called");
      finished = true;
      return outputBytes(fn(Buffer.concat(chunks)), encoding);
    }
  };
  return hash;
}
function createHmac(algorithm, key) {
  const fn = requireAlgorithm(hmacFns, algorithm, "HMAC");
  const keyBytes = inputBytes(key);
  let chunks = [];
  let finished = false;
  const hmac = {
    update(value, encoding) {
      if (finished) throw new Error("Digest already called");
      chunks.push(inputBytes(value, encoding));
      return hmac;
    },
    digest(encoding) {
      if (finished) throw new Error("Digest already called");
      finished = true;
      return outputBytes(fn(keyBytes, Buffer.concat(chunks)), encoding);
    }
  };
  return hmac;
}
function randomBytes(size, callback) {
  const result = Buffer.from(hostCrypto.randomBytes(size));
  if (typeof callback === "function") {
    Promise.resolve().then(() => callback(null, result));
    return undefined;
  }
  return result;
}
function randomFillSync(buffer, offset, size) {
  if (!ArrayBuffer.isView(buffer)) throw new TypeError("buffer must be a TypedArray");
  offset = offset === undefined ? 0 : Number(offset);
  size = size === undefined ? buffer.length - offset : Number(size);
  if (offset < 0 || size < 0 || offset + size > buffer.length) throw new RangeError("buffer range is invalid");
  const result = Buffer.from(hostCrypto.randomBytes(size));
  buffer.set(result, offset);
  return buffer;
}
function randomInt(maximum) {
  const max = Number(maximum);
  if (!Number.isSafeInteger(max) || max <= 0) throw new RangeError("maximum must be a positive safe integer");
  const bytes = hostCrypto.randomBytes(4);
  return ((((bytes[0] * 0x1000000) + (bytes[1] << 16) + (bytes[2] << 8) + bytes[3]) >>> 0) % max);
}
function timingSafeEqual(left, right) {
  left = Buffer.from(left); right = Buffer.from(right);
  if (left.length !== right.length) throw new RangeError("Input buffers must have the same byte length");
  let result = 0;
  for (let i = 0; i < left.length; ++i) result |= left[i] ^ right[i];
  return result === 0;
}
function getHashes() { return ["md5", "sha1", "sha256", "sha384", "sha512"]; }
function pbkdf2(password, salt, iterations, keylen, digest, callback) {
  if (algorithmName(digest || "sha512") !== "sha512") throw new Error("Only sha512 PBKDF2 is available");
  const promise = Promise.resolve(hostCrypto.pbkdf2Sha512(inputBytes(password), inputBytes(salt), iterations, keylen))
    .then((value) => Buffer.from(value));
  if (typeof callback === "function") {
    promise.then((value) => callback(null, value), (error) => callback(error));
    return undefined;
  }
  return promise;
}
function pbkdf2Sync() { throw new Error("pbkdf2Sync is unavailable in the QuickJS host"); }

const api = {
  createHash, createHmac, randomBytes, randomFillSync, randomInt,
  timingSafeEqual, getHashes, pbkdf2, pbkdf2Sync,
};
export { createHash, createHmac, randomBytes, randomFillSync, randomInt,
  timingSafeEqual, getHashes, pbkdf2, pbkdf2Sync };
export default api;
)MRNODE";

int nodeBufferModuleInit(JSContext* ctx, JSModuleDef* m) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue buffer = JS_GetPropertyStr(ctx, global, "Buffer");
  if (JS_IsException(buffer) || !JS_IsFunction(ctx, buffer)) {
    JS_FreeValue(ctx, buffer);
    JS_FreeValue(ctx, global);
    return -1;
  }
  JS_SetModuleExport(ctx, m, "Buffer", JS_DupValue(ctx, buffer));
  JS_SetModuleExport(ctx, m, "SlowBuffer", JS_DupValue(ctx, buffer));
  JS_SetModuleExport(ctx, m, "INSPECT_MAX_BYTES", JS_NewInt32(ctx, 50));
  JS_SetModuleExport(ctx, m, "kMaxLength", JS_NewInt64(ctx, 2147483647));
  JSValue defaultExport = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, defaultExport, "Buffer", JS_DupValue(ctx, buffer));
  JS_SetPropertyStr(ctx, defaultExport, "SlowBuffer", JS_DupValue(ctx, buffer));
  JS_SetModuleExport(ctx, m, "default", defaultExport);
  JS_FreeValue(ctx, buffer);
  JS_FreeValue(ctx, global);
  return 0;
}

bool isNodeCompatModule(const std::string& name) {
  return name == "buffer" || name == "node:buffer" || name == "crypto" || name == "node:crypto";
}

// Module loader.
int matrixrouterModuleInit(JSContext* ctx, JSModuleDef* m);

char* moduleNormalize(JSContext* ctx, const char* base, const char* name, void* opaque) {
  (void)opaque;
  if (!name) return nullptr;
  std::string n = name;
  if (n == "matrixrouter" || isNodeCompatModule(n)) return js_strdup(ctx, n.c_str());
  if (n.find(':') != std::string::npos) return nullptr;
  std::string baseStr = base ? base : "";
  size_t slash = baseStr.find_last_of('/');
  std::string dir = slash == std::string::npos ? "" : baseStr.substr(0, slash + 1);
  std::string combined = dir + n;
  std::vector<std::string> parts;
  size_t i = 0;
  while (i <= combined.size()) {
    size_t j = combined.find('/', i);
    if (j == std::string::npos) j = combined.size();
    std::string seg = combined.substr(i, j - i);
    if (seg == "" || seg == ".") {
    } else if (seg == "..") {
      if (parts.empty()) return nullptr;
      parts.pop_back();
    } else {
      parts.push_back(seg);
    }
    i = j + 1;
  }
  std::string out;
  for (size_t k = 0; k < parts.size(); ++k) {
    if (k) out += "/";
    out += parts[k];
  }
  return js_strdup(ctx, out.c_str());
}

JSModuleDef* moduleLoader(JSContext* ctx, const char* moduleName, void* opaque,
                          JSValueConst attributes) {
  (void)attributes;
  auto* impl = static_cast<PluginJsRuntime::Impl*>(opaque);
  if (!impl) return nullptr;
  std::string name = moduleName ? moduleName : "";
  std::string rel = name;
  if (startsWith(rel, "./")) rel = rel.substr(2);
  if (name == "matrixrouter") {
    JSModuleDef* m = JS_NewCModule(ctx, "matrixrouter", matrixrouterModuleInit);
    if (!m) return nullptr;
    static const char* kExports[] = {"fetch", "kv", "requestKv", "log", "plugin",
                                     "metric", "config", "secret", "timer", "net", "crypto",
                                     "ctx", "host", "registerRoute",
                                     "registerFrontend", "defineProvider", "registerTaskForm"};
    for (const char* exp : kExports) JS_AddModuleExport(ctx, m, exp);
    return m;
  }
  if (name == "buffer" || name == "node:buffer") {
    JSModuleDef* m = JS_NewCModule(ctx, name.c_str(), nodeBufferModuleInit);
    if (!m) return nullptr;
    static const char* kExports[] = {"Buffer", "SlowBuffer", "INSPECT_MAX_BYTES", "kMaxLength", "default"};
    for (const char* exp : kExports) JS_AddModuleExport(ctx, m, exp);
    return m;
  }
  if (name == "crypto" || name == "node:crypto") {
    JSValue func = JS_Eval(ctx, kNodeCryptoShim, std::strlen(kNodeCryptoShim), name.c_str(),
                           JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(func)) {
      JSValue exc = JS_GetException(ctx);
      if (impl->services.log) {
        impl->services.log(3, "node crypto shim compile error: " + errorToString(ctx, exc));
      }
      JS_FreeValue(ctx, exc);
      return nullptr;
    }
    JSModuleDef* m = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(func));
    JS_FreeValue(ctx, func);
    return m;
  }
  if (rel.find("..") != std::string::npos || rel.empty() || rel[0] == '/') return nullptr;
  auto it = impl->pkg.files.find(rel);
  if (it == impl->pkg.files.end()) {
    it = impl->pkg.files.find(rel + ".js");
    if (it == impl->pkg.files.end()) {
      it = impl->pkg.files.find(rel + ".mjs");
      if (it == impl->pkg.files.end()) return nullptr;
      rel += ".mjs";
    } else {
      rel += ".js";
    }
  }
  const std::string& src = it->second;
  JSValue func = JS_Eval(ctx, src.c_str(), src.size(), rel.c_str(),
                         JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
  if (JS_IsException(func)) {
    JSValue exc = JS_GetException(ctx);
    if (impl->services.log)
      impl->services.log(3, "module compile error: " + errorToString(ctx, exc));
    JS_FreeValue(ctx, exc);
    return nullptr;
  }
  JSModuleDef* m = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(func));
  JS_FreeValue(ctx, func);
  return m;
}

int matrixrouterModuleInit(JSContext* ctx, JSModuleDef* m) {
  // Any module-init callback can mutate the module namespace (registerFrontend
  // etc. are called during module evaluation); flag the call so endCall
  // refreshes the hook/export snapshot.
  if (auto* impl = implOf(ctx)) impl->mutatedInCall.store(true);
  auto set = [&](const char* name, JSValue fn) { JS_SetModuleExport(ctx, m, name, fn); };
  set("fetch", JS_NewCFunction(ctx, jsFetchFn, "fetch", 2));
  if (kJsSocketClassId == 0) JS_NewClassID(implOf(ctx)->rt, &kJsSocketClassId);
  JSClassDef socketClass{"matrixrouter_socket", nullptr};
  JS_NewClass(implOf(ctx)->rt, kJsSocketClassId, &socketClass);
  JSValue netObj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, netObj, "connect", JS_NewCFunction(ctx, jsNetConnectFn, "connect", 1));
  set("net", netObj);
  JSValue cryptoObj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, cryptoObj, "randomBytes", JS_NewCFunction(ctx, jsRandomBytesFn, "randomBytes", 1));
  JS_SetPropertyStr(ctx, cryptoObj, "md5", JS_NewCFunction(ctx, jsMd5Fn, "md5", 1));
  JS_SetPropertyStr(ctx, cryptoObj, "sha1", JS_NewCFunction(ctx, jsSha1Fn, "sha1", 1));
  JS_SetPropertyStr(ctx, cryptoObj, "sha256", JS_NewCFunction(ctx, jsSha256Fn, "sha256", 1));
  JS_SetPropertyStr(ctx, cryptoObj, "sha384", JS_NewCFunction(ctx, jsSha384Fn, "sha384", 1));
  JS_SetPropertyStr(ctx, cryptoObj, "sha512", JS_NewCFunction(ctx, jsSha512Fn, "sha512", 1));
  JS_SetPropertyStr(ctx, cryptoObj, "hmacSha1", JS_NewCFunction(ctx, jsHmacSha1Fn, "hmacSha1", 2));
  JS_SetPropertyStr(ctx, cryptoObj, "hmacSha256", JS_NewCFunction(ctx, jsHmacSha256Fn, "hmacSha256", 2));
  JS_SetPropertyStr(ctx, cryptoObj, "hmacSha512", JS_NewCFunction(ctx, jsHmacSha512Fn, "hmacSha512", 2));
  JS_SetPropertyStr(ctx, cryptoObj, "aesCtr", JS_NewCFunction(ctx, jsAesCtrFn, "aesCtr", 3));
  JS_SetPropertyStr(ctx, cryptoObj, "aesIgeEncrypt", JS_NewCFunction(ctx, jsAesIgeEncryptFn, "aesIgeEncrypt", 3));
  JS_SetPropertyStr(ctx, cryptoObj, "aesIgeDecrypt", JS_NewCFunction(ctx, jsAesIgeDecryptFn, "aesIgeDecrypt", 3));
  JS_SetPropertyStr(ctx, cryptoObj, "pbkdf2Sha512", JS_NewCFunction(ctx, jsPbkdf2Sha512Fn, "pbkdf2Sha512", 4));
  JS_SetPropertyStr(ctx, cryptoObj, "rsaEncrypt", JS_NewCFunction(ctx, jsRsaEncryptFn, "rsaEncrypt", 2));
  JS_SetPropertyStr(ctx, cryptoObj, "rsaPublicKey", JS_NewCFunction(ctx, jsRsaPublicKeyFn, "rsaPublicKey", 1));
  JS_SetPropertyStr(ctx, cryptoObj, "gzip", JS_NewCFunction(ctx, jsGzipFn, "gzip", 1));
  JS_SetPropertyStr(ctx, cryptoObj, "gunzip", JS_NewCFunction(ctx, jsGunzipFn, "gunzip", 1));
  set("crypto", cryptoObj);
  JSValue pluginObj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, pluginObj, "call", JS_NewCFunction(ctx, jsPluginCall, "call", 3));
  set("plugin", pluginObj);
  set("metric", JS_NewCFunction(ctx, jsMetricFn, "metric", 3));
  set("config", JS_NewCFunction(ctx, jsConfigFn, "config", 1));
  set("secret", JS_NewCFunction(ctx, jsSecretFn, "secret", 1));
  set("registerRoute", JS_NewCFunction(ctx, jsRegisterRouteFn, "registerRoute", 3));
  set("registerFrontend", JS_NewCFunction(ctx, jsRegisterFrontendFn, "registerFrontend", 1));
  set("defineProvider", JS_NewCFunction(ctx, jsDefineProviderFn, "defineProvider", 1));
  set("registerTaskForm", JS_NewCFunction(ctx, jsRegisterTaskFormFn, "registerTaskForm", 2));

  JSValue logObj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, logObj, "debug",
                    JS_NewCFunctionMagic(ctx, jsLogFn, "debug", 1, JS_CFUNC_generic_magic, 0));
  JS_SetPropertyStr(ctx, logObj, "info",
                    JS_NewCFunctionMagic(ctx, jsLogFn, "info", 1, JS_CFUNC_generic_magic, 1));
  JS_SetPropertyStr(ctx, logObj, "warn",
                    JS_NewCFunctionMagic(ctx, jsLogFn, "warn", 1, JS_CFUNC_generic_magic, 2));
  JS_SetPropertyStr(ctx, logObj, "error",
                    JS_NewCFunctionMagic(ctx, jsLogFn, "error", 1, JS_CFUNC_generic_magic, 3));
  set("log", logObj);

  JSValue kvObj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, kvObj, "get", JS_NewCFunction(ctx, jsKvGet, "get", 1));
  JS_SetPropertyStr(ctx, kvObj, "set", JS_NewCFunction(ctx, jsKvSet, "set", 2));
  JS_SetPropertyStr(ctx, kvObj, "delete", JS_NewCFunction(ctx, jsKvDelete, "delete", 1));
  JS_SetPropertyStr(ctx, kvObj, "list", JS_NewCFunction(ctx, jsKvList, "list", 1));
  set("kv", kvObj);

  JSValue rkvObj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, rkvObj, "get", JS_NewCFunction(ctx, jsReqKvGet, "get", 1));
  JS_SetPropertyStr(ctx, rkvObj, "set", JS_NewCFunction(ctx, jsReqKvSet, "set", 2));
  JS_SetPropertyStr(ctx, rkvObj, "delete", JS_NewCFunction(ctx, jsReqKvDelete, "delete", 1));
  set("requestKv", rkvObj);

  JSValue timerObj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, timerObj, "setTimeout",
                    JS_NewCFunctionMagic(ctx, jsSetTimerFn, "setTimeout", 2,
                                         JS_CFUNC_generic_magic, 0));
  JS_SetPropertyStr(ctx, timerObj, "setInterval",
                    JS_NewCFunctionMagic(ctx, jsSetTimerFn, "setInterval", 2,
                                         JS_CFUNC_generic_magic, 1));
  JS_SetPropertyStr(ctx, timerObj, "clear", JS_NewCFunction(ctx, jsClearTimerFn, "clear", 1));
  JS_SetPropertyStr(ctx, timerObj, "cron", JS_NewCFunction(ctx, jsCronFn, "cron", 2));
  set("timer", timerObj);

  set("ctx", JS_NewCFunction(ctx, jsCtxSnapshotFn, "ctxSnapshot", 0));

  JSValue hostObj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, hostObj, "getUsageSummary",
                    JS_NewCFunctionMagic(ctx, jsHostCall, "getUsageSummary", 3,
                                         JS_CFUNC_generic_magic, 0));
  JS_SetPropertyStr(ctx, hostObj, "getUser",
                    JS_NewCFunctionMagic(ctx, jsHostCall, "getUser", 1, JS_CFUNC_generic_magic,
                                         1));
  JS_SetPropertyStr(ctx, hostObj, "listProviderAccounts",
                    JS_NewCFunctionMagic(ctx, jsHostCall, "listProviderAccounts", 0,
                                         JS_CFUNC_generic_magic, 2));
  JS_SetPropertyStr(ctx, hostObj, "getProviderAccount",
                    JS_NewCFunctionMagic(ctx, jsHostCall, "getProviderAccount", 1,
                                         JS_CFUNC_generic_magic, 3));
  JS_SetPropertyStr(ctx, hostObj, "reportCheckin",
                    JS_NewCFunctionMagic(ctx, jsHostCall, "reportCheckin", 3,
                                         JS_CFUNC_generic_magic, 4));
  JS_SetPropertyStr(ctx, hostObj, "reportBalance",
                    JS_NewCFunctionMagic(ctx, jsHostCall, "reportBalance", 3,
                                         JS_CFUNC_generic_magic, 5));
  set("host", hostObj);
  return 0;
}

// Resumes completed fetches owned by `callId` (the call awaiting them). When
// `callId` is 0 only fetches that belong to no active call (fire-and-forget
// continuations from finished calls / top-level) are resumed. A fetch is never
// resumed under another call's request context.
bool pumpResumesFor(PluginJsRuntime::Impl* impl, uint64_t callId) {
  std::vector<std::pair<std::shared_ptr<JsFetchState>, Json::Value>> batch;
  std::vector<std::pair<std::shared_ptr<JsFetchState>, Json::Value>> keep;
  {
    std::lock_guard<std::mutex> lock(impl->resumeMutex);
    if (impl->pendingResumes.empty()) return false;
    batch.swap(impl->pendingResumes);
  }
  // Bound the work done in one pump: each resume can run arbitrary JS
  // continuations; a burst of fire-and-forget completions must not hold the
  // worker for an unbounded time in a single job.
  constexpr size_t kMaxResumesPerPump = 8;
  size_t resumedCount = 0;
  bool inCall = impl->inCall.load();
  bool resumed = false;
  // Time bound for the whole batch: the count cap alone let a burst of slow
  // continuations run up to 8x the JS budget in one worker job.
  int64_t batchDeadline = impl->pumpDeadlineMs.load();
  if (batchDeadline <= 0) batchDeadline = monotonicMs() + impl->services.jsTimeoutMs;
  for (auto& item : batch) {
    bool wanted;
    if (callId != 0) {
      wanted = item.first->ownerCall == callId;
    } else {
      // Fire-and-forget: when no top-level call is active every completed
      // fetch (including those of the last finished call) is resumed. While a
      // call is active only fetches not owned by it are resumed, so they can
      // never run under that call's request context.
      wanted = !inCall || item.first->ownerCall != callId;
    }
    bool withinBudget = monotonicMs() < batchDeadline && !impl->timedOut.load();
    if (wanted && resumedCount < kMaxResumesPerPump && withinBudget) {
      // Requeued items were already claimed (done=true) when out of budget;
      // mark them reclaimed so the resume actually runs.
      resumeFetch(impl, item.first, item.second, /*reclaimed=*/item.first->done.load());
      resumed = true;
      resumedCount++;
    } else {
      keep.push_back(std::move(item));
    }
  }
  if (!keep.empty()) {
    std::lock_guard<std::mutex> lock(impl->resumeMutex);
    for (auto& item : keep) impl->pendingResumes.push_back(std::move(item));
  }
  return resumed;
}

bool pumpResumes(PluginJsRuntime::Impl* impl) {
  return pumpResumesFor(impl, 0);
}

struct PhaseNames {
  const char* exportName;
  const char* middlewareName;
};

PhaseNames phaseNames(ExtensionPhase phase) {
  switch (phase) {
    case ExtensionPhase::IngressRequest:
      return {"onRequest", "ingress"};
    case ExtensionPhase::ProviderSelected:
      return {"onProviderSelected", "providerSelected"};
    case ExtensionPhase::UpstreamRequest:
      return {"onUpstreamRequest", "upstreamRequest"};
    case ExtensionPhase::ResponseChunk:
      return {"onResponseChunk", "responseChunk"};
    case ExtensionPhase::ResponseComplete:
      return {"onResponseComplete", "responseComplete"};
    case ExtensionPhase::Log:
      return {"onLog", "log"};
  }
  return {"onRequest", "ingress"};
}

// Returns the phase hook function, JS_UNDEFINED when absent, or a JS exception
// when a hostile getter on the namespace/default/middleware/hooks threw (or
// timed out). Callers must treat an exception as fail-closed: never as
// "hook missing" (and never leave a pending JS exception on the context).
JSValue findPhaseFunction(JSContext* ctx, PluginJsRuntime::Impl* impl, const PhaseNames& names) {
  if (JS_IsUndefined(impl->moduleNs)) return JS_UNDEFINED;
  JSValue fn = JS_GetPropertyStr(ctx, impl->moduleNs, names.exportName);
  if (JS_IsException(fn)) return JS_EXCEPTION;
  if (JS_IsFunction(ctx, fn)) return fn;
  JS_FreeValue(ctx, fn);
  JSValue def = JS_GetPropertyStr(ctx, impl->moduleNs, "default");
  if (JS_IsException(def)) return JS_EXCEPTION;
  if (JS_IsObject(def)) {
    for (const char* group : {"middleware", "hooks"}) {
      JSValue grp = JS_GetPropertyStr(ctx, def, group);
      if (JS_IsException(grp)) {
        JS_FreeValue(ctx, def);
        return JS_EXCEPTION;
      }
      if (JS_IsObject(grp)) {
        JSValue m = JS_GetPropertyStr(ctx, grp, names.middlewareName);
        JS_FreeValue(ctx, grp);
        if (JS_IsException(m)) {
          JS_FreeValue(ctx, def);
          return JS_EXCEPTION;
        }
        if (JS_IsFunction(ctx, m)) {
          JS_FreeValue(ctx, def);
          return m;
        }
        JS_FreeValue(ctx, m);
      } else {
        JS_FreeValue(ctx, grp);
      }
    }
  }
  JS_FreeValue(ctx, def);
  return JS_UNDEFINED;
}

bool pumpResumes(PluginJsRuntime::Impl* impl);

// Runs microtasks left queued by a finished call while the call's context is
// still installed. Without this a leftover microtask (e.g. the tail of a
// `.then` chain the hook did not await) would execute during the NEXT
// request's settle, under that request's context and requestKv.
// Bounded so a runaway chain cannot hang the worker.
void drainLeftoverMicrotasks(PluginJsRuntime::Impl* impl) {
  for (int i = 0; i < 256; ++i) {
    JSContext* pctx = nullptr;
    int r = JS_ExecutePendingJob(impl->rt, &pctx);
    if (r == 0) break;
    if (r < 0) {
      // Exception: report it, clear the exception state, keep draining so a
      // failed job's siblings do not leak into the next request's call.
      JSValue exc = JS_GetException(pctx ? pctx : impl->ctx);
      if (impl->services.log) {
        std::string msg = errorToString(impl->ctx, exc);
        impl->services.log(2, "microtask error: " + sanitizeForLog(msg, 300));
      }
      JS_FreeValue(impl->ctx, exc);
      continue;
    }
    impl->progress.fetch_add(1);
    if (impl->timedOut.load()) break;
  }
}

// Settles an exported function's return value (sync value or promise).
bool settleCallResult(PluginJsRuntime::Impl* impl, JSValue result, Json::Value& outJson,
                      std::string& errorCode, std::string& errorMessage) {
  JSContext* ctx = impl->ctx;
  // Snapshot the active context so EVERY exit path restores it (the
  // synchronous-throw path previously left the call's state installed for
  // the next request's settle and skipped the leftover microtask drain).
  PluginRequestState* const savedState0 = impl->activeState;
  const bool savedHasExplicitHost0 = impl->hasExplicitHost;
  const Json::Value savedExplicitHost0 = impl->explicitCtxHost;
  auto restoreContext0 = [&]() {
    impl->activeState = savedState0;
    impl->hasExplicitHost = savedHasExplicitHost0;
    impl->explicitCtxHost = savedExplicitHost0;
  };
  if (JS_IsException(result)) {
    JSValue exc = JS_GetException(ctx);
    if (impl->timedOut.load()) {
      errorCode = "plugin_timeout";
      errorMessage = "plugin script timed out";
    } else {
      errorCode = "plugin_error";
      if (JS_IsObject(exc)) {
        JSValue codeV = JS_GetPropertyStr(ctx, exc, "code");
        std::string c = jsToStd(ctx, codeV);
        JS_FreeValue(ctx, codeV);
        if (!c.empty()) errorCode = c;
      }
      errorMessage = errorToString(ctx, exc);
    }
    JS_FreeValue(ctx, exc);
    // Drain microtasks queued by the throwing call while its context is still
    // installed, then restore the context so nothing leaks into the next call.
    drainLeftoverMicrotasks(impl);
    restoreContext0();
    return false;
  }
  if (JS_IsPromise(result)) {
    // Save the call's request context and restore it around every resume so
    // continuations executed inside settleCallResult always run under this
    // call's context (never a previous call's).
    PluginRequestState* savedState = impl->activeState;
    bool savedHasExplicitHost = impl->hasExplicitHost;
    Json::Value savedExplicitHost = impl->explicitCtxHost;
    const uint64_t myCall = impl->activeCall.load();
    auto releaseAwaited = [&]() {};
    for (int i = 0; i < 2000000; ++i) {
      JSPromiseStateEnum st = JS_PromiseState(ctx, result);
      if (st == JS_PROMISE_FULFILLED) {
        JSValue val = JS_PromiseResult(ctx, result);
        outJson = jsToJson(ctx, val);
        JS_FreeValue(ctx, val);
        JS_FreeValue(ctx, result);
        releaseAwaited();
        drainLeftoverMicrotasks(impl);
        impl->activeState = savedState;
        impl->hasExplicitHost = savedHasExplicitHost;
        impl->explicitCtxHost = savedExplicitHost;
        return true;
      }
      if (st == JS_PROMISE_REJECTED) {
        JSValue val = JS_PromiseResult(ctx, result);
        if (impl->timedOut.load()) {
          errorCode = "plugin_timeout";
          errorMessage = "plugin script timed out";
        } else {
          errorCode = "plugin_error";
          if (JS_IsObject(val) && !JS_IsNull(val)) {
            JSValue codeV = JS_GetPropertyStr(ctx, val, "code");
            std::string c = jsToStd(ctx, codeV);
            JS_FreeValue(ctx, codeV);
            if (!c.empty()) errorCode = c;
          }
          errorMessage = errorToString(ctx, val);
        }
        JS_FreeValue(ctx, val);
        JS_FreeValue(ctx, result);
        releaseAwaited();
        drainLeftoverMicrotasks(impl);
        impl->activeState = savedState;
        impl->hasExplicitHost = savedHasExplicitHost;
        impl->explicitCtxHost = savedExplicitHost;
        return false;
      }
      JSContext* pctx = nullptr;
      impl->awaitingExternal.store(false);
      int r = JS_ExecutePendingJob(impl->rt, &pctx);
      if (r > 0) impl->progress.fetch_add(1); // actual job executed, not an idle poll
      if (r < 0) {
        JSValue exc = JS_GetException(pctx ? pctx : ctx);
        errorCode = impl->timedOut.load() ? "plugin_timeout" : "plugin_error";
        errorMessage = errorToString(ctx, exc);
        JS_FreeValue(ctx, exc);
        JS_FreeValue(ctx, result);
        // Drain queued microtasks now, under this call's context, so they do
        // not run during the next request's settle.
        drainLeftoverMicrotasks(impl);
        impl->activeState = savedState;
        impl->hasExplicitHost = savedHasExplicitHost;
        impl->explicitCtxHost = savedExplicitHost;
        return false;
      }
      if (impl->timedOut.load()) {
        errorCode = "plugin_timeout";
        errorMessage = "plugin script timed out";
        JS_FreeValue(ctx, result);
        drainLeftoverMicrotasks(impl);
        impl->activeState = savedState;
        impl->hasExplicitHost = savedHasExplicitHost;
        impl->explicitCtxHost = savedExplicitHost;
        return false;
      }
      if (r == 0) {
        // Promise is pending on an external event (fetch). Resume only fetches
        // that belong to this call (claimed above) under this call's context;
        // fetch completions for other calls stay queued for their own call.
        impl->activeState = savedState;
        impl->hasExplicitHost = savedHasExplicitHost;
        impl->explicitCtxHost = savedExplicitHost;
        impl->awaitingExternal.store(true);
        if (!pumpResumesFor(impl, myCall)) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        impl->awaitingExternal.store(false);
        int64_t d = impl->deadlineMs.load();
        if (d > 0 && monotonicMs() > d) {
          impl->timedOut.store(true);
          errorCode = "plugin_timeout";
          errorMessage = "plugin script timed out";
          releaseAwaited();
          JS_FreeValue(ctx, result);
          drainLeftoverMicrotasks(impl);
          impl->activeState = savedState;
          impl->hasExplicitHost = savedHasExplicitHost;
          impl->explicitCtxHost = savedExplicitHost;
          return false;
        }
      }
    }
    errorCode = "plugin_timeout";
    errorMessage = "plugin promise did not settle";
    releaseAwaited();
    JS_FreeValue(ctx, result);
    drainLeftoverMicrotasks(impl);
    impl->activeState = savedState;
    impl->hasExplicitHost = savedHasExplicitHost;
    impl->explicitCtxHost = savedExplicitHost;
    return false;
  }
  outJson = jsToJson(ctx, result);
  JS_FreeValue(ctx, result);
  drainLeftoverMicrotasks(impl);
  return true;
}

} // namespace

void JsFetchState::resume(const Json::Value& result) {
  if (resumeFn) resumeFn(result);
}

// ---------------------------------------------------------------------------
// PluginJsRuntime
// ---------------------------------------------------------------------------
PluginJsRuntime::PluginJsRuntime(QuickJsHostServices services, const PluginPackage& pkg)
    : impl_(std::make_shared<Impl>()) {
  impl_->services = std::move(services);
  impl_->pkg = pkg;
  descriptor_.id = pkg.id;
  descriptor_.displayName =
      impl_->services.displayName.empty() ? pkg.name : impl_->services.displayName;
  descriptor_.version = pkg.version;
  descriptor_.kind = "quickjs";
  descriptor_.requested = pkg.requestedCapabilities;
  descriptor_.granted = impl_->services.granted;
  descriptor_.configSchema = pkg.configSchema;
  descriptor_.failPolicy = impl_->services.failPolicy;
  descriptor_.priority = impl_->services.priority;

  // JSRuntime/JSContext creation is deferred to load() so it runs on the
  // plugin's JS worker thread (QuickJS objects keep thread affinity).
}

void PluginJsRuntime::initJs() {
  if (!impl_ || impl_->rt) return;
  // load() already atomically transitioned Unpinned -> Pinned under
  // lifeMutex before calling initJs(); a shutdown that wins the race leaves
  // the runtime in ShuttingDown/Finalized and initJs must never create a
  // fresh JS runtime then (no resurrection).
  if (impl_->shuttingDown.load()) return;
  JSRuntime* rt = JS_NewRuntime();
  if (!rt) return;
  impl_->rt = rt;
  impl_->jsCreated.store(true);
  JS_SetRuntimeOpaque(impl_->rt, impl_.get());
  if (impl_->services.memoryLimitBytes > 0) {
    JS_SetMemoryLimit(impl_->rt, impl_->services.memoryLimitBytes);
  }
  if (impl_->services.maxStackBytes > 0) {
    JS_SetMaxStackSize(impl_->rt, impl_->services.maxStackBytes);
  }
  JS_SetInterruptHandler(impl_->rt, interruptHandler, impl_.get());
  JS_SetHostPromiseRejectionTracker(impl_->rt, rejectionTracker, impl_.get());
  impl_->ctx = JS_NewContext(impl_->rt);
  if (!impl_->ctx) return;
  JS_SetModuleLoaderFunc2(impl_->rt, moduleNormalize, moduleLoader, nullptr, impl_.get());

  JSValue global = JS_GetGlobalObject(impl_->ctx);
  JS_SetPropertyStr(impl_->ctx, global, "global", JS_DupValue(impl_->ctx, global));
  JS_SetPropertyStr(impl_->ctx, global, "setTimeout",
                    JS_NewCFunctionMagic(impl_->ctx, jsSetTimerFn, "setTimeout", 2,
                                         JS_CFUNC_generic_magic, 0));
  JS_SetPropertyStr(impl_->ctx, global, "setInterval",
                    JS_NewCFunctionMagic(impl_->ctx, jsSetTimerFn, "setInterval", 2,
                                         JS_CFUNC_generic_magic, 1));
  JS_SetPropertyStr(impl_->ctx, global, "clearTimeout",
                    JS_NewCFunction(impl_->ctx, jsClearTimerFn, "clearTimeout", 1));
  JS_SetPropertyStr(impl_->ctx, global, "clearInterval",
                    JS_NewCFunction(impl_->ctx, jsClearTimerFn, "clearInterval", 1));
  JS_SetPropertyStr(impl_->ctx, global, "fetch",
                    JS_NewCFunction(impl_->ctx, jsFetchFn, "fetch", 2));
  JSValue console = JS_NewObject(impl_->ctx);
  JS_SetPropertyStr(impl_->ctx, console, "debug",
                    JS_NewCFunctionMagic(impl_->ctx, jsLogFn, "debug", 1,
                                         JS_CFUNC_generic_magic, 0));
  JS_SetPropertyStr(impl_->ctx, console, "info",
                    JS_NewCFunctionMagic(impl_->ctx, jsLogFn, "info", 1,
                                         JS_CFUNC_generic_magic, 1));
  JS_SetPropertyStr(impl_->ctx, console, "warn",
                    JS_NewCFunctionMagic(impl_->ctx, jsLogFn, "warn", 1,
                                         JS_CFUNC_generic_magic, 2));
  JS_SetPropertyStr(impl_->ctx, console, "error",
                    JS_NewCFunctionMagic(impl_->ctx, jsLogFn, "error", 1,
                                         JS_CFUNC_generic_magic, 3));
  JS_SetPropertyStr(impl_->ctx, global, "console", console);
  JS_FreeValue(impl_->ctx, global);
  JSValue bootstrap = JS_Eval(impl_->ctx, kNodeCompatBootstrap, std::strlen(kNodeCompatBootstrap),
                              "<node-compat>", JS_EVAL_TYPE_GLOBAL);
  if (JS_IsException(bootstrap)) {
    JSValue exc = JS_GetException(impl_->ctx);
    if (impl_->services.log) {
      impl_->services.log(3, "node compatibility shim failed: " + errorToString(impl_->ctx, exc));
    }
    JS_FreeValue(impl_->ctx, exc);
  } else {
    JS_FreeValue(impl_->ctx, bootstrap);
  }
}

PluginJsRuntime::~PluginJsRuntime() {
  if (!impl_) return;
  // If JS exists and was not finalized on the owning thread (or the owner is
  // in the middle of freeing it), do NOT destroy Impl/QuickJS here: JS
  // objects belong to the owner thread and freeing Impl from another thread
  // races any in-flight free/job. Move impl_ ownership into the orphan
  // registry (true-leak keepalive) so it is only finalized on the owner.
  bool finalizing = impl_->finalizing.load();
  bool unfinalizedJs = impl_->jsCreated.load() && !impl_->finalizedFlag.load();
  if (finalizing || unfinalizedJs) {
    std::shared_ptr<Impl> orphan = std::move(impl_);
    orphan->shuttingDown.store(true);
    retainOrphan(orphan);
    return;
  }
  // Otherwise the destructor may run on any thread: JS has been freed
  // (finalizedFlag was set only after all QuickJS frees completed).
  impl_.reset();
}

void PluginJsRuntime::setWorkerWakeup(std::function<void()> wakeup) {
  if (impl_) impl_->wakeup = std::move(wakeup);
}

void PluginJsRuntime::pumpPendingResumes() {
  if (!impl_) return;
  // Clear the coalescing flag before checking work so a completion arriving
  // during this pump schedules another pump.
  impl_->wakeupPending.store(false);
  impl_->retryArmed.store(false);
  impl_->wakeupRetryCount.store(0);
  if (!impl_->ctx || !impl_->loaded || impl_->shuttingDown.load()) return;
  pumpSocketEvents(impl_.get());
  // A settle is awaiting a fetch on this worker: leave every fetch alone;
  // settleCallResult resumes the ones its own call owns, and anything else
  // stays queued for the next fire-and-forget pump or call.
  if (impl_->awaitingExternal.load()) {
    impl_->scheduleWakeup();
    return;
  }
  // Fire-and-forget pump: not a new call (no call id), so it can never
  // steal/claim an await-owned fetch or change the id later fetches get.
  // One shared wall-clock budget covers the whole batch (resumeFetch used to
  // grant a fresh per-resume budget, turning the batch cap into 8x budget).
  int pumpBudget = impl_->services.jsTimeoutMs;
  int64_t pumpDeadline = monotonicMs() + pumpBudget;
  impl_->pumpDeadlineMs.store(pumpDeadline);
  int64_t prev = beginDeadline(impl_.get(), pumpBudget);
  if (pumpResumes(impl_.get())) {
    for (int i = 0; i < 10000; ++i) {
      if (monotonicMs() > pumpDeadline || impl_->timedOut.load()) break;
      JSContext* pctx = nullptr;
      int r = JS_ExecutePendingJob(impl_->rt, &pctx);
      if (r <= 0) break;
      impl_->progress.fetch_add(1);
      if (r < 0) {
        JSValue exc = JS_GetException(pctx ? pctx : impl_->ctx);
        JS_FreeValue(impl_->ctx, exc);
      }
    }
  }
  endDeadline(impl_.get(), prev);
  impl_->pumpDeadlineMs.store(0);
  // Anything left over (batch cap, new completions) gets another pump.
  impl_->scheduleWakeup();
}

uint64_t PluginJsRuntime::progressHeartbeat() const {
  return impl_ ? impl_->progress.load() : 0;
}

bool PluginJsRuntime::awaitingExternal() const {
  return impl_ && impl_->awaitingExternal.load();
}

bool PluginJsRuntime::onJsThread() const {
  if (!impl_) return false;
  // Never true for arbitrary threads before load() pins an owner thread.
  return impl_->ownerIsCurrentThread();
}

bool PluginJsRuntime::finalized() const {
  return !impl_ || impl_->finalizedFlag.load();
}

bool PluginJsRuntime::ownedByCurrentThread() const {
  if (!impl_) return false;
  std::lock_guard<std::mutex> lock(impl_->lifeMutex);
  return impl_->ownerSet && impl_->ownerThread == std::this_thread::get_id();
}

bool PluginJsRuntime::reapableOnCurrentThread() const {
  return impl_ && impl_->reapableFlag.load();
}

void PluginJsRuntime::markReapable() {
  if (impl_) impl_->reapableFlag.store(true);
}

void PluginJsRuntime::retainZombie() {
  if (!impl_ || impl_->finalizedFlag.load()) return;
  if (impl_->zombieRetained.exchange(true)) return;
  // Share ownership for the process-level zombie registry. Every runtime is
  // owned by a shared_ptr (make_shared in the manager, shared_ptr in tests).
  auto self = weak_from_this().lock();
  if (self) {
    if (!addZombie(self)) {
      // Registry full: drop the retained flag so a later retainZombie/exit
      // hook can try again; the runtime object itself still owns impl_ until
      // its destructor, which retains it as an orphan if needed.
      impl_->zombieRetained.store(false);
      if (impl_->services.log) {
        impl_->services.log(3, "quickjs zombie registry full; retain rejected (will retry)");
      }
    }
    return;
  }
  // No shared_ptr wrapper exists any more (the object is dying): the
  // destructor's orphan retention keeps impl_ (and its QuickJS objects) alive
  // so they are never freed from a non-owner thread.
}

void PluginJsRuntime::wakeupFailed() {
  if (!impl_) return;
  impl_->onWakeupFailed();
}

bool PluginJsRuntime::wakeupRetryPending() const {
  if (!impl_) return false;
  return impl_->retryArmed.load();
}

void PluginJsRuntime::retryWakeupIfPending() {
  if (!impl_) return;
  if (impl_->shuttingDown.load()) return;
  bool haveWork = false;
  {
    std::lock_guard<std::mutex> lock(impl_->resumeMutex);
    haveWork = !impl_->pendingResumes.empty();
  }
  if (!haveWork) {
    impl_->retryArmed.store(false);
    return;
  }
  // The wakeup post failed (queue full/stopping) and a retry is armed: clear
  // the guard and re-schedule; a fresh post failure re-arms the retry.
  if (impl_->retryArmed.exchange(false)) {
    impl_->wakeupPending.store(false);
    impl_->scheduleWakeup();
  }
}

static void freeJsOnOwnerThread(PluginJsRuntime::Impl* impl) {
  if (!impl) return;
  if (impl->ownerFinalized.exchange(true)) return;
  impl->shuttingDown.store(true);
  // finalizing blocks the destructor from resetting Impl while QuickJS
  // objects are still being freed; finalizedFlag is set only at the very end.
  impl->finalizing.store(true);
  if (impl->services.log) {
    try {
      impl->services.log(0, "finalizing js runtime");
    } catch (...) {
    }
  }
  if (impl->ctx) {
    for (auto& t : impl->timers) {
      if (!JS_IsUndefined(t->callback)) JS_FreeValue(impl->ctx, t->callback);
      t->callback = JS_UNDEFINED;
    }
    impl->timers.clear();
    if (impl->routeHandlers) {
      for (auto& fn : *impl->routeHandlers) JS_FreeValue(impl->ctx, fn);
      impl->routeHandlers.reset();
    }
    if (impl->providerDefs) {
      for (auto& fn : *impl->providerDefs) JS_FreeValue(impl->ctx, fn);
      impl->providerDefs.reset();
    }
    impl->clearSecretRefs();
    ++impl->socketGeneration;
    {
      std::lock_guard<std::mutex> lock(impl->socketMutex);
      for (auto& socket : impl->sockets) {
        if (!JS_IsUndefined(socket->readResolve)) JS_FreeValue(impl->ctx, socket->readResolve);
        if (!JS_IsUndefined(socket->readReject)) JS_FreeValue(impl->ctx, socket->readReject);
        if (!JS_IsUndefined(socket->onData)) JS_FreeValue(impl->ctx, socket->onData);
        if (!JS_IsUndefined(socket->onError)) JS_FreeValue(impl->ctx, socket->onError);
        if (!JS_IsUndefined(socket->onClose)) JS_FreeValue(impl->ctx, socket->onClose);
        socket->readResolve = JS_UNDEFINED;
        socket->readReject = JS_UNDEFINED;
        socket->onData = JS_UNDEFINED;
        socket->onError = JS_UNDEFINED;
        socket->onClose = JS_UNDEFINED;
        socket->closeNative();
      }
      impl->sockets.clear();
      for (auto& connect : impl->pendingConnects) {
        if (!JS_IsUndefined(connect->resolve)) JS_FreeValue(impl->ctx, connect->resolve);
        if (!JS_IsUndefined(connect->reject)) JS_FreeValue(impl->ctx, connect->reject);
        connect->resolve = JS_UNDEFINED;
        connect->reject = JS_UNDEFINED;
      }
      impl->pendingConnects.clear();
    }
    {
      std::lock_guard<std::mutex> lock(impl->socketEventMutex);
      for (auto& event : impl->pendingSocketEvents) {
        if (event.connect) {
          if (!JS_IsUndefined(event.connect->resolve)) JS_FreeValue(impl->ctx, event.connect->resolve);
          if (!JS_IsUndefined(event.connect->reject)) JS_FreeValue(impl->ctx, event.connect->reject);
          event.connect->resolve = JS_UNDEFINED;
          event.connect->reject = JS_UNDEFINED;
        }
      }
      impl->pendingSocketEvents.clear();
    }
    {
      std::lock_guard<std::mutex> lock(impl->fetchMutex);
      for (auto& f : impl->fetches) {
        if (!JS_IsUndefined(f->resolve)) JS_FreeValue(impl->ctx, f->resolve);
        if (!JS_IsUndefined(f->reject)) JS_FreeValue(impl->ctx, f->reject);
        if (!JS_IsUndefined(f->promiseObj)) JS_FreeValue(impl->ctx, f->promiseObj);
        f->resolve = JS_UNDEFINED;
        f->reject = JS_UNDEFINED;
        f->promiseObj = JS_UNDEFINED;
      }
      impl->fetches.clear();
    }
    if (!JS_IsUndefined(impl->moduleNs)) JS_FreeValue(impl->ctx, impl->moduleNs);
    impl->moduleNs = JS_UNDEFINED;
  }
  if (impl->ctx && impl->rt) {
    // Bound the shutdown drain: a hostile/buggy microtask chain must not hang
    // unload or process exit. Interrupts are armed with a short deadline.
    impl->deadlineMs.store(monotonicMs() + 250);
    impl->timedOut.store(false);
    for (int i = 0; i < 100; ++i) {
      JSContext* pctx = nullptr;
      if (JS_ExecutePendingJob(impl->rt, &pctx) <= 0) break;
      if (impl->timedOut.load()) break;
    }
    impl->deadlineMs.store(0);
    impl->timedOut.store(false);
  }
  {
    std::lock_guard<std::mutex> lock(impl->resumeMutex);
    impl->pendingResumes.clear();
  }
  if (impl->ctx) {
    JS_FreeContext(impl->ctx);
    impl->ctx = nullptr;
  }
  if (impl->rt) {
    JS_FreeRuntime(impl->rt);
    impl->rt = nullptr;
  }
  impl->loaded = false;
  {
    std::lock_guard<std::mutex> lock(impl->lifeMutex);
    impl->lifeState = PluginJsRuntime::Impl::LifeState::Finalized;
  }
  // Publish finalized only after every QuickJS object is freed; clearing
  // finalizing is the last access to Impl so the destructor cannot race it.
  impl->finalizedFlag.store(true);
  impl->finalizing.store(false);
}

void PluginJsRuntime::shutdown() {
  if (!impl_) return;
  Impl* impl = impl_.get();
  bool canFinalizeHere = false;
  {
    std::lock_guard<std::mutex> lock(impl->lifeMutex);
    bool isOwner = impl->ownerSet && impl->ownerThread == std::this_thread::get_id();
    switch (impl->lifeState) {
      case Impl::LifeState::Unpinned:
        // No JS was ever created and no owner thread exists: safe to free on
        // the calling thread. The Unpinned -> ShuttingDown edge is atomic
        // against load()'s Unpinned -> Pinned pin.
        impl->lifeState = Impl::LifeState::ShuttingDown;
        impl->shuttingDown.store(true);
        canFinalizeHere = true;
        break;
      case Impl::LifeState::Pinned:
        impl->lifeState = Impl::LifeState::ShuttingDown;
        impl->shuttingDown.store(true);
        // Only the pinned owner may free JS; a non-owner call only marks the
        // terminal state and the owner/worker-exit path frees it.
        canFinalizeHere = isOwner;
        break;
      case Impl::LifeState::ShuttingDown:
        impl->shuttingDown.store(true);
        canFinalizeHere = isOwner;
        break;
      case Impl::LifeState::Finalized:
        canFinalizeHere = false;
        break;
    }
  }
  if (canFinalizeHere) freeJsOnOwnerThread(impl);
}

bool PluginJsRuntime::load(std::string& errorCode, std::string& errorMessage) {
  errorCode.clear();
  errorMessage.clear();
  setLastError(std::string());
  if (!impl_) {
    errorCode = "runtime_shutdown";
    errorMessage = "plugin runtime is shutting down";
    return false;
  }
  Impl* impl = impl_.get();
  if (quickjsOrphanRegistryFull()) {
    // Fail closed: a runtime loaded now could not be safely retained if its
    // worker later detaches. Refuse the load/reload and warn.
    errorCode = "orphan_registry_full";
    errorMessage = "quickjs orphan registry is full; refusing to load plugin runtime";
    if (impl->services.log) {
      impl->services.log(3, errorMessage);
    }
    return false;
  }
  // Atomic lifecycle state machine: Unpinned -> Pinned only. ShuttingDown /
  // Finalized / already-pinned transitions are rejected so shutdown that won
  // the race can never be followed by JS creation with a dangling opaque.
  {
    std::lock_guard<std::mutex> lock(impl->lifeMutex);
    if (impl->lifeState == Impl::LifeState::ShuttingDown ||
        impl->lifeState == Impl::LifeState::Finalized || impl->shuttingDown.load()) {
      errorCode = "runtime_shutdown";
      errorMessage = "plugin runtime is shutting down";
      return false;
    }
    if (impl->lifeState != Impl::LifeState::Unpinned) {
      errorCode = "runtime_busy";
      errorMessage = "plugin runtime is already loaded/pinned";
      return false;
    }
    impl->lifeState = Impl::LifeState::Pinned;
    impl->ownerSet = true;
    impl->ownerThread = std::this_thread::get_id();
  }
  // Shutdown may have run between the pin above and initJs(); it can only
  // mark ShuttingDown (non-owner), never free while this thread is owner.
  if (impl->shuttingDown.load()) {
    errorCode = "runtime_shutdown";
    errorMessage = "plugin runtime is shutting down";
    return false;
  }
  initJs(); // on the worker thread
  if (impl->shuttingDown.load()) {
    errorCode = "runtime_shutdown";
    errorMessage = "plugin runtime is shutting down";
    return false;
  }
  if (!impl->ctx || !impl->rt) {
    errorCode = "runtime_init_failed";
    errorMessage = "failed to initialize QuickJS runtime";
    return false;
  }
  JSContext* ctx = impl->ctx;
  int64_t prev = beginCall(impl, impl->services.loadTimeoutMs);
  CallScope callScope(impl);
  impl->loading = true;
  auto entryIt = impl->pkg.files.find(impl->pkg.entry);
  if (entryIt == impl->pkg.files.end()) {
    impl->loading = false;
    endDeadline(impl, prev);
    errorCode = "manifest_invalid";
    errorMessage = "entry file missing";
    return false;
  }
  const std::string& src = entryIt->second;
  JSValue func = JS_Eval(ctx, src.c_str(), src.size(), impl->pkg.entry.c_str(),
                         JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
  if (JS_IsException(func)) {
    JSValue exc = JS_GetException(ctx);
    errorMessage = errorToString(ctx, exc);
    JS_FreeValue(ctx, exc);
    impl->loading = false;
    endDeadline(impl, prev);
    errorCode = impl->shuttingDown.load() ? "runtime_shutdown" : "syntax_error";
    if (errorCode == "runtime_shutdown") errorMessage = "plugin runtime is shutting down";
    return false;
  }
  impl->entryModule = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(func));
  // Entry evaluation may register exports/hooks (registerFrontend etc.).
  impl->mutatedInCall.store(true);
  JSValue evalResult = JS_EvalFunction(ctx, func);
  if (JS_IsException(evalResult)) {
    JSValue exc = JS_GetException(ctx);
    if (impl->shuttingDown.load()) {
      errorCode = "runtime_shutdown";
      errorMessage = "plugin runtime is shutting down";
    } else if (impl->timedOut.load()) {
      errorCode = "plugin_timeout";
      errorMessage = "plugin entry timed out during load";
    } else {
      errorCode = "load_failed";
      errorMessage = errorToString(ctx, exc);
    }
    JS_FreeValue(ctx, exc);
    impl->loading = false;
    endDeadline(impl, prev);
    return false;
  }
  // JS_EvalFunction on a module may return a promise (quickjs-ng): a rejected
  // module evaluation must fail the load, not be silently dropped.
  bool evalIsPromise = JS_IsPromise(evalResult);
  if (!evalIsPromise) {
    JS_FreeValue(ctx, evalResult);
  }
  bool jobsOk = drainJobs(impl);
  if (!jobsOk || impl->timedOut.load() || impl->shuttingDown.load()) {
    if (evalIsPromise) JS_FreeValue(ctx, evalResult);
    impl->loading = false;
    endDeadline(impl, prev);
    errorCode = impl->shuttingDown.load() ? "runtime_shutdown" : "plugin_timeout";
    errorMessage = impl->shuttingDown.load() ? "plugin runtime is shutting down"
                                             : "plugin entry timed out during load";
    return false;
  }
  if (evalIsPromise) {
    JSPromiseStateEnum st = JS_PromiseState(ctx, evalResult);
    if (st == JS_PROMISE_REJECTED) {
      JSValue exc = JS_PromiseResult(ctx, evalResult);
      errorMessage = errorToString(ctx, exc);
      JS_FreeValue(ctx, exc);
      JS_FreeValue(ctx, evalResult);
      impl->loading = false;
      endDeadline(impl, prev);
      errorCode = impl->shuttingDown.load() ? "runtime_shutdown" : "load_failed";
      return false;
    }
    if (st == JS_PROMISE_PENDING) {
      JS_FreeValue(ctx, evalResult);
      impl->loading = false;
      endDeadline(impl, prev);
      errorCode = impl->shuttingDown.load() ? "runtime_shutdown" : "load_failed";
      errorMessage = "plugin entry has an unsettled top-level promise during load";
      return false;
    }
    JS_FreeValue(ctx, evalResult);
  }
  JSValue ns = JS_GetModuleNamespace(ctx, impl->entryModule);
  if (JS_IsException(ns)) {
    JSValue exc = JS_GetException(ctx);
    errorMessage = errorToString(ctx, exc);
    JS_FreeValue(ctx, exc);
    impl->loading = false;
    endDeadline(impl, prev);
    errorCode = impl->shuttingDown.load() ? "runtime_shutdown" : "load_failed";
    return false;
  }
  impl->moduleNs = ns;
  impl->loading = false;
  bool snapOk = snapshotExports(impl);
  if (!snapOk || impl->timedOut.load() || impl->shuttingDown.load()) {
    // A getter on a hook/export ran past the load deadline or threw: fail the
    // load closed rather than loading a plugin with a silently empty hook set.
    impl->loaded = false;
    if (impl->shuttingDown.load()) {
      errorCode = "runtime_shutdown";
      errorMessage = "plugin runtime is shutting down";
    } else {
      errorCode = impl->timedOut.load() ? "plugin_timeout" : "load_failed";
      errorMessage = impl->timedOut.load() ? "plugin script timed out during load"
                                            : "plugin hook snapshot failed during load";
    }
    endDeadline(impl, prev);
    return false;
  }
  impl->loaded = true;
  impl->lastSnapshotMs = monotonicMs();
  impl->snapshotFailures = 0;
  impl->snapshotDegraded.store(false);
  endDeadline(impl, prev);
  return true;
}

bool PluginJsRuntime::hasHook(ExtensionPhase phase) const {
  if (!impl_) return false;
  {
    std::shared_lock<std::shared_mutex> lock(impl_->hookMutex);
    if (impl_->hookPhases.count(static_cast<int>(phase)) > 0) return true;
  }
  // While the snapshot refresh circuit is open/half-open the snapshot may be
  // stale (e.g. a hook was added after the last successful scan). For policy
  // phases answer conservatively: report the hook as present so callers invoke
  // it (invokePhase does a live lookup and fails closed if a getter throws)
  // instead of silently skipping a policy hook. Observation phases keep the
  // snapshot answer.
  if (impl_->snapshotDegraded.load() && isPolicyPhase(phase)) return true;
  return false;
}

bool PluginJsRuntime::hasExport(const std::string& name) const {
  if (!impl_) return false;
  std::shared_lock<std::shared_mutex> lock(impl_->hookMutex);
  return impl_->exportNames.count(name) > 0 ||
         impl_->exportNames.count("default." + name) > 0;
}

// Scans the module namespace on the worker thread after load() and snapshots
// which phase hooks / named exports exist. Caller threads then consult the
// snapshot instead of touching JSContext. Returns false when the scan could
// not complete (timeout/exception): callers then keep the previous snapshot
// rather than publishing a partial (fail-open) one.
static bool snapshotExports(PluginJsRuntime::Impl* impl) {
  JSContext* ctx = impl->ctx;
  if (!ctx || JS_IsUndefined(impl->moduleNs)) return false;
  auto aborted = [&]() { return impl->timedOut.load() || impl->shuttingDown.load(); };
  // Every non-propagating error exit (exception, timeout/interrupt) must free
  // and clear the pending exception so it cannot pollute the next operation.
  auto fail = [&]() {
    clearPendingException(ctx);
    return false;
  };
  std::set<int> phases;
  for (int i = 0; i <= static_cast<int>(ExtensionPhase::Log); ++i) {
    if (aborted()) return fail();
    ExtensionPhase phase = static_cast<ExtensionPhase>(i);
    JSValue fn = findPhaseFunction(ctx, impl, phaseNames(phase));
    if (JS_IsException(fn)) {
      // An exception during lookup (hostile getter) aborts the scan.
      JSValue exc = JS_GetException(ctx);
      JS_FreeValue(ctx, exc);
      return false;
    }
    if (!JS_IsUndefined(fn) && JS_IsFunction(ctx, fn)) phases.insert(i);
    JS_FreeValue(ctx, fn);
  }
  if (aborted()) return fail();
  std::set<std::string> names;
  // Also snapshot membership of direct `default` object members so hasExport()
  // agrees with callExport()'s fallback lookup (which reads default[name]).
  {
    JSValue dv = JS_GetPropertyStr(ctx, impl->moduleNs, "default");
    if (JS_IsException(dv)) return fail();
    if (JS_IsObject(dv)) {
      JSPropertyEnum* dtab = nullptr;
      uint32_t dlen = 0;
      if (JS_GetOwnPropertyNames(ctx, &dtab, &dlen, dv,
                                 JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0) {
        JS_FreeValue(ctx, dv);
        return fail();
      }
      for (uint32_t d = 0; d < dlen; ++d) {
        if (aborted()) {
          JS_FreePropertyEnum(ctx, dtab, dlen);
          JS_FreeValue(ctx, dv);
          return fail();
        }
        JSValue mv = JS_GetProperty(ctx, dv, dtab[d].atom);
        if (JS_IsException(mv)) {
          JS_FreePropertyEnum(ctx, dtab, dlen);
          JS_FreeValue(ctx, dv);
          return fail();
        }
        bool ok = JS_IsFunction(ctx, mv);
        JS_FreeValue(ctx, mv);
        if (ok) {
          const char* k = JS_AtomToCString(ctx, dtab[d].atom);
          if (!k) {
            clearPendingException(ctx);
            continue;
          }
          names.insert(std::string("default.") + k);
          JS_FreeCString(ctx, k);
        }
      }
      JS_FreePropertyEnum(ctx, dtab, dlen);
    }
    JS_FreeValue(ctx, dv);
  }
  JSPropertyEnum* tab = nullptr;
  uint32_t len = 0;
  if (JS_GetOwnPropertyNames(ctx, &tab, &len, impl->moduleNs,
                             JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0) {
    return fail();
  }
  for (uint32_t i = 0; i < len; ++i) {
    if (aborted()) {
      JS_FreePropertyEnum(ctx, tab, len);
      return fail();
    }
    const char* key = JS_AtomToCString(ctx, tab[i].atom);
    if (!key) {
      clearPendingException(ctx);
      continue;
    }
    std::string name(key);
    JS_FreeCString(ctx, key);
    JSValue v = JS_GetProperty(ctx, impl->moduleNs, tab[i].atom);
    if (JS_IsException(v)) {
      JS_FreePropertyEnum(ctx, tab, len);
      return fail();
    }
    bool isFn = JS_IsFunction(ctx, v);
    JS_FreeValue(ctx, v);
    if (!isFn) continue;
    names.insert(name);
    // Expose default-object members as "<group>.<member>" (middleware/hooks).
    if (name == "default") {
      JSValue def = JS_GetProperty(ctx, impl->moduleNs, tab[i].atom);
      if (JS_IsException(def)) {
        JS_FreePropertyEnum(ctx, tab, len);
        return fail();
      }
      if (JS_IsObject(def)) {
        for (const char* group : {"middleware", "hooks"}) {
          if (aborted()) {
            JS_FreeValue(ctx, def);
            JS_FreePropertyEnum(ctx, tab, len);
            return fail();
          }
          JSValue grp = JS_GetPropertyStr(ctx, def, group);
          if (JS_IsException(grp)) {
            JS_FreeValue(ctx, def);
            JS_FreePropertyEnum(ctx, tab, len);
            return fail();
          }
          if (JS_IsObject(grp)) {
            JSPropertyEnum* gtab = nullptr;
            uint32_t glen = 0;
            if (JS_GetOwnPropertyNames(ctx, &gtab, &glen, grp,
                                       JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0) {
              JS_FreeValue(ctx, grp);
              JS_FreeValue(ctx, def);
              JS_FreePropertyEnum(ctx, tab, len);
              return fail();
            }
            for (uint32_t g = 0; g < glen; ++g) {
              if (aborted()) {
                JS_FreePropertyEnum(ctx, gtab, glen);
                JS_FreeValue(ctx, grp);
                JS_FreeValue(ctx, def);
                JS_FreePropertyEnum(ctx, tab, len);
                return fail();
              }
              const char* gk = JS_AtomToCString(ctx, gtab[g].atom);
              if (!gk) {
                clearPendingException(ctx);
                continue;
              }
              std::string member(gk);
              JS_FreeCString(ctx, gk);
              JSValue mv = JS_GetProperty(ctx, grp, gtab[g].atom);
              if (JS_IsException(mv)) {
                JS_FreePropertyEnum(ctx, gtab, glen);
                JS_FreeValue(ctx, grp);
                JS_FreeValue(ctx, def);
                JS_FreePropertyEnum(ctx, tab, len);
                return fail();
              }
              bool ok = JS_IsFunction(ctx, mv);
              JS_FreeValue(ctx, mv);
              if (ok) names.insert(std::string(group) + "." + member);
            }
            JS_FreePropertyEnum(ctx, gtab, glen);
          }
          JS_FreeValue(ctx, grp);
        }
      }
      JS_FreeValue(ctx, def);
    }
  }
  JS_FreePropertyEnum(ctx, tab, len);
  if (aborted()) return fail();
  {
    std::unique_lock<std::shared_mutex> lock(impl->hookMutex);
    impl->hookPhases = std::move(phases);
    impl->exportNames = std::move(names);
  }
  return true;
}

bool isHeaderFieldNameLocal(const std::string& name) {
  if (name.empty() || name.size() > 128) return false;
  for (unsigned char c : name) {
    if (c <= 0x20 || c >= 0x7f || c == ':' || c == '/' || c == '\\') return false;
  }
  return true;
}
bool containsHeaderBreakLocal(const std::string& s) {
  return s.find('\r') != std::string::npos || s.find('\n') != std::string::npos ||
         s.find('\0') != std::string::npos;
}

ExtensionInvokeResult PluginJsRuntime::invokePhase(ExtensionPhase phase,
                                                   const Json::Value& payload,
                                                   const ExtensionHostContext& hostCtx,
                                                   PluginRequestState* dsState,
                                                   const PluginRequestMeta* dsMeta) {
  ExtensionInvokeResult out;
  if (!impl_ || !impl_->ctx || !impl_->loaded) return out;
  JSContext* ctx = impl_->ctx;
  // The deadline must cover the property lookups too: a getter on `default`
  // can run arbitrary script.
  bool isPolicyPhase = phase == ExtensionPhase::IngressRequest ||
                       phase == ExtensionPhase::ProviderSelected ||
                       phase == ExtensionPhase::UpstreamRequest ||
                       phase == ExtensionPhase::ResponseChunk ||
                       phase == ExtensionPhase::ResponseComplete;
  if (isPolicyPhase) impl_->policyInCall.store(true);
  int64_t prev = beginCall(impl_.get(), impl_->services.jsTimeoutMs);
  CallScope callScope(impl_.get());
  JSValue fn = findPhaseFunction(ctx, impl_.get(), phaseNames(phase));
  if (JS_IsException(fn)) {
    // A throwing getter on the namespace/default must not silently look like
    // "hook absent" (which would fail open). Fail the call closed; the
    // previous snapshot stays in place for other callers.
    JSValue exc = JS_GetException(ctx);
    std::string msg = errorToString(ctx, exc);
    JS_FreeValue(ctx, exc);
    endDeadline(impl_.get(), prev);
    out.hookFound = true;
    out.failed = true;
    out.failureCode = impl_->timedOut.load() ? "plugin_timeout" : "plugin_error";
    out.failureMessage = msg.empty() ? "hook lookup failed" : msg;
    return out;
  }
  if (JS_IsUndefined(fn)) {
    endDeadline(impl_.get(), prev);
    out.hookFound = false;
    return out;
  }
  if (!JS_IsFunction(ctx, fn)) {
    JS_FreeValue(ctx, fn);
    endDeadline(impl_.get(), prev);
    out.hookFound = false;
    return out;
  }
  out.hookFound = true;
  calls_++;
  // Policy phase: a hook may have been removed/added at runtime; mark so the
  // end-of-call refresh re-snapshots (bounded + failure-budgeted).
  impl_->mutatedInCall.store(true);

  // Deep redact the payload: nested credential-named fields (e.g. a body
  // object with `token`/`api_key`) must not reach plugin JS.
  Json::Value redactedPayload = redactJsonForPlugin(payload);
  JSValue arg = jsonToJs(ctx, redactedPayload);
  if (!JS_IsObject(arg)) {
    JS_FreeValue(ctx, arg);
    arg = JS_NewObject(ctx);
  }
  // Context snapshot attached as `arg.ctx` (for plugins that want it inline).
  Json::Value ctxJson(Json::objectValue);
  ctxJson["requestId"] = hostCtx.requestId;
  ctxJson["attemptNo"] = static_cast<int>(hostCtx.attemptNo);
  ctxJson["userId"] = !hostCtx.userId.empty() ? Json::Value(hostCtx.userId)
                                                : Json::Value(Json::nullValue);
  ctxJson["model"] = hostCtx.model;
  ctxJson["protocol"] = hostCtx.protocol;
  ctxJson["stream"] = hostCtx.stream;
  if (!hostCtx.sessionId.empty()) ctxJson["sessionId"] = hostCtx.sessionId;
  Json::Value prov(Json::objectValue);
  if (!hostCtx.accountId.empty()) prov["accountId"] = hostCtx.accountId;
  if (!hostCtx.templateId.empty()) prov["templateId"] = hostCtx.templateId;
  if (!hostCtx.providerProtocol.empty()) prov["protocol"] = hostCtx.providerProtocol;
  if (!hostCtx.providerModel.empty()) prov["model"] = hostCtx.providerModel;
  if (!hostCtx.endpoint.empty()) prov["endpoint"] = redactUrlForPlugin(hostCtx.endpoint);
  if (!hostCtx.baseUrl.empty()) prov["baseUrl"] = redactUrlForPlugin(hostCtx.baseUrl);
  if (!prov.empty()) ctxJson["provider"] = prov;
  ctxJson = redactJsonForPlugin(ctxJson);
  JS_SetPropertyStr(ctx, arg, "ctx", jsonToJs(ctx, ctxJson));

  // Make the explicit ctx and request state visible to ctx()/requestKv().
  impl_->explicitCtxHost = ctxJson;
  impl_->hasExplicitHost = true;
  impl_->activeState = dsState;
  if (dsMeta) impl_->activeMeta = *dsMeta;
  impl_->activeMeta.requestId = hostCtx.requestId;
  impl_->activeMeta.userId = hostCtx.userId;
  impl_->activeMeta.model = hostCtx.model;
  impl_->activeMeta.protocol = hostCtx.protocol;
  impl_->activeMeta.sessionId = hostCtx.sessionId;
  impl_->activeMeta.stream = hostCtx.stream;

  JSValue result = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
  JS_FreeValue(ctx, arg);
  JS_FreeValue(ctx, fn);
  Json::Value outJson;
  std::string errCode, errMsg;
  bool ok = settleCallResult(impl_.get(), result, outJson, errCode, errMsg);
  if (impl_->timedOut.load()) {
    ok = false;
    errCode = "plugin_timeout";
    errMsg = "plugin script timed out";
  }
  endDeadline(impl_.get(), prev);
  impl_->hasExplicitHost = false;
  impl_->explicitCtxHost = Json::Value(Json::objectValue);
  impl_->activeState = nullptr;
  if (!ok) {
    errors_++;
    setLastError(errMsg);
    out.failed = true;
    out.failureCode = errCode;
    out.failureMessage = errMsg;
    return out;
  }
  // Translate only the decision fields meaningful for the current phase.
  {
    bool isIngress = phase == ExtensionPhase::IngressRequest;
    bool isSelect = phase == ExtensionPhase::ProviderSelected;
    bool isUpstream = phase == ExtensionPhase::UpstreamRequest;
    bool isChunk = phase == ExtensionPhase::ResponseChunk;
    bool isComplete = phase == ExtensionPhase::ResponseComplete;
    (void)isComplete;
    if (!isIngress && !isSelect && !isUpstream && !isChunk) {
      return out; // Log/ResponseComplete: no decision surface
    }
    if (outJson.isObject()) {
    if (outJson.isMember("abort") && outJson["abort"].isBool() &&
        outJson["abort"].asBool()) {
      out.decision.abort = true;
      out.decision.errorCode = outJson.isMember("errorCode") && outJson["errorCode"].isString()
                                   ? outJson["errorCode"].asString()
                                   : "request_rejected";
      out.decision.errorMessage =
          outJson.isMember("errorMessage") && outJson["errorMessage"].isString()
              ? outJson["errorMessage"].asString()
              : "Request rejected by plugin";
    }
    if (isIngress && outJson.isMember("headers") && outJson["headers"].isObject()) {
      for (const auto& name : outJson["headers"].getMemberNames()) {
        PluginHeaderOp op;
        op.name = name;
        if (outJson["headers"][name].isNull()) {
          op.remove = true;
        } else {
          op.value = outJson["headers"][name].isString()
                         ? outJson["headers"][name].asString()
                         : dumpJson(outJson["headers"][name]);
        }
        out.decision.headerOps.push_back(std::move(op));
      }
    }
    if (isSelect && outJson.isMember("selectedIndex") && outJson["selectedIndex"].isNumeric()) {
      out.decision.selectedCandidate = outJson["selectedIndex"].asUInt();
    }
    if (isChunk && outJson.isMember("drop") && outJson["drop"].isBool()) {
      ChunkPatch cp;
      cp.drop = outJson["drop"].asBool();
      out.decision.chunkPatch = cp;
    }
    if (isChunk && outJson.isMember("delta") && outJson["delta"].isString()) {
      if (!out.decision.chunkPatch) out.decision.chunkPatch = ChunkPatch();
      out.decision.chunkPatch->delta = outJson["delta"].asString();
    }
    if (isUpstream && outJson.isMember("patch") && outJson["patch"].isObject()) {
      const Json::Value& p = outJson["patch"];
      if (p.isMember("headers") && p["headers"].isObject()) {
        if (!out.decision.upstreamPatch) out.decision.upstreamPatch = UpstreamPatch();
        for (const auto& name : p["headers"].getMemberNames()) {
          out.decision.upstreamPatch->headers[name] =
              p["headers"][name].isString() ? p["headers"][name].asString()
                                            : dumpJson(p["headers"][name]);
        }
      }
      if (p.isMember("endpoint") && p["endpoint"].isString()) {
        if (!out.decision.upstreamPatch) out.decision.upstreamPatch = UpstreamPatch();
        out.decision.upstreamPatch->endpoint = p["endpoint"].asString();
      }
      if (p.isMember("body") && p["body"].isString()) {
        if (!out.decision.upstreamPatch) out.decision.upstreamPatch = UpstreamPatch();
        out.decision.upstreamPatch->body = p["body"].asString();
      }
    }
    if ((isUpstream || isIngress) && outJson.isMember("shortCircuit") && outJson["shortCircuit"].isObject()) {
      const Json::Value& sc = outJson["shortCircuit"];
        int status = sc.isMember("status") && sc["status"].isInt() ? sc["status"].asInt() : 200;
        if (status < 100 || status > 599) {
          errors_++;
          setLastError("shortCircuit status out of range");
          out.hookFound = false;
          out.failed = true;
          out.failureCode = "plugin_invalid_status";
          out.failureMessage = "shortCircuit status must be 100..599";
          return out;
        }
        PluginHttpResponse resp;
        resp.status = status;
        resp.body = sc.isMember("body") && sc["body"].isString() ? sc["body"].asString() : "";
        if (sc.isMember("contentType") && sc["contentType"].isString()) {
          resp.contentType = sc["contentType"].asString();
        }
        if (sc.isMember("headers") && sc["headers"].isObject()) {
          for (const auto& name : sc["headers"].getMemberNames()) {
            if (!isHeaderFieldNameLocal(name) || containsHeaderBreakLocal(name)) {
              errors_++;
              setLastError("shortCircuit header name invalid");
              out.hookFound = false;
              out.failed = true;
              out.failureCode = "plugin_forbidden_header";
              out.failureMessage = "shortCircuit header name invalid";
              return out;
            }
            std::string ln = toLower(name);
            if (isForbiddenResponseHeader(ln)) continue;
            if (resp.headers.size() >= 64) continue;
            bool dup = false;
            for (const auto& existing : resp.headers) {
              if (toLower(existing.first) == ln) dup = true;
            }
            if (dup) continue;
            std::string val = sc["headers"][name].isString() ? sc["headers"][name].asString()
                                                             : dumpJson(sc["headers"][name]);
            if (containsHeaderBreakLocal(val) || val.size() > 4096) {
              out.hookFound = false;
              out.failed = true;
              out.failureCode = "plugin_forbidden_header";
              out.failureMessage = "shortCircuit header value contains CR/LF";
              return out;
            }
            resp.headers[name] = val;
          }
        }
        if (containsHeaderBreakLocal(resp.contentType)) resp.contentType = "application/json";
        if (resp.body.size() > 1024 * 1024) {
          out.hookFound = false;
          out.failed = true;
          out.failureCode = "plugin_invalid_response";
          out.failureMessage = "shortCircuit body too large";
          return out;
        }
        out.decision.shortCircuit = resp;
    }
  }
  }
  return out;
}

bool PluginJsRuntime::callExport(const std::string& name, const std::vector<Json::Value>& args,
                                 Json::Value& outJson, std::string& errorCode,
                                 std::string& errorMessage, int timeoutMs) {
  return callExportWithSecret(name, args, std::string(), outJson, errorCode, errorMessage,
                              timeoutMs);
}

bool PluginJsRuntime::callExportWithSecret(const std::string& name,
                                           const std::vector<Json::Value>& args,
                                           const std::string& authSecret, Json::Value& outJson,
                                           std::string& errorCode, std::string& errorMessage,
                                           int timeoutMs, std::vector<std::string> authSecretHosts,
                                           std::vector<std::string> authSecretSchemes,
                                           const Json::Value& credentials,
                                           const Json::Value& nonSecretCredentials) {
  if (impl_) impl_->policyInCall.store(true);
  errorCode.clear();
  errorMessage.clear();
  if (!impl_ || !impl_->ctx || JS_IsUndefined(impl_->moduleNs) || !impl_->loaded) {
    errorCode = "plugin_not_loaded";
    errorMessage = "plugin runtime is not loaded";
    return false;
  }
  JSContext* ctx = impl_->ctx;
  int64_t prev = beginCall(impl_.get(), timeoutMs);
  CallScope callScope(impl_.get());
  JSValue fn = JS_GetPropertyStr(ctx, impl_->moduleNs, name.c_str());
  if (JS_IsException(fn) || !JS_IsFunction(ctx, fn)) {
    if (JS_IsException(fn)) clearPendingException(ctx);
    JS_FreeValue(ctx, fn);
    JSValue def = JS_GetPropertyStr(ctx, impl_->moduleNs, "default");
    if (JS_IsException(def)) {
      clearPendingException(ctx);
      JS_FreeValue(ctx, def);
      def = JS_UNDEFINED;
    }
    if (!JS_IsException(def) && JS_IsObject(def)) {
      fn = JS_GetPropertyStr(ctx, def, name.c_str());
      JS_FreeValue(ctx, def);
    } else {
      JS_FreeValue(ctx, def);
      fn = JS_UNDEFINED;
    }
    if (JS_IsException(fn) || !JS_IsFunction(ctx, fn)) {
      if (JS_IsException(fn)) clearPendingException(ctx);
      JS_FreeValue(ctx, fn);
      endDeadline(impl_.get(), prev);
      errorCode = "hook_missing";
      errorMessage = "plugin does not export " + name;
      return false;
    }
  }
  std::vector<JSValue> argv;
  argv.reserve(args.size());
  for (const auto& a : args) argv.push_back(jsonToJs(ctx, a));
  if (credentials.isObject() && !argv.empty() && JS_IsObject(argv[0])) {
    JSValue refs = JS_NewObjectProto(ctx, JS_NULL);
    for (const auto& key : credentials.getMemberNames()) {
      JSValue value;
      if (nonSecretCredentials.isObject() && nonSecretCredentials.isMember(key) &&
          nonSecretCredentials[key].isString()) {
        value = JS_NewString(ctx, nonSecretCredentials[key].asString().c_str());
      } else {
        value = impl_->newSecretRef(ctx, credentials[key].asString(),
                                    authSecretHosts, authSecretSchemes, true);
      }
      if (JS_IsException(value) || JS_SetPropertyStr(ctx, refs, key.c_str(), value) < 0) {
        JS_FreeValue(ctx, refs);
        for (auto& value : argv) JS_FreeValue(ctx, value);
        JS_FreeValue(ctx, fn);
        clearPendingException(ctx);
        endDeadline(impl_.get(), prev);
        errorCode = "task_credentials_unavailable";
        return false;
      }
    }
    JS_SetPropertyStr(ctx, argv[0], "credentials", refs);
  }
  if (!authSecret.empty() && !argv.empty() && JS_IsObject(argv[0])) {
    // Hosts derived from task target URLs are exact bindings (host or
    // host:port), never patterns: a "*" / ".com" target must fail closed.
    JSValue ref = impl_->newSecretRef(ctx, authSecret, std::move(authSecretHosts),
                                      std::move(authSecretSchemes), /*exactHosts=*/true);
    if (!JS_IsException(ref)) {
      JS_SetPropertyStr(ctx, argv[0], "auth_value", ref);
    }
  }
  JSValue result = JS_Call(ctx, fn, JS_UNDEFINED, static_cast<int>(argv.size()),
                           argv.empty() ? nullptr : argv.data());
  for (auto& a : argv) JS_FreeValue(ctx, a);
  JS_FreeValue(ctx, fn);
  bool ok = settleCallResult(impl_.get(), result, outJson, errorCode, errorMessage);
  if (impl_->timedOut.load()) {
    ok = false;
    errorCode = "plugin_timeout";
    errorMessage = "plugin script timed out";
  }
  endDeadline(impl_.get(), prev);
  if (!ok) {
    errors_++;
    setLastError(errorMessage);
  }
  return ok;
}

// Sets the ctx snapshot used by ctx()/host calls during a plugin task.
void PluginJsRuntime::setTaskContext(const Json::Value& ctxJson) {
  if (!impl_) return;
  impl_->explicitCtxHost = ctxJson;
  impl_->hasExplicitHost = true;
}

void PluginJsRuntime::resetTaskContext() {
  if (!impl_) return;
  impl_->hasExplicitHost = false;
  impl_->explicitCtxHost = Json::Value(Json::objectValue);
}

void PluginJsRuntime::updateConfig(const Json::Value& config) {
  if (!impl_) return;
  impl_->services.config = config;
}

std::string PluginJsRuntime::Impl::randomToken() { return randomHex(16); }

void PluginJsRuntime::clearSecretTokens() {
  if (!impl_) return;
  impl_->clearSecretRefs();
}

bool PluginJsRuntime::invokeRoute(int handlerIndex, const Json::Value& requestArg,
                                  Json::Value& outJson, std::string& errorCode,
                                  std::string& errorMessage) {
  if (impl_) impl_->policyInCall.store(true);
  errorCode.clear();
  errorMessage.clear();
  if (!impl_ || !impl_->ctx || !impl_->routeHandlers || handlerIndex < 0 ||
      static_cast<size_t>(handlerIndex) >= impl_->routeHandlers->size()) {
    errorCode = "route_missing";
    errorMessage = "route handler not found";
    return false;
  }
  JSContext* ctx = impl_->ctx;
  JSValue fn = JS_DupValue(ctx, (*impl_->routeHandlers)[static_cast<size_t>(handlerIndex)]);
  JSValue arg = jsonToJs(ctx, requestArg);
  int64_t prev = beginCall(impl_.get(), impl_->services.jsTimeoutMs);
  CallScope callScope(impl_.get());
  JSValue result = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
  JS_FreeValue(ctx, arg);
  JS_FreeValue(ctx, fn);
  bool ok = settleCallResult(impl_.get(), result, outJson, errorCode, errorMessage);
  if (impl_->timedOut.load()) {
    ok = false;
    errorCode = "plugin_timeout";
    errorMessage = "plugin script timed out";
  }
  endDeadline(impl_.get(), prev);
  if (!ok) {
    errors_++;
    setLastError(errorMessage);
  }
  return ok;
}

bool PluginJsRuntime::invokeProviderDef(int defIndex, const std::string& member,
                                        const std::vector<Json::Value>& args, Json::Value& outJson,
                                        std::string& errorCode, std::string& errorMessage,
                                        int timeoutMs) {
  if (impl_) impl_->policyInCall.store(true);
  errorCode.clear();
  errorMessage.clear();
  if (!impl_ || !impl_->ctx || !impl_->providerDefs || defIndex < 0 ||
      static_cast<size_t>(defIndex) >= impl_->providerDefs->size()) {
    errorCode = "provider_missing";
    errorMessage = "provider definition not found";
    return false;
  }
  JSContext* ctx = impl_->ctx;
  int64_t prev = beginCall(impl_.get(), timeoutMs);
  CallScope callScope(impl_.get());
  JSValue def = JS_DupValue(ctx, (*impl_->providerDefs)[static_cast<size_t>(defIndex)]);
  JSValue fn = JS_GetPropertyStr(ctx, def, member.c_str());
  if (JS_IsException(fn) || !JS_IsFunction(ctx, fn)) {
    if (JS_IsException(fn)) clearPendingException(ctx);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, def);
    endDeadline(impl_.get(), prev);
    errorCode = "provider_missing";
    errorMessage = "provider definition member missing: " + member;
    return false;
  }
  std::vector<JSValue> argv;
  argv.reserve(args.size());
  for (const auto& a : args) argv.push_back(jsonToJs(ctx, a));
  JSValue result = JS_Call(ctx, fn, def, static_cast<int>(argv.size()),
                           argv.empty() ? nullptr : argv.data());
  for (auto& a : argv) JS_FreeValue(ctx, a);
  JS_FreeValue(ctx, fn);
  JS_FreeValue(ctx, def);
  bool ok = settleCallResult(impl_.get(), result, outJson, errorCode, errorMessage);
  if (impl_->timedOut.load()) {
    ok = false;
    errorCode = "plugin_timeout";
    errorMessage = "plugin script timed out";
  }
  endDeadline(impl_.get(), prev);
  if (!ok) {
    errors_++;
    setLastError(errorMessage);
  }
  return ok;
}

bool PluginJsRuntime::invokeTimer(uint64_t timerId, std::string& errorMessage) {
  if (!impl_ || !impl_->ctx) return false;
  JSContext* ctx = impl_->ctx;
  JsTimerState* target = nullptr;
  for (auto& t : impl_->timers) {
    if (t->id == timerId) {
      target = t.get();
      break;
    }
  }
  if (!target || target->cancelled || JS_IsUndefined(target->callback)) return true;
  if (target->running) {
    errorMessage = "timer_overlap";
    return false;
  }
  target->running = true;
  int64_t prev = beginCall(impl_.get(), impl_->services.jsTimeoutMs);
  CallScope callScope(impl_.get());
  JSValue result = JS_Call(ctx, target->callback, JS_UNDEFINED, 0, nullptr);
  Json::Value ignored;
  std::string errCode, errMsg;
  bool ok = settleCallResult(impl_.get(), result, ignored, errCode, errMsg);
  if (impl_->timedOut.load()) {
    ok = false;
    errCode = "plugin_timeout";
    errMsg = "plugin script timed out";
  }
  endDeadline(impl_.get(), prev);
  target->running = false;
  if (target->oneShot || target->cancelled) {
    JS_FreeValue(ctx, target->callback);
    target->callback = JS_UNDEFINED;
  } else if (!target->cronExpr.empty()) {
    CronSpec spec;
    if (parseCron(target->cronExpr, spec)) {
      int64_t wallNow = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
      int64_t nextWall = nextCronMs(spec, wallNow);
      if (nextWall <= 0) {
        // No upcoming match within the search window: park far in the future
        // instead of busy-looping every millisecond.
        target->dueMs = monotonicMs() + 24LL * 3600 * 1000;
      } else {
        target->dueMs = monotonicMs() + std::max<int64_t>(1, nextWall - wallNow);
      }
    } else {
      target->dueMs = monotonicMs() + std::max<int64_t>(1, target->intervalMs);
    }
  } else {
    target->dueMs = monotonicMs() + std::max<int64_t>(1, target->intervalMs);
  }
  if (!ok) {
    errors_++;
    setLastError(errMsg);
    errorMessage = errCode + ": " + errMsg;
    if (impl_->services.log) {
      impl_->services.log(2, "timer callback failed: " + sanitizeForLog(errorMessage, 300));
    }
    return false;
  }
  return true;
}

std::vector<PluginJsRuntime::DueTimer> PluginJsRuntime::takeDueTimers(int64_t nowMs) {
  std::vector<DueTimer> due;
  if (!impl_) return due;
  for (auto it = impl_->timers.begin(); it != impl_->timers.end();) {
    JsTimerState& t = **it;
    if (t.cancelled || JS_IsUndefined(t.callback)) {
      it = impl_->timers.erase(it);
      continue;
    }
    if (!t.running && t.dueMs <= nowMs) {
      due.push_back(DueTimer{t.id, t.intervalMs});
    }
    ++it;
  }
  return due;
}

Json::Value PluginJsRuntime::lifecycleJson() const { return impl_->lifecycle; }

// ---------------------------------------------------------------------------
// PluginJsWorker
// ---------------------------------------------------------------------------
struct PluginJsWorker::Impl : std::enable_shared_from_this<PluginJsWorker::Impl> {
  struct Job {
    std::function<void()> fn;
    std::shared_ptr<std::atomic<bool>> done;      // fn completed
    std::shared_ptr<std::atomic<bool>> cancelled; // never started (timeout / stop)
    std::shared_ptr<std::atomic<bool>> dropped;   // discarded by stop(): did NOT run
    std::shared_ptr<std::atomic<bool>> threw;     // fn threw: caller must fail closed
    // 0 = queued, 1 = claimed by the worker (will run), 2 = cancelled by caller.
    // A single CAS makes "start vs cancel" mutually exclusive.
    std::shared_ptr<std::atomic<int>> state;
    bool detached = false;
    std::function<bool()> yieldable;   // true while blocked awaiting an event
    std::function<uint64_t()> progress; // monotonically increasing heartbeat
  };
  std::thread thread;
  std::mutex controlMutex; // serializes start()/stop()
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<Job> queue;
  static constexpr size_t kMaxQueue = 256;
  bool stop = false; // guarded by mutex
  std::atomic<bool> started{false};
  std::string pluginId;
  std::thread::id threadId{};
  std::atomic<bool> busy{false};
  std::atomic<bool> timedOut{false};
  std::atomic<bool> awaitingExternal{false};
  std::mutex threadIdMutex;
  std::function<void()> onWorkerExit;
  // Set by the worker loop just before the thread returns; stop() waits on it
  // (bounded) instead of joining without a deadline.
  std::atomic<bool> exited{false};
  static constexpr int kStopJoinTimeoutMs = 5000;
};

PluginJsWorker::PluginJsWorker() : impl_(std::make_shared<Impl>()) {}
PluginJsWorker::~PluginJsWorker() { stop(); }

void PluginJsWorker::start(const std::string& pluginId, std::function<void()> onWorkerExit) {
  auto shared = impl_;
  if (!shared) return;
  std::lock_guard<std::mutex> control(shared->controlMutex);
  if (shared->started.load()) return;
  {
    std::lock_guard<std::mutex> lock(shared->mutex);
    if (shared->stop) return; // a stopped worker is never restarted
  }
  shared->pluginId = pluginId;
  shared->onWorkerExit = std::move(onWorkerExit);
  shared->exited.store(false);
  // The thread owns a reference to the shared Impl (not `this`), so a worker
  // object going away cannot leave the thread touching freed memory.
  shared->thread = std::thread([shared]() {
    {
      std::lock_guard<std::mutex> lock(shared->threadIdMutex);
      shared->threadId = std::this_thread::get_id();
    }
    for (;;) {
      Impl::Job job;
      {
        std::unique_lock<std::mutex> lock(shared->mutex);
        shared->cv.wait(lock, [&shared]() { return shared->stop || !shared->queue.empty(); });
        if (shared->queue.empty()) {
          if (shared->stop) break;
          continue;
        }
        job = std::move(shared->queue.front());
        shared->queue.pop_front();
      }
      // Atomic claim via CAS on `state`: either the worker claims the job
      // (0 -> 1) or a caller cancels it (0 -> 2); never both. A cancelled job
      // is never executed; a claimed job cannot be cancelled anymore.
      if (job.state) {
        int expected = 0;
        bool claimed = job.state->compare_exchange_strong(expected, 1);
        if (!claimed && expected == 2) {
          // Caller cancelled the job before it started: never execute it.
          if (job.done) job.done->store(true);
          continue;
        }
        // expected == 1 would mean someone else claimed it (unreachable: one
        // worker thread); proceed.
      }
      if (job.cancelled && job.cancelled->load()) {
        if (job.done) job.done->store(true);
        continue;
      }
      shared->busy.store(true);
      if (job.fn) {
        // A job exception must never std::terminate the process; log it and
        // keep the worker alive for subsequent jobs.
        try {
          job.fn();
        } catch (const std::exception& e) {
          if (job.threw) job.threw->store(true);
          std::string msg = e.what() ? e.what() : "std::exception";
          std::fprintf(stderr, "matrixrouter: plugin worker job exception [%s]: %s\n",
                       shared->pluginId.c_str(), sanitizeForLog(msg, 300).c_str());
        } catch (...) {
          if (job.threw) job.threw->store(true);
          std::fprintf(stderr, "matrixrouter: plugin worker job exception [%s]: unknown\n",
                       shared->pluginId.c_str());
        }
      }
      shared->busy.store(false);
      if (job.done) job.done->store(true);
    }
    // Nothing queued runs after stop; jobs were marked cancelled/dropped.
    // Destroy the dropped jobs here (on the worker thread, lock released) so
    // releasing a job's captured shared_ptrs never destroys a JS runtime or
    // its Impl on the stopping caller's thread.
    std::deque<Impl::Job> dropped;
    {
      std::lock_guard<std::mutex> lock(shared->mutex);
      dropped.swap(shared->queue);
    }
    dropped.clear();
    // Reap zombies owned by THIS thread from an EARLIER exit (this thread has
    // provably left its JS loop, so it is safe to finalize them here). This
    // runs BEFORE the exit hook so a zombie retained by the hook just below
    // is never reaped in the same pass (its owner loop is this thread and it
    // may still be referenced by a stuck job); it is reaped at the start of
    // the next worker-exit that reuses this thread, or at process exit.
    {
      std::lock_guard<std::mutex> lock(zombieMutex());
      for (auto& z : zombieList()) {
        if (z && z->ownedByCurrentThread()) z->markReapable();
      }
    }
    sweepZombiesOwnedByCurrentThread();
    // Worker-exit hook (JS finalize / zombie retention): runs on the worker
    // thread after the in-flight job finished, so QuickJS is freed by a thread
    // that no longer races it.
    if (shared->onWorkerExit) {
      try {
        shared->onWorkerExit();
      } catch (...) {
      }
    }
    shared->exited.store(true);
  });
  shared->started.store(true);
}

void PluginJsWorker::stop() {
  auto shared = impl_;
  if (!shared) return;
  std::lock_guard<std::mutex> control(shared->controlMutex);
  if (!shared->started.load()) return;
  shared->started.store(false);
  std::deque<Impl::Job> dropped;
  {
    std::lock_guard<std::mutex> lock(shared->mutex);
    shared->stop = true;
    for (auto& job : shared->queue) {
      // Queued work is discarded, not completed: never mark it done (that
      // would make the caller read an uninitialised result and let a policy
      // hook appear to have succeeded). A cancelled/dropped job stays
      // un-run; the waiter observes a failure via its `dropped` flag.
      if (job.state) {
        int expected = 0;
        job.state->compare_exchange_strong(expected, 2);
      }
      if (job.cancelled) job.cancelled->store(true);
      if (job.dropped) job.dropped->store(true);
    }
    // Move the jobs out; they are destroyed after the lock is released so a
    // captured shared_ptr (e.g. a PluginJsRuntime) never runs its destructor
    // while the mutex is held. If the worker is stuck in JS, the lambda's
    // shared_ptr is the last reference: the runtime's destructor is now safe
    // because shutdown() from a non-owner thread only marks the terminal
    // state and never frees JS (see PluginJsRuntime::shutdown).
    dropped.swap(shared->queue);
  }
  shared->cv.notify_all();
  dropped.clear();
  // Bounded join: a worker stuck in a non-interruptible job (e.g. a job that
  // ignores the JS interrupt) must not block unload/process exit forever.
  // Wait up to kStopJoinTimeoutMs for the loop to exit, then detach the
  // thread; the shared Impl keeps the thread's state alive until it returns
  // and the zombie/orphan registry retains any non-finalized JS runtime.
  if (shared->thread.joinable()) {
    int64_t deadline = monotonicMs() + Impl::kStopJoinTimeoutMs;
    while (!shared->exited.load() && monotonicMs() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (shared->exited.load()) {
      shared->thread.join();
    } else {
      // Timed out: detach rather than blocking forever. `shared` (Impl) keeps
      // the loop's memory alive; a non-finalized JS runtime is retained by the
      // zombie/orphan registry, never freed from this caller thread.
      shared->thread.detach();
    }
  }
}

PluginJsWorker::RunOutcome PluginJsWorker::runOutcome(
    const std::function<void()>& fn, int timeoutMs,
    std::function<bool()> yieldable, std::function<uint64_t()> progress) {
  RunOutcome oc;
  auto shared = impl_;
  bool sameThread = false;
  {
    std::lock_guard<std::mutex> lock(shared->threadIdMutex);
    sameThread = std::this_thread::get_id() == shared->threadId;
  }
  if (!shared->started.load() || sameThread) {
    // JS must only run on the worker thread; refuse when the worker is not
    // running (shutdown/unload) instead of running it inline on the caller.
    oc.queued = true;
    return oc;
  }
  auto done = std::make_shared<std::atomic<bool>>(false);
  auto cancelled = std::make_shared<std::atomic<bool>>(false);
  auto dropped = std::make_shared<std::atomic<bool>>(false);
  auto threw = std::make_shared<std::atomic<bool>>(false);
  auto state = std::make_shared<std::atomic<int>>(0);
  {
    std::lock_guard<std::mutex> lock(shared->mutex);
    if (shared->stop || shared->queue.size() >= Impl::kMaxQueue) {
      oc.queued = true;
      return oc;
    }
    shared->queue.push_back(Impl::Job{fn, done, cancelled, dropped, threw, state, false,
                                      std::move(yieldable), std::move(progress)});
  }
  shared->cv.notify_one();
  int64_t start = monotonicMs();
  if (timeoutMs <= 0) timeoutMs = 1000; // never wait forever
  int64_t waitUntil = start + timeoutMs + 500;
  int64_t hardLimit = start + static_cast<int64_t>(timeoutMs) * 4 + 500;
  uint64_t lastProgress = 0;
  for (;;) {
    if (done->load()) {
      if (dropped->load()) {
        oc.queued = true;
        return oc;
      }
      oc.completed = true;
      oc.threw = threw->load();
      return oc;
    }
    if (dropped->load()) {
      oc.queued = true;
      return oc;
    }
    int64_t now = monotonicMs();
    if (waitUntil > 0 && now > waitUntil) {
      // A job waiting on an external event (pending fetch) with a live
      // heartbeat is not stuck: extend while progress keeps moving, bounded.
      bool extend = false;
      if (yieldable && progress && now < hardLimit && yieldable()) {
        uint64_t p = progress();
        // Real progress only: a value that keeps changing because the waiter
        // polls (or an unconditional timer) must not hold the wait open. The
        // heartbeat counter is advanced only when JS work actually executed.
        if (p != lastProgress) {
          lastProgress = p;
          extend = true;
        }
      }
      if (!extend) {
        // Atomic claim/cancel: only cancel when the worker has not claimed the
        // job yet. A job that never started (still queued) is "queued" — a
        // capacity pressure, NOT the plugin's own failure, so it must not trip
        // the breaker. If it was already claimed the plugin is executing and
        // exceeded its deadline: that is a real timeout (trip allowed).
        int expected = 0;
        if (state->compare_exchange_strong(expected, 2)) {
          cancelled->store(true);
          oc.queued = true;
          return oc;
        }
        if (expected == 1) oc.timedOut = true;
        else oc.queued = true;
        return oc;
      }
      waitUntil = now + 100;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

bool PluginJsWorker::run(const std::function<void()>& fn, int timeoutMs,
                         std::function<bool()> yieldable, std::function<uint64_t()> progress) {
  return runOutcome(fn, timeoutMs, std::move(yieldable), std::move(progress)).completed;
}

bool PluginJsWorker::post(std::function<void()> fn) {
  auto shared = impl_;
  if (!shared || !shared->started.load()) return false;
  auto cancelled = std::make_shared<std::atomic<bool>>(false);
  {
    std::lock_guard<std::mutex> lock(shared->mutex);
    if (shared->stop || shared->queue.size() >= Impl::kMaxQueue) return false;
    shared->queue.push_back(Impl::Job{std::move(fn), nullptr, cancelled, nullptr, nullptr,
                                      std::make_shared<std::atomic<int>>(0), true, nullptr,
                                      nullptr});
  }
  shared->cv.notify_one();
  return true;
}

bool PluginJsWorker::isThread(std::thread::id thread) const {
  std::lock_guard<std::mutex> lock(impl_->threadIdMutex);
  return impl_->started.load() && thread == impl_->threadId;
}

bool PluginJsWorker::isCurrentThread() const {
  std::lock_guard<std::mutex> lock(impl_->threadIdMutex);
  return impl_->started.load() && std::this_thread::get_id() == impl_->threadId;
}

} // namespace mr
