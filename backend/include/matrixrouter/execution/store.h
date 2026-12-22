#pragma once

#include <optional>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/persistence/db.h"

namespace mr {

struct RequestRecord {
  std::string id;
  std::string userId;
  std::string credentialId;
  std::string sessionId;
  std::string model;
  std::string protocol;
  std::string upstreamProtocol;
  std::string status;
  std::string finishReason;
  bool isStream = false;
  std::string traceId;
  int clientStatusCode = 0;
  std::string errorCategory;
  std::string errorMessage;
  bool committed = false;
  std::string routePolicyId;
  std::string priceVersionId;
  std::string providerAccountId;
  std::string providerKeyId;
  std::string providerTemplateId;
  std::string createdAt;
  std::string startedAt;
  std::string finishedAt;
};

struct RequestAttempt {
  std::string id;
  std::string requestId;
  int attemptNo = 0;
  std::string providerTemplateId;
  std::string providerAccountId;
  std::string providerKeyId;
  std::string upstreamProtocol;
  std::string model;
  std::string status;
  int httpStatus = 0;
  std::string errorCategory;
  std::string errorMessage;
  bool committed = false;
  std::string startedAt;
  std::string finishedAt;
};

Json::Value requestRecordToJson(const RequestRecord& r);
Json::Value requestAttemptToJson(const RequestAttempt& a);

class RequestStore {
 public:
  explicit RequestStore(SqliteDb& db) : db_(db) {}

  void createRequestInTx(const RequestRecord& r);
  std::string createAttempt(const RequestAttempt& a);
  void finishAttempt(const std::string& id, const std::string& status, int httpStatus,
                     const std::string& errorCategory, const std::string& errorMessage,
                     bool committed);
  void updateRoute(const std::string& requestId, const std::string& policyId,
                   const std::string& upstreamProtocol, const std::string& templateId,
                   const std::string& accountId, const std::string& keyId);
  void markCommitted(const std::string& requestId);
  std::optional<RequestRecord> getRequest(const std::string& id);
  std::vector<RequestRecord> listRequests(int limit, int offset,
                                          const std::string& userId = "",
                                          const std::string& status = "");
  std::vector<RequestAttempt> attemptsFor(const std::string& requestId);

 private:
  SqliteDb& db_;
};

} // namespace mr
