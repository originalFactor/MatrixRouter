#pragma once

#include <optional>
#include <string>
#include <vector>

#include "matrixrouter/persistence/db.h"

namespace mr {

struct User {
  std::string id;
  std::string username;
  std::string email;
  std::string passwordHash;
  std::string role;
  std::string status;
  std::string inviteTokenHash;
  std::string inviteExpiresAt;
  std::string createdAt;
  std::string updatedAt;

  bool canLogin() const { return status == "active" && !passwordHash.empty(); }
};

struct AdminSession {
  std::string id;
  std::string userId;
  std::string tokenHash;
  std::string createdAt;
  std::string expiresAt;
  std::string lastUsedAt;
  std::string revokedAt;
};

struct Credential {
  std::string id;
  std::string userId;
  std::string label;
  std::string keyHash;
  std::string prefix;
  std::string status;
  std::string createdAt;
  std::string lastUsedAt;
  std::string revokedAt;
};

class IdentityStore {
 public:
  explicit IdentityStore(SqliteDb& db) : db_(db) {}

  std::optional<User> findUserById(const std::string& id);
  std::optional<User> findUserByUsername(const std::string& username);
  std::optional<User> findUserByEmail(const std::string& email);
  std::optional<User> findUserByInviteTokenHash(const std::string& hash);
  std::vector<User> listUsers();
  int countUsers();

  User createUser(const std::string& username, const std::string& role, const std::string& status,
                  const std::string& passwordHash, const std::string& inviteTokenHash,
                  const std::string& inviteExpiresAt, const std::string& currency = "USD",
                  const std::string& email = "");
  void updateUser(const std::string& id, const std::optional<std::string>& role,
                  const std::optional<std::string>& status);
  void setInvite(const std::string& userId, const std::string& inviteTokenHash,
                 const std::string& inviteExpiresAt, const std::string& status);
  void acceptInvite(const std::string& userId, const std::string& passwordHash);
  void updatePasswordHash(const std::string& userId, const std::string& passwordHash);

  AdminSession createAdminSession(const std::string& userId, const std::string& tokenHash,
                                  const std::string& expiresAt);
  std::optional<AdminSession> findAdminSessionByTokenHash(const std::string& tokenHash);
  void touchAdminSession(const std::string& sessionId);
  void revokeAdminSessionByTokenHash(const std::string& tokenHash);
  void revokeAdminSessionsForUser(const std::string& userId);

  Credential createCredential(const std::string& userId, const std::string& label,
                              const std::string& keyHash, const std::string& prefix);
  std::optional<Credential> findCredentialByHash(const std::string& hash);
  std::optional<Credential> findCredentialById(const std::string& id);
  std::vector<Credential> listCredentials(const std::string& userId);
  void touchCredential(const std::string& credentialId);
  bool revokeCredential(const std::string& userId, const std::string& credentialId);

 private:
  SqliteDb& db_;
};

} // namespace mr
