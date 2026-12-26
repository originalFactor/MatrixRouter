#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/core/crypto.h"
#include "matrixrouter/persistence/db.h"

namespace mr {

struct SmtpConfig {
  bool enabled = false;
  std::string host;
  int port = 587;
  std::string security = "starttls"; // none | starttls | ssl
  std::string username;
  std::string password; // decrypted in memory only; never logged or returned
  bool passwordConfigured = false;
  std::string fromAddress;
  std::string fromDisplayName = "MatrixRouter";
  std::string replyTo;
  int connectTimeoutMs = 10000;
  int sendTimeoutMs = 30000;
  // Optional CA certificate chain in PEM format used to verify the SMTP
  // server (keeps certificate verification enabled).
  std::string caCertificatePem;
  // Explicit admin opt-in to disable certificate verification. Defaults to
  // false and is warned about in the admin UI.
  bool insecureSkipTlsVerify = false;
  // Optional CA bundle path inherited from the gateway config (not persisted
  // in the DB settings row).
  std::string caBundlePath;
};

struct RegistrationConfig {
  bool enabled = false;
  std::vector<std::string> allowedEmailDomains; // empty = unrestricted
  int codeTtlSeconds = 600;
  int resendCooldownSeconds = 60;
  int emailHourlyLimit = 5;
  int ipHourlyLimit = 20;
  int maxCodeAttempts = 5;
  std::string productName = "MatrixRouter";
};

struct ModelRoutingConfig {
  bool showProviderModels = true;
  bool showAggregateModels = true;
};

class SettingsStore {
 public:
  explicit SettingsStore(SqliteDb& db) : db_(db) {}

  SmtpConfig getSmtpConfig(const MasterKey& masterKey);
  // Parses/validates JSON input, preserves the stored password when the
  // `password` field is omitted or empty, and encrypts a new password with
  // the master key. Returns the saved config (password in memory only).
  SmtpConfig saveSmtpConfig(const Json::Value& input, const MasterKey& masterKey);
  static Json::Value smtpConfigToPublicJson(const SmtpConfig& cfg);

  RegistrationConfig getRegistrationConfig();
  RegistrationConfig saveRegistrationConfig(const Json::Value& input);
  static Json::Value registrationConfigToJson(const RegistrationConfig& cfg);

  ModelRoutingConfig getModelRoutingConfig();
  ModelRoutingConfig saveModelRoutingConfig(const Json::Value& input);
  static Json::Value modelRoutingConfigToJson(const ModelRoutingConfig& cfg);

  // Runtime auto-compaction overrides (system_settings key "compaction_config").
  // When no row exists the supplied config-file defaults are returned.
  CompactionConfig getCompactionConfig(const CompactionConfig& defaults);
  CompactionConfig saveCompactionConfig(const Json::Value& input,
                                        const CompactionConfig& defaults);
  static Json::Value compactionConfigToJson(const CompactionConfig& cfg);

  // Runtime configuration is persisted as one versioned JSON object so the
  // admin console can update all non-startup settings without a restart.
  Config getRuntimeConfig(const Config& defaults);
  Config saveRuntimeConfig(const Json::Value& input, const Config& defaults);
  static Json::Value runtimeConfigToJson(const Config& cfg);

  static void validateSmtpConfig(const SmtpConfig& cfg);
  static void validateRegistrationConfig(const RegistrationConfig& cfg);
  static std::string normalizeDomainWhitelistEntry(const std::string& raw);

 private:
  Json::Value getJson(const std::string& key);
  void setJson(const std::string& key, const Json::Value& value);

  SqliteDb& db_;
};

} // namespace mr
