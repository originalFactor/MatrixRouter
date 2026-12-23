#include "matrixrouter/core/config.h"

#include <cstdlib>
#include <fstream>
#include <sstream>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

uint32_t parseCapabilities(const Json::Value& v) {
  if (v.isUInt()) return v.asUInt();
  if (v.isInt()) return static_cast<uint32_t>(v.asInt());
  if (!v.isArray()) return 0;
  uint32_t mask = 0;
  for (const auto& item : v) {
    if (!item.isString()) continue;
    std::string s = toLower(item.asString());
    if (s == "log") mask |= 1u << 0;
    else if (s == "metrics") mask |= 1u << 1;
    else if (s == "request_kv" || s == "kv") mask |= 1u << 2;
    else if (s == "candidate_select") mask |= 1u << 3;
    else if (s == "request_header_modify" || s == "header_modify") mask |= 1u << 4;
    else if (s == "response_observe" || s == "observe") mask |= 1u << 5;
    else throw ConfigError("unknown plugin capability: " + item.asString());
  }
  return mask;
}

void warnUnknownKeys(const Json::Value& j, const std::vector<const char*>& allowed,
                     const std::string& prefix, std::vector<std::string>& out) {
  if (!j.isObject()) return;
  for (const auto& name : j.getMemberNames()) {
    bool known = false;
    for (const char* a : allowed) {
      if (name == a) {
        known = true;
        break;
      }
    }
    if (!known) out.push_back(prefix + name);
  }
}

void loadGateway(const Json::Value& j, GatewayConfig& g) {
  if (!j.isObject()) return;
  g.max_request_bytes = static_cast<size_t>(jsonInt64(j, "max_request_bytes", g.max_request_bytes));
  g.max_buffer_bytes = static_cast<size_t>(jsonInt64(j, "max_buffer_bytes", g.max_buffer_bytes));
  g.max_upstream_chunk_bytes =
      static_cast<size_t>(jsonInt64(j, "max_upstream_chunk_bytes", g.max_upstream_chunk_bytes));
  g.max_upstream_response_bytes = static_cast<size_t>(
      jsonInt64(j, "max_upstream_response_bytes", g.max_upstream_response_bytes));
  g.connect_timeout_ms = static_cast<int>(jsonInt64(j, "connect_timeout_ms", g.connect_timeout_ms));
  g.request_timeout_ms =
      static_cast<int>(jsonInt64(j, "request_timeout_ms", g.request_timeout_ms));
  g.ttft_timeout_ms = static_cast<int>(jsonInt64(j, "ttft_timeout_ms", g.ttft_timeout_ms));
  g.idle_timeout_ms = static_cast<int>(jsonInt64(j, "idle_timeout_ms", g.idle_timeout_ms));
  g.worker_threads = static_cast<int>(jsonInt64(j, "worker_threads", g.worker_threads));
  g.max_concurrent_global =
      static_cast<int>(jsonInt64(j, "max_concurrent_global", g.max_concurrent_global));
  g.max_concurrent_per_user =
      static_cast<int>(jsonInt64(j, "max_concurrent_per_user", g.max_concurrent_per_user));
  g.default_max_attempts =
      static_cast<int>(jsonInt64(j, "default_max_attempts", g.default_max_attempts));
  g.default_output_tokens =
      static_cast<int>(jsonInt64(j, "default_output_tokens", g.default_output_tokens));
  g.reserve_floor_micros = jsonInt64(j, "reserve_floor_micros", g.reserve_floor_micros);
  g.cooldown_seconds = static_cast<int>(jsonInt64(j, "cooldown_seconds", g.cooldown_seconds));
  g.cooldown_max_seconds =
      static_cast<int>(jsonInt64(j, "cooldown_max_seconds", g.cooldown_max_seconds));
  g.key_max_consecutive_failures =
      static_cast<int>(jsonInt64(j, "key_max_consecutive_failures", g.key_max_consecutive_failures));
  g.allow_ws_http_fallback = jsonBool(j, "allow_ws_http_fallback", g.allow_ws_http_fallback);
  g.max_sse_queue_chunks =
      static_cast<int>(jsonInt64(j, "max_sse_queue_chunks", g.max_sse_queue_chunks));
}

