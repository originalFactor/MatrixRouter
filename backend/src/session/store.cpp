#include "matrixrouter/session/store.h"

#include "matrixrouter/core/util.h"
#include "matrixrouter/protocol/normalized.h"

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

std::string itemRoleString(const IRItem& item) {
  switch (item.type) {
    case IRItemType::Message:
      return item.role.empty() ? "user" : item.role;
    case IRItemType::FunctionCall:
    case IRItemType::Reasoning:
    case IRItemType::BuiltinToolCall:
      return "assistant";
    case IRItemType::FunctionCallOutput:
    case IRItemType::BuiltinToolOutput:
      return "tool";
    case IRItemType::Compaction:
    case IRItemType::Unknown:
      return "user";
  }
  return "user";
}

std::string joinItemPartsText(const std::vector<IRPart>& parts) {
  std::string text;
  for (const auto& p : parts) {
    std::string piece = p.type == "text" || p.type == "refusal"
                            ? (p.text.empty() ? p.data : p.text)
                            : (p.type == "image" ? "[image]" : "[" + p.type + "]");
    if (piece.empty()) continue;
    if (!text.empty()) text += "\n";
    text += piece;
  }
  return text;
}

Message legacyMessageForItem(const IRItem& item) {
  Message m;
  switch (item.type) {
    case IRItemType::Message: {
      m.role = item.role == "assistant" ? Role::Assistant : Role::User;
      for (const auto& p : item.parts) {
        Part lp;
        if (p.type == "image") {
          lp.type = PartType::Image;
          lp.imageUrl = p.url;
          lp.mediaType = p.mediaType;
          lp.imageData = p.data;
        } else {
          lp.type = PartType::Text;
          lp.text = p.text.empty() ? p.data : p.text;
        }
        m.parts.push_back(std::move(lp));
      }
      if (m.parts.empty()) {
        Part lp;
        lp.type = PartType::Text;
        m.parts.push_back(std::move(lp));
      }
      break;
    }
    case IRItemType::Reasoning: {
      m.role = Role::Assistant;
      Part p;
      p.type = PartType::Thinking;
      p.signature = item.signature;
      p.redactedData = item.redactedData;
      if (!item.text.empty()) {
        p.text = item.text;
      } else {
        for (size_t i = 0; i < item.summary.size(); ++i) {
          if (i) p.text += "\n";
          p.text += item.summary[i];
        }
      }
      m.parts.push_back(std::move(p));
      break;
    }
    case IRItemType::FunctionCall: {
      m.role = Role::Assistant;
      Part p;
      p.type = PartType::ToolUse;
      p.toolUseId = item.callId.empty() ? item.id : item.callId;
      p.toolName = item.name;
      p.toolInputRaw = item.arguments;
      Json::Value parsed;
      if (tryParseJson(item.arguments, parsed) && parsed.isObject()) p.toolInput = parsed;
      m.parts.push_back(std::move(p));
      break;
    }
    case IRItemType::FunctionCallOutput:
    case IRItemType::BuiltinToolOutput: {
      m.role = Role::Tool;
      Part p;
      p.type = PartType::ToolResult;
      p.toolUseId = item.callId.empty() ? item.id : item.callId;
      p.isError = item.isError;
      p.toolResultText = !item.output.empty() ? item.output : joinItemPartsText(item.parts);
      m.parts.push_back(std::move(p));
      break;
    }
    case IRItemType::BuiltinToolCall:
    case IRItemType::Compaction:
    case IRItemType::Unknown: {
      m.role = item.type == IRItemType::BuiltinToolCall ? Role::Assistant : Role::User;
      Part p;
      p.type = PartType::Text;
      if (item.type == IRItemType::Compaction) {
        p.text = item.text.empty() ? "[compaction item]" : item.text;
      } else {
        p.text = !item.text.empty() ? item.text : joinItemPartsText(item.parts);
      }
      m.parts.push_back(std::move(p));
      break;
    }
  }
  return m;
}

