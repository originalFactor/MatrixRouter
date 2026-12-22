#include "matrixrouter/core/util.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <sstream>

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

namespace mr {

int64_t nowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string isoFromMs(int64_t ms) {
  std::time_t seconds = static_cast<std::time_t>(ms / 1000);
  int millis = static_cast<int>(ms % 1000);
  if (millis < 0) {
    millis += 1000;
    seconds -= 1;
  }
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &seconds);
#else
  gmtime_r(&seconds, &tm);
#endif
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900,
                tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, millis);
  return std::string(buf);
}

std::string nowIso() { return isoFromMs(nowMs()); }

std::string isoAfterSeconds(int seconds) { return isoFromMs(nowMs() + int64_t(seconds) * 1000); }

std::string isoAfterHours(int hours) { return isoAfterSeconds(hours * 3600); }

std::string randomHex(size_t bytes) {
  std::vector<unsigned char> buf(bytes);
  if (bytes > 0 && RAND_bytes(buf.data(), static_cast<int>(bytes)) != 1) {
    throw CryptoError("random generation failed");
  }
  return hexEncode(buf.data(), buf.size());
}

std::string newId() {
  std::vector<unsigned char> b(16);
  if (RAND_bytes(b.data(), 16) != 1) throw CryptoError("random generation failed");
  b[6] = static_cast<unsigned char>((b[6] & 0x0F) | 0x40);
  b[8] = static_cast<unsigned char>((b[8] & 0x3F) | 0x80);
  std::string h = hexEncode(b.data(), b.size());
  return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4) + "-" + h.substr(16, 4) +
         "-" + h.substr(20, 12);
}

std::string hexEncode(const unsigned char* data, size_t len) {
  static const char* digits = "0123456789abcdef";
  std::string out;
  out.resize(len * 2);
  for (size_t i = 0; i < len; ++i) {
    out[2 * i] = digits[(data[i] >> 4) & 0xF];
    out[2 * i + 1] = digits[data[i] & 0xF];
  }
  return out;
}

std::string hexEncode(const std::string& data) {
  return hexEncode(reinterpret_cast<const unsigned char*>(data.data()), data.size());
}

std::vector<unsigned char> hexDecode(const std::string& hex) {
  if (hex.size() % 2 != 0) throw CryptoError("invalid hex length");
  std::vector<unsigned char> out(hex.size() / 2);
  auto val = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < out.size(); ++i) {
    int hi = val(hex[2 * i]);
    int lo = val(hex[2 * i + 1]);
    if (hi < 0 || lo < 0) throw CryptoError("invalid hex character");
    out[i] = static_cast<unsigned char>((hi << 4) | lo);
  }
  return out;
}

std::string base64Encode(const unsigned char* data, size_t len) {
  if (len == 0) return std::string();
  std::string out(4 * ((len + 2) / 3), '\0');
  int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(&out[0]), data,
                          static_cast<int>(len));
  if (n < 0) throw CryptoError("base64 encode failed");
  out.resize(static_cast<size_t>(n));
  return out;
}

std::string base64Encode(const std::string& data) {
  return base64Encode(reinterpret_cast<const unsigned char*>(data.data()), data.size());
}

std::string base64Decode(const std::string& encoded) {
  std::string clean;
  clean.reserve(encoded.size());
  for (char c : encoded) {
    if (c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
    clean.push_back(c);
  }
  if (clean.empty()) return std::string();
  if (clean.size() % 4 != 0) throw CryptoError("invalid base64 length");
  size_t pad = 0;
  if (!clean.empty() && clean.back() == '=') pad++;
  if (clean.size() > 1 && clean[clean.size() - 2] == '=') pad++;
  std::string out(3 * (clean.size() / 4), '\0');
  int n = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(&out[0]),
                          reinterpret_cast<const unsigned char*>(clean.data()),
                          static_cast<int>(clean.size()));
  if (n < 0) throw CryptoError("base64 decode failed");
  out.resize(static_cast<size_t>(n) - pad);
  return out;
}

std::string sha256Hex(const std::string& data) {
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int len = 0;
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  if (!ctx) throw CryptoError("digest init failed");
  bool ok = EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1 &&
            EVP_DigestUpdate(ctx, data.data(), data.size()) == 1 &&
            EVP_DigestFinal_ex(ctx, digest, &len) == 1;
  EVP_MD_CTX_free(ctx);
  if (!ok) throw CryptoError("sha256 failed");
  return hexEncode(digest, len);
}

std::string sha1Base64(const std::string& data) {
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int len = 0;
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  if (!ctx) throw CryptoError("digest init failed");
  bool ok = EVP_DigestInit_ex(ctx, EVP_sha1(), nullptr) == 1 &&
            EVP_DigestUpdate(ctx, data.data(), data.size()) == 1 &&
            EVP_DigestFinal_ex(ctx, digest, &len) == 1;
  EVP_MD_CTX_free(ctx);
  if (!ok) throw CryptoError("sha1 failed");
  return base64Encode(digest, len);
}

bool constantTimeEquals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  volatile unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    diff = static_cast<unsigned char>(diff | (static_cast<unsigned char>(a[i]) ^
                                              static_cast<unsigned char>(b[i])));
  }
  return diff == 0;
}

std::string toLower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

std::string trim(const std::string& s) {
  size_t start = 0;
  while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) start++;
  size_t end = s.size();
  while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) end--;
  return s.substr(start, end - start);
}

std::vector<std::string> split(const std::string& s, char delim) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == delim) {
      out.push_back(cur);
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  out.push_back(cur);
  return out;
}

