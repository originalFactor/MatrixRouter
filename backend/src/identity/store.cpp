#include "matrixrouter/identity/store.h"

#include <sqlite3.h>

#include "matrixrouter/accounting/store.h"
#include "matrixrouter/core/util.h"

namespace mr {
namespace {

User userFromRow(const SqlRow& r) {
  User u;
  u.id = rowText(r, "id");
  u.username = rowText(r, "username");
  u.email = rowText(r, "email");
  u.passwordHash = rowText(r, "password_hash");
  u.role = rowText(r, "role");
  u.status = rowText(r, "status");
  u.inviteTokenHash = rowText(r, "invite_token_hash");
  u.inviteExpiresAt = rowText(r, "invite_expires_at");
  u.createdAt = rowText(r, "created_at");
  u.updatedAt = rowText(r, "updated_at");
  return u;
}

AdminSession sessionFromRow(const SqlRow& r) {
  AdminSession s;
  s.id = rowText(r, "id");
  s.userId = rowText(r, "user_id");
  s.tokenHash = rowText(r, "token_hash");
  s.createdAt = rowText(r, "created_at");
  s.expiresAt = rowText(r, "expires_at");
  s.lastUsedAt = rowText(r, "last_used_at");
  s.revokedAt = rowText(r, "revoked_at");
  return s;
}

Credential credentialFromRow(const SqlRow& r) {
  Credential c;
  c.id = rowText(r, "id");
  c.userId = rowText(r, "user_id");
  c.label = rowText(r, "label");
  c.keyHash = rowText(r, "key_hash");
  c.prefix = rowText(r, "prefix");
  c.status = rowText(r, "status");
  c.createdAt = rowText(r, "created_at");
  c.lastUsedAt = rowText(r, "last_used_at");
  c.revokedAt = rowText(r, "revoked_at");
  return c;
}

} // namespace

std::optional<User> IdentityStore::findUserById(const std::string& id) {
  auto row = db_.queryOne("SELECT * FROM users WHERE id = ?", {SqlValue::text(id)});
  if (!row) return std::nullopt;
  return userFromRow(*row);
}

std::optional<User> IdentityStore::findUserByUsername(const std::string& username) {
  auto row = db_.queryOne("SELECT * FROM users WHERE username = ?", {SqlValue::text(username)});
  if (!row) return std::nullopt;
  return userFromRow(*row);
}

std::optional<User> IdentityStore::findUserByEmail(const std::string& email) {
  if (email.empty()) return std::nullopt;
  auto row = db_.queryOne("SELECT * FROM users WHERE email = ?", {SqlValue::text(email)});
  if (!row) return std::nullopt;
  return userFromRow(*row);
}

std::optional<User> IdentityStore::findUserByInviteTokenHash(const std::string& hash) {
  auto row = db_.queryOne("SELECT * FROM users WHERE invite_token_hash = ?",
                          {SqlValue::text(hash)});
  if (!row) return std::nullopt;
  return userFromRow(*row);
}

std::vector<User> IdentityStore::listUsers() {
  auto rows = db_.query("SELECT * FROM users ORDER BY created_at ASC, id ASC");
  std::vector<User> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(userFromRow(r));
  return out;
}

int IdentityStore::countUsers() {
  auto row = db_.queryOne("SELECT COUNT(*) AS c FROM users");
  return row ? static_cast<int>(rowInt(*row, "c")) : 0;
}

User IdentityStore::createUser(const std::string& username, const std::string& role,
                               const std::string& status, const std::string& passwordHash,
                               const std::string& inviteTokenHash,
                               const std::string& inviteExpiresAt,
                               const std::string& currency, const std::string& email) {
  Transaction txn(db_);
  User u;
  u.id = newId();
  u.username = username;
  u.email = email;
  u.role = role;
  u.status = status;
  u.passwordHash = passwordHash;
  u.inviteTokenHash = inviteTokenHash;
  u.inviteExpiresAt = inviteExpiresAt;
  u.createdAt = nowIso();
  u.updatedAt = u.createdAt;
  try {
    db_.execute(
        "INSERT INTO users(id, username, email, password_hash, role, status, invite_token_hash, "
        "invite_expires_at, created_at, updated_at) VALUES(?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text(u.id), SqlValue::text(u.username),
         u.email.empty() ? SqlValue::null() : SqlValue::text(u.email),
         u.passwordHash.empty() ? SqlValue::null() : SqlValue::text(u.passwordHash),
         SqlValue::text(u.role), SqlValue::text(u.status),
         u.inviteTokenHash.empty() ? SqlValue::null() : SqlValue::text(u.inviteTokenHash),
         u.inviteExpiresAt.empty() ? SqlValue::null() : SqlValue::text(u.inviteExpiresAt),
         SqlValue::text(u.createdAt), SqlValue::text(u.updatedAt)});
  } catch (const SqliteError& e) {
    if ((e.code & 0xff) == SQLITE_CONSTRAINT) {
      std::string msg = e.what();
      if (!email.empty() && msg.find("users.email") != std::string::npos) {
        throw ApiError(409, "email_taken", "This email cannot be registered");
      }
      throw ApiError(409, "username_taken", "Username already exists");
    }
    throw;
  }
  AccountingStore accounting(db_);
  accounting.ensureWallet(u.id, currency);
  txn.commit();
  return u;
}

