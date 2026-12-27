#include "matrixrouter/accounting/store.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <limits>
#include <map>

#include "app/log.h"
#include "matrixrouter/core/util.h"

namespace mr {
namespace {

int64_t saturatingAdd(int64_t left, int64_t right) {
  if (right > 0 && left > std::numeric_limits<int64_t>::max() - right) {
    return std::numeric_limits<int64_t>::max();
  }
  if (right < 0 && left < std::numeric_limits<int64_t>::min() - right) {
    return std::numeric_limits<int64_t>::min();
  }
  return left + right;
}

int64_t nonNegativeNegate(int64_t value) {
  if (value >= 0) return 0;
  if (value == std::numeric_limits<int64_t>::min()) return std::numeric_limits<int64_t>::max();
  return -value;
}

LedgerEntry ledgerFromRow(const SqlRow& r) {
  LedgerEntry e;
  e.id = rowText(r, "id");
  e.userId = rowText(r, "user_id");
  e.type = rowText(r, "type");
  e.amountMicros = rowInt(r, "amount_micros");
  e.balanceAfterMicros = rowInt(r, "balance_after_micros");
  e.currency = rowText(r, "currency", "USD");
  e.idempotencyKey = rowText(r, "idempotency_key");
  e.requestId = rowText(r, "request_id");
  e.metadataJson = rowText(r, "metadata_json", "{}");
  e.createdAt = rowText(r, "created_at");
  return e;
}

std::vector<std::string> parseCronList(const std::string& json) {
  std::vector<std::string> out;
  Json::Value v;
  if (!tryParseJson(json, v) || !v.isArray()) return out;
  for (const auto& item : v) {
    if (item.isString()) {
      std::string s = trim(item.asString());
      if (!s.empty()) out.push_back(s);
    }
  }
  return out;
}

std::string dumpCronList(const std::vector<std::string>& crons) {
  Json::Value arr(Json::arrayValue);
  for (const auto& c : crons) arr.append(c);
  return dumpJson(arr);
}

PriceVersion priceFromRow(const SqlRow& r) {
  PriceVersion p;
  p.id = rowText(r, "id");
  p.modelPattern = rowText(r, "model_pattern");
  p.effectiveCrons = parseCronList(rowText(r, "effective_crons_json", "[]"));
  p.inputPerMillionMicros = rowInt(r, "input_per_million_micros");
  p.outputPerMillionMicros = rowInt(r, "output_per_million_micros");
  p.cacheReadPerMillionMicros = rowInt(r, "cache_read_per_million_micros");
  p.cacheWritePerMillionMicros = rowInt(r, "cache_write_per_million_micros");
  p.configVersion = static_cast<int>(rowInt(r, "config_version", 1));
  p.createdAt = rowText(r, "created_at");
  p.updatedAt = rowText(r, "updated_at");
  return p;
}

BillingRecord billingFromRow(const SqlRow& r) {
  BillingRecord b;
  b.id = rowText(r, "id");
  b.requestId = rowText(r, "request_id");
  b.userId = rowText(r, "user_id");
  b.priceVersionId = rowText(r, "price_version_id");
  b.amountMicros = rowInt(r, "amount_micros");
  b.currency = rowText(r, "currency", "USD");
  b.status = rowText(r, "status");
  b.adjustmentOf = rowText(r, "adjustment_of");
  b.metadataJson = rowText(r, "metadata_json", "{}");
  b.createdAt = rowText(r, "created_at");
  return b;
}

UsageRecord usageFromRow(const SqlRow& r) {
  UsageRecord u;
  u.id = rowText(r, "id");
  u.requestId = rowText(r, "request_id");
  u.attemptId = rowText(r, "attempt_id");
  u.providerAccountId = rowText(r, "provider_account_id");
  u.providerKeyId = rowText(r, "provider_key_id");
  u.providerUsageJson = rowText(r, "provider_usage_json");
  u.gatewayEstimateJson = rowText(r, "gateway_estimate_json");
  u.usageSource = rowText(r, "usage_source");
  u.promptTokens = rowInt(r, "prompt_tokens");
  u.completionTokens = rowInt(r, "completion_tokens");
  u.cacheReadTokens = rowInt(r, "cache_read_tokens");
  u.cacheWriteTokens = rowInt(r, "cache_write_tokens");
  u.reasoningTokens = rowInt(r, "reasoning_tokens");
  u.totalTokens = rowInt(r, "total_tokens");
  u.priceVersionId = rowText(r, "price_version_id");
  u.currency = rowText(r, "currency", "USD");
  u.createdAt = rowText(r, "created_at");
  return u;
}

int64_t parseMinuteUtcMs(const std::string& ts) {
  // ts is YYYY-MM-DDTHH:MM[:SS][.sss][Z]
  int year = 0, mon = 0, day = 0, hour = 0, min = 0, sec = 0;
  if (std::sscanf(ts.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &year, &mon, &day, &hour, &min,
                  &sec) != 6) {
    if (std::sscanf(ts.c_str(), "%4d-%2d-%2dT%2d:%2d", &year, &mon, &day, &hour, &min) != 5) {
      return 0;
    }
    sec = 0;
  }
  std::tm tm{};
  tm.tm_year = year - 1900;
  tm.tm_mon = mon - 1;
  tm.tm_mday = day;
  tm.tm_hour = hour;
  tm.tm_min = min;
  tm.tm_sec = sec;
#if defined(_WIN32)
  time_t t = _mkgmtime(&tm);
#else
  time_t t = timegm(&tm);
#endif
  return static_cast<int64_t>(t) * 1000;
}

void normalizeCronList(std::vector<std::string> in, std::vector<std::string>& out) {
  // Callers may pass the same vector as input and output (out aliases in).
  out.clear();
  for (const auto& raw : in) {
    std::string c = trim(raw);
    if (c.empty()) continue;
    cron::CronSpec spec;
    if (!cron::parseCron(c, spec)) {
      throw ApiError(400, "invalid_argument", "Invalid effective cron expression: " + c, {c});
    }
    if (std::find(out.begin(), out.end(), c) == out.end()) out.push_back(c);
  }
}

Json::Value settlementToJson(const SettlementInput& in) {
  Json::Value v(Json::objectValue);
  v["request_id"] = in.requestId;
  v["user_id"] = in.userId;
  v["price_version_id"] = in.priceVersionId;
  v["currency"] = in.currency;
  v["prompt_tokens"] = static_cast<Json::Int64>(in.usage.promptTokens);
  v["completion_tokens"] = static_cast<Json::Int64>(in.usage.completionTokens);
  v["cache_read_tokens"] = static_cast<Json::Int64>(in.usage.cacheReadTokens);
  v["cache_write_tokens"] = static_cast<Json::Int64>(in.usage.cacheWriteTokens);
  v["reasoning_tokens"] = static_cast<Json::Int64>(in.usage.reasoningTokens);
  v["actual_micros"] = static_cast<Json::Int64>(in.actualMicros);
  v["usage_source"] = in.usageSource;
  v["provider_usage_json"] = in.providerUsageJson;
  v["gateway_estimate_json"] = in.gatewayEstimateJson;
  v["attempt_id"] = in.attemptId;
  v["provider_account_id"] = in.providerAccountId;
  v["provider_key_id"] = in.providerKeyId;
  v["billing_metadata_json"] = in.billingMetadataJson;
  v["request_status"] = in.requestStatus;
  v["finish_reason"] = in.finishReason;
  v["error_category"] = in.errorCategory;
  v["error_message"] = in.errorMessage;
  v["client_status_code"] = in.clientStatusCode;
  v["committed"] = in.committed;
  v["upstream_protocol"] = in.upstreamProtocol;
  v["route_policy_id"] = in.routePolicyId;
  v["provider_template_id"] = in.providerTemplateId;
  return v;
}

int64_t jsonInt64(const Json::Value& v, const char* key) {
  const Json::Value& x = v[key];
  if (x.isInt64()) return x.asInt64();
  if (x.isUInt64()) return static_cast<int64_t>(x.asUInt64());
  if (x.isDouble()) return static_cast<int64_t>(x.asDouble());
  return 0;
}

std::string jsonString(const Json::Value& v, const char* key) {
  const Json::Value& x = v[key];
  return x.isString() ? x.asString() : std::string();
}

// Decodes the persisted payload. Throws on malformed JSON or a missing
// request_id so a corrupt row is retried and reported instead of settling at
// a substituted zero amount.
SettlementInput settlementFromJson(const std::string& payload) {
  Json::Value v;
  if (!tryParseJson(payload, v) || !v.isObject()) {
    throw std::runtime_error("invalid settlement recovery payload");
  }
  SettlementInput in;
  in.requestId = jsonString(v, "request_id");
  if (in.requestId.empty()) {
    throw std::runtime_error("settlement recovery payload missing request_id");
  }
  in.userId = jsonString(v, "user_id");
  in.priceVersionId = jsonString(v, "price_version_id");
  in.currency = jsonString(v, "currency");
  in.usage.promptTokens = jsonInt64(v, "prompt_tokens");
  in.usage.completionTokens = jsonInt64(v, "completion_tokens");
  in.usage.cacheReadTokens = jsonInt64(v, "cache_read_tokens");
  in.usage.cacheWriteTokens = jsonInt64(v, "cache_write_tokens");
  in.usage.reasoningTokens = jsonInt64(v, "reasoning_tokens");
  in.actualMicros = jsonInt64(v, "actual_micros");
  in.usageSource = jsonString(v, "usage_source");
  in.providerUsageJson = jsonString(v, "provider_usage_json");
  in.gatewayEstimateJson = jsonString(v, "gateway_estimate_json");
  in.attemptId = jsonString(v, "attempt_id");
  in.providerAccountId = jsonString(v, "provider_account_id");
  in.providerKeyId = jsonString(v, "provider_key_id");
  in.billingMetadataJson = jsonString(v, "billing_metadata_json");
  in.requestStatus = jsonString(v, "request_status");
  in.finishReason = jsonString(v, "finish_reason");
  in.errorCategory = jsonString(v, "error_category");
  in.errorMessage = jsonString(v, "error_message");
  in.clientStatusCode = static_cast<int>(jsonInt64(v, "client_status_code"));
  in.committed = v["committed"].isBool() && v["committed"].asBool();
  in.upstreamProtocol = jsonString(v, "upstream_protocol");
  in.routePolicyId = jsonString(v, "route_policy_id");
  in.providerTemplateId = jsonString(v, "provider_template_id");
  return in;
}

// Deletes the recovery row inside the caller's transaction. Must only run
// after every settlement write has been made so a failed settle keeps the
// payload for the next recovery tick.
void deleteRecoveryInTx(SqliteDb& db, const std::string& requestId) {
  db.execute("DELETE FROM request_settlement_recovery WHERE request_id = ?",
             {SqlValue::text(requestId)});
}

} // namespace

void AccountingStore::ensureWallet(const std::string& userId, const std::string& currency) {
  db_.execute(
      "INSERT OR IGNORE INTO wallet_accounts(user_id, balance_micros, currency, status, updated_at) "
      "VALUES(?, 0, ?, 'active', ?)",
      {SqlValue::text(userId), SqlValue::text(currency), SqlValue::text(nowIso())});
}

std::optional<WalletAccount> AccountingStore::getWallet(const std::string& userId) {
  auto row = db_.queryOne(
      "SELECT user_id, balance_micros, currency, status, updated_at FROM wallet_accounts WHERE user_id = ?",
      {SqlValue::text(userId)});
  if (!row) return std::nullopt;
  WalletAccount w;
  w.userId = rowText(*row, "user_id");
  w.balanceMicros = rowInt(*row, "balance_micros");
  w.currency = rowText(*row, "currency", "USD");
  w.status = rowText(*row, "status", "active");
  w.updatedAt = rowText(*row, "updated_at");
  return w;
}

LedgerEntry AccountingStore::insertLedgerInTx(const std::string& userId, const std::string& type,
                                              int64_t amountMicros,
                                              const std::string& idempotencyKey,
                                              const std::string& requestId,
                                              const std::string& currency,
                                              const std::string& metadataJson) {
  auto walletRow = db_.queryOne("SELECT balance_micros FROM wallet_accounts WHERE user_id = ?",
                                {SqlValue::text(userId)});
  if (!walletRow) throw ApiError(402, "wallet_not_found", "Wallet account not found");
  int64_t balance = rowInt(*walletRow, "balance_micros");
  int64_t newBalance = saturatingAdd(balance, amountMicros);
  std::string now = nowIso();
  db_.execute("UPDATE wallet_accounts SET balance_micros = ?, updated_at = ? WHERE user_id = ?",
              {SqlValue::integer(newBalance), SqlValue::text(now), SqlValue::text(userId)});
  LedgerEntry e;
  e.id = newId();
  e.userId = userId;
  e.type = type;
  e.amountMicros = amountMicros;
  e.balanceAfterMicros = newBalance;
  e.currency = currency;
  e.idempotencyKey = idempotencyKey;
  e.requestId = requestId;
  e.metadataJson = metadataJson;
  e.createdAt = now;
  db_.execute(
      "INSERT INTO wallet_ledger(id, user_id, type, amount_micros, balance_after_micros, currency, "
      "idempotency_key, request_id, metadata_json, created_at) VALUES(?,?,?,?,?,?,?,?,?,?)",
      {SqlValue::text(e.id), SqlValue::text(e.userId), SqlValue::text(e.type),
       SqlValue::integer(e.amountMicros), SqlValue::integer(e.balanceAfterMicros),
       SqlValue::text(e.currency), SqlValue::text(e.idempotencyKey),
       requestId.empty() ? SqlValue::null() : SqlValue::text(requestId),
       SqlValue::text(e.metadataJson), SqlValue::text(e.createdAt)});
  return e;
}

LedgerEntry AccountingStore::adjust(const std::string& userId, int64_t amountMicros,
                                    const std::string& idempotencyKey,
                                    const std::string& metadataJson, bool allowNegative) {
  Transaction txn(db_);
  if (auto existing = findLedgerByKey(idempotencyKey)) {
    if (existing->userId != userId) {
      throw ApiError(409, "idempotency_key_conflict",
                     "Idempotency key is already used by another user");
    }
    txn.commit();
    return *existing;
  }
  auto wallet = getWallet(userId);
  if (!wallet) {
    ensureWallet(userId);
    wallet = getWallet(userId);
  }
  if (wallet->status != "active") {
    throw ApiError(409, "wallet_frozen", "Wallet account is not active");
  }
  if (!allowNegative && saturatingAdd(wallet->balanceMicros, amountMicros) < 0) {
    throw ApiError(409, "insufficient_balance", "Adjustment would make wallet balance negative");
  }
  LedgerEntry e = insertLedgerInTx(userId, "adjust", amountMicros, idempotencyKey, "",
                                   wallet->currency, metadataJson);
  txn.commit();
  return e;
}

LedgerEntry AccountingStore::reserveInTx(const std::string& userId, const std::string& requestId,
                                         int64_t amountMicros, const std::string& metadataJson) {
  if (db_.transactionDepth() == 0) {
    throw std::logic_error("reserveInTx requires an active transaction");
  }
  std::string key = "reserve:" + requestId;
  if (auto existing = findLedgerByKey(key)) return *existing;
  if (amountMicros < 0) amountMicros = 0;
  auto wallet = getWallet(userId);
  if (!wallet) throw ApiError(402, "wallet_not_found", "Wallet account not found");
  if (wallet->status != "active") {
    throw ApiError(403, "wallet_frozen", "Wallet account is not active");
  }
  if (wallet->balanceMicros < amountMicros) {
    throw ApiError(402, "insufficient_balance", "Insufficient balance for request reservation");
  }
  return insertLedgerInTx(userId, "reserve", -amountMicros, key, requestId, wallet->currency,
                          metadataJson);
}

std::optional<LedgerEntry> AccountingStore::findLedgerByKey(const std::string& idempotencyKey) {
  auto row = db_.queryOne("SELECT * FROM wallet_ledger WHERE idempotency_key = ?",
                          {SqlValue::text(idempotencyKey)});
  if (!row) return std::nullopt;
  return ledgerFromRow(*row);
}

std::optional<LedgerEntry> AccountingStore::findLedgerByRequestAndType(const std::string& requestId,
                                                                       const std::string& type) {
  auto row = db_.queryOne(
      "SELECT * FROM wallet_ledger WHERE request_id = ? AND type = ? ORDER BY created_at LIMIT 1",
      {SqlValue::text(requestId), SqlValue::text(type)});
  if (!row) return std::nullopt;
  return ledgerFromRow(*row);
}

void AccountingStore::settle(const SettlementInput& input,
                             const std::function<void()>& sessionCommit) {
  Transaction txn(db_);
  settleInTx(input, sessionCommit);
  txn.commit();
}

void AccountingStore::settleInTx(const SettlementInput& input,
                                 const std::function<void()>& sessionCommit) {
  if (db_.transactionDepth() == 0) {
    throw std::logic_error("settleInTx requires an active transaction");
  }
  // Idempotent replay: billing record already exists => settlement done.
  // Clear any stale recovery row left by an earlier failed attempt so it is
  // not retried again.
  if (auto existing = findBillingByRequest(input.requestId)) {
    if (db_.transactionDepth() > 0) {
      deleteRecoveryInTx(db_, input.requestId);
    }
    return;
  }
  std::string reserveKey = "reserve:" + input.requestId;
  auto reserveEntry = findLedgerByKey(reserveKey);
  if (!reserveEntry) {
    throw std::runtime_error("settlement without reservation for request " + input.requestId);
  }
  const std::string& userId = reserveEntry->userId;
  int64_t reservedAmount = nonNegativeNegate(reserveEntry->amountMicros);
  if (reservedAmount < 0) reservedAmount = 0;
  std::string currency = input.currency.empty() ? reserveEntry->currency : input.currency;
  const int64_t actualMicros = std::max<int64_t>(0, input.actualMicros);

  auto wallet = getWallet(userId);
  if (!wallet) throw std::runtime_error("wallet missing during settlement");
  std::string now = nowIso();

  // Release the hold, then charge the actual amount. Both entries carry unique
  // idempotency keys so a replay cannot double-apply.
  if (!findLedgerByKey("release:" + input.requestId)) {
    insertLedgerInTx(userId, "release", reservedAmount, "release:" + input.requestId,
                     input.requestId, currency, "{}");
  }
  if (!findLedgerByKey("charge:" + input.requestId)) {
    insertLedgerInTx(userId, "charge", -actualMicros, "charge:" + input.requestId,
                     input.requestId, currency, input.billingMetadataJson);
  }

  db_.execute(
      "INSERT INTO usage_records(id, request_id, attempt_id, provider_account_id, provider_key_id, "
      "provider_usage_json, gateway_estimate_json, usage_source, prompt_tokens, completion_tokens, "
      "cache_read_tokens, cache_write_tokens, reasoning_tokens, total_tokens, price_version_id, "
      "currency, created_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
      {SqlValue::text(newId()), SqlValue::text(input.requestId),
       input.attemptId.empty() ? SqlValue::null() : SqlValue::text(input.attemptId),
       input.providerAccountId.empty() ? SqlValue::null()
                                       : SqlValue::text(input.providerAccountId),
       input.providerKeyId.empty() ? SqlValue::null() : SqlValue::text(input.providerKeyId),
       input.providerUsageJson.empty() ? SqlValue::null()
                                       : SqlValue::text(input.providerUsageJson),
       SqlValue::text(input.gatewayEstimateJson.empty() ? "{}" : input.gatewayEstimateJson),
       SqlValue::text(input.usageSource), SqlValue::integer(input.usage.promptTokens),
       SqlValue::integer(input.usage.completionTokens),
       SqlValue::integer(input.usage.cacheReadTokens),
       SqlValue::integer(input.usage.cacheWriteTokens),
       SqlValue::integer(input.usage.reasoningTokens),
       SqlValue::integer(input.usage.totalTokens()),
       input.priceVersionId.empty() ? SqlValue::null() : SqlValue::text(input.priceVersionId),
       SqlValue::text(currency), SqlValue::text(now)});

  db_.execute(
      "INSERT INTO billing_records(id, request_id, user_id, price_version_id, amount_micros, "
      "currency, status, adjustment_of, metadata_json, created_at) VALUES(?,?,?,?,?,?,?,?,?,?)",
      {SqlValue::text(newId()), SqlValue::text(input.requestId), SqlValue::text(userId),
       input.priceVersionId.empty() ? SqlValue::null() : SqlValue::text(input.priceVersionId),
       SqlValue::integer(actualMicros), SqlValue::text(currency), SqlValue::text("settled"),
       SqlValue::null(),
       SqlValue::text(input.billingMetadataJson.empty() ? "{}" : input.billingMetadataJson),
       SqlValue::text(now)});

  db_.execute(
      "UPDATE request_records SET status = ?, finish_reason = ?, error_category = ?, "
      "error_message = ?, client_status_code = ?, committed = ?, finished_at = ?, "
      "upstream_protocol = COALESCE(NULLIF(?, ''), upstream_protocol), "
      "route_policy_id = COALESCE(NULLIF(?, ''), route_policy_id), "
      "provider_account_id = COALESCE(NULLIF(?, ''), provider_account_id), "
      "provider_key_id = COALESCE(NULLIF(?, ''), provider_key_id), "
      "provider_template_id = COALESCE(NULLIF(?, ''), provider_template_id), "
      "price_version_id = COALESCE(NULLIF(?, ''), price_version_id) WHERE id = ?",
      {SqlValue::text(input.requestStatus),
       input.finishReason.empty() ? SqlValue::null() : SqlValue::text(input.finishReason),
       input.errorCategory.empty() ? SqlValue::null() : SqlValue::text(input.errorCategory),
       input.errorMessage.empty() ? SqlValue::null() : SqlValue::text(input.errorMessage),
       input.clientStatusCode > 0 ? SqlValue::integer(input.clientStatusCode) : SqlValue::null(),
       SqlValue::integer(input.committed ? 1 : 0), SqlValue::text(now),
       SqlValue::text(input.upstreamProtocol), SqlValue::text(input.routePolicyId),
       SqlValue::text(input.providerAccountId), SqlValue::text(input.providerKeyId),
       SqlValue::text(input.providerTemplateId), SqlValue::text(input.priceVersionId),
       SqlValue::text(input.requestId)});

  if (sessionCommit && input.requestStatus == "succeeded") {
    db_.exec("SAVEPOINT session_commit;");
    try {
      sessionCommit();
      db_.exec("RELEASE SAVEPOINT session_commit;");
    } catch (...) {
      db_.exec("ROLLBACK TO SAVEPOINT session_commit;");
      db_.exec("RELEASE SAVEPOINT session_commit;");
    }
  }
  // Only now that every settlement write succeeded in this transaction does
  // the recovery payload go away; a failure above (or a rollback of the
  // caller's transaction) keeps it for the next recovery tick.
  deleteRecoveryInTx(db_, input.requestId);
}

void AccountingStore::markSettlementFailure(const SettlementInput& input) {
  if (input.requestId.empty()) {
    throw std::invalid_argument("markSettlementFailure requires a request id");
  }
  Transaction txn(db_);
  int64_t changed = db_.execute(
      "UPDATE request_records SET status = 'failed', error_category = 'settlement_failed', "
      "error_message = ?, finished_at = ?, "
      "finish_reason = COALESCE(NULLIF(?, ''), finish_reason), "
      "client_status_code = COALESCE(?, client_status_code), "
      "committed = COALESCE(?, committed), "
      "upstream_protocol = COALESCE(NULLIF(?, ''), upstream_protocol), "
      "route_policy_id = COALESCE(NULLIF(?, ''), route_policy_id), "
      "provider_account_id = COALESCE(NULLIF(?, ''), provider_account_id), "
      "provider_key_id = COALESCE(NULLIF(?, ''), provider_key_id), "
      "provider_template_id = COALESCE(NULLIF(?, ''), provider_template_id), "
      "price_version_id = COALESCE(NULLIF(?, ''), price_version_id) WHERE id = ?",
      {sanitizeForLog(input.errorMessage, 300).empty()
           ? SqlValue::null()
           : SqlValue::text(sanitizeForLog(input.errorMessage, 300)),
       SqlValue::text(nowIso()),
       SqlValue::text(input.finishReason),
       input.clientStatusCode > 0 ? SqlValue::integer(input.clientStatusCode) : SqlValue::null(),
       input.committed ? SqlValue::integer(1) : SqlValue::null(),
       SqlValue::text(input.upstreamProtocol), SqlValue::text(input.routePolicyId),
       SqlValue::text(input.providerAccountId), SqlValue::text(input.providerKeyId),
       SqlValue::text(input.providerTemplateId), SqlValue::text(input.priceVersionId),
       SqlValue::text(input.requestId)});
  if (changed == 0) {
    throw std::runtime_error("markSettlementFailure: request not found " + input.requestId);
  }
  // Persist the complete original SettlementInput so recovery can replay the
  // exact amount, usage counters and metadata instead of settling at zero.
  // The upsert preserves the original created_at and bumps attempt_count so
  // repeated failures of the same request stay observable.
  std::string payload = dumpJson(settlementToJson(input));
  std::string now = nowIso();
  db_.execute(
      "INSERT INTO request_settlement_recovery(request_id, payload_json, created_at, "
      "updated_at, attempt_count, last_error) VALUES(?,?,?,?,1,?) "
      "ON CONFLICT(request_id) DO UPDATE SET payload_json = excluded.payload_json, "
      "updated_at = excluded.updated_at, attempt_count = attempt_count + 1, "
      "last_error = excluded.last_error",
      {SqlValue::text(input.requestId), SqlValue::text(payload), SqlValue::text(now),
       SqlValue::text(now),
       SqlValue::text(sanitizeForLog(input.errorMessage, 500))});
  // The reservation and the settle idempotency keys ("release:"/"charge:")
  // stay intact so a retry finishes the settlement exactly once. No billing
  // or charge rows are created here.
  txn.commit();
}

std::optional<SettlementInput> AccountingStore::findSettlementRecovery(const std::string& requestId) {
  auto row = db_.queryOne(
      "SELECT payload_json FROM request_settlement_recovery WHERE request_id = ?",
      {SqlValue::text(requestId)});
  if (!row) return std::nullopt;
  return settlementFromJson(rowText(*row, "payload_json"));
}

std::optional<BillingRecord> AccountingStore::findBillingByRequest(const std::string& requestId) {
  auto row = db_.queryOne("SELECT * FROM billing_records WHERE request_id = ?",
                          {SqlValue::text(requestId)});
  if (!row) return std::nullopt;
  return billingFromRow(*row);
}

std::vector<LedgerEntry> AccountingStore::listLedger(const std::string& userId, int limit,
                                                     int offset) {
  auto rows = db_.query(
      "SELECT * FROM wallet_ledger WHERE user_id = ? ORDER BY created_at DESC, id DESC LIMIT ? OFFSET ?",
      {SqlValue::text(userId), SqlValue::integer(limit), SqlValue::integer(offset)});
  std::vector<LedgerEntry> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(ledgerFromRow(r));
  return out;
}

std::vector<BillingRecord> AccountingStore::listBilling(const std::string& userId, int limit,
                                                        int offset) {
  auto rows = db_.query(
      "SELECT * FROM billing_records WHERE user_id = ? ORDER BY created_at DESC LIMIT ? OFFSET ?",
      {SqlValue::text(userId), SqlValue::integer(limit), SqlValue::integer(offset)});
  std::vector<BillingRecord> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(billingFromRow(r));
  return out;
}

std::vector<UsageRecord> AccountingStore::listUsage(const std::string& userId, int limit,
                                                    int offset) {
  auto rows = db_.query(
      "SELECT u.* FROM usage_records u JOIN request_records r ON r.id = u.request_id "
      "WHERE r.user_id = ? ORDER BY u.created_at DESC LIMIT ? OFFSET ?",
      {SqlValue::text(userId), SqlValue::integer(limit), SqlValue::integer(offset)});
  std::vector<UsageRecord> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(usageFromRow(r));
  return out;
}

std::vector<PriceVersion> AccountingStore::listPriceVersions() {
  auto rows = db_.query("SELECT * FROM price_versions ORDER BY created_at DESC");
  std::vector<PriceVersion> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(priceFromRow(r));
  return out;
}

std::vector<PriceVersion> AccountingStore::listPriceVersionsPaged(int limit, int offset,
                                                                  int* totalOut) {
  if (totalOut) {
    auto cnt = db_.queryOne("SELECT COUNT(*) AS c FROM price_versions");
    *totalOut = cnt ? static_cast<int>(rowInt(*cnt, "c")) : 0;
  }
  auto rows = db_.query(
      "SELECT * FROM price_versions ORDER BY created_at DESC, id ASC LIMIT ? OFFSET ?",
      {SqlValue::integer(std::max(0, limit)), SqlValue::integer(std::max(0, offset))});
  std::vector<PriceVersion> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(priceFromRow(r));
  return out;
}

std::optional<PriceVersion> AccountingStore::getPriceVersion(const std::string& id) {
  auto row = db_.queryOne("SELECT * FROM price_versions WHERE id = ?", {SqlValue::text(id)});
  if (!row) return std::nullopt;
  return priceFromRow(*row);
}

std::optional<PriceVersion> AccountingStore::findActivePrice(const std::string& model,
                                                             const std::string& atIso) {
  int64_t epochMs = parseMinuteUtcMs(atIso.empty() ? nowIso() : atIso);
  if (epochMs == 0) {
    epochMs = nowMs();
  }
  auto rows = db_.query("SELECT * FROM price_versions");
  std::vector<PriceVersion> matching;
  std::vector<std::string> patterns;
  for (const auto& r : rows) {
    PriceVersion p = priceFromRow(r);
    if (!globMatch(p.modelPattern, model)) continue;
    if (!p.effectiveCrons.empty()) {
      bool active = false;
      for (const auto& expr : p.effectiveCrons) {
        cron::CronSpec spec;
        if (cron::parseCron(expr, spec) && cron::cronMatches(spec, epochMs)) {
          active = true;
          break;
        }
      }
      if (!active) continue;
    }
    patterns.push_back(p.modelPattern);
    matching.push_back(std::move(p));
  }
  if (matching.empty()) return std::nullopt;
  const std::string* bestPattern = longestPatternMatch(patterns, model);
  if (!bestPattern) return std::nullopt;
  for (auto& p : matching) {
    if (p.modelPattern == *bestPattern) return p;
  }
  return std::nullopt;
}

PriceVersion AccountingStore::createPriceVersion(const PriceVersion& p) {
  Transaction txn(db_);
  PriceVersion out = p;
  if (out.id.empty()) out.id = newId();
  if (trim(out.modelPattern).empty()) {
    throw ApiError(400, "invalid_argument", "model_pattern is required");
  }
  normalizeCronList(out.effectiveCrons, out.effectiveCrons);
  if (out.inputPerMillionMicros < 0 || out.outputPerMillionMicros < 0 ||
      out.cacheReadPerMillionMicros < 0 || out.cacheWritePerMillionMicros < 0) {
    throw ApiError(400, "invalid_argument", "price rates must be non-negative");
  }
  std::string now = nowIso();
  out.configVersion = 1;
  out.createdAt = now;
  out.updatedAt = now;
  db_.execute(
      "INSERT INTO price_versions(id, model_pattern, effective_crons_json, "
      "input_per_million_micros, output_per_million_micros, cache_read_per_million_micros, "
      "cache_write_per_million_micros, config_version, created_at, updated_at) "
      "VALUES(?,?,?,?,?,?,?,?,?,?)",
      {SqlValue::text(out.id), SqlValue::text(out.modelPattern),
       SqlValue::text(dumpCronList(out.effectiveCrons)),
       SqlValue::integer(out.inputPerMillionMicros),
       SqlValue::integer(out.outputPerMillionMicros),
       SqlValue::integer(out.cacheReadPerMillionMicros),
       SqlValue::integer(out.cacheWritePerMillionMicros),
       SqlValue::integer(out.configVersion), SqlValue::text(out.createdAt),
       SqlValue::text(out.updatedAt)});
  txn.commit();
  return out;
}

PriceVersion AccountingStore::updatePriceVersion(const std::string& id, const PriceVersion& p) {
  Transaction txn(db_);
  auto existing = getPriceVersion(id);
  if (!existing) throw ApiError(404, "not_found", "Price version not found");
  PriceVersion out = p;
  out.id = id;
  out.configVersion = existing->configVersion + 1;
  out.createdAt = existing->createdAt;
  out.updatedAt = nowIso();
  if (trim(out.modelPattern).empty()) {
    throw ApiError(400, "invalid_argument", "model_pattern is required");
  }
  normalizeCronList(out.effectiveCrons, out.effectiveCrons);
  if (out.inputPerMillionMicros < 0 || out.outputPerMillionMicros < 0 ||
      out.cacheReadPerMillionMicros < 0 || out.cacheWritePerMillionMicros < 0) {
    throw ApiError(400, "invalid_argument", "price rates must be non-negative");
  }
  db_.execute(
      "UPDATE price_versions SET model_pattern=?, effective_crons_json=?, "
      "input_per_million_micros=?, output_per_million_micros=?, "
      "cache_read_per_million_micros=?, cache_write_per_million_micros=?, "
      "config_version=?, updated_at=? WHERE id=?",
      {SqlValue::text(out.modelPattern), SqlValue::text(dumpCronList(out.effectiveCrons)),
       SqlValue::integer(out.inputPerMillionMicros),
       SqlValue::integer(out.outputPerMillionMicros),
       SqlValue::integer(out.cacheReadPerMillionMicros),
       SqlValue::integer(out.cacheWritePerMillionMicros),
       SqlValue::integer(out.configVersion), SqlValue::text(out.updatedAt), SqlValue::text(id)});
  txn.commit();
  return out;
}

PriceVersion AccountingStore::upsertCatalogPrice(const CatalogModel& model, bool& created,
                                                  bool& changed) {
  created = false;
  changed = false;
  Transaction txn(db_);
  if (trim(model.modelName).empty()) {
    throw ApiError(400, "invalid_argument", "model_pattern is required");
  }
  // Exact-pattern lookup (like-for-like with the catalog model name).
  auto row = db_.queryOne("SELECT * FROM price_versions WHERE model_pattern = ? LIMIT 1",
                          {SqlValue::text(model.modelName)});
  if (!row) {
    PriceVersion out;
    out.modelPattern = model.modelName;
    out.inputPerMillionMicros = std::max<int64_t>(0, model.inputPerMillionMicros);
    out.outputPerMillionMicros = std::max<int64_t>(0, model.outputPerMillionMicros);
    out.cacheReadPerMillionMicros = std::max<int64_t>(0, model.cacheReadPerMillionMicros);
    out.cacheWritePerMillionMicros = std::max<int64_t>(0, model.cacheWritePerMillionMicros);
    out.id = newId();
    std::string now = nowIso();
    out.configVersion = 1;
    out.createdAt = now;
    out.updatedAt = now;
    db_.execute(
        "INSERT INTO price_versions(id, model_pattern, effective_crons_json, "
        "input_per_million_micros, output_per_million_micros, cache_read_per_million_micros, "
        "cache_write_per_million_micros, config_version, created_at, updated_at) "
        "VALUES(?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text(out.id), SqlValue::text(out.modelPattern), SqlValue::text("[]"),
         SqlValue::integer(out.inputPerMillionMicros),
         SqlValue::integer(out.outputPerMillionMicros),
         SqlValue::integer(out.cacheReadPerMillionMicros),
         SqlValue::integer(out.cacheWritePerMillionMicros),
         SqlValue::integer(out.configVersion), SqlValue::text(out.createdAt),
         SqlValue::text(out.updatedAt)});
    txn.commit();
    created = true;
    return out;
  }
  PriceVersion existing = priceFromRow(*row);
  // Only bump config_version/updated_at when a rate actually moved.
  bool ratesChanged =
      existing.inputPerMillionMicros != std::max<int64_t>(0, model.inputPerMillionMicros) ||
      existing.outputPerMillionMicros != std::max<int64_t>(0, model.outputPerMillionMicros) ||
      existing.cacheReadPerMillionMicros != std::max<int64_t>(0, model.cacheReadPerMillionMicros) ||
      existing.cacheWritePerMillionMicros != std::max<int64_t>(0, model.cacheWritePerMillionMicros);
  if (!ratesChanged) {
    txn.commit();
    return existing;
  }
  PriceVersion out = existing;
  out.inputPerMillionMicros = std::max<int64_t>(0, model.inputPerMillionMicros);
  out.outputPerMillionMicros = std::max<int64_t>(0, model.outputPerMillionMicros);
  out.cacheReadPerMillionMicros = std::max<int64_t>(0, model.cacheReadPerMillionMicros);
  out.cacheWritePerMillionMicros = std::max<int64_t>(0, model.cacheWritePerMillionMicros);
  out.configVersion += 1;
  out.updatedAt = nowIso();
  db_.execute(
      "UPDATE price_versions SET input_per_million_micros=?, output_per_million_micros=?, "
      "cache_read_per_million_micros=?, cache_write_per_million_micros=?, config_version=?, "
      "updated_at=? WHERE id=?",
      {SqlValue::integer(out.inputPerMillionMicros),
       SqlValue::integer(out.outputPerMillionMicros),
       SqlValue::integer(out.cacheReadPerMillionMicros),
       SqlValue::integer(out.cacheWritePerMillionMicros),
       SqlValue::integer(out.configVersion), SqlValue::text(out.updatedAt),
       SqlValue::text(out.id)});
  txn.commit();
  changed = true;
  return out;
}

