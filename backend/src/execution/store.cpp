#include "matrixrouter/execution/store.h"

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

RequestRecord requestFromRow(const SqlRow& r) {
  RequestRecord q;
  q.id = rowText(r, "id");
  q.userId = rowText(r, "user_id");
  q.credentialId = rowText(r, "credential_id");
  q.sessionId = rowText(r, "session_id");
  q.model = rowText(r, "model");
  q.protocol = rowText(r, "protocol");
  q.upstreamProtocol = rowText(r, "upstream_protocol");
  q.status = rowText(r, "status");
  q.finishReason = rowText(r, "finish_reason");
  q.isStream = rowInt(r, "is_stream") != 0;
  q.traceId = rowText(r, "trace_id");
  q.clientStatusCode = static_cast<int>(rowInt(r, "client_status_code"));
  q.errorCategory = rowText(r, "error_category");
  q.errorMessage = rowText(r, "error_message");
  q.committed = rowInt(r, "committed") != 0;
  q.routePolicyId = rowText(r, "route_policy_id");
  q.priceVersionId = rowText(r, "price_version_id");
  q.providerAccountId = rowText(r, "provider_account_id");
  q.providerKeyId = rowText(r, "provider_key_id");
  q.providerTemplateId = rowText(r, "provider_template_id");
  q.createdAt = rowText(r, "created_at");
  q.startedAt = rowText(r, "started_at");
  q.finishedAt = rowText(r, "finished_at");
  return q;
}

RequestAttempt attemptFromRow(const SqlRow& r) {
  RequestAttempt a;
  a.id = rowText(r, "id");
  a.requestId = rowText(r, "request_id");
  a.attemptNo = static_cast<int>(rowInt(r, "attempt_no"));
  a.providerTemplateId = rowText(r, "provider_template_id");
  a.providerAccountId = rowText(r, "provider_account_id");
  a.providerKeyId = rowText(r, "provider_key_id");
  a.upstreamProtocol = rowText(r, "upstream_protocol");
  a.model = rowText(r, "model");
  a.status = rowText(r, "status");
  a.httpStatus = static_cast<int>(rowInt(r, "http_status"));
  a.errorCategory = rowText(r, "error_category");
  a.errorMessage = rowText(r, "error_message");
  a.committed = rowInt(r, "committed") != 0;
  a.startedAt = rowText(r, "started_at");
  a.finishedAt = rowText(r, "finished_at");
  return a;
}

} // namespace

Json::Value requestRecordToJson(const RequestRecord& r) {
  Json::Value j(Json::objectValue);
  j["id"] = r.id;
  j["user_id"] = r.userId;
  j["credential_id"] = r.credentialId;
  j["session_id"] = r.sessionId.empty() ? Json::Value(Json::nullValue) : Json::Value(r.sessionId);
  j["model"] = r.model;
  j["protocol"] = r.protocol;
  j["upstream_protocol"] = r.upstreamProtocol;
  j["status"] = r.status;
  j["finish_reason"] = r.finishReason;
  j["is_stream"] = r.isStream;
  j["trace_id"] = r.traceId;
  j["client_status_code"] = r.clientStatusCode;
  j["error_category"] = r.errorCategory;
  j["error_message"] = r.errorMessage;
  j["committed"] = r.committed;
  j["route_policy_id"] = r.routePolicyId;
  j["price_version_id"] = r.priceVersionId;
  j["provider_account_id"] = r.providerAccountId;
  j["provider_key_id"] = r.providerKeyId;
  j["provider_template_id"] = r.providerTemplateId;
  j["created_at"] = r.createdAt;
  j["started_at"] = r.startedAt;
  j["finished_at"] = r.finishedAt;
  return j;
}

