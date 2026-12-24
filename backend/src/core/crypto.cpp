#include "matrixrouter/core/crypto.h"

#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

constexpr int kNonceBytes = 12;
constexpr int kTagBytes = 16;
constexpr int kKeyBytes = 32;

std::string makeAad(const std::string& context) {
  return std::string("matrixrouter|v1|") + context;
}

std::string randomBytesRaw(size_t n) {
  std::vector<unsigned char> b(n);
  if (n > 0 && RAND_bytes(b.data(), static_cast<int>(n)) != 1) {
    throw CryptoError("random generation failed");
  }
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

} // namespace

std::vector<unsigned char> MasterKey::parseKeyMaterial(const std::string& text) {
  std::string t = trim(text);
  if (startsWith(t, "hex:")) {
    t = t.substr(4);
  } else if (startsWith(t, "base64:")) {
    t = t.substr(7);
  }
  std::vector<unsigned char> bytes;
  if (t.size() == 64) {
    bool allHex = true;
    for (char c : t) {
      if (!std::isxdigit(static_cast<unsigned char>(c))) {
        allHex = false;
        break;
      }
    }
    if (allHex) bytes = hexDecode(t);
  }
  if (bytes.empty()) {
    try {
      std::string decoded = base64Decode(t);
      bytes.assign(decoded.begin(), decoded.end());
    } catch (const std::exception&) {
      throw CryptoError("master key must be 32 bytes encoded as hex or base64");
    }
  }
  if (bytes.size() != kKeyBytes) {
    throw CryptoError("master key must decode to exactly 32 bytes");
  }
  return bytes;
}

std::string MasterKey::computeKeyId(const std::vector<unsigned char>& key) {
  std::string raw(reinterpret_cast<const char*>(key.data()), key.size());
  return sha256Hex(raw).substr(0, 16);
}

std::string MasterKey::generateBase64Key() {
  std::vector<unsigned char> b(kKeyBytes);
  if (RAND_bytes(b.data(), kKeyBytes) != 1) throw CryptoError("random generation failed");
  return base64Encode(b.data(), b.size());
}

MasterKey MasterKey::fromBytes(const std::vector<unsigned char>& current,
                               const std::vector<std::vector<unsigned char>>& previous) {
  if (current.size() != kKeyBytes) throw CryptoError("master key must be 32 bytes");
  MasterKey mk;
  mk.current_.bytes = current;
  mk.current_.id = computeKeyId(current);
  for (const auto& p : previous) {
    if (p.size() != kKeyBytes) throw CryptoError("previous master key must be 32 bytes");
    Entry e;
    e.bytes = p;
    e.id = computeKeyId(p);
    if (e.id != mk.current_.id) mk.previous_.push_back(std::move(e));
  }
  return mk;
}

MasterKey MasterKey::load(const Config& cfg, const std::function<void(const std::string&)>& log) {
  std::vector<unsigned char> current;
  bool loaded = false;

  const char* envValue = cfg.master_key_env.empty() ? nullptr : std::getenv(cfg.master_key_env.c_str());
  if (envValue && *envValue) {
    current = parseKeyMaterial(envValue);
    loaded = true;
  } else if (!cfg.master_key_file.empty() &&
             std::filesystem::exists(cfg.master_key_file)) {
    std::ifstream in(cfg.master_key_file, std::ios::binary);
    if (!in) throw CryptoError("cannot read master key file: " + cfg.master_key_file);
    std::stringstream ss;
    ss << in.rdbuf();
    current = parseKeyMaterial(ss.str());
    loaded = true;
  }

  if (!loaded) {
    if (cfg.master_key_file.empty()) {
      throw CryptoError("no master key configured (env " + cfg.master_key_env +
                        " is unset and master_key_file is empty)");
    }
    current = parseKeyMaterial(generateBase64Key());
    std::filesystem::path p(cfg.master_key_file);
    if (p.has_parent_path()) {
      std::error_code ec;
      std::filesystem::create_directories(p.parent_path(), ec);
    }
    {
      std::ofstream out(cfg.master_key_file, std::ios::binary | std::ios::trunc);
      if (!out) throw CryptoError("cannot write master key file: " + cfg.master_key_file);
      out << base64Encode(current.data(), current.size()) << "\n";
    }
#if !defined(_WIN32)
    std::error_code ec;
    std::filesystem::permissions(p, std::filesystem::perms::owner_read |
                                        std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace, ec);
#endif
    if (log) log("generated new master key file: " + cfg.master_key_file);
  }

  std::vector<std::vector<unsigned char>> previous;
  for (const auto& prev : cfg.previous_master_keys) {
    previous.push_back(parseKeyMaterial(prev));
  }
  return fromBytes(current, previous);
}

