#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "matrixrouter/persistence/db.h"

namespace mr {

struct SidecarTask {
  std::string id;
  std::string accountId;
  std::string providerKeyId;
  std::string taskType;
  std::string status;
  std::string idempotencyKey;
  std::string requestSnapshotJson = "{}";
  std::string resultJson;
  int attempts = 0;
  int maxAttempts = 5;
  std::string leaseOwner;
  std::string leaseExpiresAt;
  std::string lastError;
  std::string scheduledAt;
  std::string createdAt;
  std::string updatedAt;
  std::string completedAt;
};

struct SidecarState {
  std::string version;
  std::string lastHeartbeatAt;
  std::string lastClaimAt;
  int queuedTasks = 0;
};

class SidecarStore {
 public:
  explicit SidecarStore(SqliteDb& db) : db_(db) {}

  std::string enqueue(const std::string& accountId, const std::string& providerKeyId,
                      const std::string& taskType, const std::string& idempotencyKey,
                      const std::string& requestSnapshotJson, const std::string& scheduledAt,
                      int maxAttempts);

  std::optional<SidecarTask> claim(const std::string& leaseOwner, int leaseSeconds);

  bool completeTask(const std::string& taskId, const std::string& idempotencyKey, bool ok,
                    bool retryable, const std::string& resultJson, const std::string& errorJson,
                    const std::function<void(SqliteDb&, const SidecarTask&)>& inTx = nullptr);

  std::vector<SidecarTask> listTasks(int limit, const std::string& status = "");
  std::optional<SidecarTask> getTask(const std::string& taskId);
  void cancelTask(const std::string& taskId);
  int countPending();

  SidecarState getState();
  void heartbeat(const std::string& version, int queuedTasks);

 private:
  SqliteDb& db_;
};

} // namespace mr
