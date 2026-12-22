#include "matrixrouter/session/store.h"

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

SessionRecord sessionFromRow(const SqlRow& r) {
  SessionRecord s;
  s.id = rowText(r, "id");
  s.userId = rowText(r, "user_id");
  s.protocol = rowText(r, "protocol");
  s.model = rowText(r, "model");
  s.title = rowText(r, "title");
  s.status = rowText(r, "status");
  s.metadataJson = rowText(r, "metadata_json", "{}");
  s.createdAt = rowText(r, "created_at");
  s.updatedAt = rowText(r, "updated_at");
  s.expiresAt = rowText(r, "expires_at");
  return s;
}

SessionMessageRecord messageFromRow(const SqlRow& r) {
  SessionMessageRecord m;
  m.id = rowText(r, "id");
  m.sessionId = rowText(r, "session_id");
  m.seq = rowInt(r, "seq");
  m.role = rowText(r, "role");
  m.contentJson = rowText(r, "content_json", "{}");
  m.source = rowText(r, "source", "client");
  m.active = rowInt(r, "active", 1) != 0;
  m.createdAt = rowText(r, "created_at");
  return m;
}

std::string roleToString(Role r) {
  switch (r) {
    case Role::User:
      return "user";
    case Role::Assistant:
      return "assistant";
    case Role::Tool:
      return "tool";
  }
  return "user";
}

} // namespace

std::optional<SessionRecord> SessionStore::getSessionById(const std::string& id) {
  auto row = db_.queryOne("SELECT * FROM sessions WHERE id = ?", {SqlValue::text(id)});
  if (!row) return std::nullopt;
  return sessionFromRow(*row);
}

std::optional<SessionRecord> SessionStore::getSessionForUser(const std::string& id,
                                                             const std::string& userId) {
  auto row = db_.queryOne("SELECT * FROM sessions WHERE id = ? AND user_id = ?",
                          {SqlValue::text(id), SqlValue::text(userId)});
  if (!row) return std::nullopt;
  return sessionFromRow(*row);
}

std::vector<SessionMessageRecord> SessionStore::activeMessages(const std::string& sessionId) {
  auto rows = db_.query(
      "SELECT * FROM session_messages WHERE session_id = ? AND active = 1 ORDER BY seq ASC",
      {SqlValue::text(sessionId)});
  std::vector<SessionMessageRecord> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(messageFromRow(r));
  return out;
}

std::vector<SessionMessageRecord> SessionStore::listAllMessages(const std::string& sessionId) {
  auto rows = db_.query(
      "SELECT * FROM session_messages WHERE session_id = ? ORDER BY seq ASC",
      {SqlValue::text(sessionId)});
  std::vector<SessionMessageRecord> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(messageFromRow(r));
  return out;
}

void SessionStore::ensureSessionRowInTx(const std::string& sessionId, const std::string& userId,
                                        const std::string& protocol, const std::string& model,
                                        int ttlHours) {
  if (db_.transactionDepth() == 0) {
    throw std::logic_error("ensureSessionRowInTx requires an active transaction");
  }
  auto existing = getSessionById(sessionId);
  if (existing) {
    if (existing->userId != userId) {
      throw ApiError(404, "session_not_found", "Session not found");
    }
    return;
  }
  std::string now = nowIso();
  std::string expires = isoAfterHours(ttlHours);
  db_.execute(
      "INSERT INTO sessions(id, user_id, protocol, model, title, status, metadata_json, "
      "created_at, updated_at, expires_at) VALUES(?,?,?,?,'','active','{}',?,?,?)",
      {SqlValue::text(sessionId), SqlValue::text(userId), SqlValue::text(protocol),
       SqlValue::text(model), SqlValue::text(now), SqlValue::text(now), SqlValue::text(expires)});
}