std::string join(const std::vector<std::string>& parts, const std::string& sep) {
  std::string out;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i) out += sep;
    out += parts[i];
  }
  return out;
}

bool startsWith(const std::string& s, const std::string& prefix) {
  return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(const std::string& s, const std::string& suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string sanitizeForLog(const std::string& s, size_t maxLen) {
  std::string out;
  out.reserve(std::min(s.size(), maxLen));
  for (char c : s) {
    if (out.size() >= maxLen) break;
    unsigned char uc = static_cast<unsigned char>(c);
    if (uc == '\n' || uc == '\r' || uc == '\t') {
      out.push_back(' ');
    } else if (uc < 0x20) {
      out.push_back('?');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string utf8Truncate(const std::string& s, size_t maxChars) {
  size_t count = 0;
  size_t i = 0;
  while (i < s.size() && count < maxChars) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    size_t step = 1;
    if ((c & 0x80) == 0) step = 1;
    else if ((c & 0xE0) == 0xC0) step = 2;
    else if ((c & 0xF0) == 0xE0) step = 3;
    else if ((c & 0xF8) == 0xF0) step = 4;
    if (i + step > s.size()) break;
    i += step;
    count++;
  }
  return s.substr(0, i);
}

Json::Value parseJson(const std::string& text) {
  Json::Value root;
  Json::CharReaderBuilder builder;
  builder["collectComments"] = false;
  std::string errs;
  std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
  if (!reader->parse(text.data(), text.data() + text.size(), &root, &errs)) {
    throw ApiError(400, "invalid_json", "Request body is not valid JSON");
  }
  return root;
}

bool tryParseJson(const std::string& text, Json::Value& out) {
  Json::CharReaderBuilder builder;
  builder["collectComments"] = false;
  std::string errs;
  std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
  return reader->parse(text.data(), text.data() + text.size(), &out, &errs);
}

std::string dumpJson(const Json::Value& value, bool pretty) {
  Json::StreamWriterBuilder builder;
  if (pretty) {
    builder["indentation"] = "  ";
  } else {
    builder["indentation"] = "";
  }
  return Json::writeString(builder, value);
}

std::string jsonString(const Json::Value& obj, const char* key, const std::string& def) {
  if (!obj.isObject()) return def;
  const Json::Value& v = obj[key];
  if (v.isString()) return v.asString();
  return def;
}

int64_t jsonInt64(const Json::Value& obj, const char* key, int64_t def) {
  if (!obj.isObject()) return def;
  const Json::Value& v = obj[key];
  if (v.isInt64()) return v.asInt64();
  if (v.isUInt64()) return static_cast<int64_t>(v.asUInt64());
  if (v.isDouble()) return static_cast<int64_t>(v.asDouble());
  return def;
}

double jsonDouble(const Json::Value& obj, const char* key, double def) {
  if (!obj.isObject()) return def;
  const Json::Value& v = obj[key];
  if (v.isNumeric()) return v.asDouble();
  return def;
}

bool jsonBool(const Json::Value& obj, const char* key, bool def) {
  if (!obj.isObject()) return def;
  const Json::Value& v = obj[key];
  if (v.isBool()) return v.asBool();
  return def;
}

Json::Value jsonObjectOrEmpty(const Json::Value& obj, const char* key) {
  if (!obj.isObject()) return Json::Value(Json::objectValue);
  const Json::Value& v = obj[key];
  if (v.isObject()) return v;
  return Json::Value(Json::objectValue);
}

Json::Value openAiErrorJson(const std::string& message, const std::string& type,
                            const std::string& code) {
  Json::Value root(Json::objectValue);
  Json::Value err(Json::objectValue);
  err["message"] = message;
  err["type"] = type;
  err["param"] = Json::Value(Json::nullValue);
  err["code"] = code;
  root["error"] = err;
  return root;
}

Json::Value anthropicErrorJson(const std::string& message, const std::string& type) {
  Json::Value root(Json::objectValue);
  root["type"] = "error";
  Json::Value err(Json::objectValue);
  err["type"] = type.empty() ? "api_error" : type;
  err["message"] = message;
  root["error"] = err;
  return root;
}

std::string protocolErrorBody(const std::string& protocol, int status, const std::string& message,
                              const std::string& code, const std::string& type) {
  if (protocol == "anthropic_messages") {
    std::string atype = type;
    if (atype.empty()) {
      if (status == 400) atype = "invalid_request_error";
      else if (status == 401) atype = "authentication_error";
      else if (status == 403) atype = "permission_error";
      else if (status == 404) atype = "not_found_error";
      else if (status == 429) atype = "rate_limit_error";
      else if (status == 529 || status == 503) atype = "overloaded_error";
      else atype = "api_error";
    }
    return dumpJson(anthropicErrorJson(message, atype));
  }
  std::string otype = type;
  if (otype.empty()) {
    if (status == 400) otype = "invalid_request_error";
    else if (status == 401) otype = "authentication_error";
    else if (status == 403) otype = "permission_error";
    else if (status == 404) otype = "not_found_error";
    else if (status == 429) otype = "rate_limit_error";
    else if (status >= 500) otype = "api_error";
    else otype = "invalid_request_error";
  }
  return dumpJson(openAiErrorJson(message, otype, code));
}

int64_t parseRetryAfterSeconds(const std::string& value, int64_t maxSeconds) {
  if (value.empty()) return -1;
  try {
    size_t pos = 0;
    long long n = std::stoll(trim(value), &pos);
    if (pos == 0 || n < 0) return -1;
    if (n > maxSeconds) n = maxSeconds;
    return static_cast<int64_t>(n);
  } catch (...) {
    return -1;
  }
}

} // namespace mr