void AccountingStore::deletePriceVersion(const std::string& id) {
  Transaction txn(db_);
  auto used = db_.queryOne(
      "SELECT 1 AS x FROM usage_records WHERE price_version_id = ? "
      "UNION ALL SELECT 1 FROM billing_records WHERE price_version_id = ? LIMIT 1",
      {SqlValue::text(id), SqlValue::text(id)});
  if (used) throw ApiError(409, "price_version_in_use", "Price version is referenced by history");
  db_.execute("DELETE FROM price_versions WHERE id = ?", {SqlValue::text(id)});
  txn.commit();
}

int AccountingStore::recoverPendingRequests() {
  // Total bounded batch per tick so a backlog (failed settlements and legacy
  // reserved/in_progress rows together) cannot stall the maintenance loop.
  constexpr int kRecoveryBatchLimit = 100;
  int processed = 0;
  int recovered = 0;

  // Terminal settlements that failed after the request finished. They keep
  // their reservation and stable settle keys; replaying the persisted
  // SettlementInput finishes the ledger/billing writes exactly once with the
  // original amount and usage counters. Only rows with a reservation, no
  // billing record and no committed charge are retried; a bad row (missing or
  // corrupt payload, missing reservation) is isolated in try/catch and
  // records a sanitized last_error so it cannot block the rest of the batch.
  {
    constexpr int kFailedBatchLimit = 64;
    auto failedRows = db_.query(
        "SELECT r.id, r.error_category FROM request_records r "
        "WHERE r.error_category = 'settlement_failed' "
        "AND EXISTS (SELECT 1 FROM wallet_ledger l WHERE l.request_id = r.id "
        "AND l.type = 'reserve') "
        "AND NOT EXISTS (SELECT 1 FROM wallet_ledger l WHERE l.request_id = r.id "
        "AND l.type = 'charge') "
        "AND NOT EXISTS (SELECT 1 FROM billing_records b WHERE b.request_id = r.id) "
        "ORDER BY r.created_at ASC, r.id ASC LIMIT ?",
        {SqlValue::integer(kFailedBatchLimit)});
    for (const auto& r : failedRows) {
      if (processed >= kRecoveryBatchLimit) break;
      processed++;
      std::string requestId = rowText(r, "id");
      try {
        Transaction txn(db_);
        auto payloadRow = db_.queryOne(
            "SELECT payload_json FROM request_settlement_recovery WHERE request_id = ?",
            {SqlValue::text(requestId)});
        if (!payloadRow) {
          throw std::runtime_error("settlement recovery payload missing");
        }
        SettlementInput si = settlementFromJson(rowText(*payloadRow, "payload_json"));
        if (si.requestId != requestId) {
          throw std::runtime_error("settlement recovery payload request mismatch");
        }
        // settleInTx runs inside this transaction: it is a no-op if the
        // billing record was already written and deletes the recovery row
        // only after all settlement writes succeed.
        settleInTx(si, nullptr);
        txn.commit();
        recovered++;
      } catch (const std::exception& e) {
        std::string err = sanitizeForLog(e.what(), 500);
        logWarn("settlement recovery failed request=" + requestId + " error=" + err);
        // Leave the request and payload for the next tick; record the
        // sanitized error so repeated failures stay observable.
        try {
          if (db_.transactionDepth() > 0) db_.rollback();
        } catch (...) {
        }
        try {
          db_.execute(
              "UPDATE request_settlement_recovery SET attempt_count = attempt_count + 1, "
              "updated_at = ?, last_error = ? WHERE request_id = ?",
              {SqlValue::text(nowIso()), SqlValue::text(err), SqlValue::text(requestId)});
        } catch (const std::exception& recordError) {
          logWarn("settlement recovery error record failed request=" + requestId +
                  " error=" + sanitizeForLog(recordError.what(), 200));
        }
      }
    }
  }

  // Legacy gateway-restart recovery for rows left reserved/in_progress by an
  // unclean shutdown. Shares the same bounded batch and per-row isolation.
  if (processed < kRecoveryBatchLimit) {
    auto rows = db_.query(
        "SELECT id FROM request_records WHERE status IN ('reserved','in_progress') "
        "ORDER BY created_at ASC, id ASC LIMIT ?",
        {SqlValue::integer(kRecoveryBatchLimit - processed)});
    for (const auto& r : rows) {
      if (processed >= kRecoveryBatchLimit) break;
      processed++;
      std::string requestId = rowText(r, "id");
      try {
        Transaction txn(db_);
        if (findBillingByRequest(requestId)) {
          txn.commit();
          continue;
        }
        auto reserveEntry = findLedgerByKey("reserve:" + requestId);
        if (reserveEntry && !findLedgerByKey("release:" + requestId) &&
            !findLedgerByKey("charge:" + requestId)) {
          int64_t reservedAmount = nonNegativeNegate(reserveEntry->amountMicros);
          if (reservedAmount < 0) reservedAmount = 0;
          insertLedgerInTx(reserveEntry->userId, "release", reservedAmount,
                           "release:" + requestId, requestId, reserveEntry->currency,
                           "{\"reason\":\"gateway_restarted\"}");
        }
        std::string now = nowIso();
        db_.execute(
            "UPDATE request_records SET status='failed', error_category='gateway_restarted', "
            "error_message='gateway restarted before request settled', finished_at=? WHERE id=?",
            {SqlValue::text(now), SqlValue::text(requestId)});
        db_.execute(
            "UPDATE request_attempts SET status='cancelled', finished_at=? WHERE request_id=? "
            "AND finished_at IS NULL",
            {SqlValue::text(now), SqlValue::text(requestId)});
        txn.commit();
        recovered++;
      } catch (const std::exception& e) {
        logWarn("pending request recovery failed request=" + requestId +
                " error=" + sanitizeForLog(e.what(), 500));
      }
    }
  }

  return recovered;
}

