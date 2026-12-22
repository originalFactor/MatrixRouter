#include "matrixrouter/sidecar/store.h"

#include <sqlite3.h>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

SidecarTask taskFromRow(const SqlRow& r) {
  SidecarTask t;
  t.id = rowText(r, "id");
  t.accountId = rowText(r, "account_id");
  t.providerKeyId = rowText(r, "provider_key_id");
  t.taskType = rowText(r, "task_type");
  t.status = rowText(r, "status");
  t.idempotencyKey = rowText(r, "idempotency_key");
  t.requestSnapshotJson = rowText(r, "request_snapshot_json", "{}");
  t.resultJson = rowText(r, "result_json");
  t.attempts = static_cast<int>(rowInt(r, "attempts"));
  t.maxAttempts = static_cast<int>(rowInt(r, "max_attempts", 5));
  t.leaseOwner = rowText(r, "lease_owner");
  t.leaseExpiresAt = rowText(r, "lease_expires_at");
  t.lastError = rowText(r, "last_error");
  t.scheduledAt = rowText(r, "scheduled_at");
  t.createdAt = rowText(r, "created_at");
  t.updatedAt = rowText(r, "updated_at");
  t.completedAt = rowText(r, "completed_at");
  return t;
}

} // namespace

std::string SidecarStore::enqueue(const std::string& accountId,
                                  const std::string& providerKeyId,
                                  const std::string& taskType,
                                  const std::string& idempotencyKey,
                                  const std::string& requestSnapshotJson,
                                  const std::string& scheduledAt, int maxAttempts) {
  if (taskType != "checkin" && taskType != "balance") {
    throw ApiError(400, "invalid_argument", "task_type must be checkin or balance");
  }
  std::string id = newId();
  std::string now = nowIso();
  std::string sched = scheduledAt.empty() ? now : scheduledAt;
  if (maxAttempts < 1) maxAttempts = 1;
  try {
    db_.execute(
        "INSERT INTO sidecar_tasks(id, account_id, provider_key_id, task_type, status, "
        "idempotency_key, request_snapshot_json, attempts, max_attempts, scheduled_at, "
        "created_at, updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text(id), SqlValue::text(accountId),
         providerKeyId.empty() ? SqlValue::null() : SqlValue::text(providerKeyId),
         SqlValue::text(taskType), SqlValue::text("pending"), SqlValue::text(idempotencyKey),
         SqlValue::text(requestSnapshotJson.empty() ? "{}" : requestSnapshotJson),
         SqlValue::integer(0), SqlValue::integer(maxAttempts), SqlValue::text(sched),
         SqlValue::text(now), SqlValue::text(now)});
  } catch (const SqliteError& e) {
    if ((e.code & 0xff) == SQLITE_CONSTRAINT) {
      throw ApiError(409, "duplicate_task", "A sidecar task with this idempotency key exists");
    }
    throw;
  }
  return id;
}

std::optional<SidecarTask> SidecarStore::claim(const std::string& leaseOwner, int leaseSeconds) {
  Transaction txn(db_);
  std::string now = nowIso();
  // Requeue expired leases, or fail tasks that exhausted attempts.
  db_.execute(
      "UPDATE sidecar_tasks SET status = CASE WHEN attempts >= max_attempts THEN 'failed' "
      "ELSE 'pending' END, lease_owner = NULL, lease_expires_at = NULL, "
      "last_error = COALESCE(last_error, 'lease expired'), "
      "completed_at = CASE WHEN attempts >= max_attempts THEN ? ELSE completed_at END, "
      "updated_at = ? WHERE status = 'running' AND lease_expires_at IS NOT NULL AND "
      "lease_expires_at <= ?",
      {SqlValue::text(now), SqlValue::text(now), SqlValue::text(now)});
  auto row = db_.queryOne(
      "SELECT * FROM sidecar_tasks WHERE status = 'pending' AND scheduled_at <= ? "
      "ORDER BY created_at ASC, id ASC LIMIT 1",
      {SqlValue::text(now)});
  if (!row) {
    txn.commit();
    return std::nullopt;
  }
  SidecarTask t = taskFromRow(*row);
  std::string leaseExpires = isoAfterSeconds(std::max(5, leaseSeconds));
  db_.execute(
      "UPDATE sidecar_tasks SET status = 'running', attempts = attempts + 1, lease_owner = ?, "
      "lease_expires_at = ?, updated_at = ? WHERE id = ? AND status = 'pending'",
      {SqlValue::text(leaseOwner), SqlValue::text(leaseExpires), SqlValue::text(now),
       SqlValue::text(t.id)});
  db_.execute("UPDATE sidecar_state SET last_claim_at = ? WHERE id = 1",
              {SqlValue::text(now)});
  t.status = "running";
  t.attempts += 1;
  t.leaseOwner = leaseOwner;
  t.leaseExpiresAt = leaseExpires;
  t.updatedAt = now;
  txn.commit();
  return t;
}