void loadSession(const Json::Value& j, SessionConfig& s) {
  if (!j.isObject()) return;
  s.enabled = jsonBool(j, "enabled", s.enabled);
  s.ttl_hours = static_cast<int>(jsonInt64(j, "ttl_hours", s.ttl_hours));
  s.cleanup_interval_seconds =
      static_cast<int>(jsonInt64(j, "cleanup_interval_seconds", s.cleanup_interval_seconds));
  s.compaction_threshold_tokens =
      static_cast<int>(jsonInt64(j, "compaction_threshold_tokens", s.compaction_threshold_tokens));
  s.keep_recent_tokens =
      static_cast<int>(jsonInt64(j, "keep_recent_tokens", s.keep_recent_tokens));
  s.summary_snippet_chars =
      static_cast<int>(jsonInt64(j, "summary_snippet_chars", s.summary_snippet_chars));
}

void loadAdmin(const Json::Value& j, AdminConfig& a) {
  if (!j.isObject()) return;
  a.session_ttl_minutes =
      static_cast<int>(jsonInt64(j, "session_ttl_minutes", a.session_ttl_minutes));
  a.invite_ttl_hours = static_cast<int>(jsonInt64(j, "invite_ttl_hours", a.invite_ttl_hours));
  a.bootstrap_username = jsonString(j, "bootstrap_username", a.bootstrap_username);
  a.bootstrap_password_env =
      jsonString(j, "bootstrap_password_env", a.bootstrap_password_env);
  a.login_rate_limit_per_minute =
      static_cast<int>(jsonInt64(j, "login_rate_limit_per_minute", a.login_rate_limit_per_minute));
  a.api_rate_limit_per_minute =
      static_cast<int>(jsonInt64(j, "api_rate_limit_per_minute", a.api_rate_limit_per_minute));
}

void loadSidecar(const Json::Value& j, SidecarConfig& s) {
  if (!j.isObject()) return;
  s.enabled = jsonBool(j, "enabled", s.enabled);
  s.token_env = jsonString(j, "token_env", s.token_env);
  s.lease_seconds = static_cast<int>(jsonInt64(j, "lease_seconds", s.lease_seconds));
  s.allow_non_loopback = jsonBool(j, "allow_non_loopback", s.allow_non_loopback);
  s.scheduler_interval_seconds =
      static_cast<int>(jsonInt64(j, "scheduler_interval_seconds", s.scheduler_interval_seconds));
  s.max_attempts = static_cast<int>(jsonInt64(j, "max_attempts", s.max_attempts));
  s.sidecar_url = jsonString(j, "sidecar_url", s.sidecar_url);
}

void loadPlugins(const Json::Value& j, PluginsConfig& p) {
  if (!j.isObject()) return;
  p.enabled = jsonBool(j, "enabled", p.enabled);
  p.slow_hook_warn_ms = static_cast<int>(jsonInt64(j, "slow_hook_warn_ms", p.slow_hook_warn_ms));
  p.timeout_ms = static_cast<int>(jsonInt64(j, "timeout_ms", p.timeout_ms));
  p.observation_fail_policy =
      jsonString(j, "observation_fail_policy", p.observation_fail_policy);
  if (p.observation_fail_policy != "fail_open" && p.observation_fail_policy != "fail_closed") {
    throw ConfigError("plugins.observation_fail_policy must be fail_open or fail_closed");
  }
  if (!j["allow"].isArray()) return;
  for (const auto& item : j["allow"]) {
    if (!item.isObject()) throw ConfigError("plugins.allow entries must be objects");
    PluginsConfig::Entry e;
    e.path = jsonString(item, "path");
    e.id = jsonString(item, "id");
    e.factory_id = jsonString(item, "factory_id", e.factory_id);
    e.sha256 = toLower(jsonString(item, "sha256"));
    e.granted_capabilities = parseCapabilities(item["granted_capabilities"]);
    if (item.isMember("config")) {
      e.config_json = item["config"].isString() ? item["config"].asString()
                                                : dumpJson(item["config"]);
    }
    e.fail_policy = jsonString(item, "fail_policy");
    if (!e.fail_policy.empty() && e.fail_policy != "fail_open" &&
        e.fail_policy != "fail_closed") {
      throw ConfigError("plugins.allow fail_policy must be fail_open or fail_closed");
    }
    if (e.path.empty()) throw ConfigError("plugins.allow entry requires path");
    if (e.id.empty()) e.id = e.path;
    p.entries.push_back(std::move(e));
  }
}

