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
  // Retry backoff and protocol-probe recovery knobs (layered template/provider/
  // key retry config can override the backoff values).
  int retry_backoff_ms = 0;
  double retry_backoff_multiplier = 2.0;
  int retry_max_backoff_ms = 5000;
  int protocol_failure_ttl_seconds = 60;
  // Learned capability markers (streaming/websocket/native_compaction) expire
  // after this TTL; an expired marker allows a single real-request probe.
  int capability_marker_ttl_seconds = 86400;
  int default_output_tokens = 1024;
  int64_t reserve_floor_micros = 0;
  int cooldown_seconds = 30;
  int cooldown_max_seconds = 300;
  int key_max_consecutive_failures = 10;
  bool allow_ws_http_fallback = true;
  int max_sse_queue_chunks = 1024;
};

// Auto-compaction settings. Triggering is based exclusively on the number of
// IR context items (see countContextItems); token thresholds are retired.
struct CompactionConfig {
  int max_items = 80;
  double target_ratio = 0.5;
  std::optional<double> max_ratio;
  bool native_trigger_enabled = true;
  bool compact_endpoint_enabled = true;
  std::string compact_endpoint_path = "/responses/compact";
  bool summary_enabled = true;
  std::string summary_model;
  // Optional provider selector for the summary call (cross-provider).
  std::string summary_provider;
  std::string summary_prompt =
      "Summarize the following conversation concisely for continued context. "
      "Keep key facts, decisions, tool results and open tasks.\n\n{conversation}";
  bool pack_enabled = true;
  int cache_ttl_hours = 24;
  int timeout_ms = 15000;
  int max_requests = 0;
};

struct SessionConfig {
  bool enabled = true;
  int ttl_hours = 24;
  int cleanup_interval_seconds = 300;
  CompactionConfig compaction;
};

struct AccountingConfig {
  std::string default_currency = "USD";
  // Price catalog source for POST /api/price-versions/sync-catalog.
  std::string catalog_url = "https://pi.dev/api/models";
};

struct AdminConfig {
  int session_ttl_minutes = 720;
  int invite_ttl_hours = 168;
  std::string bootstrap_username = "admin";
  std::string bootstrap_password_env = "MATRIXROUTER_ADMIN_PASSWORD";
  int login_rate_limit_per_minute = 20;
  int api_rate_limit_per_minute = 600;
};

struct PluginsConfig {
  struct Entry {
    std::string id;
    std::string path;
    std::string factory_id = "default";
    std::string sha256;
    // Retained internally for source compatibility until the pre-1.0 schema cleanup.
    uint32_t granted_capabilities = 0;
    uint32_t granted_capabilities_v2 = 0;
    std::string config_json = "{}";
    std::string fail_policy; // "" = use default; "fail_open" | "fail_closed"
    int priority = 100;
    std::string kind; // "" = auto; "native" | "quickjs"
    std::vector<std::string> net_allowlist;
    bool allow_private = false;
    std::vector<std::string> secrets; // secret names injected from env at startup
    // Per-secret outbound binding: for a secret named in `secrets`, `hosts`
    // restricts which hosts fetch() may send its value to (empty = the
    // plugin's net_allowlist). `schemes` restricts http/https (empty = both;
    // "https" rejects plaintext http for that secret).
    struct SecretSpec {
      std::string name;
      std::vector<std::string> hosts;
      std::vector<std::string> schemes;
    };
    std::vector<SecretSpec> secret_specs;
    std::string secret_env_prefix;    // optional env prefix override
  };
  bool enabled = true;
  int slow_hook_warn_ms = 50;
  int timeout_ms = 500;
  int js_timeout_ms = 500;
  int circuit_breaker_seconds = 30;
  int error_budget = 5;
  int error_budget_window_seconds = 60;
  int max_quickjs_plugins = 32;
  int js_memory_mb = 64;
  int js_stack_kb = 1024;
  int js_fetch_timeout_ms = 10000;
  int plugin_call_max_timeout_ms = 120000;
  int max_sockets_per_plugin = 8;
  size_t kv_max_bytes = 4 * 1024 * 1024;
  int timer_poll_ms = 250;
  bool timer_catch_up = false;
  int max_task_attempts = 5;
  int route_rate_limit_per_minute = 60;
  size_t route_max_response_bytes = 1024 * 1024;
  size_t route_max_body_bytes = 1024 * 1024;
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
  // Retired keys that were recognised but intentionally ignored.
  std::vector<std::string> deprecated_keys;

  GatewayConfig gateway;
  SessionConfig session;
  AccountingConfig accounting;
  AdminConfig admin;
  PluginsConfig plugins;
  RetentionConfig retention;

  static Config load(const std::string& path);
  Json::Value toJson() const;
};

void validateCompactionConfig(const CompactionConfig& cfg);
void normalizeCompactionFields(Json::Value& fields);
void applyCompactionFields(CompactionConfig& cfg, const Json::Value& fields);
Json::Value compactionFields(const CompactionConfig& cfg);

// Applies only settings that are safe to change while the gateway is running.
// Startup-only fields such as listen, database, master keys, worker counts and
// plugin load entries are rejected by this function.
void applyRuntimeConfigFields(Config& cfg, const Json::Value& fields);
void validateRuntimeConfig(const Config& cfg);
Json::Value runtimeConfigFields(const Config& cfg);

} // namespace mr
