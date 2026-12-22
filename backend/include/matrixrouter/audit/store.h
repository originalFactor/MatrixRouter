#pragma once

#include <optional>
#include <string>
#include <vector>

#include "matrixrouter/persistence/db.h"

namespace mr {

struct AuditEvent {
  std::string id;
  std::string actorType;
  std::string actorId;
  std::string action;
  std::string objectType;
  std::string objectId;
  std::optional<int> configVersion;
  std::string detailJson;
  std::string createdAt;
};

struct ConfigVersionRecord {
  std::string id;
  std::string entityType;
  std::string entityId;
  int configVersion = 0;
  std::string snapshotJson;
  std::string actorId;
  std::string note;
  std::string createdAt;
};

class AuditStore {
 public:
  explicit AuditStore(SqliteDb& db) : db_(db) {}

  void record(const std::string& actorType, const std::string& actorId,
              const std::string& action, const std::string& objectType,
              const std::string& objectId, const std::string& detailJson = "{}",
              std::optional<int> configVersion = std::nullopt);

  void recordConfigVersion(const std::string& entityType, const std::string& entityId,
                           int configVersion, const std::string& snapshotJson,
                           const std::string& actorId, const std::string& note = "");

  std::vector<AuditEvent> listAudit(int limit = 100, int offset = 0,
                                    const std::string& actionFilter = "");
  std::vector<ConfigVersionRecord> listConfigVersions(const std::string& entityType,
                                                      const std::string& entityId);

 private:
  SqliteDb& db_;
};

} // namespace mr
