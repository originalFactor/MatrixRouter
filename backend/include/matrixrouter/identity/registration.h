#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "matrixrouter/audit/store.h"
#include "matrixrouter/core/crypto.h"
#include "matrixrouter/core/settings.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/identity/store.h"
#include "matrixrouter/identity/verification.h"
#include "matrixrouter/persistence/db.h"

namespace mr {

struct SendCodeResult {
  bool ok = true;
  int expiresInSeconds = 0;
  int resendCooldownSeconds = 0;
  std::string message;
};

class RegistrationRateLimiter {
 public:
  struct Decision {
    bool allowed = true;
    int retryAfterSeconds = 0;
  };

  Decision checkAndConsume(const std::string& email, const std::string& ip, int cooldownSeconds,
                           int emailHourlyLimit, int ipHourlyLimit, int64_t nowMs);
  void reset();

 private:
  std::mutex mutex_;
  std::map<std::string, std::deque<int64_t>> emailSends_;
  std::map<std::string, std::deque<int64_t>> ipSends_;
  int64_t lastSweepMs_ = 0;
};

class RegistrationService {
 public:
  using ConfigProvider = std::function<RegistrationConfig()>;
  using MailDispatch = std::function<bool(const std::string& to, const std::string& subject,
                                          const std::string& text, const std::string& html,
                                          std::string* error)>;
  using Clock = std::function<int64_t()>;
  using CodeGenerator = std::function<std::string()>;

  RegistrationService(SqliteDb& db, IdentityStore& identity, EmailVerificationStore& codes,
                      MasterKey& masterKey, AuditStore& audit, ConfigProvider configProvider,
                      MailDispatch mailDispatch, std::string defaultCurrency = "USD",
                      Clock clock = nowMs, CodeGenerator codeGenerator = {});

  SendCodeResult sendVerificationCode(const std::string& rawEmail, const std::string& ip);
  User registerAccount(const std::string& rawEmail, const std::string& username,
                       const std::string& password, const std::string& code,
                       const std::string& ip);
  int cleanupExpiredCodes();
  void resetRateLimitsForTest();

  static std::string generateVerificationCode();
  static bool isValidCodeFormat(const std::string& code);
  static std::string hashCode(const MasterKey& masterKey,
                              const std::string& normalizedEmail, const std::string& code);
  static bool emailDomainAllowed(const std::string& normalizedEmail,
                                 const std::vector<std::string>& allowedDomains);
  static std::string validateEmail(const std::string& rawEmail, const RegistrationConfig& cfg);
  static void validateUsername(const std::string& username);

 private:
  RegistrationRateLimiter limiter_;
  SqliteDb& db_;
  IdentityStore& identity_;
  EmailVerificationStore& codes_;
  MasterKey& masterKey_;
  AuditStore& audit_;
  ConfigProvider configProvider_;
  MailDispatch mailDispatch_;
  std::string defaultCurrency_;
  Clock clock_;
  CodeGenerator codeGenerator_;
};

} // namespace mr
