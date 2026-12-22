#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "matrixrouter/accounting/store.h"
#include "matrixrouter/audit/store.h"
#include "matrixrouter/core/config.h"
#include "matrixrouter/core/crypto.h"
#include "matrixrouter/execution/executor.h"
#include "matrixrouter/execution/pool.h"
#include "matrixrouter/execution/store.h"
#include "matrixrouter/identity/store.h"
#include "matrixrouter/persistence/db.h"
#include "matrixrouter/plugins/manager.h"
#include "matrixrouter/provider/store.h"
#include "matrixrouter/session/store.h"
#include "matrixrouter/sidecar/store.h"

namespace mr {

struct AppState {
  Config cfg;
  std::unique_ptr<SqliteDb> db;
  std::unique_ptr<MasterKey> masterKey;
  std::unique_ptr<AuditStore> audit;
  std::unique_ptr<IdentityStore> identity;
  std::unique_ptr<AccountingStore> accounting;
  std::unique_ptr<ProviderStore> providers;
  std::unique_ptr<RequestStore> requests;
  std::unique_ptr<SessionStore> sessions;
  std::unique_ptr<SidecarStore> sidecar;
  std::unique_ptr<PluginManager> plugins;
  std::unique_ptr<WorkerPool> pool;
  std::unique_ptr<GatewayExecutor> executor;
  std::string sidecarToken;
  std::atomic<bool> shuttingDown{false};
  std::chrono::steady_clock::time_point startedAt;

  std::mutex loginMutex;
  std::map<std::string, std::pair<int64_t, int>> loginWindows;
};

AppState& appState();
void setAppState(std::unique_ptr<AppState> state);
void clearAppState();

} // namespace mr
