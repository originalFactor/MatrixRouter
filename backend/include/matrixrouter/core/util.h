#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <json/json.h>

namespace mr {

struct ApiError : std::runtime_error {
  int status;
  std::string code;
  std::vector<std::string> details;

  ApiError(int s, std::string c, const std::string& message,
           std::vector<std::string> d = {})
      : std::runtime_error(message), status(s), code(std::move(c)), details(std::move(d)) {}
};

struct CryptoError : std::runtime_error {
  explicit CryptoError(const std::string& message) : std::runtime_error(message) {}
};

struct ConfigError : std::runtime_error {
  explicit ConfigError(const std::string& message) : std::runtime_error(message) {}
};

int64_t nowMs();
// Monotonic clock in milliseconds; use with deadline APIs that reject
// wall-clock jumps (transport deadlines).
int64_t steadyNowMs();
std::string isoFromMs(int64_t ms);
std::string nowIso();
std::string isoAfterSeconds(int seconds);
std::string isoAfterHours(int hours);

std::string newId();
std::string randomHex(size_t bytes);
std::string hexEncode(const unsigned char* data, size_t len);
std::string hexEncode(const std::string& data);
std::vector<unsigned char> hexDecode(const std::string& hex);
std::string base64Encode(const unsigned char* data, size_t len);
std::string base64Encode(const std::string& data);
std::string base64Decode(const std::string& encoded);
std::string sha256Hex(const std::string& data);
std::string sha1Base64(const std::string& data);
bool constantTimeEquals(const std::string& a, const std::string& b);

std::string toLower(std::string s);
std::string trim(const std::string& s);
std::vector<std::string> split(const std::string& s, char delim);
std::string join(const std::vector<std::string>& parts, const std::string& sep);
bool startsWith(const std::string& s, const std::string& prefix);
bool endsWith(const std::string& s, const std::string& suffix);
std::string sanitizeForLog(const std::string& s, size_t maxLen = 512);
std::string utf8Truncate(const std::string& s, size_t maxChars);

Json::Value parseJson(const std::string& text);
bool tryParseJson(const std::string& text, Json::Value& out);
std::string dumpJson(const Json::Value& value, bool pretty = false);

std::string jsonString(const Json::Value& obj, const char* key,
                       const std::string& def = std::string());
int64_t jsonInt64(const Json::Value& obj, const char* key, int64_t def = 0);
double jsonDouble(const Json::Value& obj, const char* key, double def = 0.0);
bool jsonBool(const Json::Value& obj, const char* key, bool def = false);
Json::Value jsonObjectOrEmpty(const Json::Value& obj, const char* key);

Json::Value openAiErrorJson(const std::string& message, const std::string& type,
                            const std::string& code);
Json::Value anthropicErrorJson(const std::string& message, const std::string& type);
std::string protocolErrorBody(const std::string& protocol, int status, const std::string& message,
                              const std::string& code, const std::string& type = "");

int64_t parseRetryAfterSeconds(const std::string& value, int64_t maxSeconds);

namespace cron {
// 5-field UTC cron (min hour dom month dow). Supports '*', lists, ranges and
// '/step'; dow accepts 0-7 (0 and 7 are Sunday). dom/dow follow the standard
// OR rule when both fields are restricted.
struct CronSpec {
  std::array<bool, 60> mins{};
  std::array<bool, 24> hours{};
  std::array<bool, 32> dom{};
  std::array<bool, 13> month{};
  std::array<bool, 7> dow{};
  bool domRestricted = false;
  bool dowRestricted = false;
};

bool parseCron(const std::string& expr, CronSpec& spec);
// True when the UTC minute containing `epochMs` matches the spec.
bool cronMatches(const CronSpec& spec, int64_t epochMs);
} // namespace cron

} // namespace mr
