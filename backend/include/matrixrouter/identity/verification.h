#pragma once

#include <optional>
#include <string>

#include "matrixrouter/persistence/db.h"

namespace mr {

struct EmailVerificationCode {
  std::string id;
  std::string email;
  std::string codeHash;
  std::string expiresAt;
  int attempts = 0;
  std::string ip;
  std::string createdAt;
};

class EmailVerificationStore {
 public:
  explicit EmailVerificationStore(SqliteDb& db) : db_(db) {}

  // Stores a new code and removes any previous code for the same email in one
  // transaction, so only the most recent code can ever verify.
  void replaceCode(const std::string& email, const std::string& codeHash,
                   const std::string& expiresAt, const std::string& ip);
  std::optional<EmailVerificationCode> findLatest(const std::string& email);
  void incrementAttempts(const std::string& id);
  bool deleteCode(const std::string& id);
  void deleteByEmail(const std::string& email);
  int cleanupExpired(const std::string& nowIso);

 private:
  SqliteDb& db_;
};

} // namespace mr