void loadRetention(const Json::Value& j, RetentionConfig& r) {
  if (!j.isObject()) return;
  r.usage_days = static_cast<int>(jsonInt64(j, "usage_days", r.usage_days));
  r.billing_days = static_cast<int>(jsonInt64(j, "billing_days", r.billing_days));
  r.audit_days = static_cast<int>(jsonInt64(j, "audit_days", r.audit_days));
}

} // namespace

Config Config::load(const std::string& path) {
  Config cfg;
  Json::Value root(Json::objectValue);
  if (!path.empty()) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw ConfigError("cannot open config file: " + path);
    std::stringstream ss;
    ss << in.rdbuf();
    try {
      root = parseJson(ss.str());
    } catch (const std::exception& e) {
      throw ConfigError(std::string("invalid config JSON: ") + e.what());
    }
    if (!root.isObject()) throw ConfigError("config root must be a JSON object");
  }

  cfg.listen = jsonString(root, "listen", cfg.listen);
  cfg.port = static_cast<int>(jsonInt64(root, "port", cfg.port));
  cfg.threads = static_cast<int>(jsonInt64(root, "threads", cfg.threads));
  cfg.database = jsonString(root, "database", cfg.database);
  cfg.master_key_env = jsonString(root, "master_key_env", cfg.master_key_env);
  cfg.master_key_file = jsonString(root, "master_key_file", cfg.master_key_file);
  cfg.log_level = toLower(jsonString(root, "log_level", cfg.log_level));
  cfg.insecure_skip_tls_verify =
      jsonBool(root, "insecure_skip_tls_verify", cfg.insecure_skip_tls_verify);
  cfg.migrations_dir = jsonString(root, "migrations_dir", cfg.migrations_dir);
  cfg.release_reservations_on_start =
      jsonBool(root, "release_reservations_on_start", cfg.release_reservations_on_start);
  if (root["ca_bundle_path"].isString() && !root["ca_bundle_path"].asString().empty()) {
    cfg.ca_bundle_path = root["ca_bundle_path"].asString();
  }
  if (root["previous_master_keys"].isArray()) {
    for (const auto& v : root["previous_master_keys"]) {
      if (v.isString() && !v.asString().empty()) cfg.previous_master_keys.push_back(v.asString());
    }
  }
  if (const char* prev = std::getenv("MATRIXROUTER_PREVIOUS_MASTER_KEYS")) {
    for (const auto& part : split(prev, ',')) {
      std::string t = trim(part);
      if (!t.empty()) cfg.previous_master_keys.push_back(t);
    }
  }

  loadGateway(root["gateway"], cfg.gateway);
  loadSession(root["session"], cfg.session);
  cfg.accounting.default_currency =
      jsonString(root["accounting"], "default_currency", cfg.accounting.default_currency);
  loadAdmin(root["admin"], cfg.admin);
  loadSidecar(root["sidecar"], cfg.sidecar);
  loadPlugins(root["plugins"], cfg.plugins);
  loadRetention(root["retention"], cfg.retention);

  // Report unrecognised keys (typos were previously ignored silently).
  warnUnknownKeys(root,
                  {"listen", "port", "threads", "database", "master_key_env",
                   "master_key_file", "log_level", "insecure_skip_tls_verify",
                   "migrations_dir", "release_reservations_on_start", "ca_bundle_path",
                   "previous_master_keys", "gateway", "session", "accounting", "admin",
                   "sidecar", "plugins", "retention"},
                  "", cfg.unknown_keys);
  warnUnknownKeys(root["gateway"],
                  {"max_request_bytes", "max_buffer_bytes", "max_upstream_chunk_bytes",
                   "max_upstream_response_bytes", "connect_timeout_ms", "request_timeout_ms",
                   "ttft_timeout_ms", "idle_timeout_ms", "worker_threads",
                   "max_concurrent_global", "max_concurrent_per_user", "default_max_attempts",
                   "default_output_tokens", "reserve_floor_micros", "cooldown_seconds",
                   "cooldown_max_seconds", "key_max_consecutive_failures",
                   "allow_ws_http_fallback", "max_sse_queue_chunks"},
                  "gateway.", cfg.unknown_keys);
  warnUnknownKeys(root["session"],
                  {"enabled", "ttl_hours", "cleanup_interval_seconds",
                   "compaction_threshold_tokens", "keep_recent_tokens", "summary_snippet_chars"},
                  "session.", cfg.unknown_keys);
  warnUnknownKeys(root["accounting"], {"default_currency"}, "accounting.", cfg.unknown_keys);
  warnUnknownKeys(root["admin"],
                  {"session_ttl_minutes", "invite_ttl_hours", "bootstrap_username",
                   "bootstrap_password_env", "login_rate_limit_per_minute",
                   "api_rate_limit_per_minute"},
                  "admin.", cfg.unknown_keys);
  warnUnknownKeys(root["sidecar"],
                  {"enabled", "token_env", "lease_seconds", "allow_non_loopback",
                   "scheduler_interval_seconds", "max_attempts", "sidecar_url"},
                  "sidecar.", cfg.unknown_keys);
  warnUnknownKeys(root["plugins"],
                  {"enabled", "slow_hook_warn_ms", "timeout_ms", "observation_fail_policy",
                   "allow"},
                  "plugins.", cfg.unknown_keys);
  warnUnknownKeys(root["retention"], {"usage_days", "billing_days", "audit_days"},
                  "retention.", cfg.unknown_keys);
  if (root["plugins"]["allow"].isArray()) {
    for (const auto& item : root["plugins"]["allow"]) {
      if (!item.isObject()) continue;
      warnUnknownKeys(item,
                      {"id", "path", "factory_id", "sha256", "granted_capabilities", "config",
                       "fail_policy"},
                      "plugins.allow[].", cfg.unknown_keys);
    }
  }

  // Environment overrides for deployment flexibility.
  if (const char* v = std::getenv("MR_LISTEN")) cfg.listen = v;
  if (const char* v = std::getenv("MR_PORT")) cfg.port = std::atoi(v);
  if (const char* v = std::getenv("MR_THREADS")) cfg.threads = std::atoi(v);
  if (const char* v = std::getenv("MR_DB")) cfg.database = v;

  // Validation with deterministic error reporting.
  if (cfg.port < 1 || cfg.port > 65535) throw ConfigError("port must be in 1..65535");
  if (cfg.threads < 1 || cfg.threads > 256) throw ConfigError("threads must be in 1..256");
  if (cfg.gateway.worker_threads < 1 || cfg.gateway.worker_threads > 1024) {
    throw ConfigError("gateway.worker_threads must be in 1..1024");
  }
  if (cfg.gateway.max_request_bytes < 1024) {
    throw ConfigError("gateway.max_request_bytes must be >= 1024");
  }
  if (cfg.gateway.max_buffer_bytes < 4096) {
    throw ConfigError("gateway.max_buffer_bytes must be >= 4096");
  }
  if (cfg.gateway.max_sse_queue_chunks < 1) {
    throw ConfigError("gateway.max_sse_queue_chunks must be >= 1");
  }
  if (cfg.gateway.request_timeout_ms < 1000) {
    throw ConfigError("gateway.request_timeout_ms must be >= 1000");
  }
  if (cfg.gateway.connect_timeout_ms < 100) {
    throw ConfigError("gateway.connect_timeout_ms must be >= 100");
  }
  if (cfg.gateway.ttft_timeout_ms < 1) {
    throw ConfigError("gateway.ttft_timeout_ms must be >= 1");
  }
  if (cfg.gateway.idle_timeout_ms < 1) {
    throw ConfigError("gateway.idle_timeout_ms must be >= 1");
  }
  if (cfg.gateway.max_upstream_chunk_bytes < 1024 ||
      cfg.gateway.max_upstream_chunk_bytes > 64 * 1024 * 1024) {
    throw ConfigError("gateway.max_upstream_chunk_bytes must be in 1024..67108864");
  }
  if (cfg.gateway.max_upstream_response_bytes < 1024) {
    throw ConfigError("gateway.max_upstream_response_bytes must be >= 1024");
  }
  if (cfg.gateway.max_sse_queue_chunks > 1000000) {
    throw ConfigError("gateway.max_sse_queue_chunks must be <= 1000000");
  }
  if (cfg.session.ttl_hours < 1) throw ConfigError("session.ttl_hours must be >= 1");
  if (cfg.session.compaction_threshold_tokens < 256) {
    throw ConfigError("session.compaction_threshold_tokens must be >= 256");
  }
  if (cfg.admin.session_ttl_minutes < 1) {
    throw ConfigError("admin.session_ttl_minutes must be >= 1");
  }
  if (cfg.sidecar.lease_seconds < 5) throw ConfigError("sidecar.lease_seconds must be >= 5");
  if (cfg.plugins.timeout_ms < 1) throw ConfigError("plugins.timeout_ms must be >= 1");
  if (cfg.database.empty()) throw ConfigError("database path must not be empty");
  if (cfg.log_level != "debug" && cfg.log_level != "info" && cfg.log_level != "warn" &&
      cfg.log_level != "error") {
    throw ConfigError("log_level must be debug|info|warn|error");
  }
  return cfg;
}

