#include "matrixrouter/identity/registration.h"

#include <algorithm>
#include <cctype>
#include <cstdio>

#include <openssl/rand.h>

#include "app/log.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/mail/mime.h"

namespace mr {
namespace {

void pruneDeque(std::deque<int64_t>& q, int64_t now) {
  while (!q.empty() && now - q.front() >= 3600000) q.pop_front();
}

} // namespace

RegistrationRateLimiter::Decision RegistrationRateLimiter::checkAndConsume(
    const std::string& email, const std::string& ip, int cooldownSeconds, int emailHourlyLimit,
    int ipHourlyLimit, int64_t now) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (lastSweepMs_ == 0 || now < lastSweepMs_ || now - lastSweepMs_ >= 300000) {
    lastSweepMs_ = now;
    for (auto it = emailSends_.begin(); it != emailSends_.end();) {
      pruneDeque(it->second, now);
      if (it->second.empty()) it = emailSends_.erase(it);
      else ++it;
    }
    for (auto it = ipSends_.begin(); it != ipSends_.end();) {
      pruneDeque(it->second, now);
      if (it->second.empty()) it = ipSends_.erase(it);
      else ++it;
    }
  }
  pruneDeque(emailSends_[email], now);
  pruneDeque(ipSends_[ip], now);
  auto& eq = emailSends_[email];
  auto& iq = ipSends_[ip];
  Decision d;
  if (cooldownSeconds > 0 && !eq.empty()) {
    int64_t elapsed = now - eq.back();
    int64_t cooldownMs = static_cast<int64_t>(cooldownSeconds) * 1000;
    if (elapsed < cooldownMs) {
      d.allowed = false;
      int64_t remain = (cooldownMs - elapsed + 999) / 1000;
      d.retryAfterSeconds = static_cast<int>(std::max<int64_t>(1, remain));
      return d;
    }
  }
  if (emailHourlyLimit > 0 && static_cast<int>(eq.size()) >= emailHourlyLimit) {
    d.allowed = false;
    int64_t remainMs = 3600000 - (now - eq.front());
    d.retryAfterSeconds = static_cast<int>(std::max<int64_t>(1, (remainMs + 999) / 1000));
    return d;
  }
  if (ipHourlyLimit > 0 && static_cast<int>(iq.size()) >= ipHourlyLimit) {
    d.allowed = false;
    int64_t remainMs = 3600000 - (now - iq.front());
    d.retryAfterSeconds = static_cast<int>(std::max<int64_t>(1, (remainMs + 999) / 1000));
    return d;
  }
  eq.push_back(now);
  iq.push_back(now);
  return d;
}

void RegistrationRateLimiter::reset() {
  std::lock_guard<std::mutex> lock(mutex_);
  emailSends_.clear();
  ipSends_.clear();
  lastSweepMs_ = 0;
}

RegistrationService::RegistrationService(SqliteDb& db, IdentityStore& identity,
                                         EmailVerificationStore& codes, MasterKey& masterKey,
                                         AuditStore& audit, ConfigProvider configProvider,
                                         MailDispatch mailDispatch, std::string defaultCurrency,
                                         Clock clock, CodeGenerator codeGenerator)
    : db_(db),
      identity_(identity),
      codes_(codes),
      masterKey_(masterKey),
      audit_(audit),
      configProvider_(std::move(configProvider)),
      mailDispatch_(std::move(mailDispatch)),
      defaultCurrency_(std::move(defaultCurrency)),
      clock_(std::move(clock)),
      codeGenerator_(std::move(codeGenerator)) {
  if (!clock_) clock_ = []() { return nowMs(); };
  if (!codeGenerator_) {
    codeGenerator_ = []() { return RegistrationService::generateVerificationCode(); };
  }
}

std::string RegistrationService::generateVerificationCode() {
  // Rejection sampling keeps the six-digit distribution uniform.
  constexpr uint32_t kRange = 1000000u;
  constexpr uint32_t kLimit = (0xFFFFFFFFu / kRange) * kRange; // 4,294,000,000
  for (;;) {
    unsigned char buf[4];
    if (RAND_bytes(buf, 4) != 1) throw CryptoError("random generation failed");
    uint32_t v = (static_cast<uint32_t>(buf[0]) << 24) |
                 (static_cast<uint32_t>(buf[1]) << 16) |
                 (static_cast<uint32_t>(buf[2]) << 8) | static_cast<uint32_t>(buf[3]);
    if (v >= kLimit) continue;
    char out[8];
    std::snprintf(out, sizeof(out), "%06u", v % kRange);
    return std::string(out);
  }
}