std::vector<StatsBucket> AccountingStore::queryTimeseries(int64_t fromMs, int64_t toMs,
                                                          int bucketMinutes) {
  if (bucketMinutes < 1) bucketMinutes = 15;
  int64_t bucketMs = int64_t(bucketMinutes) * 60 * 1000;
  int64_t alignedStart = (fromMs / bucketMs) * bucketMs;
  std::string fromIso = isoFromMs(alignedStart);
  std::string toIso = isoFromMs(toMs);

  std::map<int64_t, StatsBucket> buckets;
  for (int64_t t = alignedStart; t < toMs; t += bucketMs) {
    StatsBucket b;
    b.bucketStart = isoFromMs(t);
    buckets[t] = b;
  }

  auto bucketFor = [&](const std::string& createdAt) -> StatsBucket* {
    int64_t ms = parseMinuteUtcMs(createdAt.substr(0, 16));
    int64_t key = (ms / bucketMs) * bucketMs;
    auto it = buckets.find(key);
    return it == buckets.end() ? nullptr : &it->second;
  };

  auto reqRows = db_.query(
      "SELECT substr(created_at,1,16) AS minute, COUNT(*) AS total, "
      "SUM(CASE WHEN status='succeeded' THEN 1 ELSE 0 END) AS succeeded, "
      "SUM(CASE WHEN status='failed' THEN 1 ELSE 0 END) AS failed, "
      "SUM(CASE WHEN status='cancelled' THEN 1 ELSE 0 END) AS cancelled, "
      "SUM(CASE WHEN status='partial' THEN 1 ELSE 0 END) AS partial "
      "FROM request_records WHERE created_at >= ? AND created_at < ? GROUP BY minute",
      {SqlValue::text(fromIso), SqlValue::text(toIso)});
  for (const auto& r : reqRows) {
    StatsBucket* b = bucketFor(rowText(r, "minute"));
    if (!b) continue;
    b->requests += rowInt(r, "total");
    b->succeeded += rowInt(r, "succeeded");
    b->failed += rowInt(r, "failed");
    b->cancelled += rowInt(r, "cancelled");
    b->partial += rowInt(r, "partial");
  }

  auto usageRows = db_.query(
      "SELECT substr(created_at,1,16) AS minute, SUM(prompt_tokens) AS p, "
      "SUM(completion_tokens) AS c, SUM(total_tokens) AS t "
      "FROM usage_records WHERE created_at >= ? AND created_at < ? GROUP BY minute",
      {SqlValue::text(fromIso), SqlValue::text(toIso)});
  for (const auto& r : usageRows) {
    StatsBucket* b = bucketFor(rowText(r, "minute"));
    if (!b) continue;
    b->promptTokens += rowInt(r, "p");
    b->completionTokens += rowInt(r, "c");
    b->totalTokens += rowInt(r, "t");
  }

  auto billingRows = db_.query(
      "SELECT substr(created_at,1,16) AS minute, SUM(amount_micros) AS revenue "
      "FROM billing_records WHERE created_at >= ? AND created_at < ? AND status='settled' "
      "GROUP BY minute",
      {SqlValue::text(fromIso), SqlValue::text(toIso)});
  for (const auto& r : billingRows) {
    StatsBucket* b = bucketFor(rowText(r, "minute"));
    if (!b) continue;
    b->revenueMicros += rowInt(r, "revenue");
  }

  std::vector<StatsBucket> out;
  out.reserve(buckets.size());
  for (auto& kv : buckets) out.push_back(kv.second);
  return out;
}