Json::Value Config::toJson() const {
  Json::Value root(Json::objectValue);
  root["listen"] = listen;
  root["port"] = port;
  root["threads"] = threads;
  root["database"] = database;
  root["master_key_env"] = master_key_env;
  root["master_key_file"] = master_key_file;
  root["log_level"] = log_level;
  root["insecure_skip_tls_verify"] = insecure_skip_tls_verify;
  root["release_reservations_on_start"] = release_reservations_on_start;

  Json::Value gw(Json::objectValue);
  gw["max_request_bytes"] = static_cast<Json::UInt64>(gateway.max_request_bytes);
  gw["max_buffer_bytes"] = static_cast<Json::UInt64>(gateway.max_buffer_bytes);
  gw["max_upstream_chunk_bytes"] = static_cast<Json::UInt64>(gateway.max_upstream_chunk_bytes);
  gw["max_upstream_response_bytes"] =
      static_cast<Json::UInt64>(gateway.max_upstream_response_bytes);
  gw["connect_timeout_ms"] = gateway.connect_timeout_ms;
  gw["request_timeout_ms"] = gateway.request_timeout_ms;
  gw["ttft_timeout_ms"] = gateway.ttft_timeout_ms;
  gw["idle_timeout_ms"] = gateway.idle_timeout_ms;
  gw["worker_threads"] = gateway.worker_threads;
  gw["max_concurrent_global"] = gateway.max_concurrent_global;
  gw["max_concurrent_per_user"] = gateway.max_concurrent_per_user;
  gw["default_max_attempts"] = gateway.default_max_attempts;
  gw["default_output_tokens"] = gateway.default_output_tokens;
  gw["reserve_floor_micros"] = static_cast<Json::Int64>(gateway.reserve_floor_micros);
  gw["cooldown_seconds"] = gateway.cooldown_seconds;
  gw["cooldown_max_seconds"] = gateway.cooldown_max_seconds;
  gw["key_max_consecutive_failures"] = gateway.key_max_consecutive_failures;
  gw["allow_ws_http_fallback"] = gateway.allow_ws_http_fallback;
  gw["max_sse_queue_chunks"] = gateway.max_sse_queue_chunks;
  root["gateway"] = gw;

  Json::Value sess(Json::objectValue);
  sess["enabled"] = session.enabled;
  sess["ttl_hours"] = session.ttl_hours;
  sess["cleanup_interval_seconds"] = session.cleanup_interval_seconds;
  sess["compaction_threshold_tokens"] = session.compaction_threshold_tokens;
  sess["keep_recent_tokens"] = session.keep_recent_tokens;
  sess["summary_snippet_chars"] = session.summary_snippet_chars;
  root["session"] = sess;

  root["accounting"]["default_currency"] = accounting.default_currency;
  root["admin"]["session_ttl_minutes"] = admin.session_ttl_minutes;
  root["admin"]["invite_ttl_hours"] = admin.invite_ttl_hours;
  root["admin"]["bootstrap_username"] = admin.bootstrap_username;
  root["admin"]["login_rate_limit_per_minute"] = admin.login_rate_limit_per_minute;
  root["admin"]["api_rate_limit_per_minute"] = admin.api_rate_limit_per_minute;
  root["sidecar"]["enabled"] = sidecar.enabled;
  root["sidecar"]["lease_seconds"] = sidecar.lease_seconds;
  root["sidecar"]["allow_non_loopback"] = sidecar.allow_non_loopback;
  root["sidecar"]["scheduler_interval_seconds"] = sidecar.scheduler_interval_seconds;
  root["sidecar"]["max_attempts"] = sidecar.max_attempts;
  root["plugins"]["enabled"] = plugins.enabled;
  root["plugins"]["slow_hook_warn_ms"] = plugins.slow_hook_warn_ms;
  root["plugins"]["timeout_ms"] = plugins.timeout_ms;
  root["plugins"]["observation_fail_policy"] = plugins.observation_fail_policy;
  root["retention"]["usage_days"] = retention.usage_days;
  root["retention"]["billing_days"] = retention.billing_days;
  root["retention"]["audit_days"] = retention.audit_days;
  return root;
}

} // namespace mr