Json::Value requestAttemptToJson(const RequestAttempt& a) {
  Json::Value j(Json::objectValue);
  j["id"] = a.id;
  j["request_id"] = a.requestId;
  j["attempt_no"] = a.attemptNo;
  j["provider_template_id"] = a.providerTemplateId;
  j["provider_account_id"] = a.providerAccountId;
  j["provider_key_id"] = a.providerKeyId;
  j["upstream_protocol"] = a.upstreamProtocol;
  j["model"] = a.model;
  j["status"] = a.status;
  j["http_status"] = a.httpStatus;
  j["error_category"] = a.errorCategory;
  j["error_message"] = a.errorMessage;
  j["committed"] = a.committed;
  j["started_at"] = a.startedAt;
  j["finished_at"] = a.finishedAt;
  return j;
}

void RequestStore::createRequestInTx(const RequestRecord& r) {
  if (db_.transactionDepth() == 0) {
    throw std::logic_error("createRequestInTx requires an active transaction");
  }
  db_.execute(
      "INSERT INTO request_records(id, user_id, credential_id, session_id, model, protocol, "
      "upstream_protocol, status, finish_reason, is_stream, trace_id, client_status_code, "
      "error_category, error_message, committed, route_policy_id, price_version_id, "
      "provider_account_id, provider_key_id, provider_template_id, created_at, started_at) "
      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
      {SqlValue::text(r.id), SqlValue::text(r.userId), SqlValue::text(r.credentialId),
       r.sessionId.empty() ? SqlValue::null() : SqlValue::text(r.sessionId),
       SqlValue::text(r.model), SqlValue::text(r.protocol),
       r.upstreamProtocol.empty() ? SqlValue::null() : SqlValue::text(r.upstreamProtocol),
       SqlValue::text(r.status), SqlValue::text(r.finishReason),
       SqlValue::integer(r.isStream ? 1 : 0), SqlValue::text(r.traceId),
       r.clientStatusCode > 0 ? SqlValue::integer(r.clientStatusCode) : SqlValue::null(),
       r.errorCategory.empty() ? SqlValue::null() : SqlValue::text(r.errorCategory),
       r.errorMessage.empty() ? SqlValue::null() : SqlValue::text(r.errorMessage),
       SqlValue::integer(r.committed ? 1 : 0),
       r.routePolicyId.empty() ? SqlValue::null() : SqlValue::text(r.routePolicyId),
       r.priceVersionId.empty() ? SqlValue::null() : SqlValue::text(r.priceVersionId),
       r.providerAccountId.empty() ? SqlValue::null() : SqlValue::text(r.providerAccountId),
       r.providerKeyId.empty() ? SqlValue::null() : SqlValue::text(r.providerKeyId),
       r.providerTemplateId.empty() ? SqlValue::null() : SqlValue::text(r.providerTemplateId),
       SqlValue::text(r.createdAt.empty() ? nowIso() : r.createdAt),
       SqlValue::text(r.startedAt.empty() ? nowIso() : r.startedAt)});
}

std::string RequestStore::createAttempt(const RequestAttempt& a) {
  RequestAttempt out = a;
  if (out.id.empty()) out.id = newId();
  if (out.startedAt.empty()) out.startedAt = nowIso();
  db_.execute(
      "INSERT INTO request_attempts(id, request_id, attempt_no, provider_template_id, "
      "provider_account_id, provider_key_id, upstream_protocol, model, status, http_status, "
      "error_category, error_message, committed, started_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
      {SqlValue::text(out.id), SqlValue::text(out.requestId), SqlValue::integer(out.attemptNo),
       out.providerTemplateId.empty() ? SqlValue::null() : SqlValue::text(out.providerTemplateId),
       out.providerAccountId.empty() ? SqlValue::null() : SqlValue::text(out.providerAccountId),
       out.providerKeyId.empty() ? SqlValue::null() : SqlValue::text(out.providerKeyId),
       out.upstreamProtocol.empty() ? SqlValue::null() : SqlValue::text(out.upstreamProtocol),
       out.model.empty() ? SqlValue::null() : SqlValue::text(out.model),
       SqlValue::text(out.status.empty() ? "started" : out.status),
       out.httpStatus > 0 ? SqlValue::integer(out.httpStatus) : SqlValue::null(),
       out.errorCategory.empty() ? SqlValue::null() : SqlValue::text(out.errorCategory),
       out.errorMessage.empty() ? SqlValue::null() : SqlValue::text(out.errorMessage),
       SqlValue::integer(out.committed ? 1 : 0), SqlValue::text(out.startedAt)});
  return out.id;
}