bool SidecarStore::completeTask(const std::string& taskId, const std::string& idempotencyKey,
                                bool ok, bool retryable, const std::string& resultJson,
                                const std::string& errorJson,
                                const std::function<void(SqliteDb&, const SidecarTask&)>& inTx) {
  Transaction txn(db_);
  auto row = db_.queryOne("SELECT * FROM sidecar_tasks WHERE id = ?", {SqlValue::text(taskId)});
  if (!row) {
    txn.commit();
    return false;
  }
  SidecarTask t = taskFromRow(*row);
  if (t.idempotencyKey != idempotencyKey) {
    txn.commit();
    return false;
  }
  if (t.status == "completed" || t.status == "failed") {
    txn.commit();
    return true; // idempotent replay
  }
  std::string now = nowIso();
  if (ok) {
    t.status = "completed";
    t.resultJson = resultJson.empty() ? "{}" : resultJson;
    t.lastError.clear();
    t.completedAt = now;
  } else {
    t.resultJson = resultJson;
    t.lastError = sanitizeForLog(errorJson.empty() ? "sidecar task failed" : errorJson, 400);
    if (retryable && t.attempts < t.maxAttempts) {
      t.status = "pending";
      t.scheduledAt = isoAfterSeconds(std::min(300, 5 * t.attempts * t.attempts));
      t.leaseOwner.clear();
      t.leaseExpiresAt.clear();
    } else {
      t.status = "failed";
      t.completedAt = now;
    }
  }
  t.updatedAt = now;
  db_.execute(
      "UPDATE sidecar_tasks SET status = ?, result_json = ?, last_error = ?, scheduled_at = ?, "
      "lease_owner = NULL, lease_expires_at = NULL, completed_at = ?, updated_at = ? WHERE id = ?",
      {SqlValue::text(t.status),
       t.resultJson.empty() ? SqlValue::null() : SqlValue::text(t.resultJson),
       t.lastError.empty() ? SqlValue::null() : SqlValue::text(t.lastError),
       SqlValue::text(t.scheduledAt),
       t.completedAt.empty() ? SqlValue::null() : SqlValue::text(t.completedAt),
       SqlValue::text(t.updatedAt), SqlValue::text(taskId)});
  if (inTx) inTx(db_, t);
  txn.commit();
  return true;
}

std::vector<SidecarTask> SidecarStore::listTasks(int limit, const std::string& status) {
  std::vector<SqlRow> rows;
  if (status.empty()) {
    rows = db_.query("SELECT * FROM sidecar_tasks ORDER BY created_at DESC, id DESC LIMIT ?",
                     {SqlValue::integer(limit)});
  } else {
    rows = db_.query(
        "SELECT * FROM sidecar_tasks WHERE status = ? ORDER BY created_at DESC, id DESC LIMIT ?",
        {SqlValue::text(status), SqlValue::integer(limit)});
  }
  std::vector<SidecarTask> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(taskFromRow(r));
  return out;
}

std::optional<SidecarTask> SidecarStore::getTask(const std::string& taskId) {
  auto row = db_.queryOne("SELECT * FROM sidecar_tasks WHERE id = ?", {SqlValue::text(taskId)});
  if (!row) return std::nullopt;
  return taskFromRow(*row);
}

void SidecarStore::cancelTask(const std::string& taskId) {
  std::string now = nowIso();
  db_.execute(
      "UPDATE sidecar_tasks SET status = 'cancelled', completed_at = ?, updated_at = ? "
      "WHERE id = ? AND status IN ('pending','running')",
      {SqlValue::text(now), SqlValue::text(now), SqlValue::text(taskId)});
}

int SidecarStore::countPending() {
  auto row = db_.queryOne("SELECT COUNT(*) AS c FROM sidecar_tasks WHERE status = 'pending'");
  return row ? static_cast<int>(rowInt(*row, "c")) : 0;
}

SidecarState SidecarStore::getState() {
  auto row = db_.queryOne("SELECT * FROM sidecar_state WHERE id = 1");
  SidecarState s;
  if (row) {
    s.version = rowText(*row, "version");
    s.lastHeartbeatAt = rowText(*row, "last_heartbeat_at");
    s.lastClaimAt = rowText(*row, "last_claim_at");
    s.queuedTasks = static_cast<int>(rowInt(*row, "queued_tasks"));
  }
  return s;
}

void SidecarStore::heartbeat(const std::string& version, int queuedTasks) {
  db_.execute(
      "UPDATE sidecar_state SET version = ?, last_heartbeat_at = ?, queued_tasks = ? WHERE id = 1",
      {SqlValue::text(version), SqlValue::text(nowIso()), SqlValue::integer(queuedTasks)});
}

} // namespace mr