const MasterKey::Entry* MasterKey::find(const std::string& id) const {
  if (current_.id == id) return &current_;
  for (const auto& e : previous_) {
    if (e.id == id) return &e;
  }
  return nullptr;
}

bool MasterKey::canDecrypt(const std::string& envelope) const {
  auto parts = split(envelope, ':');
  if (parts.size() != 3 || parts[0] != "mr1") return false;
  return find(parts[1]) != nullptr;
}

std::string MasterKey::encrypt(const std::string& plaintext, const std::string& context) const {
  std::vector<unsigned char> nonce(kNonceBytes);
  if (RAND_bytes(nonce.data(), kNonceBytes) != 1) throw CryptoError("random generation failed");
  std::vector<unsigned char> cipher(plaintext.size() + kTagBytes);
  std::vector<unsigned char> tag(kTagBytes);
  std::string aad = makeAad(context);

  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  if (!ctx) throw CryptoError("cipher init failed");
  int len = 0;
  int total = 0;
  bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, kNonceBytes, nullptr) == 1 &&
            EVP_EncryptInit_ex(ctx, nullptr, nullptr, current_.bytes.data(), nonce.data()) == 1 &&
            EVP_EncryptUpdate(ctx, nullptr, &len,
                              reinterpret_cast<const unsigned char*>(aad.data()),
                              static_cast<int>(aad.size())) == 1;
  if (ok && !plaintext.empty()) {
    ok = EVP_EncryptUpdate(ctx, cipher.data(), &len,
                           reinterpret_cast<const unsigned char*>(plaintext.data()),
                           static_cast<int>(plaintext.size())) == 1;
    total = len;
  }
  if (ok) {
    ok = EVP_EncryptFinal_ex(ctx, cipher.data() + total, &len) == 1;
    total += len;
  }
  if (ok) {
    ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, kTagBytes, tag.data()) == 1;
  }
  EVP_CIPHER_CTX_free(ctx);
  if (!ok) throw CryptoError("secret encryption failed");

  std::string blob;
  blob.reserve(kNonceBytes + kTagBytes + static_cast<size_t>(total));
  blob.append(reinterpret_cast<const char*>(nonce.data()), nonce.size());
  blob.append(reinterpret_cast<const char*>(tag.data()), tag.size());
  blob.append(reinterpret_cast<const char*>(cipher.data()), static_cast<size_t>(total));
  return "mr1:" + current_.id + ":" + base64Encode(blob);
}

std::string MasterKey::decrypt(const std::string& envelope, const std::string& context) const {
  auto parts = split(envelope, ':');
  if (parts.size() != 3 || parts[0] != "mr1") throw CryptoError("invalid secret envelope");
  const Entry* entry = find(parts[1]);
  if (!entry) throw CryptoError("unknown master key id in secret envelope");
  std::string blob;
  try {
    blob = base64Decode(parts[2]);
  } catch (const std::exception&) {
    throw CryptoError("invalid secret envelope encoding");
  }
  if (blob.size() < kNonceBytes + kTagBytes) throw CryptoError("truncated secret envelope");
  const unsigned char* nonce = reinterpret_cast<const unsigned char*>(blob.data());
  const unsigned char* tag = nonce + kNonceBytes;
  const unsigned char* ct = tag + kTagBytes;
  size_t ctLen = blob.size() - kNonceBytes - kTagBytes;
  std::string aad = makeAad(context);
  std::string plain(ctLen, '\0');

  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  if (!ctx) throw CryptoError("cipher init failed");
  int len = 0;
  int total = 0;
  bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, kNonceBytes, nullptr) == 1 &&
            EVP_DecryptInit_ex(ctx, nullptr, nullptr, entry->bytes.data(), nonce) == 1 &&
            EVP_DecryptUpdate(ctx, nullptr, &len,
                              reinterpret_cast<const unsigned char*>(aad.data()),
                              static_cast<int>(aad.size())) == 1;
  if (ok && ctLen > 0) {
    ok = EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(&plain[0]), &len, ct,
                           static_cast<int>(ctLen)) == 1;
    total = len;
  }
  if (ok) {
    ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kTagBytes, const_cast<unsigned char*>(tag)) == 1;
  }
  if (ok) {
    ok = EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(&plain[0]) + total, &len) == 1;
    total += len;
  }
  EVP_CIPHER_CTX_free(ctx);
  if (!ok) throw CryptoError("secret decryption failed");
  plain.resize(static_cast<size_t>(total));
  return plain;
}