void SessionStore::commitTurnInTx(const std::string& sessionId, const std::string& userId,
                                  const std::string& protocol, const std::string& model,
                                  const std::string& title, const CompactionPlan& plan,
                                  const std::vector<Message>& currentMessages,
                                  const Message& assistantMessage, int ttlHours) {
  if (db_.transactionDepth() == 0) {
    throw std::logic_error("commitTurnInTx requires an active transaction");
  }
  auto session = getSessionById(sessionId);
  if (!session) {
    throw ApiError(404, "session_not_found", "Session not found");
  }
  if (session->userId != userId) {
    throw ApiError(403, "session_forbidden", "Session belongs to another user");
  }
  std::string now = nowIso();
  std::string expires = isoAfterHours(ttlHours);

  auto active = activeMessages(sessionId);
  auto seqRow = db_.queryOne("SELECT COALESCE(MAX(seq), 0) AS max_seq FROM session_messages "
                             "WHERE session_id = ?",
                             {SqlValue::text(sessionId)});
  int64_t nextSeq = (seqRow ? rowInt(*seqRow, "max_seq") : 0) + 1;

  if (plan.summarizeCount > 0) {
    int count = std::min<int>(plan.summarizeCount, static_cast<int>(active.size()));
    for (int i = 0; i < count; ++i) {
      db_.execute(
          "UPDATE session_messages SET active = 0, content_json = '{}' WHERE id = ? AND active = 1",
          {SqlValue::text(active[static_cast<size_t>(i)].id)});
    }
    if (!plan.summaryText.empty()) {
      Message summaryMsg;
      summaryMsg.role = Role::User;
      Part p;
      p.type = PartType::Text;
      p.text = plan.summaryText;
      summaryMsg.parts.push_back(std::move(p));
      db_.execute(
          "INSERT INTO session_messages(id, session_id, seq, role, content_json, source, active, "
          "created_at) VALUES(?,?,?,?,?,?,1,?)",
          {SqlValue::text(newId()), SqlValue::text(sessionId), SqlValue::integer(nextSeq++),
           SqlValue::text("user"), SqlValue::text(dumpJson(messageToJson(summaryMsg))),
           SqlValue::text("gateway_summary"), SqlValue::text(now)});
    }
  }

  for (const auto& m : currentMessages) {
    db_.execute(
        "INSERT INTO session_messages(id, session_id, seq, role, content_json, source, active, "
        "created_at) VALUES(?,?,?,?,?,?,1,?)",
        {SqlValue::text(newId()), SqlValue::text(sessionId), SqlValue::integer(nextSeq++),
         SqlValue::text(roleToString(m.role)), SqlValue::text(dumpJson(messageToJson(m))),
         SqlValue::text("client"), SqlValue::text(now)});
  }
  db_.execute(
      "INSERT INTO session_messages(id, session_id, seq, role, content_json, source, active, "
      "created_at) VALUES(?,?,?,?,?,?,1,?)",
      {SqlValue::text(newId()), SqlValue::text(sessionId), SqlValue::integer(nextSeq++),
       SqlValue::text("assistant"),
       SqlValue::text(dumpJson(messageToJson(assistantMessage))), SqlValue::text("client"),
       SqlValue::text(now)});

  db_.execute(
      "UPDATE sessions SET protocol = ?, model = ?, title = COALESCE(NULLIF(?, ''), title), "
      "status = 'active', updated_at = ?, expires_at = ? WHERE id = ?",
      {SqlValue::text(protocol), SqlValue::text(model), SqlValue::text(title),
       SqlValue::text(now), SqlValue::text(expires), SqlValue::text(sessionId)});
}

std::vector<SessionRecord> SessionStore::listSessions(const std::string& userId, int limit,
                                                      int offset) {
  std::vector<SqlRow> rows;
  if (userId.empty()) {
    rows = db_.query("SELECT * FROM sessions ORDER BY updated_at DESC LIMIT ? OFFSET ?",
                     {SqlValue::integer(limit), SqlValue::integer(offset)});
  } else {
    rows = db_.query(
        "SELECT * FROM sessions WHERE user_id = ? ORDER BY updated_at DESC LIMIT ? OFFSET ?",
        {SqlValue::text(userId), SqlValue::integer(limit), SqlValue::integer(offset)});
  }
  std::vector<SessionRecord> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(sessionFromRow(r));
  return out;
}

int SessionStore::deleteSession(const std::string& sessionId, const std::string& ownerUserId) {
  Transaction txn(db_);
  auto session = getSessionById(sessionId);
  if (!session) {
    txn.commit();
    return 0;
  }
  if (!ownerUserId.empty() && session->userId != ownerUserId) {
    throw ApiError(404, "session_not_found", "Session not found");
  }
  int changes = static_cast<int>(db_.execute("DELETE FROM sessions WHERE id = ?",
                                             {SqlValue::text(sessionId)}));
  txn.commit();
  return changes;
}

int SessionStore::deleteSessionsForUser(const std::string& userId) {
  Transaction txn(db_);
  int changes = static_cast<int>(
      db_.execute("DELETE FROM sessions WHERE user_id = ?", {SqlValue::text(userId)}));
  txn.commit();
  return changes;
}

int SessionStore::cleanupExpired(const std::string& now) {
  Transaction txn(db_);
  int changes = static_cast<int>(
      db_.execute("DELETE FROM sessions WHERE expires_at <= ?", {SqlValue::text(now)}));
  txn.commit();
  return changes;
}

} // namespace mr
