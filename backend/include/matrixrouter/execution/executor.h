#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "matrixrouter/core/config.h"
#include "matrixrouter/core/crypto.h"
#include "matrixrouter/execution/stream_sink.h"
#include "matrixrouter/persistence/db.h"
#include "matrixrouter/plugins/manager.h"
#include "matrixrouter/protocol/normalized.h"
#include "matrixrouter/routing/router.h"
#include "matrixrouter/session/compaction.h"

namespace mr {

class UpstreamConnection;
class PluginManager;

struct RotationContext {
  std::string identity;
  std::string clientId;
  std::string accountId;
  std::string model;
  int limit = 0;
};

struct GatewayRequest {
  Protocol protocol = Protocol::OpenAIChat;
  std::string body;
  std::map<std::string, std::string> headers; // lower-case keys
  bool wsFrames = false;
  // Responses WebSocket lane metadata.
  std::string wsStreamId;
  std::string wsConnectionId;
  std::string clientIp;
  // Set for WebSocket turns after the upgrade handshake authenticated the key.
  std::string authUserId;
  std::string authCredentialId;
  // Optional client liveness probe (used for non-stream HTTP cancellation).
  std::function<bool()> clientAlive;
  // Internal compaction helper calls (summary model). They still traverse the
  // normal executor path (pricing, accounting, rate limit) but must not
  // recurse into compaction, record a session turn, or consume a concurrency
  // slot already held by the outer request.
  bool skipCompaction = false;
  bool skipSession = false;
  bool skipConcurrency = false;
  int timeoutMs = 0; // overrides gateway.request_timeout_ms when > 0
  std::string forceAccountId;
  std::string forceTemplateId;
  RotationContext summaryRotation;
};

struct HttpResult {
  int status = 200;
  std::string contentType = "application/json";
  std::string body;
  std::map<std::string, std::string> headers;
};

using StartStreamFn =
    std::function<std::shared_ptr<StreamSink>(int status,
                                              const std::map<std::string, std::string>& headers)>;
using FinishHttpFn = std::function<void(HttpResult&&)>;

struct AuthResult {
  bool ok = false;
  std::string userId;
  std::string credentialId;
  std::string username;
  int status = 401;
  std::string code;
  std::string message;
};

class GatewayExecutor {
 public:
  GatewayExecutor(SqliteDb& db, const Config& cfg, MasterKey& masterKey, PluginManager& plugins);

  AuthResult authenticateHeaders(const std::map<std::string, std::string>& headers);
  std::string createSessionForUser(const std::string& userId, Protocol protocol);
  std::vector<std::string> listModels();
  std::vector<std::string> listRoutingTargets();

  // Blocks until the request reaches its terminal settlement and response has
  // been handed to finish()/startStream(). Call only from a worker thread.
  void execute(const GatewayRequest& req, const StartStreamFn& startStream,
               const FinishHttpFn& finish);

  // Cancels all active upstream connections (shutdown path).
  void cancelAll();

  // Startup recovery of unfinished requests and reservations.
  int recoverOnStartup();

  // Session expiry cleanup + configured usage/billing/audit retention.
  void runRetentionCleanup();

  // Drops response state entries scoped to a closed Responses WebSocket
  // connection (store=false cache lifetime).
  void dropConnectionResponses(const std::string& connectionId);

  // Admin manual compaction for one session (runs on a worker thread).
  struct ManualCompactionResult {
    bool ok = false;
    bool found = true;
    std::string error;
    std::string level;
    int beforeItems = 0;
    int afterItems = 0;
    int replacedCount = 0;
    bool cacheHit = false;
    bool failOpen = false;
    std::string warning;
  };
  ManualCompactionResult compactSessionManually(const std::string& sessionId);

 private:
  struct StoredResponseState {
    std::vector<IRItem> items; // full conversation context (input + output)
    bool store = true;
    std::string connectionId;
    int64_t createdAtMs = 0;
  };
  std::optional<StoredResponseState> findStoredResponse(const std::string& id,
                                                        const std::string& connectionId);
  void storeResponseState(const std::string& id, StoredResponseState state);
  bool acquireSlot(const std::string& userId, int maxConcurrent);
  void releaseSlot(const std::string& userId);
  bool checkRateLimit(const std::string& userId, int limitPerMinute);

  CompactionOperators buildCompactionOperators(const CompactionConfig& cfg,
                                               const std::string& userId,
                                               const std::string& credentialId,
                                               const IRRequest& requestTemplate,
                                               const std::optional<Candidate>& primary,
                                               const RotationContext& rotation);

  SqliteDb& db_;
  const Config& cfg_;
  MasterKey& masterKey_;
  PluginManager& plugins_;

  std::mutex admissionMutex_;
  int globalActive_ = 0;
  std::map<std::string, int> userActive_;
  struct RateWindow {
    int64_t windowStartMs = 0;
    int count = 0;
  };
  std::map<std::string, RateWindow> rateWindows_;

  std::mutex activeMutex_;
  std::map<std::string, std::shared_ptr<UpstreamConnection>> activeConnections_;
  std::atomic<bool> shuttingDown_{false};

  std::mutex responseStateMutex_;
  std::map<std::string, StoredResponseState> responseStates_;
};

// Backfills per-side missing/zero provider usage returns from the gateway
// token estimates (used by billing; exposed for unit tests).
Usage backfillUsageForBilling(const Usage& provider, int64_t estPrompt, int64_t estCompletion);

} // namespace mr
