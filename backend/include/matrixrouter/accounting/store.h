#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/accounting/catalog.h"
#include "matrixrouter/accounting/pricing.h"
#include "matrixrouter/persistence/db.h"

namespace mr {

struct WalletAccount {
  std::string userId;
  int64_t balanceMicros = 0;
  std::string currency = "USD";
  std::string status = "active";
  std::string updatedAt;
};

struct LedgerEntry {
  std::string id;
  std::string userId;
  std::string type;
  int64_t amountMicros = 0;
  int64_t balanceAfterMicros = 0;
  std::string currency = "USD";
  std::string idempotencyKey;
  std::string requestId;
  std::string metadataJson = "{}";
  std::string createdAt;
};

struct UsageRecord {
  std::string id;
  std::string requestId;
  std::string attemptId;
  std::string providerAccountId;
  std::string providerKeyId;
  std::string providerUsageJson;
  std::string gatewayEstimateJson;
  std::string usageSource;
  int64_t promptTokens = 0;
  int64_t completionTokens = 0;
  int64_t cacheReadTokens = 0;
  int64_t cacheWriteTokens = 0;
  int64_t reasoningTokens = 0;
  int64_t totalTokens = 0;
  std::string priceVersionId;
  std::string currency = "USD";
  std::string createdAt;
};

struct BillingRecord {
  std::string id;
  std::string requestId;
  std::string userId;
  std::string priceVersionId;
  int64_t amountMicros = 0;
  std::string currency = "USD";
  std::string status;
  std::string adjustmentOf;
  std::string metadataJson = "{}";
  std::string createdAt;
};

struct SettlementInput {
  std::string requestId;
  std::string userId;
  std::string priceVersionId;
  std::string currency = "USD";
  UsageTokens usage;
  int64_t actualMicros = 0;
  std::string usageSource = "gateway_estimate";
  std::string providerUsageJson; // empty => NULL
  std::string gatewayEstimateJson;
  std::string attemptId;
  std::string providerAccountId;
  std::string providerKeyId;
  std::string billingMetadataJson = "{}";
  std::string requestStatus = "succeeded";
  std::string finishReason;
  std::string errorCategory;
  std::string errorMessage;
  int clientStatusCode = 0;
  bool committed = false;
  std::string upstreamProtocol;
  std::string routePolicyId;
  std::string providerTemplateId;
};

struct StatsBucket {
  std::string bucketStart;
  int64_t requests = 0;
  int64_t succeeded = 0;
  int64_t failed = 0;
  int64_t cancelled = 0;
  int64_t partial = 0;
  int64_t promptTokens = 0;
  int64_t completionTokens = 0;
  int64_t totalTokens = 0;
  int64_t revenueMicros = 0;
};

class AccountingStore {
 public:
  explicit AccountingStore(SqliteDb& db) : db_(db) {}

  void ensureWallet(const std::string& userId, const std::string& currency = "USD");

  LedgerEntry adjust(const std::string& userId, int64_t amountMicros,
                     const std::string& idempotencyKey, const std::string& metadataJson = "{}",
                     bool allowNegative = true);

  // Must be called inside an active transaction (see Transaction).
  LedgerEntry reserveInTx(const std::string& userId, const std::string& requestId,
                          int64_t amountMicros, const std::string& metadataJson = "{}");

  // Idempotent terminal settlement in one transaction. The optional session
  // commit callback runs in a SAVEPOINT so a session failure cannot lose the
  // billing settlement.
  void settle(const SettlementInput& input,
              const std::function<void()>& sessionCommit = nullptr);

  // Records that a terminal settlement failed after its reservation was
  // created. Persists the full original settlement input in
  // request_settlement_recovery together with the settlement_failed request
  // state in one transaction, keeps the reservation and the stable settle
  // idempotency keys untouched, and creates no billing or charge rows.
  // recoverPendingRequests replays the stored payload. Throws when the
  // payload cannot be persisted or the request row is missing.
  void markSettlementFailure(const SettlementInput& input);

  // Stored settlement input for a failed settlement, if a recovery row
  // exists. Test and maintenance helper.
  std::optional<SettlementInput> findSettlementRecovery(const std::string& requestId);

  std::optional<LedgerEntry> findLedgerByKey(const std::string& idempotencyKey);
  std::optional<LedgerEntry> findLedgerByRequestAndType(const std::string& requestId,
                                                        const std::string& type);
  std::optional<WalletAccount> getWallet(const std::string& userId);
  std::vector<LedgerEntry> listLedger(const std::string& userId, int limit = 100, int offset = 0);
  std::vector<BillingRecord> listBilling(const std::string& userId, int limit = 100,
                                         int offset = 0);
  std::vector<UsageRecord> listUsage(const std::string& userId, int limit = 100, int offset = 0);
  std::optional<BillingRecord> findBillingByRequest(const std::string& requestId);

  std::vector<PriceVersion> listPriceVersions();
  // Paged list ordered by created_at DESC (with stable id tiebreaker).
  // `totalOut` receives the full row count when non-null.
  std::vector<PriceVersion> listPriceVersionsPaged(int limit, int offset, int* totalOut = nullptr);
  std::optional<PriceVersion> getPriceVersion(const std::string& id);
  // Longest literal match among active prices (effective crons allow none, or
  // at least one matching the admission minute), bound for the whole request.
  std::optional<PriceVersion> findActivePrice(const std::string& model,
                                              const std::string& atIso);
  PriceVersion createPriceVersion(const PriceVersion& p);
  PriceVersion updatePriceVersion(const std::string& id, const PriceVersion& p);
  void deletePriceVersion(const std::string& id);

  // Upsert a catalog model as a price version keyed by its exact model pattern.
  // Creates a new version when no price with the same model_pattern exists;
  // otherwise updates the existing version's rates in place (keeping its
  // id/config_version/effective crons) when any rate changed. Returns the
  // resulting version; `created`/`changed` report which path was taken.
  PriceVersion upsertCatalogPrice(const CatalogModel& model, bool& created, bool& changed);

  // Settles previously failed settlements and releases reservations left by
  // an unclean shutdown. The total rows processed per invocation is bounded
  // (legacy pending rows plus failed settlements share one batch). Each row
  // is isolated in try/catch so one bad row is logged and retried on a later
  // tick without blocking the remaining rows. Returns the number of requests
  // resolved.
  int recoverPendingRequests();

  std::vector<StatsBucket> queryTimeseries(int64_t fromMs, int64_t toMs, int bucketMinutes);
  Json::Value querySummary(int64_t fromMs, int64_t toMs);

 private:
  LedgerEntry insertLedgerInTx(const std::string& userId, const std::string& type,
                               int64_t amountMicros, const std::string& idempotencyKey,
                               const std::string& requestId, const std::string& currency,
                               const std::string& metadataJson);
  // Runs inside the caller's transaction; replays the settlement idempotently.
  void settleInTx(const SettlementInput& input,
                  const std::function<void()>& sessionCommit);
  SqliteDb& db_;
};

} // namespace mr