bool RegistrationService::isValidCodeFormat(const std::string& code) {
  if (code.size() != 6) return false;
  for (unsigned char c : code) {
    if (!std::isdigit(c)) return false;
  }
  return true;
}

std::string RegistrationService::hashCode(const MasterKey& masterKey,
                                           const std::string& normalizedEmail,
                                           const std::string& code) {
  return masterKey.hmacSha256Hex(normalizedEmail + "|" + code, "email_verification_code");
}

bool RegistrationService::emailDomainAllowed(const std::string& normalizedEmail,
                                              const std::vector<std::string>& allowedDomains) {
  if (allowedDomains.empty()) return true;
  std::string domain = emailDomain(normalizedEmail);
  for (const auto& allowed : allowedDomains) {
    if (toLower(trim(allowed)) == domain) return true;
  }
  return false;
}

std::string RegistrationService::validateEmail(const std::string& rawEmail,
                                               const RegistrationConfig& cfg) {
  std::string email = normalizeEmail(rawEmail);
  if (!isValidEmailAddress(email)) {
    throw ApiError(400, "invalid_email", "Enter a valid email address");
  }
  if (!emailDomainAllowed(email, cfg.allowedEmailDomains)) {
    throw ApiError(400, "email_domain_not_allowed", "This email domain is not allowed");
  }
  return email;
}

void RegistrationService::validateUsername(const std::string& rawUsername) {
  std::string username = trim(rawUsername);
  if (username.size() < 3 || username.size() > 64) {
    throw ApiError(400, "invalid_argument", "username must be 3..64 characters");
  }
  for (unsigned char c : username) {
    if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.')) {
      throw ApiError(400, "invalid_argument", "username contains invalid characters");
    }
  }
}

SendCodeResult RegistrationService::sendVerificationCode(const std::string& rawEmail,
                                                         const std::string& ip) {
  RegistrationConfig cfg = configProvider_();
  if (!cfg.enabled) {
    throw ApiError(403, "registration_disabled", "Registration is disabled");
  }
  std::string email = validateEmail(rawEmail, cfg);
  std::string ipKey = ip.empty() ? "unknown" : ip;
  int64_t now = clock_();
  auto decision = limiter_.checkAndConsume(email, ipKey, cfg.resendCooldownSeconds,
                                           cfg.emailHourlyLimit, cfg.ipHourlyLimit, now);
  if (!decision.allowed) {
    Json::Value detail(Json::objectValue);
    detail["retry_after_seconds"] = decision.retryAfterSeconds;
    audit_.record("anonymous", ipKey, "register_code_rate_limited", "email", email,
                  dumpJson(detail));
    throw ApiError(429, "rate_limit_exceeded",
                   "Too many verification code requests; try again later");
  }

  SendCodeResult out;
  out.ok = true;
  out.expiresInSeconds = cfg.codeTtlSeconds;
  out.resendCooldownSeconds = cfg.resendCooldownSeconds;
  out.message = "If this address can be registered, a verification code has been sent.";

  if (identity_.findUserByEmail(email)) {
    // Anti-enumeration: send a notice instead of a code, but return the exact
    // same response as for an unregistered address.
    std::string text;
    std::string html;
    renderExistingAccountNotice(cfg.productName, text, html);
    std::string err;
    if (!mailDispatch_(email, cfg.productName + " account notice", text, html, &err)) {
      logWarn("existing-account notice mail failed: " + sanitizeForLog(err, 160));
    }
    audit_.record("anonymous", ipKey, "register_code_existing_email", "email", email, "{}");
    return out;
  }

  std::string code = codeGenerator_();
  if (!isValidCodeFormat(code)) {
    throw ApiError(500, "internal_error", "Failed to generate verification code");
  }
  std::string expiresAt = isoFromMs(now + static_cast<int64_t>(cfg.codeTtlSeconds) * 1000);
  codes_.replaceCode(email, hashCode(masterKey_, email, code), expiresAt, ipKey);
  std::string text;
  std::string html;
  renderVerificationEmail(cfg.productName, code, cfg.codeTtlSeconds, text, html);
  std::string err;
  if (!mailDispatch_(email, cfg.productName + " verification code", text, html, &err)) {
    codes_.deleteByEmail(email);
    audit_.record("anonymous", ipKey, "register_code_send_failed", "email", email,
                  "{\"reason\":\"mail_unavailable\"}");
    throw ApiError(503, "mail_unavailable", "Email delivery is temporarily unavailable");
  }
  Json::Value detail(Json::objectValue);
  detail["ttl_seconds"] = cfg.codeTtlSeconds;
  detail["resend_cooldown_seconds"] = cfg.resendCooldownSeconds;
  audit_.record("anonymous", ipKey, "register_code_sent", "email", email, dumpJson(detail));
  return out;
}

