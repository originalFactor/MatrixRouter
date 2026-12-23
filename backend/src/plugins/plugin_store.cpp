#include "matrixrouter/plugins/plugin_store.h"

#include <algorithm>

#include "matrixrouter/core/crypto.h"
#include "matrixrouter/core/util.h"

namespace mr {
namespace {

std::string pluginConfigRow(SqliteDb& db, const std::string& pluginId, bool& found) {
  auto row = db.queryOne("SELECT config_json FROM plugin_config WHERE plugin_id = ?",
                         {SqlValue::text(pluginId)});
  found = row.has_value();
  return found ? rowText(*row, "config_json", "{}") : std::string();
}

PluginTask taskFromRow(const SqlRow& r) {
  PluginTask t;
  t.id = rowText(r, "id");
  t.pluginId = rowText(r, "plugin_id");
  t.accountId = rowText(r, "account_id");
  t.taskType = rowText(r, "task_type");
  t.status = rowText(r, "status");
  t.idempotencyKey = rowText(r, "idempotency_key");
  t.payloadJson = rowText(r, "payload_json", "{}");
  t.resultJson = rowText(r, "result_json");
  t.attempts = static_cast<int>(rowInt(r, "attempts"));
  t.maxAttempts = static_cast<int>(rowInt(r, "max_attempts", 5));
  t.scheduledAt = rowText(r, "scheduled_at");
  t.nextRunAt = rowText(r, "next_run_at");
  t.leaseOwner = rowText(r, "lease_owner");
  t.leaseExpiresAt = rowText(r, "lease_expires_at");
  t.lastError = rowText(r, "last_error");
  t.createdAt = rowText(r, "created_at");
  t.updatedAt = rowText(r, "updated_at");
  t.completedAt = rowText(r, "completed_at");
  return t;
}

} // namespace

// ---------- PluginConfigStore ----------

std::optional<std::string> PluginConfigStore::get(const std::string& pluginId) {
  bool found = false;
  std::string json = pluginConfigRow(db_, pluginId, found);
  if (!found) return std::nullopt;
  return json;
}

void PluginConfigStore::set(const std::string& pluginId, const std::string& configJson) {
  db_.execute(
      "INSERT INTO plugin_config(plugin_id, config_json, updated_at) VALUES(?,?,?) "
      "ON CONFLICT(plugin_id) DO UPDATE SET config_json=excluded.config_json, "
      "updated_at=excluded.updated_at",
      {SqlValue::text(pluginId), SqlValue::text(configJson), SqlValue::text(nowIso())});
}

void PluginConfigStore::remove(const std::string& pluginId) {
  db_.execute("DELETE FROM plugin_config WHERE plugin_id = ?", {SqlValue::text(pluginId)});
}

// ---------- PluginKvStore ----------

size_t PluginKvStore::usageBytes(const std::string& pluginId) {
  auto row = db_.queryOne(
      "SELECT COALESCE(SUM(LENGTH(key) + LENGTH(value)), 0) AS total FROM plugin_kv "
      "WHERE plugin_id = ?",
      {SqlValue::text(pluginId)});
  return row ? static_cast<size_t>(rowInt(*row, "total")) : 0;
}

PluginKvStore::Result PluginKvStore::get(const std::string& pluginId, const std::string& key,
                                         std::string& out) {
  if (key.empty() || key.size() > 512) return Result::Invalid;
  auto row = db_.queryOne("SELECT value FROM plugin_kv WHERE plugin_id = ? AND key = ?",
                          {SqlValue::text(pluginId), SqlValue::text(key)});
  if (!row) return Result::NotFound;
  out = rowText(*row, "value");
  return Result::Ok;
}

PluginKvStore::Result PluginKvStore::set(const std::string& pluginId, const std::string& key,
                                         const std::string& value) {
  if (key.empty() || key.size() > 512) return Result::Invalid;
  if (value.size() > 256 * 1024) return Result::TooLarge;
  auto existing = db_.queryOne(
      "SELECT LENGTH(value) AS len FROM plugin_kv WHERE plugin_id = ? AND key = ?",
      {SqlValue::text(pluginId), SqlValue::text(key)});
  size_t current = usageBytes(pluginId);
  size_t oldLen = existing ? static_cast<size_t>(rowInt(*existing, "len")) : 0;
  size_t newLen = key.size() + value.size();
  size_t adjusted = current - std::min(current, oldLen) + newLen;
  if (adjusted > maxBytesPerPlugin_) return Result::QuotaExceeded;
  db_.execute(
      "INSERT INTO plugin_kv(plugin_id, key, value, updated_at) VALUES(?,?,?,?) "
      "ON CONFLICT(plugin_id, key) DO UPDATE SET value=excluded.value, "
      "updated_at=excluded.updated_at",
      {SqlValue::text(pluginId), SqlValue::text(key), SqlValue::text(value),
       SqlValue::text(nowIso())});
  return Result::Ok;
}

PluginKvStore::Result PluginKvStore::erase(const std::string& pluginId, const std::string& key) {
  if (key.empty() || key.size() > 512) return Result::Invalid;
  db_.execute("DELETE FROM plugin_kv WHERE plugin_id = ? AND key = ?",
              {SqlValue::text(pluginId), SqlValue::text(key)});
  return Result::Ok;
}

PluginKvStore::Result PluginKvStore::list(const std::string& pluginId, const std::string& prefix,
                                          std::vector<std::string>& keys) {
  keys.clear();
  std::vector<SqlRow> rows;
  if (prefix.empty()) {
    rows = db_.query("SELECT key FROM plugin_kv WHERE plugin_id = ? ORDER BY key ASC LIMIT 4096",
                     {SqlValue::text(pluginId)});
  } else {
    std::string like = prefix;
    // Escape LIKE wildcards so a literal prefix only matches literal keys.
    std::string escaped;
    for (char c : prefix) {
      if (c == '%' || c == '_' || c == '\\') escaped.push_back('\\');
      escaped.push_back(c);
    }
    rows = db_.query(
        "SELECT key FROM plugin_kv WHERE plugin_id = ? AND key LIKE ? ESCAPE '\\' "
        "ORDER BY key ASC LIMIT 4096",
        {SqlValue::text(pluginId), SqlValue::text(escaped + "%")});
    (void)like;
  }
  for (const auto& r : rows) keys.push_back(rowText(r, "key"));
  return Result::Ok;
}

// ---------- PluginSecretStore ----------

bool PluginSecretStore::exists(const std::string& pluginId, const std::string& name) {
  auto row = db_.queryOne("SELECT 1 AS x FROM plugin_secret WHERE plugin_id = ? AND name = ?",
                          {SqlValue::text(pluginId), SqlValue::text(name)});
  return row.has_value();
}

void PluginSecretStore::put(const std::string& pluginId, const std::string& name,
                            const std::string& plaintext) {
  std::string cipher = key_.encrypt(plaintext, "plugin_secret:" + pluginId + ":" + name);
  std::string now = nowIso();
  db_.execute(
      "INSERT INTO plugin_secret(plugin_id, name, ciphertext, created_at, updated_at) "
      "VALUES(?,?,?,?,?) ON CONFLICT(plugin_id, name) DO UPDATE SET "
      "ciphertext=excluded.ciphertext, updated_at=excluded.updated_at",
      {SqlValue::text(pluginId), SqlValue::text(name), SqlValue::text(cipher),
       SqlValue::text(now), SqlValue::text(now)});
}

bool PluginSecretStore::resolve(const std::string& pluginId, const std::string& name,
                                std::string& out, bool& found) {
  found = false;
  auto row = db_.queryOne(
      "SELECT ciphertext FROM plugin_secret WHERE plugin_id = ? AND name = ?",
      {SqlValue::text(pluginId), SqlValue::text(name)});
  if (!row) return false;
  try {
    out = key_.decrypt(rowText(*row, "ciphertext"), "plugin_secret:" + pluginId + ":" + name);
    found = true;
    return true;
  } catch (...) {
    return false;
  }
}

// ---------- PluginTaskStore ----------

std::string PluginTaskStore::enqueue(const std::string& pluginId, const std::string& accountId,
                                     const std::string& taskType,
                                     const std::string& idempotencyKey,
                                     const std::string& payloadJson,
                                     const std::string& scheduledAt, int maxAttempts) {
  std::string id = newId();
  std::string now = nowIso();
  std::string sched = scheduledAt.empty() ? now : scheduledAt;
  if (maxAttempts < 1) maxAttempts = 1;
  try {
    db_.execute(
        "INSERT INTO plugin_task(id, plugin_id, account_id, task_type, status, idempotency_key, "
        "payload_json, attempts, max_attempts, scheduled_at, next_run_at, created_at, "
        "updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text(id), SqlValue::text(pluginId),
         accountId.empty() ? SqlValue::null() : SqlValue::text(accountId),
         SqlValue::text(taskType), SqlValue::text("pending"), SqlValue::text(idempotencyKey),
         SqlValue::text(payloadJson.empty() ? "{}" : payloadJson), SqlValue::integer(0),
         SqlValue::integer(maxAttempts), SqlValue::text(sched), SqlValue::text(sched),
         SqlValue::text(now), SqlValue::text(now)});
  } catch (const SqliteError& e) {
    if ((e.code & 0xff) == 19 /* SQLITE_CONSTRAINT */) {
      throw ApiError(409, "duplicate_task", "A plugin task with this idempotency key exists");
    }
    throw;
  }
  return id;
}

