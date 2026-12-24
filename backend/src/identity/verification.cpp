#include "matrixrouter/identity/verification.h"

#include "matrixrouter/core/util.h"

namespace mr {

void EmailVerificationStore::replaceCode(const std::string& email,
                                         const std::string& codeHash,
                                         const std::string& expiresAt, const std::string& ip) {
  Transaction txn(db_);
  db_.execute("DELETE FROM email_verification_codes WHERE email = ?",
              {SqlValue::text(email)});
  db_.execute(
      "INSERT INTO email_verification_codes(id, email, code_hash, expires_at, attempts, ip, "
      "created_at) VALUES(?,?,?,?,0,?,?)",
      {SqlValue::text(newId()), SqlValue::text(email), SqlValue::text(codeHash),
       SqlValue::text(expiresAt), SqlValue::text(ip), SqlValue::text(nowIso())});
  txn.commit();
}

std::optional<EmailVerificationCode> EmailVerificationStore::findLatest(
    const std::string& email) {
  auto row = db_.queryOne(
      "SELECT * FROM email_verification_codes WHERE email = ? "
      "ORDER BY created_at DESC, id DESC LIMIT 1",
      {SqlValue::text(email)});
  if (!row) return std::nullopt;
  EmailVerificationCode c;
  c.id = rowText(*row, "id");
  c.email = rowText(*row, "email");
  c.codeHash = rowText(*row, "code_hash");
  c.expiresAt = rowText(*row, "expires_at");
  c.attempts = static_cast<int>(rowInt(*row, "attempts", 0));
  c.ip = rowText(*row, "ip");
  c.createdAt = rowText(*row, "created_at");
  return c;
}

void EmailVerificationStore::incrementAttempts(const std::string& id) {
  db_.execute("UPDATE email_verification_codes SET attempts = attempts + 1 WHERE id = ?",
              {SqlValue::text(id)});
}

bool EmailVerificationStore::deleteCode(const std::string& id) {
  return db_.execute("DELETE FROM email_verification_codes WHERE id = ?",
                     {SqlValue::text(id)}) > 0;
}

void EmailVerificationStore::deleteByEmail(const std::string& email) {
  db_.execute("DELETE FROM email_verification_codes WHERE email = ?", {SqlValue::text(email)});
}

int EmailVerificationStore::cleanupExpired(const std::string& nowIso) {
  return static_cast<int>(db_.execute(
      "DELETE FROM email_verification_codes WHERE expires_at <= ?", {SqlValue::text(nowIso)}));
}

} // namespace mr
