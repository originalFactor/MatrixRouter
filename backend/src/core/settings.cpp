#include "matrixrouter/core/settings.h"

#include <algorithm>
#include <cctype>
#include <set>

#include "matrixrouter/core/config.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/mail/mime.h"
#include "matrixrouter/provider/config.h"

namespace mr {
namespace {

std::string jsonStringField(const Json::Value& obj, const char* key, const std::string& def) {
  if (!obj.isObject() || !obj.isMember(key) || obj[key].isNull()) return def;
  if (!obj[key].isString()) {
    throw ApiError(400, "invalid_argument", std::string(key) + " must be a string");
  }
  return obj[key].asString();
}

int jsonIntField(const Json::Value& obj, const char* key, int def) {
  if (!obj.isObject() || !obj.isMember(key) || obj[key].isNull()) return def;
  const Json::Value& v = obj[key];
  if (v.isIntegral()) return v.asInt();
  if (v.isDouble() && v.asDouble() == static_cast<double>(static_cast<int>(v.asDouble()))) {
    return static_cast<int>(v.asDouble());
  }
  throw ApiError(400, "invalid_argument", std::string(key) + " must be an integer");
}

bool jsonBoolField(const Json::Value& obj, const char* key, bool def) {
  if (!obj.isObject() || !obj.isMember(key) || obj[key].isNull()) return def;
  if (!obj[key].isBool()) {
    throw ApiError(400, "invalid_argument", std::string(key) + " must be boolean");
  }
  return obj[key].asBool();
}

bool hasField(const Json::Value& obj, const char* key) {
  return obj.isObject() && obj.isMember(key) && !obj[key].isNull();
}

std::string validateHostValue(const std::string& raw) {
  std::string host = trim(raw);
  if (host.size() > 253) throw ApiError(400, "invalid_argument", "host is too long");
  for (unsigned char c : host) {
    if (c <= 0x20 || c == 0x7f) {
      throw ApiError(400, "invalid_argument", "host contains invalid characters");
    }
  }
  return host;
}

} // namespace

Json::Value SettingsStore::getJson(const std::string& key) {
  auto row = db_.queryOne("SELECT value_json FROM system_settings WHERE key = ?",
                          {SqlValue::text(key)});
  if (!row) return Json::Value(Json::objectValue);
  Json::Value parsed;
  if (!tryParseJson(rowText(*row, "value_json", "{}"), parsed) || !parsed.isObject()) {
    return Json::Value(Json::objectValue);
  }
  return parsed;
}

void SettingsStore::setJson(const std::string& key, const Json::Value& value) {
  db_.execute(
      "INSERT INTO system_settings(key, value_json, updated_at) VALUES(?,?,?) "
      "ON CONFLICT(key) DO UPDATE SET value_json = excluded.value_json, "
      "updated_at = excluded.updated_at",
      {SqlValue::text(key), SqlValue::text(dumpJson(value)), SqlValue::text(nowIso())});
}

SmtpConfig SettingsStore::getSmtpConfig(const MasterKey& masterKey) {
  Json::Value j = getJson("smtp_config");
  SmtpConfig cfg;
  cfg.enabled = jsonBool(j, "enabled", false);
  cfg.host = jsonString(j, "host");
  cfg.port = static_cast<int>(jsonInt64(j, "port", 587));
  cfg.security = toLower(jsonString(j, "security", "starttls"));
  cfg.username = jsonString(j, "username");
  cfg.passwordConfigured = false;
  std::string cipher = jsonString(j, "password_ciphertext");
  if (!cipher.empty()) {
    cfg.password = masterKey.decrypt(cipher, "smtp_password");
    cfg.passwordConfigured = true;
  }
  cfg.fromAddress = jsonString(j, "from_address");
  cfg.fromDisplayName = jsonString(j, "from_display_name", "MatrixRouter");
  cfg.replyTo = jsonString(j, "reply_to");
  cfg.connectTimeoutMs = static_cast<int>(jsonInt64(j, "connect_timeout_ms", 10000));
  cfg.sendTimeoutMs = static_cast<int>(jsonInt64(j, "send_timeout_ms", 30000));
  cfg.caCertificatePem = jsonString(j, "ca_certificate_pem");
  cfg.insecureSkipTlsVerify = jsonBool(j, "insecure_tls_skip_verify", false);
  return cfg;
}

void SettingsStore::validateSmtpConfig(const SmtpConfig& cfg) {
  if (cfg.host != trim(cfg.host)) throw ApiError(400, "invalid_argument", "host must be trimmed");
  if (hasHeaderInjectionChars(cfg.host)) {
    throw ApiError(400, "invalid_argument", "host contains invalid characters");
  }
  if (cfg.port < 1 || cfg.port > 65535) {
    throw ApiError(400, "invalid_argument", "port must be in 1..65535");
  }
  if (cfg.security != "none" && cfg.security != "starttls" && cfg.security != "ssl") {
    throw ApiError(400, "invalid_argument", "security must be none, starttls or ssl");
  }
  if (cfg.connectTimeoutMs < 500 || cfg.connectTimeoutMs > 120000) {
    throw ApiError(400, "invalid_argument", "connect_timeout_ms must be in 500..120000");
  }
  if (cfg.sendTimeoutMs < 1000 || cfg.sendTimeoutMs > 300000) {
    throw ApiError(400, "invalid_argument", "send_timeout_ms must be in 1000..300000");
  }
  if (hasHeaderInjectionChars(cfg.username)) {
    throw ApiError(400, "invalid_argument", "username contains invalid characters");
  }
  if (hasHeaderInjectionChars(cfg.fromDisplayName) || cfg.fromDisplayName.size() > 128) {
    throw ApiError(400, "invalid_argument",
                   "from_display_name must not contain control characters or exceed 128 chars");
  }
  if (!cfg.fromAddress.empty() && !isValidEmailAddress(cfg.fromAddress)) {
    throw ApiError(400, "invalid_argument", "from_address must be a valid email address");
  }
  if (!cfg.replyTo.empty() && !isValidEmailAddress(cfg.replyTo)) {
    throw ApiError(400, "invalid_argument", "reply_to must be a valid email address");
  }
  if (cfg.caCertificatePem.size() > 256 * 1024) {
    throw ApiError(400, "invalid_argument", "ca_certificate_pem is too large");
  }
  if (!cfg.caCertificatePem.empty()) {
    if (cfg.caCertificatePem.find('\0') != std::string::npos ||
        cfg.caCertificatePem.find("PRIVATE KEY") != std::string::npos) {
      throw ApiError(400, "invalid_argument",
                     "ca_certificate_pem must contain certificates only");
    }
    if (cfg.caCertificatePem.find("-----BEGIN CERTIFICATE-----") == std::string::npos ||
        cfg.caCertificatePem.find("-----END CERTIFICATE-----") == std::string::npos) {
      throw ApiError(400, "invalid_argument",
                     "ca_certificate_pem must be a PEM encoded X.509 certificate");
    }
  }
  if (cfg.enabled) {
    if (cfg.host.empty()) {
      throw ApiError(400, "invalid_argument", "host is required when SMTP is enabled");
    }
    if (cfg.fromAddress.empty()) {
      throw ApiError(400, "invalid_argument", "from_address is required when SMTP is enabled");
    }
    if (!cfg.password.empty() && cfg.username.empty()) {
      throw ApiError(400, "invalid_argument", "username is required when password is set");
    }
  }
}

SmtpConfig SettingsStore::saveSmtpConfig(const Json::Value& input, const MasterKey& masterKey) {
  if (!input.isObject()) {
    throw ApiError(400, "invalid_argument", "Request body must be a JSON object");
  }
  Json::Value existing = getJson("smtp_config");
  SmtpConfig cfg;
  cfg.enabled = jsonBoolField(input, "enabled", jsonBool(existing, "enabled", false));
  cfg.host = validateHostValue(jsonStringField(input, "host", jsonString(existing, "host")));
  cfg.port = jsonIntField(input, "port", static_cast<int>(jsonInt64(existing, "port", 587)));
  cfg.security = toLower(jsonStringField(input, "security",
                                        jsonString(existing, "security", "starttls")));
  cfg.username = jsonStringField(input, "username", jsonString(existing, "username"));
  cfg.fromAddress =
      trim(jsonStringField(input, "from_address", jsonString(existing, "from_address")));
  cfg.fromDisplayName = jsonStringField(
      input, "from_display_name", jsonString(existing, "from_display_name", "MatrixRouter"));
  cfg.replyTo = trim(jsonStringField(input, "reply_to", jsonString(existing, "reply_to")));
  cfg.connectTimeoutMs = jsonIntField(
      input, "connect_timeout_ms",
      static_cast<int>(jsonInt64(existing, "connect_timeout_ms", 10000)));
  cfg.sendTimeoutMs = jsonIntField(input, "send_timeout_ms",
                                   static_cast<int>(jsonInt64(existing, "send_timeout_ms", 30000)));
  cfg.caCertificatePem = trim(jsonStringField(
      input, "ca_certificate_pem", jsonString(existing, "ca_certificate_pem")));
  cfg.insecureSkipTlsVerify = jsonBoolField(
      input, "insecure_tls_skip_verify", jsonBool(existing, "insecure_tls_skip_verify", false));

  std::string passwordCiphertext = jsonString(existing, "password_ciphertext");
  bool clearPassword = jsonBoolField(input, "clear_password", false);
  if (clearPassword) {
    passwordCiphertext.clear();
  }
  if (hasField(input, "password")) {
    if (!input["password"].isString()) {
      throw ApiError(400, "invalid_argument", "password must be a string");
    }
    std::string newPassword = input["password"].asString();
    if (!newPassword.empty()) {
      if (newPassword.size() > 4096) {
        throw ApiError(400, "invalid_argument", "password is too long");
      }
      passwordCiphertext = masterKey.encrypt(newPassword, "smtp_password");
    }
  }
  cfg.passwordConfigured = !passwordCiphertext.empty();

  validateSmtpConfig(cfg);
  if (cfg.passwordConfigured && cfg.username.empty()) {
    throw ApiError(400, "invalid_argument", "username is required when password is set");
  }

  Json::Value stored(Json::objectValue);
  stored["enabled"] = cfg.enabled;
  stored["host"] = cfg.host;
  stored["port"] = cfg.port;
  stored["security"] = cfg.security;
  stored["username"] = cfg.username;
  stored["password_ciphertext"] = passwordCiphertext;
  stored["from_address"] = cfg.fromAddress;
  stored["from_display_name"] = cfg.fromDisplayName;
  stored["reply_to"] = cfg.replyTo;
  stored["connect_timeout_ms"] = cfg.connectTimeoutMs;
  stored["send_timeout_ms"] = cfg.sendTimeoutMs;
  stored["ca_certificate_pem"] = cfg.caCertificatePem;
  stored["insecure_tls_skip_verify"] = cfg.insecureSkipTlsVerify;
  setJson("smtp_config", stored);

  // Return a decrypted copy for callers that immediately use it; public JSON
  // serialization never includes the password or its ciphertext.
  if (!passwordCiphertext.empty()) {
    cfg.password = masterKey.decrypt(passwordCiphertext, "smtp_password");
  }
  return cfg;
}

Json::Value SettingsStore::smtpConfigToPublicJson(const SmtpConfig& cfg) {
  Json::Value j(Json::objectValue);
  j["enabled"] = cfg.enabled;
  j["host"] = cfg.host;
  j["port"] = cfg.port;
  j["security"] = cfg.security;
  j["username"] = cfg.username;
  j["password_configured"] = cfg.passwordConfigured || !cfg.password.empty();
  j["from_address"] = cfg.fromAddress;
  j["from_display_name"] = cfg.fromDisplayName;
  j["reply_to"] = cfg.replyTo;
  j["connect_timeout_ms"] = cfg.connectTimeoutMs;
  j["send_timeout_ms"] = cfg.sendTimeoutMs;
  j["ca_certificate_pem"] = cfg.caCertificatePem;
  j["insecure_tls_skip_verify"] = cfg.insecureSkipTlsVerify;
  return j;
}

RegistrationConfig SettingsStore::getRegistrationConfig() {
  Json::Value j = getJson("registration_config");
  RegistrationConfig cfg;
  cfg.enabled = jsonBool(j, "enabled", false);
  if (j.isMember("allowed_email_domains") && j["allowed_email_domains"].isArray()) {
    for (const auto& item : j["allowed_email_domains"]) {
      if (item.isString() && !trim(item.asString()).empty()) {
        cfg.allowedEmailDomains.push_back(toLower(trim(item.asString())));
      }
    }
  }
  cfg.codeTtlSeconds = static_cast<int>(jsonInt64(j, "code_ttl_seconds", 600));
  cfg.resendCooldownSeconds = static_cast<int>(jsonInt64(j, "resend_cooldown_seconds", 60));
  cfg.emailHourlyLimit = static_cast<int>(jsonInt64(j, "email_hourly_limit", 5));
  cfg.ipHourlyLimit = static_cast<int>(jsonInt64(j, "ip_hourly_limit", 20));
  cfg.maxCodeAttempts = static_cast<int>(jsonInt64(j, "max_code_attempts", 5));
  cfg.productName = jsonString(j, "product_name", "MatrixRouter");
  return cfg;
}

std::string SettingsStore::normalizeDomainWhitelistEntry(const std::string& raw) {
  std::string d = toLower(trim(raw));
  if (!d.empty() && d.front() == '@') d.erase(0, 1);
  if (!isValidDomainName(d)) {
    throw ApiError(400, "invalid_argument", "invalid domain in allowed_email_domains: " + raw);
  }
  return d;
}

void SettingsStore::validateRegistrationConfig(const RegistrationConfig& cfg) {
  if (cfg.codeTtlSeconds < 1 || cfg.codeTtlSeconds > 86400) {
    throw ApiError(400, "invalid_argument", "code_ttl_seconds must be in 1..86400");
  }
  if (cfg.resendCooldownSeconds < 0 || cfg.resendCooldownSeconds > 86400) {
    throw ApiError(400, "invalid_argument", "resend_cooldown_seconds must be in 0..86400");
  }
  if (cfg.emailHourlyLimit < 1 || cfg.emailHourlyLimit > 1000) {
    throw ApiError(400, "invalid_argument", "email_hourly_limit must be in 1..1000");
  }
  if (cfg.ipHourlyLimit < 1 || cfg.ipHourlyLimit > 10000) {
    throw ApiError(400, "invalid_argument", "ip_hourly_limit must be in 1..10000");
  }
  if (cfg.maxCodeAttempts < 1 || cfg.maxCodeAttempts > 20) {
    throw ApiError(400, "invalid_argument", "max_code_attempts must be in 1..20");
  }
  if (trim(cfg.productName).empty() || cfg.productName.size() > 64 ||
      hasHeaderInjectionChars(cfg.productName)) {
    throw ApiError(400, "invalid_argument", "product_name must be 1..64 printable characters");
  }
  for (const auto& d : cfg.allowedEmailDomains) {
    std::string normalized = normalizeDomainWhitelistEntry(d);
    if (normalized != d) {
      throw ApiError(400, "invalid_argument", "allowed_email_domains must be normalized");
    }
  }
}

RegistrationConfig SettingsStore::saveRegistrationConfig(const Json::Value& input) {
  if (!input.isObject()) {
    throw ApiError(400, "invalid_argument", "Request body must be a JSON object");
  }
  RegistrationConfig existing = getRegistrationConfig();
  RegistrationConfig cfg;
  cfg.enabled = jsonBoolField(input, "enabled", existing.enabled);
  if (hasField(input, "allowed_email_domains")) {
    cfg.allowedEmailDomains.clear();
    const Json::Value& v = input["allowed_email_domains"];
    std::set<std::string> seen;
    auto addDomain = [&](const std::string& raw) {
      std::string trimmed = trim(raw);
      if (trimmed.empty()) return;
      std::string d = normalizeDomainWhitelistEntry(trimmed);
      if (seen.insert(d).second) cfg.allowedEmailDomains.push_back(d);
    };
    if (v.isArray()) {
      for (const auto& item : v) {
        if (!item.isString()) {
          throw ApiError(400, "invalid_argument",
                         "allowed_email_domains must be an array of strings");
        }
        addDomain(item.asString());
      }
    } else if (v.isString()) {
      std::string raw = v.asString();
      size_t pos = 0;
      while (pos <= raw.size()) {
        size_t next = raw.find_first_of(",;\n", pos);
        if (next == std::string::npos) next = raw.size();
        addDomain(raw.substr(pos, next - pos));
        pos = next + 1;
      }
    } else {
      throw ApiError(400, "invalid_argument",
                     "allowed_email_domains must be an array of strings");
    }
  } else {
    cfg.allowedEmailDomains = existing.allowedEmailDomains;
  }
  cfg.codeTtlSeconds = jsonIntField(input, "code_ttl_seconds", existing.codeTtlSeconds);
  cfg.resendCooldownSeconds =
      jsonIntField(input, "resend_cooldown_seconds", existing.resendCooldownSeconds);
  cfg.emailHourlyLimit = jsonIntField(input, "email_hourly_limit", existing.emailHourlyLimit);
  cfg.ipHourlyLimit = jsonIntField(input, "ip_hourly_limit", existing.ipHourlyLimit);
  cfg.maxCodeAttempts = jsonIntField(input, "max_code_attempts", existing.maxCodeAttempts);
  cfg.productName = trim(jsonStringField(input, "product_name", existing.productName));
  validateRegistrationConfig(cfg);

  Json::Value stored = registrationConfigToJson(cfg);
  setJson("registration_config", stored);
  return cfg;
}

Json::Value SettingsStore::registrationConfigToJson(const RegistrationConfig& cfg) {
  Json::Value j(Json::objectValue);
  j["enabled"] = cfg.enabled;
  Json::Value domains(Json::arrayValue);
  for (const auto& d : cfg.allowedEmailDomains) domains.append(d);
  j["allowed_email_domains"] = domains;
  j["code_ttl_seconds"] = cfg.codeTtlSeconds;
  j["resend_cooldown_seconds"] = cfg.resendCooldownSeconds;
  j["email_hourly_limit"] = cfg.emailHourlyLimit;
  j["ip_hourly_limit"] = cfg.ipHourlyLimit;
  j["max_code_attempts"] = cfg.maxCodeAttempts;
  j["product_name"] = cfg.productName;
  return j;
}

Json::Value SettingsStore::compactionConfigToJson(const CompactionConfig& cfg) {
  Json::Value j(Json::objectValue);
  j["max_items"] = cfg.max_items;
  j["keep_recent_items"] = cfg.keep_recent_items;
  j["native_trigger_enabled"] = cfg.native_trigger_enabled;
  j["compact_endpoint_enabled"] = cfg.compact_endpoint_enabled;
  j["compact_endpoint_path"] = cfg.compact_endpoint_path;
  j["compact_endpoint_provider"] = cfg.compact_endpoint_provider;
  j["summary_enabled"] = cfg.summary_enabled;
  j["summary_model"] = cfg.summary_model;
  j["summary_provider"] = cfg.summary_provider;
  j["summary_prompt"] = cfg.summary_prompt;
  j["summary_max_chars"] = cfg.summary_max_chars;
  j["pack_enabled"] = cfg.pack_enabled;
  j["pack_item_max_chars"] = cfg.pack_item_max_chars;
  j["pack_total_max_chars"] = cfg.pack_total_max_chars;
  j["cache_ttl_hours"] = cfg.cache_ttl_hours;
  j["summary_timeout_ms"] = cfg.summary_timeout_ms;
  j["compact_timeout_ms"] = cfg.compact_timeout_ms;
  j["max_rounds"] = cfg.max_rounds;
  return j;
}

CompactionConfig SettingsStore::getCompactionConfig(const CompactionConfig& defaults) {
  Json::Value j = getJson("compaction_config");
  if (!j.isObject() || j.empty()) return defaults;
  try {
    CompactionConfig cfg;
    cfg.max_items = jsonIntField(j, "max_items", defaults.max_items);
    cfg.keep_recent_items = jsonIntField(j, "keep_recent_items", defaults.keep_recent_items);
    cfg.native_trigger_enabled =
        jsonBoolField(j, "native_trigger_enabled", defaults.native_trigger_enabled);
    cfg.compact_endpoint_enabled =
        jsonBoolField(j, "compact_endpoint_enabled", defaults.compact_endpoint_enabled);
    cfg.compact_endpoint_path =
        jsonStringField(j, "compact_endpoint_path", defaults.compact_endpoint_path);
    cfg.compact_endpoint_provider =
        jsonStringField(j, "compact_endpoint_provider", defaults.compact_endpoint_provider);
    cfg.summary_enabled = jsonBoolField(j, "summary_enabled", defaults.summary_enabled);
    cfg.summary_model = jsonStringField(j, "summary_model", defaults.summary_model);
    cfg.summary_provider = jsonStringField(j, "summary_provider", defaults.summary_provider);
    cfg.summary_prompt = jsonStringField(j, "summary_prompt", defaults.summary_prompt);
    cfg.summary_max_chars = jsonIntField(j, "summary_max_chars", defaults.summary_max_chars);
    cfg.pack_enabled = jsonBoolField(j, "pack_enabled", defaults.pack_enabled);
    cfg.pack_item_max_chars =
        jsonIntField(j, "pack_item_max_chars", defaults.pack_item_max_chars);
    cfg.pack_total_max_chars =
        jsonIntField(j, "pack_total_max_chars", defaults.pack_total_max_chars);
    cfg.cache_ttl_hours = jsonIntField(j, "cache_ttl_hours", defaults.cache_ttl_hours);
    cfg.summary_timeout_ms = jsonIntField(j, "summary_timeout_ms", defaults.summary_timeout_ms);
    cfg.compact_timeout_ms = jsonIntField(j, "compact_timeout_ms", defaults.compact_timeout_ms);
    cfg.max_rounds = jsonIntField(j, "max_rounds", defaults.max_rounds);
    validateCompactionConfig(cfg);
    return cfg;
  } catch (...) {
    return defaults;
  }
}

CompactionConfig SettingsStore::saveCompactionConfig(const Json::Value& input,
                                                     const CompactionConfig& defaults) {
  if (!input.isObject()) {
    throw ApiError(400, "invalid_argument", "Request body must be a JSON object");
  }
  CompactionConfig existing = getCompactionConfig(defaults);
  CompactionConfig cfg;
  cfg.max_items = jsonIntField(input, "max_items", existing.max_items);
  cfg.keep_recent_items = jsonIntField(input, "keep_recent_items", existing.keep_recent_items);
  cfg.native_trigger_enabled =
      jsonBoolField(input, "native_trigger_enabled", existing.native_trigger_enabled);
  cfg.compact_endpoint_enabled =
      jsonBoolField(input, "compact_endpoint_enabled", existing.compact_endpoint_enabled);
  cfg.compact_endpoint_path =
      jsonStringField(input, "compact_endpoint_path", existing.compact_endpoint_path);
  cfg.compact_endpoint_provider =
      jsonStringField(input, "compact_endpoint_provider", existing.compact_endpoint_provider);
  cfg.summary_enabled = jsonBoolField(input, "summary_enabled", existing.summary_enabled);
  cfg.summary_model = jsonStringField(input, "summary_model", existing.summary_model);
  cfg.summary_provider = jsonStringField(input, "summary_provider", existing.summary_provider);
  cfg.summary_prompt = jsonStringField(input, "summary_prompt", existing.summary_prompt);
  cfg.summary_max_chars = jsonIntField(input, "summary_max_chars", existing.summary_max_chars);
  cfg.pack_enabled = jsonBoolField(input, "pack_enabled", existing.pack_enabled);
  cfg.pack_item_max_chars =
      jsonIntField(input, "pack_item_max_chars", existing.pack_item_max_chars);
  cfg.pack_total_max_chars =
      jsonIntField(input, "pack_total_max_chars", existing.pack_total_max_chars);
  cfg.cache_ttl_hours = jsonIntField(input, "cache_ttl_hours", existing.cache_ttl_hours);
  cfg.summary_timeout_ms = jsonIntField(input, "summary_timeout_ms", existing.summary_timeout_ms);
  cfg.compact_timeout_ms = jsonIntField(input, "compact_timeout_ms", existing.compact_timeout_ms);
  cfg.max_rounds = jsonIntField(input, "max_rounds", existing.max_rounds);
  if (cfg.compact_endpoint_path.size() > 2048) {
    throw ApiError(400, "invalid_argument", "compact_endpoint_path is too long");
  }
  if (cfg.compact_endpoint_provider.size() > 256 || cfg.summary_provider.size() > 256 ||
      cfg.summary_model.size() > 256) {
    throw ApiError(400, "invalid_argument", "provider/model selector is too long");
  }
  try {
    validateCompactionConfig(cfg);
  } catch (const ConfigError& e) {
    throw ApiError(400, "invalid_argument", e.what());
  }
  setJson("compaction_config", compactionConfigToJson(cfg));
  bumpProviderCatalogGeneration();
  return cfg;
}

} // namespace mr
