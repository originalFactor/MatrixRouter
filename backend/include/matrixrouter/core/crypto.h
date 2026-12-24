#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "matrixrouter/core/config.h"

namespace mr {

struct ApiKeyMaterial {
  std::string fullKey;
  std::string prefix;
  std::string hash;
};

class MasterKey {
 public:
  static MasterKey load(const Config& cfg,
                        const std::function<void(const std::string&)>& log = nullptr);
  static MasterKey fromBytes(const std::vector<unsigned char>& current,
                             const std::vector<std::vector<unsigned char>>& previous = {});

  std::string encrypt(const std::string& plaintext,
                      const std::string& context = "provider_key") const;
  std::string decrypt(const std::string& envelope,
                      const std::string& context = "provider_key") const;
  std::string reencrypt(const std::string& envelope,
                        const std::string& context = "provider_key") const;
  // HMAC-SHA256 keyed by the current master key, domain-separated by context.
  // Used e.g. for keyed hashes (email verification codes) that never store
  // the original value or the key-derived digest key.
  std::string hmacSha256Hex(const std::string& data,
                            const std::string& context = "email_verification_code") const;

  const std::string& keyId() const { return current_.id; }
  bool canDecrypt(const std::string& envelope) const;

  static std::string generateBase64Key();
  static std::vector<unsigned char> parseKeyMaterial(const std::string& text);
  static std::string computeKeyId(const std::vector<unsigned char>& key);

 private:
  struct Entry {
    std::vector<unsigned char> bytes;
    std::string id;
  };
  Entry current_;
  std::vector<Entry> previous_;
  const Entry* find(const std::string& id) const;
};

constexpr int kPasswordHashIterations = 600000;
std::string passwordHash(const std::string& password, int iterations = kPasswordHashIterations);
bool verifyPassword(const std::string& password, const std::string& stored);
int passwordHashIterations(const std::string& stored);
// Verifies and then performs extra PBKDF2 work so the call costs at least
// `targetIterations` total iterations regardless of the stored hash cost or
// whether the stored hash is malformed. Used by login to equalize timing for
// unknown users, legacy hashes and corrupt hashes. Returns the verify result.
bool verifyPasswordPadded(const std::string& password, const std::string& stored,
                          int targetIterations = kPasswordHashIterations);
// A precomputed valid hash of an unguessable random password, verified once for
// unknown/unloginable users so the timing matches a real lookup.
const std::string& dummyPasswordHash();

ApiKeyMaterial generateApiKey();
std::string hashApiKey(const std::string& fullKey);

} // namespace mr