std::optional<PluginTask> PluginTaskStore::claim(const std::string& leaseOwner, int leaseSeconds) {
  Transaction txn(db_);
  std::string now = nowIso();
  db_.execute(
      "UPDATE plugin_task SET status = CASE WHEN attempts >= max_attempts THEN 'failed' "
      "ELSE 'pending' END, lease_owner = NULL, lease_expires_at = NULL, "
      "last_error = COALESCE(last_error, 'lease expired'), "
      "completed_at = CASE WHEN attempts >= max_attempts THEN ? ELSE completed_at END, "
      "updated_at = ? WHERE status = 'running' AND lease_expires_at IS NOT NULL AND "
      "lease_expires_at <= ?",
      {SqlValue::text(now), SqlValue::text(now), SqlValue::text(now)});
  auto row = db_.queryOne(
      "SELECT * FROM plugin_task WHERE status = 'pending' AND COALESCE(next_run_at, scheduled_at) "
      "<= ? ORDER BY created_at ASC, id ASC LIMIT 1",
      {SqlValue::text(now)});
  if (!row) {
    txn.commit();
    return std::nullopt;
  }
  PluginTask t = taskFromRow(*row);
  std::string leaseExpires = isoAfterSeconds(std::max(5, leaseSeconds));
  db_.execute(
      "UPDATE plugin_task SET status = 'running', attempts = attempts + 1, lease_owner = ?, "
      "lease_expires_at = ?, updated_at = ? WHERE id = ? AND status = 'pending'",
      {SqlValue::text(leaseOwner), SqlValue::text(leaseExpires), SqlValue::text(now),
       SqlValue::text(t.id)});
  t.status = "running";
  t.attempts += 1;
  t.leaseOwner = leaseOwner;
  t.leaseExpiresAt = leaseExpires;
  t.updatedAt = now;
  txn.commit();
  return t;
}

