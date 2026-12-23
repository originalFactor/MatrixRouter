#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "matrixrouter/persistence/db.h"

namespace mr {

// Persistent plugin config (admin-managed via plugin_config table, merged with
// the allow[] config JSON).
class PluginConfigStore {
 public:
  explicit PluginConfigStore(SqliteDb& db) : db_(db) {}
  std::optional<std::string> get(const std::string& pluginId);
  void set(const std::string& pluginId, const std::string& configJson);
  void remove(const std::string& pluginId);

 private:
  SqliteDb& db_;
};

// Persistent plugin KV with per-plugin quotas (plugin_kv table).
class PluginKvStore {
 public:
  explicit PluginKvStore(SqliteDb& db, size_t maxBytesPerPlugin = 4 * 1024 * 1024)
      : db_(db), maxBytesPerPlugin_(maxBytesPerPlugin) {}

  enum class Result { Ok, NotFound, TooLarge, QuotaExceeded, Invalid };
  Result get(const std::string& pluginId, const std::string& key, std::string& out);
  Result set(const std::string& pluginId, const std::string& key, const std::string& value);
  Result erase(const std::string& pluginId, const std::string& key);
  Result list(const std::string& pluginId, const std::string& prefix,
              std::vector<std::string>& keys);
  size_t usageBytes(const std::string& pluginId);

 private:
  SqliteDb& db_;
  size_t maxBytesPerPlugin_;
};

// Encrypted plugin secrets (plugin_secret table).
class PluginSecretStore {
 public:
  explicit PluginSecretStore(SqliteDb& db, const class MasterKey& key) : db_(db), key_(key) {}
  bool exists(const std::string& pluginId, const std::string& name);
  void put(const std::string& pluginId, const std::string& name, const std::string& plaintext);
  bool resolve(const std::string& pluginId, const std::string& name, std::string& out,
               bool& found);

 private:
  SqliteDb& db_;
  const MasterKey& key_;
};

// Durable plugin tasks (plugin_task table) replacing sidecar_tasks.
struct PluginTask {
  std::string id;
  std::string pluginId;
  std::string accountId;
  std::string taskType;
  std::string status;
  std::string idempotencyKey;
  std::string payloadJson = "{}";
  std::string resultJson;
  int attempts = 0;
  int maxAttempts = 5;
  std::string scheduledAt;
  std::string nextRunAt;
  std::string leaseOwner;
  std::string leaseExpiresAt;
  std::string lastError;
  std::string createdAt;
  std::string updatedAt;
  std::string completedAt;
};

class PluginTaskStore {
 public:
  explicit PluginTaskStore(SqliteDb& db) : db_(db) {}

  std::string enqueue(const std::string& pluginId, const std::string& accountId,
                      const std::string& taskType, const std::string& idempotencyKey,
                      const std::string& payloadJson, const std::string& scheduledAt,
                      int maxAttempts);

  std::optional<PluginTask> claim(const std::string& leaseOwner, int leaseSeconds);
  bool completeTask(const std::string& taskId, bool ok, bool retryable,
                    const std::string& resultJson, const std::string& errorMessage);
  std::vector<PluginTask> listTasks(int limit, const std::string& status = "",
                                    const std::string& pluginId = "");
  std::optional<PluginTask> getTask(const std::string& taskId);
  void cancelTask(const std::string& taskId);
  int countPending(const std::string& pluginId = "");

 private:
  SqliteDb& db_;
};

} // namespace mr
