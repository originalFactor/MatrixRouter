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

ApiKeyMaterial generateApiKey();
std::string hashApiKey(const std::string& fullKey);

} // namespace mr