std::string contentJsonForItem(const IRItem& item) {
  Json::Value v = messageToJson(legacyMessageForItem(item));
  v["_ir_item"] = irItemToJson(item);
  return dumpJson(v);
}

bool itemsFromContentJson(const std::string& contentJson, std::vector<IRItem>& out) {
  Json::Value v;
  if (!tryParseJson(contentJson, v) || !v.isObject()) return false;
  if (v["_ir_item"].isObject()) {
    out.push_back(irItemFromJson(v["_ir_item"]));
    return true;
  }
  try {
    Message m = messageFromJson(v);
    auto items = irItemsFromMessages({m});
    for (auto& item : items) out.push_back(std::move(item));
    return true;
  } catch (...) {
    return false;
  }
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

std::vector<IRItem> SessionStore::activeItems(const std::string& sessionId) {
  auto rows = db_.query(
      "SELECT content_json FROM session_messages WHERE session_id = ? AND active = 1 "
      "ORDER BY seq ASC",
      {SqlValue::text(sessionId)});
  std::vector<IRItem> out;
  for (const auto& r : rows) {
    itemsFromContentJson(rowText(r, "content_json", "{}"), out);
  }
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

void SessionStore::commitTurnItemsInTx(const std::string& sessionId, const std::string& userId,
                                       const std::string& protocol, const std::string& model,
                                       const std::string& title,
                                       const std::vector<IRItem>& currentItems,
                                       const std::vector<IRItem>& assistantItems,
                                       bool replaceActive,
                                       const std::vector<IRItem>& effectiveContextItems,
                                       int ttlHours) {
  if (db_.transactionDepth() == 0) {
    throw std::logic_error("commitTurnItemsInTx requires an active transaction");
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
  auto seqRow = db_.queryOne(
      "SELECT COALESCE(MAX(seq), 0) AS max_seq FROM session_messages WHERE session_id = ?",
      {SqlValue::text(sessionId)});
  int64_t nextSeq = (seqRow ? rowInt(*seqRow, "max_seq") : 0) + 1;

  auto insertItem = [&](const IRItem& item, const std::string& source) {
    db_.execute(
        "INSERT INTO session_messages(id, session_id, seq, role, content_json, source, active, "
        "created_at) VALUES(?,?,?,?,?,?,1,?)",
        {SqlValue::text(newId()), SqlValue::text(sessionId), SqlValue::integer(nextSeq++),
         SqlValue::text(itemRoleString(item)), SqlValue::text(contentJsonForItem(item)),
         SqlValue::text(source), SqlValue::text(now)});
  };

  if (replaceActive) {
    // Rewrite the active history in one coherent order: compaction/summary
    // item(s) first, then retained context, then the assistant output.
    db_.execute(
        "UPDATE session_messages SET active = 0, content_json = '{}' "
        "WHERE session_id = ? AND active = 1",
        {SqlValue::text(sessionId)});
    for (const auto& item : effectiveContextItems) {
      insertItem(item, isCompactedItem(item) ? "gateway_summary" : "client");
    }
    for (const auto& item : assistantItems) {
      insertItem(item, isCompactedItem(item) ? "gateway_summary" : "client");
    }
  } else {
    for (const auto& item : currentItems) {
      insertItem(item, isCompactedItem(item) ? "gateway_summary" : "client");
    }
    for (const auto& item : assistantItems) {
      insertItem(item, isCompactedItem(item) ? "gateway_summary" : "client");
    }
  }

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
  db_.execute("DELETE FROM upstream_sessions WHERE expires_at <= ?", {SqlValue::text(now)});
  int changes = static_cast<int>(
      db_.execute("DELETE FROM sessions WHERE expires_at <= ?", {SqlValue::text(now)}));
  txn.commit();
  return changes;
}

} // namespace mr