void IdentityStore::updateUser(const std::string& id, const std::optional<std::string>& role,
                               const std::optional<std::string>& status) {
  Transaction txn(db_);
  auto existing = findUserById(id);
  if (!existing) throw ApiError(404, "not_found", "User not found");
  std::string newRole = role.value_or(existing->role);
  std::string newStatus = status.value_or(existing->status);
  if (newRole != "admin" && newRole != "user") throw ApiError(400, "invalid_role", "Invalid role");
  if (newStatus != "active" && newStatus != "disabled" && newStatus != "invited") {
    throw ApiError(400, "invalid_status", "Invalid user status");
  }
  db_.execute("UPDATE users SET role = ?, status = ?, updated_at = ? WHERE id = ?",
              {SqlValue::text(newRole), SqlValue::text(newStatus), SqlValue::text(nowIso()),
               SqlValue::text(id)});
  txn.commit();
}

void IdentityStore::setInvite(const std::string& userId, const std::string& inviteTokenHash,
                              const std::string& inviteExpiresAt, const std::string& status) {
  db_.execute(
      "UPDATE users SET invite_token_hash = ?, invite_expires_at = ?, status = ?, updated_at = ? "
      "WHERE id = ?",
      {SqlValue::text(inviteTokenHash), SqlValue::text(inviteExpiresAt), SqlValue::text(status),
       SqlValue::text(nowIso()), SqlValue::text(userId)});
}

void IdentityStore::acceptInvite(const std::string& userId, const std::string& passwordHash) {
  db_.execute(
      "UPDATE users SET password_hash = ?, status = 'active', invite_token_hash = NULL, "
      "invite_expires_at = NULL, updated_at = ? WHERE id = ?",
      {SqlValue::text(passwordHash), SqlValue::text(nowIso()), SqlValue::text(userId)});
}

void IdentityStore::updatePasswordHash(const std::string& userId, const std::string& passwordHash) {
  db_.execute("UPDATE users SET password_hash = ?, updated_at = ? WHERE id = ?",
              {SqlValue::text(passwordHash), SqlValue::text(nowIso()), SqlValue::text(userId)});
}

AdminSession IdentityStore::createAdminSession(const std::string& userId,
                                               const std::string& tokenHash,
                                               const std::string& expiresAt) {
  AdminSession s;
  s.id = newId();
  s.userId = userId;
  s.tokenHash = tokenHash;
  s.createdAt = nowIso();
  s.expiresAt = expiresAt;
  db_.execute(
      "INSERT INTO admin_sessions(id, user_id, token_hash, created_at, expires_at) "
      "VALUES(?,?,?,?,?)",
      {SqlValue::text(s.id), SqlValue::text(s.userId), SqlValue::text(s.tokenHash),
       SqlValue::text(s.createdAt), SqlValue::text(s.expiresAt)});
  return s;
}