Json::Value AccountingStore::querySummary(int64_t fromMs, int64_t toMs) {
  std::string fromIso = isoFromMs(fromMs);
  std::string toIso = isoFromMs(toMs);
  Json::Value out(Json::objectValue);
  out["from"] = fromIso;
  out["to"] = toIso;

  auto reqRow = db_.queryOne(
      "SELECT COUNT(*) AS total, "
      "SUM(CASE WHEN status='succeeded' THEN 1 ELSE 0 END) AS succeeded, "
      "SUM(CASE WHEN status='failed' THEN 1 ELSE 0 END) AS failed, "
      "SUM(CASE WHEN status='cancelled' THEN 1 ELSE 0 END) AS cancelled, "
      "SUM(CASE WHEN status='partial' THEN 1 ELSE 0 END) AS partial "
      "FROM request_records WHERE created_at >= ? AND created_at < ?",
      {SqlValue::text(fromIso), SqlValue::text(toIso)});
  out["requests"] = reqRow ? rowInt(*reqRow, "total") : 0;
  out["succeeded"] = reqRow ? rowInt(*reqRow, "succeeded") : 0;
  out["failed"] = reqRow ? rowInt(*reqRow, "failed") : 0;
  out["cancelled"] = reqRow ? rowInt(*reqRow, "cancelled") : 0;
  out["partial"] = reqRow ? rowInt(*reqRow, "partial") : 0;

  auto usageRow = db_.queryOne(
      "SELECT COALESCE(SUM(prompt_tokens),0) AS p, COALESCE(SUM(completion_tokens),0) AS c, "
      "COALESCE(SUM(total_tokens),0) AS t "
      "FROM usage_records WHERE created_at >= ? AND created_at < ?",
      {SqlValue::text(fromIso), SqlValue::text(toIso)});
  out["prompt_tokens"] = usageRow ? rowInt(*usageRow, "p") : 0;
  out["completion_tokens"] = usageRow ? rowInt(*usageRow, "c") : 0;
  out["total_tokens"] = usageRow ? rowInt(*usageRow, "t") : 0;

  auto billingRow = db_.queryOne(
      "SELECT COALESCE(SUM(amount_micros),0) AS revenue FROM billing_records "
      "WHERE created_at >= ? AND created_at < ? AND status='settled'",
      {SqlValue::text(fromIso), SqlValue::text(toIso)});
  out["revenue_micros"] = billingRow ? rowInt(*billingRow, "revenue") : 0;
  return out;
}

} // namespace mr
