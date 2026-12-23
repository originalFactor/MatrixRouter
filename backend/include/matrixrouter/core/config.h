#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <json/json.h>

namespace mr {

struct GatewayConfig {
  size_t max_request_bytes = 4 * 1024 * 1024;
  size_t max_buffer_bytes = 256 * 1024;
  size_t max_upstream_chunk_bytes = 64 * 1024;
  size_t max_upstream_response_bytes = 16 * 1024 * 1024;
  int connect_timeout_ms = 5000;
  int request_timeout_ms = 120000;
  int ttft_timeout_ms = 30000;
  int idle_timeout_ms = 60000;
  int worker_threads = 16;
  int max_concurrent_global = 128;
  int max_concurrent_per_user = 8;
  int default_max_attempts = 3;
  int default_output_tokens = 1024;
  int64_t reserve_floor_micros = 0;
  int cooldown_seconds = 30;
  int cooldown_max_seconds = 300;
  int key_max_consecutive_failures = 10;
  bool allow_ws_http_fallback = true;
  int max_sse_queue_chunks = 1024;
};

struct SessionConfig {
  bool enabled = true;
  int ttl_hours = 24;
  int cleanup_interval_seconds = 300;
  int compaction_threshold_tokens = 6000;
  int keep_recent_tokens = 2000;
  int summary_snippet_chars = 400;
};

struct AccountingConfig {
  std::string default_currency = "USD";
};

struct AdminConfig {
  int session_ttl_minutes = 720;
  int invite_ttl_hours = 168;
  std::string bootstrap_username = "admin";
  std::string bootstrap_password_env = "MATRIXROUTER_ADMIN_PASSWORD";
  int login_rate_limit_per_minute = 20;
  int api_rate_limit_per_minute = 600;
};

struct SidecarConfig {
  bool enabled = false;
  std::string token_env = "MATRIXROUTER_SIDECAR_TOKEN";
  int lease_seconds = 60;
  bool allow_non_loopback = false;
  int scheduler_interval_seconds = 30;
  int max_attempts = 5;
  std::string sidecar_url = "http://127.0.0.1:8090";
};

struct PluginsConfig {
  struct Entry {
    std::string id;
    std::string path;
    std::string factory_id = "default";
    std::string sha256;
    uint32_t granted_capabilities = 0;
    std::string config_json = "{}";
    std::string fail_policy; // "" = use default; "fail_open" | "fail_closed"
  };
  bool enabled = false;
  int slow_hook_warn_ms = 50;
  int timeout_ms = 500;
  std::string observation_fail_policy = "fail_open";
  std::vector<Entry> entries;
};

struct RetentionConfig {
  int usage_days = 0;   // 0 = keep forever
  int billing_days = 0; // 0 = keep forever
  int audit_days = 0;   // 0 = keep forever
};

struct Config {
  std::string listen = "127.0.0.1";
  int port = 8080;
  int threads = 4;
  std::string database = "data/matrixrouter.db";
  std::string master_key_env = "MATRIXROUTER_MASTER_KEY";
  std::string master_key_file = "data/master.key";
  std::vector<std::string> previous_master_keys;
  std::string log_level = "info";
  std::optional<std::string> ca_bundle_path;
  bool insecure_skip_tls_verify = false;
  std::string migrations_dir;
  bool release_reservations_on_start = true;
  // Dotted paths of config JSON keys not recognised by the loader. Unknown keys
  // are ignored; callers surface them so typos do not fail silently.
  std::vector<std::string> unknown_keys;

  GatewayConfig gateway;
  SessionConfig session;
  AccountingConfig accounting;
  AdminConfig admin;
  SidecarConfig sidecar;
  PluginsConfig plugins;
  RetentionConfig retention;

  static Config load(const std::string& path);
  Json::Value toJson() const;
};

} // namespace mr