std::optional<AdminSession> IdentityStore::findAdminSessionByTokenHash(
    const std::string& tokenHash) {
  auto row = db_.queryOne("SELECT * FROM admin_sessions WHERE token_hash = ?",
                          {SqlValue::text(tokenHash)});
  if (!row) return std::nullopt;
  return sessionFromRow(*row);
}

void IdentityStore::touchAdminSession(const std::string& sessionId) {
  db_.execute("UPDATE admin_sessions SET last_used_at = ? WHERE id = ?",
              {SqlValue::text(nowIso()), SqlValue::text(sessionId)});
}

void IdentityStore::revokeAdminSessionByTokenHash(const std::string& tokenHash) {
  db_.execute("UPDATE admin_sessions SET revoked_at = ? WHERE token_hash = ? AND revoked_at IS NULL",
              {SqlValue::text(nowIso()), SqlValue::text(tokenHash)});
}

void IdentityStore::revokeAdminSessionsForUser(const std::string& userId) {
  db_.execute("UPDATE admin_sessions SET revoked_at = ? WHERE user_id = ? AND revoked_at IS NULL",
              {SqlValue::text(nowIso()), SqlValue::text(userId)});
}

Credential IdentityStore::createCredential(const std::string& userId, const std::string& label,
                                           const std::string& keyHash,
                                           const std::string& prefix) {
  Credential c;
  c.id = newId();
  c.userId = userId;
  c.label = label;
  c.keyHash = keyHash;
  c.prefix = prefix;
  c.status = "active";
  c.createdAt = nowIso();
  db_.execute(
      "INSERT INTO user_credentials(id, user_id, label, key_hash, prefix, status, created_at) "
      "VALUES(?,?,?,?,?,?,?)",
      {SqlValue::text(c.id), SqlValue::text(c.userId), SqlValue::text(c.label),
       SqlValue::text(c.keyHash), SqlValue::text(c.prefix), SqlValue::text(c.status),
       SqlValue::text(c.createdAt)});
  return c;
}

std::optional<Credential> IdentityStore::findCredentialByHash(const std::string& hash) {
  auto row = db_.queryOne("SELECT * FROM user_credentials WHERE key_hash = ?",
                          {SqlValue::text(hash)});
  if (!row) return std::nullopt;
  return credentialFromRow(*row);
}

std::optional<Credential> IdentityStore::findCredentialById(const std::string& id) {
  auto row = db_.queryOne("SELECT * FROM user_credentials WHERE id = ?", {SqlValue::text(id)});
  if (!row) return std::nullopt;
  return credentialFromRow(*row);
}

std::vector<Credential> IdentityStore::listCredentials(const std::string& userId) {
  auto rows = db_.query(
      "SELECT * FROM user_credentials WHERE user_id = ? ORDER BY created_at DESC, id DESC",
      {SqlValue::text(userId)});
  std::vector<Credential> out;
  out.reserve(rows.size());
  for (const auto& r : rows) out.push_back(credentialFromRow(r));
  return out;
}

void IdentityStore::touchCredential(const std::string& credentialId) {
  db_.execute("UPDATE user_credentials SET last_used_at = ? WHERE id = ?",
              {SqlValue::text(nowIso()), SqlValue::text(credentialId)});
}

bool IdentityStore::revokeCredential(const std::string& userId, const std::string& credentialId) {
  return db_.execute(
             "UPDATE user_credentials SET status = 'revoked', revoked_at = ? "
             "WHERE id = ? AND user_id = ? AND status = 'active'",
             {SqlValue::text(nowIso()), SqlValue::text(credentialId), SqlValue::text(userId)}) >
         0;
}

} // namespace mr