User RegistrationService::registerAccount(const std::string& rawEmail,
                                          const std::string& username,
                                          const std::string& password, const std::string& code,
                                          const std::string& ip) {
  RegistrationConfig cfg = configProvider_();
  if (!cfg.enabled) {
    throw ApiError(403, "registration_disabled", "Registration is disabled");
  }
  std::string email = validateEmail(rawEmail, cfg);
  validateUsername(username);
  if (password.size() < 8) {
    throw ApiError(400, "weak_password", "Password must be at least 8 characters");
  }
  if (password.size() > 4096) {
    throw ApiError(400, "invalid_argument", "Password is too long");
  }
  std::string ipKey = ip.empty() ? "unknown" : ip;
  auto failCode = [&](const char* reason, int attempts) -> User {
    Json::Value detail(Json::objectValue);
    detail["reason"] = reason;
    detail["attempts"] = attempts;
    audit_.record("anonymous", ipKey, "register_code_failed", "email", email, dumpJson(detail));
    throw ApiError(400, "invalid_verification_code",
                   "Verification code is invalid or expired");
  };
  if (!isValidCodeFormat(code)) return failCode("format", 0);

  int64_t now = clock_();
  auto rec = codes_.findLatest(email);
  if (!rec) return failCode("missing", 0);
  if (rec->expiresAt <= isoFromMs(now)) {
    codes_.deleteCode(rec->id);
    return failCode("expired", rec->attempts);
  }
  if (rec->attempts >= cfg.maxCodeAttempts) {
    codes_.deleteCode(rec->id);
    return failCode("too_many_attempts", rec->attempts);
  }
  std::string expected = hashCode(masterKey_, email, code);
  if (!constantTimeEquals(rec->codeHash, expected)) {
    int attempts = rec->attempts + 1;
    if (attempts >= cfg.maxCodeAttempts) {
      codes_.deleteCode(rec->id);
    } else {
      codes_.incrementAttempts(rec->id);
    }
    return failCode(attempts >= cfg.maxCodeAttempts ? "max_attempts" : "mismatch", attempts);
  }
  // One-time use: consume before account creation so a replay cannot succeed.
  codes_.deleteCode(rec->id);

  if (identity_.findUserByEmail(email)) {
    audit_.record("anonymous", ipKey, "register_failed", "email", email,
                  "{\"reason\":\"email_unavailable\"}");
    throw ApiError(409, "email_taken", "This email cannot be registered");
  }
  std::string trimmedUsername = trim(username);
  try {
    User user = identity_.createUser(trimmedUsername, "user", "active", passwordHash(password),
                                     "", "", defaultCurrency_, email);
    audit_.record("user", user.id, "user_registered", "user", user.id,
                  "{\"method\":\"email\"}");
    return user;
  } catch (const ApiError& e) {
    Json::Value detail(Json::objectValue);
    detail["reason"] = e.code;
    audit_.record("anonymous", ipKey, "register_failed", "email", email, dumpJson(detail));
    throw;
  }
}

int RegistrationService::cleanupExpiredCodes() {
  return codes_.cleanupExpired(isoFromMs(clock_()));
}

void RegistrationService::resetRateLimitsForTest() { limiter_.reset(); }

} // namespace mr