bool PluginTaskStore::completeTask(const std::string& taskId, bool ok, bool retryable,
                                   const std::string& resultJson,
                                   const std::string& errorMessage) {
  Transaction txn(db_);
  auto row = db_.queryOne("SELECT * FROM plugin_task WHERE id = ?", {SqlValue::text(taskId)});
  if (!row) {
    txn.commit();
    return false;
  }
  PluginTask t = taskFromRow(*row);
  if (t.status == "completed" || t.status == "failed" || t.status == "cancelled") {
    txn.commit();
    return true;
  }
  std::string now = nowIso();
  std::string scheduled = t.scheduledAt;
  std::string lastError;
  if (ok) {
    t.status = "completed";
    t.resultJson = resultJson.empty() ? "{}" : resultJson;
    t.completedAt = now;
  } else {
    if (!resultJson.empty()) t.resultJson = resultJson;
    lastError = sanitizeForLog(errorMessage.empty() ? "plugin task failed" : errorMessage, 400);
    if (retryable && t.attempts < t.maxAttempts) {
      t.status = "pending";
      scheduled = isoAfterSeconds(std::min(300, 5 * t.attempts * t.attempts));
    } else {
      t.status = "failed";
      t.completedAt = now;
    }
  }
  t.scheduledAt = scheduled;
  t.lastError = lastError;
  t.updatedAt = now;
  db_.execute(
      "UPDATE plugin_task SET status = ?, result_json = ?, last_error = ?, scheduled_at = ?, "
      "next_run_at = ?, lease_owner = NULL, lease_expires_at = NULL, completed_at = ?, "
      "updated_at = ? WHERE id = ?",
      {SqlValue::text(t.status),
       t.resultJson.empty() ? SqlValue::null() : SqlValue::text(t.resultJson),
       t.lastError.empty() ? SqlValue::null() : SqlValue::text(t.lastError),
       SqlValue::text(t.scheduledAt), SqlValue::text(t.scheduledAt),
       t.completedAt.empty() ? SqlValue::null() : SqlValue::text(t.completedAt),
       SqlValue::text(t.updatedAt), SqlValue::text(taskId)});
  txn.commit();
  return true;
}