void RequestStore::finishAttempt(const std::string& id, const std::string& status, int httpStatus,
                                 const std::string& errorCategory,
                                 const std::string& errorMessage, bool committed) {
  db_.execute(
      "UPDATE request_attempts SET status = ?, http_status = ?, error_category = ?, "
      "error_message = ?, committed = ?, finished_at = ? WHERE id = ?",
      {SqlValue::text(status),
       httpStatus > 0 ? SqlValue::integer(httpStatus) : SqlValue::null(),
       errorCategory.empty() ? SqlValue::null() : SqlValue::text(errorCategory),
       errorMessage.empty() ? SqlValue::null()
                            : SqlValue::text(sanitizeForLog(errorMessage, 300)),
       SqlValue::integer(committed ? 1 : 0), SqlValue::text(nowIso()), SqlValue::text(id)});
}

void RequestStore::updateRoute(const std::string& requestId, const std::string& policyId,
                               const std::string& upstreamProtocol,
                               const std::string& templateId, const std::string& accountId,
                               const std::string& keyId) {
  db_.execute(
      "UPDATE request_records SET status = 'in_progress', "
      "route_policy_id = COALESCE(NULLIF(?, ''), route_policy_id), "
      "upstream_protocol = COALESCE(NULLIF(?, ''), upstream_protocol), "
      "provider_template_id = COALESCE(NULLIF(?, ''), provider_template_id), "
      "provider_account_id = COALESCE(NULLIF(?, ''), provider_account_id), "
      "provider_key_id = COALESCE(NULLIF(?, ''), provider_key_id) WHERE id = ?",
      {SqlValue::text(policyId), SqlValue::text(upstreamProtocol), SqlValue::text(templateId),
       SqlValue::text(accountId), SqlValue::text(keyId), SqlValue::text(requestId)});
}

void RequestStore::markCommitted(const std::string& requestId) {
  db_.execute("UPDATE request_records SET committed = 1 WHERE id = ?",
              {SqlValue::text(requestId)});
}

std::optional<RequestRecord> RequestStore::getRequest(const std::string& id) {
  auto row = db_.queryOne("SELECT * FROM request_records WHERE id = ?", {SqlValue::text(id)});
  if (!row) return std::nullopt;
  return requestFromRow(*row);
}

std::vector<RequestRecord> RequestStore::listRequests(int limit, int offset,
                                                      const std::string& userId,
                                                      const std::string& status) {
  std::string sql = "SELECT * FROM request_records WHERE 1=1";
  SqlParams params;
  if (!userId.empty()) {
    sql += " AND user_id = ?";
    params.push_back(SqlValue::text(userId));
  }
  if (!status.empty()) {
    sql += " AND status = ?";
    params.push_back(SqlValue::text(status));
  }
  sql += " ORDER BY created_at DESC, id DESC LIMIT ? OFFSET ?";
  params.push_back(SqlValue::integer(limit));
  params.push_back(SqlValue::integer(offset));
  auto rows = db_.query(sql, params);
  std::vector<RequestRecord> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(requestFromRow(r));
  return out;
}

std::vector<RequestAttempt> RequestStore::attemptsFor(const std::string& requestId) {
  auto rows = db_.query(
      "SELECT * FROM request_attempts WHERE request_id = ? ORDER BY attempt_no ASC",
      {SqlValue::text(requestId)});
  std::vector<RequestAttempt> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(attemptFromRow(r));
  return out;
}

} // namespace mr
