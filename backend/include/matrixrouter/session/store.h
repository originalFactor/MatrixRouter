#pragma once

#include <optional>
#include <string>
#include <vector>

#include "matrixrouter/persistence/db.h"
#include "matrixrouter/session/compaction.h"

namespace mr {

struct SessionRecord {
  std::string id;
  std::string userId;
  std::string protocol;
  std::string model;
  std::string title;
  std::string status;
  std::string metadataJson = "{}";
  std::string createdAt;
  std::string updatedAt;
  std::string expiresAt;
};

struct SessionMessageRecord {
  std::string id;
  std::string sessionId;
  int64_t seq = 0;
  std::string role;
  std::string contentJson;
  std::string source;
  bool active = true;
  std::string createdAt;
};

class SessionStore {
 public:
  explicit SessionStore(SqliteDb& db) : db_(db) {}

  std::optional<SessionRecord> getSessionById(const std::string& id);
  std::optional<SessionRecord> getSessionForUser(const std::string& id,
                                                 const std::string& userId);
  std::vector<SessionMessageRecord> activeMessages(const std::string& sessionId);
  std::vector<SessionMessageRecord> listAllMessages(const std::string& sessionId);

  // Must be called inside an active transaction during admission.
  void ensureSessionRowInTx(const std::string& sessionId, const std::string& userId,
                            const std::string& protocol, const std::string& model, int ttlHours);

  // Called inside the settlement transaction only for successful requests.
  void commitTurnInTx(const std::string& sessionId, const std::string& userId,
                      const std::string& protocol, const std::string& model,
                      const std::string& title, const CompactionPlan& plan,
                      const std::vector<Message>& currentMessages,
                      const Message& assistantMessage, int ttlHours);

  std::vector<SessionRecord> listSessions(const std::string& userId, int limit, int offset);
  int deleteSession(const std::string& sessionId, const std::string& ownerUserId);
  int deleteSessionsForUser(const std::string& userId);
  int cleanupExpired(const std::string& nowIso);

 private:
  SqliteDb& db_;
};

} // namespace mr