std::vector<PluginTask> PluginTaskStore::listTasks(int limit, const std::string& status,
                                                   const std::string& pluginId) {
  std::string sql = "SELECT * FROM plugin_task WHERE 1=1";
  SqlParams params;
  if (!status.empty()) {
    sql += " AND status = ?";
    params.push_back(SqlValue::text(status));
  }
  if (!pluginId.empty()) {
    sql += " AND plugin_id = ?";
    params.push_back(SqlValue::text(pluginId));
  }
  sql += " ORDER BY created_at DESC, id DESC LIMIT ?";
  params.push_back(SqlValue::integer(limit));
  auto rows = db_.query(sql, params);
  std::vector<PluginTask> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(taskFromRow(r));
  return out;
}

std::optional<PluginTask> PluginTaskStore::getTask(const std::string& taskId) {
  auto row = db_.queryOne("SELECT * FROM plugin_task WHERE id = ?", {SqlValue::text(taskId)});
  if (!row) return std::nullopt;
  return taskFromRow(*row);
}

void PluginTaskStore::cancelTask(const std::string& taskId) {
  std::string now = nowIso();
  db_.execute(
      "UPDATE plugin_task SET status = 'cancelled', completed_at = ?, updated_at = ? "
      "WHERE id = ? AND status IN ('pending','running')",
      {SqlValue::text(now), SqlValue::text(now), SqlValue::text(taskId)});
}

int PluginTaskStore::countPending(const std::string& pluginId) {
  SqlRow row;
  if (pluginId.empty()) {
    auto r = db_.queryOne("SELECT COUNT(*) AS c FROM plugin_task WHERE status = 'pending'");
    return r ? static_cast<int>(rowInt(*r, "c")) : 0;
  }
  auto r = db_.queryOne(
      "SELECT COUNT(*) AS c FROM plugin_task WHERE status = 'pending' AND plugin_id = ?",
      {SqlValue::text(pluginId)});
  return r ? static_cast<int>(rowInt(*r, "c")) : 0;
}

} // namespace mr