std::string MasterKey::reencrypt(const std::string& envelope, const std::string& context) const {
  return encrypt(decrypt(envelope, context), context);
}

std::string MasterKey::hmacSha256Hex(const std::string& data, const std::string& context) const {
  std::string message = makeAad(context) + "|" + data;
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int len = 0;
  if (!HMAC(EVP_sha256(), current_.bytes.data(), static_cast<int>(current_.bytes.size()),
            reinterpret_cast<const unsigned char*>(message.data()), message.size(), digest,
            &len)) {
    throw CryptoError("hmac generation failed");
  }
  return hexEncode(digest, len);
}

std::string passwordHash(const std::string& password, int iterations) {
  if (iterations < 10000) iterations = 10000;
  std::vector<unsigned char> salt(16);
  if (RAND_bytes(salt.data(), 16) != 1) throw CryptoError("random generation failed");
  std::vector<unsigned char> out(32);
  if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()), salt.data(),
                        static_cast<int>(salt.size()), iterations, EVP_sha256(), 32,
                        out.data()) != 1) {
    throw CryptoError("password hash failed");
  }
  return "pbkdf2-sha256$" + std::to_string(iterations) + "$" +
         base64Encode(salt.data(), salt.size()) + "$" + base64Encode(out.data(), out.size());
}

int passwordHashIterations(const std::string& stored) {
  auto parts = split(stored, '$');
  if (parts.size() != 4 || parts[0] != "pbkdf2-sha256") return 0;
  try {
    return std::stoi(parts[1]);
  } catch (...) {
    return 0;
  }
}

namespace {

void runPbkdf2(const std::string& password, const std::string& salt, int iterations) {
  std::vector<unsigned char> out(32);
  PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                    reinterpret_cast<const unsigned char*>(salt.data()),
                    static_cast<int>(salt.size()), std::max(1, iterations), EVP_sha256(), 32,
                    out.data());
}

} // namespace

bool verifyPassword(const std::string& password, const std::string& stored) {
  auto parts = split(stored, '$');
  if (parts.size() != 4 || parts[0] != "pbkdf2-sha256") return false;
  int iterations = 0;
  try {
    iterations = std::stoi(parts[1]);
  } catch (...) {
    return false;
  }
  if (iterations < 1000 || iterations > 2000000) return false;
  std::string salt, expected;
  try {
    salt = base64Decode(parts[2]);
    expected = base64Decode(parts[3]);
  } catch (...) {
    return false;
  }
  if (expected.empty() || salt.empty()) return false;
  std::vector<unsigned char> out(expected.size());
  if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                        reinterpret_cast<const unsigned char*>(salt.data()),
                        static_cast<int>(salt.size()), iterations, EVP_sha256(),
                        static_cast<int>(out.size()), out.data()) != 1) {
    return false;
  }
  std::string actual(reinterpret_cast<const char*>(out.data()), out.size());
  return constantTimeEquals(actual, expected);
}

bool verifyPasswordPadded(const std::string& password, const std::string& stored,
                          int targetIterations) {
  bool ok = verifyPassword(password, stored);
  int storedIterations = passwordHashIterations(stored);
  // Invalid/malformed hashes spend zero PBKDF2 work in verifyPassword; pad the
  // whole target cost so all failure paths take the same time.
  int extra = storedIterations >= 1000 ? targetIterations - storedIterations : targetIterations;
  if (extra > 0) runPbkdf2(password, "matrixrouter-timing-pad-salt", extra);
  return ok;
}

const std::string& dummyPasswordHash() {
  static const std::string hash = [] {
    std::vector<unsigned char> filler(32);
    RAND_bytes(filler.data(), static_cast<int>(filler.size()));
    return passwordHash("dummy-" + base64Encode(filler.data(), filler.size()));
  }();
  return hash;
}

ApiKeyMaterial generateApiKey() {
  ApiKeyMaterial m;
  m.fullKey = "mr_" + randomHex(6) + "_" + randomHex(20);
  m.prefix = m.fullKey.substr(0, 15);
  m.hash = hashApiKey(m.fullKey);
  return m;
}

std::string hashApiKey(const std::string& fullKey) { return sha256Hex(fullKey); }

} // namespace mr
