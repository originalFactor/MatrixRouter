#include "matrixrouter/core/config.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <type_traits>

#include "matrixrouter/core/util.h"
#include "matrixrouter/plugins/extension.h"

namespace mr {
namespace {

// Shared host/pattern syntax check for `allow[].net_allowlist` and
// `allow[].secrets[].hosts`. Rejects bare dot forms (".", ".com", "..", empty
// segments), spaces, slashes, ports, and wildcard characters inside a label.
// Single-label hostnames (e.g. an intranet/private name such as "ollama" or
// "gateway", or "localhost") are legal and accepted: they only match that
// exact host. "*" is accepted only when `allowWildcard` is true; the caller
// emits a warning for explicit "*".
inline bool isValidHostPattern(const std::string& hostLower, bool allowWildcard) {
  if (hostLower.empty()) return false;
  if (hostLower == "*") return allowWildcard;
  if (hostLower.size() > 253) return false;
  std::string body = hostLower;
  if (body[0] == '.') {
    // Leading-dot subdomain suffix: must have at least one label after it.
    body.erase(0, 1);
    if (body.empty()) return false;
  }
  // Reject empty labels ("a..b", trailing "."), and characters that cannot be
  // part of a hostname.
  bool lastDot = true;
  for (size_t i = 0; i < body.size(); ++i) {
    char c = body[i];
    if (c == '.') {
      if (lastDot) return false;
      lastDot = true;
      continue;
    }
    lastDot = false;
    bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ':' ||
              c == '[' || c == ']';
    if (!ok) return false;
  }
  if (lastDot) return false;
  // A leading-dot suffix must be a dotted multi-label domain, not a single
  // label: ".com" would match every namesake under that TLD and is rejected.
  if (hostLower[0] == '.' && body.find('.') == std::string::npos) return false;
  return true;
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

std::string configString(const Json::Value& obj, const char* key,
                        const std::string& def = std::string()) {
  if (!obj.isObject() || !obj.isMember(key)) return def;
  if (!obj[key].isString()) throw ConfigError(std::string("config.") + key + " must be a string");
  return obj[key].asString();
}

int64_t configInt64(const Json::Value& obj, const char* key, int64_t def) {
  if (!obj.isObject() || !obj.isMember(key)) return def;
  if (!obj[key].isInt64() && !obj[key].isUInt64() && !obj[key].isInt() && !obj[key].isUInt()) {
    throw ConfigError(std::string("config.") + key + " must be an integer");
  }
  if (obj[key].isUInt64() && obj[key].asUInt64() > static_cast<Json::UInt64>(INT64_MAX)) {
    throw ConfigError(std::string("config.") + key + " is out of range");
  }
  return obj[key].asInt64();
}

double configDouble(const Json::Value& obj, const char* key, double def) {
  if (!obj.isObject() || !obj.isMember(key)) return def;
  if (!obj[key].isDouble() && !obj[key].isInt() && !obj[key].isUInt() &&
      !obj[key].isInt64() && !obj[key].isUInt64()) {
    throw ConfigError(std::string("config.") + key + " must be a number");
  }
  return obj[key].asDouble();
}

bool configBool(const Json::Value& obj, const char* key, bool def) {
  if (!obj.isObject() || !obj.isMember(key)) return def;
  if (!obj[key].isBool()) throw ConfigError(std::string("config.") + key + " must be a boolean");
  return obj[key].asBool();
}

void requireObject(const Json::Value& root, const char* key) {
  if (root.isMember(key) && !root[key].isObject()) {
    throw ConfigError(std::string("config.") + key + " must be an object");
  }
}

void loadGateway(const Json::Value& j, GatewayConfig& g) {
  if (!j.isObject()) return;
  g.max_request_bytes = static_cast<size_t>(configInt64(j, "max_request_bytes", g.max_request_bytes));
  g.max_buffer_bytes = static_cast<size_t>(configInt64(j, "max_buffer_bytes", g.max_buffer_bytes));
  g.max_upstream_chunk_bytes =
      static_cast<size_t>(configInt64(j, "max_upstream_chunk_bytes", g.max_upstream_chunk_bytes));
  g.max_upstream_response_bytes = static_cast<size_t>(
      configInt64(j, "max_upstream_response_bytes", g.max_upstream_response_bytes));
  g.connect_timeout_ms = static_cast<int>(configInt64(j, "connect_timeout_ms", g.connect_timeout_ms));
  g.request_timeout_ms =
      static_cast<int>(configInt64(j, "request_timeout_ms", g.request_timeout_ms));
  g.ttft_timeout_ms = static_cast<int>(configInt64(j, "ttft_timeout_ms", g.ttft_timeout_ms));
  g.idle_timeout_ms = static_cast<int>(configInt64(j, "idle_timeout_ms", g.idle_timeout_ms));
  g.worker_threads = static_cast<int>(configInt64(j, "worker_threads", g.worker_threads));
  g.max_concurrent_global =
      static_cast<int>(configInt64(j, "max_concurrent_global", g.max_concurrent_global));
  g.max_concurrent_per_user =
      static_cast<int>(configInt64(j, "max_concurrent_per_user", g.max_concurrent_per_user));
  g.default_max_attempts =
      static_cast<int>(configInt64(j, "default_max_attempts", g.default_max_attempts));
  g.retry_backoff_ms = static_cast<int>(configInt64(j, "retry_backoff_ms", g.retry_backoff_ms));
  g.retry_backoff_multiplier =
      configDouble(j, "retry_backoff_multiplier", g.retry_backoff_multiplier);
  g.retry_max_backoff_ms =
      static_cast<int>(configInt64(j, "retry_max_backoff_ms", g.retry_max_backoff_ms));
  g.protocol_failure_ttl_seconds = static_cast<int>(
      configInt64(j, "protocol_failure_ttl_seconds", g.protocol_failure_ttl_seconds));
  g.capability_marker_ttl_seconds = static_cast<int>(
      configInt64(j, "capability_marker_ttl_seconds", g.capability_marker_ttl_seconds));
  g.default_output_tokens =
      static_cast<int>(configInt64(j, "default_output_tokens", g.default_output_tokens));
  g.reserve_floor_micros = configInt64(j, "reserve_floor_micros", g.reserve_floor_micros);
  g.cooldown_seconds = static_cast<int>(configInt64(j, "cooldown_seconds", g.cooldown_seconds));
  g.cooldown_max_seconds =
      static_cast<int>(configInt64(j, "cooldown_max_seconds", g.cooldown_max_seconds));
  g.key_max_consecutive_failures =
      static_cast<int>(configInt64(j, "key_max_consecutive_failures", g.key_max_consecutive_failures));
  g.allow_ws_http_fallback = configBool(j, "allow_ws_http_fallback", g.allow_ws_http_fallback);
  g.max_sse_queue_chunks =
      static_cast<int>(configInt64(j, "max_sse_queue_chunks", g.max_sse_queue_chunks));
}

void loadSession(const Json::Value& j, SessionConfig& s) {
  if (!j.isObject()) return;
  s.enabled = configBool(j, "enabled", s.enabled);
  s.ttl_hours = static_cast<int>(configInt64(j, "ttl_hours", s.ttl_hours));
  s.cleanup_interval_seconds =
      static_cast<int>(configInt64(j, "cleanup_interval_seconds", s.cleanup_interval_seconds));
  applyCompactionFields(s.compaction, j);
}

void validateCompactionConfigImpl(const CompactionConfig& c) {
  if (c.max_items < 2) throw ConfigError("session.max_items must be >= 2");
  if (!(c.target_ratio > 0 && c.target_ratio <= 1))
    throw ConfigError("session.target_ratio must be in (0, 1]");
  if (c.max_ratio && !(*c.max_ratio > 0 && *c.max_ratio <= 1))
    throw ConfigError("session.max_ratio must be in (0, 1]");
  if (c.cache_ttl_hours < 1 || c.cache_ttl_hours > 876000) {
    throw ConfigError("session.cache_ttl_hours must be in 1..876000");
  }
  if (c.timeout_ms < 100 || c.timeout_ms > 600000)
    throw ConfigError("session.timeout_ms must be in 100..600000");
  if (c.max_requests < 0) throw ConfigError("session.max_requests must be >= 0");
  if (c.summary_prompt.size() > 64 * 1024) {
    throw ConfigError("session.summary_prompt must be <= 65536 bytes");
  }
  if (!c.compact_endpoint_path.empty()) {
    if (c.compact_endpoint_path.find('\r') != std::string::npos ||
        c.compact_endpoint_path.find('\n') != std::string::npos ||
        c.compact_endpoint_path.find('\0') != std::string::npos) {
      throw ConfigError("session.compact_endpoint_path contains invalid characters");
    }
    if (!startsWith(c.compact_endpoint_path, "/") || startsWith(c.compact_endpoint_path, "//"))
      throw ConfigError("session.compact_endpoint_path must be a provider-relative path");
  }
  if (c.compact_endpoint_path.empty()) {
    throw ConfigError("session.compact_endpoint_path must not be empty");
  }
}

void loadAdmin(const Json::Value& j, AdminConfig& a) {
  if (!j.isObject()) return;
  a.session_ttl_minutes =
      static_cast<int>(configInt64(j, "session_ttl_minutes", a.session_ttl_minutes));
  a.invite_ttl_hours = static_cast<int>(configInt64(j, "invite_ttl_hours", a.invite_ttl_hours));
  a.bootstrap_username = configString(j, "bootstrap_username", a.bootstrap_username);
  a.bootstrap_password_env =
      configString(j, "bootstrap_password_env", a.bootstrap_password_env);
  a.login_rate_limit_per_minute =
      static_cast<int>(configInt64(j, "login_rate_limit_per_minute", a.login_rate_limit_per_minute));
  a.api_rate_limit_per_minute =
      static_cast<int>(configInt64(j, "api_rate_limit_per_minute", a.api_rate_limit_per_minute));
}

void loadPlugins(const Json::Value& j, PluginsConfig& p) {
  if (!j.isObject()) return;
  p.enabled = configBool(j, "enabled", p.enabled);
  p.slow_hook_warn_ms = static_cast<int>(configInt64(j, "slow_hook_warn_ms", p.slow_hook_warn_ms));
  p.timeout_ms = static_cast<int>(configInt64(j, "timeout_ms", p.timeout_ms));
  p.js_timeout_ms = static_cast<int>(configInt64(j, "js_timeout_ms", p.js_timeout_ms));
  p.circuit_breaker_seconds =
      static_cast<int>(configInt64(j, "circuit_breaker_seconds", p.circuit_breaker_seconds));
  p.error_budget = static_cast<int>(configInt64(j, "error_budget", p.error_budget));
  p.error_budget_window_seconds = static_cast<int>(
      configInt64(j, "error_budget_window_seconds", p.error_budget_window_seconds));
  p.max_quickjs_plugins =
      static_cast<int>(configInt64(j, "max_quickjs_plugins", p.max_quickjs_plugins));
  p.js_memory_mb = static_cast<int>(configInt64(j, "js_memory_mb", p.js_memory_mb));
  p.js_stack_kb = static_cast<int>(configInt64(j, "js_stack_kb", p.js_stack_kb));
  p.js_fetch_timeout_ms =
      static_cast<int>(configInt64(j, "js_fetch_timeout_ms", p.js_fetch_timeout_ms));
  p.plugin_call_max_timeout_ms = static_cast<int>(
      configInt64(j, "plugin_call_max_timeout_ms", p.plugin_call_max_timeout_ms));
  p.max_sockets_per_plugin = static_cast<int>(
      configInt64(j, "max_sockets_per_plugin", p.max_sockets_per_plugin));
  p.kv_max_bytes = static_cast<size_t>(configInt64(j, "kv_max_bytes", p.kv_max_bytes));
  p.timer_poll_ms = static_cast<int>(configInt64(j, "timer_poll_ms", p.timer_poll_ms));
  p.timer_catch_up = configBool(j, "timer_catch_up", p.timer_catch_up);
  p.max_task_attempts = static_cast<int>(configInt64(j, "max_task_attempts", p.max_task_attempts));
  p.route_rate_limit_per_minute = static_cast<int>(
      configInt64(j, "route_rate_limit_per_minute", p.route_rate_limit_per_minute));
  p.route_max_response_bytes =
      static_cast<size_t>(configInt64(j, "route_max_response_bytes", p.route_max_response_bytes));
  p.route_max_body_bytes =
      static_cast<size_t>(configInt64(j, "route_max_body_bytes", p.route_max_body_bytes));
  p.observation_fail_policy =
      configString(j, "observation_fail_policy", p.observation_fail_policy);
  if (p.observation_fail_policy != "fail_open" && p.observation_fail_policy != "fail_closed") {
    throw ConfigError("plugins.observation_fail_policy must be fail_open or fail_closed");
  }
  if (p.js_timeout_ms < 1) throw ConfigError("plugins.js_timeout_ms must be >= 1");
  if (p.plugin_call_max_timeout_ms < 1) {
    throw ConfigError("plugins.plugin_call_max_timeout_ms must be >= 1");
  }
  if (p.max_sockets_per_plugin < 1) {
    throw ConfigError("plugins.max_sockets_per_plugin must be >= 1");
  }
  if (p.circuit_breaker_seconds < 1) {
    throw ConfigError("plugins.circuit_breaker_seconds must be >= 1");
  }
  if (p.error_budget < 1) throw ConfigError("plugins.error_budget must be >= 1");
  if (p.max_quickjs_plugins < 1) throw ConfigError("plugins.max_quickjs_plugins must be >= 1");
  if (p.js_memory_mb < 1) throw ConfigError("plugins.js_memory_mb must be >= 1");
  if (!j.isMember("allow")) return;
  if (!j["allow"].isArray()) throw ConfigError("plugins.allow must be an array");
  for (const auto& item : j["allow"]) {
    if (!item.isObject()) throw ConfigError("plugins.allow entries must be objects");
    PluginsConfig::Entry e;
    e.path = configString(item, "path");
    e.id = configString(item, "id");
    e.factory_id = configString(item, "factory_id", e.factory_id);
    if (item.isMember("sha256") && !item["sha256"].isNull()) {
      // sha256 pins the package digest. A wrong JSON type (number, object,
      // array) must be a config error, not silently skipped pinning.
      if (!item["sha256"].isString()) {
        throw ConfigError("plugins.allow sha256 must be a string");
      }
      e.sha256 = toLower(trim(item["sha256"].asString()));
      if (!e.sha256.empty()) {
        bool hexOk = e.sha256.size() == 64;
        for (char c : e.sha256) {
          if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            hexOk = false;
            break;
          }
        }
        if (!hexOk) {
          throw ConfigError("plugins.allow sha256 must be 64 hex characters");
        }
      }
    }
    if (item.isMember("config")) {
      e.config_json = item["config"].isString() ? item["config"].asString()
                                                : dumpJson(item["config"]);
    }
    e.fail_policy = configString(item, "fail_policy");
    if (!e.fail_policy.empty() && e.fail_policy != "fail_open" &&
        e.fail_policy != "fail_closed") {
      throw ConfigError("plugins.allow fail_policy must be fail_open or fail_closed");
    }
    e.priority = static_cast<int>(configInt64(item, "priority", e.priority));
    e.kind = configString(item, "kind");
    if (item.isMember("granted_capabilities")) {
      const auto& granted = item["granted_capabilities"];
      if (!granted.isArray()) {
        throw ConfigError("plugins.allow granted_capabilities must be an array");
      }
      for (const auto& capability : granted) {
        if (!capability.isString() || !isKnownCapabilityName(capability.asString())) {
          throw ConfigError("plugins.allow granted_capabilities contains an unknown capability");
        }
      }
      e.granted_capabilities = UINT32_MAX;
      e.granted_capabilities_v2 = UINT32_MAX;
    }
    if (item.isMember("granted_capabilities_v2")) {
      if (!item["granted_capabilities_v2"].isUInt()) {
        throw ConfigError("plugins.allow granted_capabilities_v2 must be an unsigned integer");
      }
      e.granted_capabilities_v2 = item["granted_capabilities_v2"].asUInt();
    }
    e.allow_private = configBool(item, "allow_private", e.allow_private);
    if (item.isMember("net_allowlist") && !item["net_allowlist"].isNull()) {
      if (!item["net_allowlist"].isArray()) {
        throw ConfigError("plugins.allow net_allowlist must be an array of host patterns");
      }
      for (const auto& v : item["net_allowlist"]) {
        if (!v.isString()) {
          throw ConfigError("plugins.allow net_allowlist entries must be non-empty strings");
        }
        std::string host = toLower(trim(v.asString()));
        if (host.empty() || !isValidHostPattern(host, /*allowWildcard=*/true)) {
          throw ConfigError("plugins.allow net_allowlist entry is invalid: " + v.asString());
        }
        // "*" is a wildcard over every host; accept it explicitly but make
        // sure the operator sees it in the config validation output.
        if (host == "*") {
          std::fprintf(stderr,
                       "[config] warning: plugins.allow net_allowlist contains '*': "
                       "plugin can reach any host\n");
        }
        e.net_allowlist.push_back(host);
      }
    }
    if (item.isMember("secrets") && !item["secrets"].isNull()) {
      if (!item["secrets"].isArray()) {
        throw ConfigError("plugins.allow secrets must be an array");
      }
      for (const auto& v : item["secrets"]) {
        PluginsConfig::Entry::SecretSpec spec;
        if (v.isString()) {
          spec.name = v.asString();
          if (spec.name.empty()) {
            throw ConfigError("plugins.allow secrets entry name must not be empty");
          }
        } else if (v.isObject()) {
          if (!v.isMember("name") || !v["name"].isString() || v["name"].asString().empty()) {
            throw ConfigError("plugins.allow secrets object requires a non-empty name");
          }
          // Unknown secret-spec fields are rejected: a typo like `host` used
          // to drop the binding silently and widen to the net_allowlist.
          {
            static const char* kSecretKeys[] = {"name", "hosts", "scheme", "schemes"};
            for (const auto& name : v.getMemberNames()) {
              bool known = false;
              for (const char* k : kSecretKeys) {
                if (name == k) {
                  known = true;
                  break;
                }
              }
              if (!known) {
                throw ConfigError("plugins.allow secrets unknown field: " + name);
              }
            }
          }
          spec.name = v["name"].asString();
          if (v.isMember("hosts")) {
            // Explicit null is a misconfiguration, not "no binding": reject.
            if (v["hosts"].isNull() || !v["hosts"].isArray() || v["hosts"].empty()) {
              throw ConfigError("plugins.allow secrets hosts must be a non-empty array of hosts");
            }
            for (const auto& h : v["hosts"]) {
              if (!h.isString() || h.asString().empty()) {
                throw ConfigError(
                    "plugins.allow secrets hosts entries must be non-empty strings");
              }
              std::string host = toLower(trim(h.asString()));
              // Same host syntax as net_allowlist: exact host (including
              // single-label intranet names), leading-dot subdomain suffix
              // with at least one label, or explicit "*".
              if (!isValidHostPattern(host, /*allowWildcard=*/true)) {
                throw ConfigError("plugins.allow secrets hosts entry is invalid: " + h.asString());
              }
              spec.hosts.push_back(host);
            }
          }
          if (v.isMember("scheme")) {
            if (v["scheme"].isNull() || !v["scheme"].isString()) {
              throw ConfigError("plugins.allow secrets scheme must be http or https");
            }
            std::string sc = toLower(trim(v["scheme"].asString()));
            if (sc != "http" && sc != "https") {
              throw ConfigError("plugins.allow secrets scheme must be http or https");
            }
            spec.schemes.push_back(sc);
          }
          if (v.isMember("schemes")) {
            if (v["schemes"].isNull() || !v["schemes"].isArray() || v["schemes"].empty()) {
              throw ConfigError(
                  "plugins.allow secrets schemes must be a non-empty array of http/https");
            }
            for (const auto& sc : v["schemes"]) {
              if (!sc.isString()) {
                throw ConfigError("plugins.allow secrets schemes entries must be http or https");
              }
              std::string s = toLower(trim(sc.asString()));
              if (s != "http" && s != "https") {
                throw ConfigError("plugins.allow secrets schemes entries must be http or https");
              }
              spec.schemes.push_back(s);
            }
          }
        } else {
          throw ConfigError("plugins.allow secrets entries must be strings or objects");
        }
        for (const auto& prev : e.secret_specs) {
          if (prev.name == spec.name) {
            throw ConfigError("plugins.allow duplicate secret spec: " + spec.name);
          }
        }
        e.secrets.push_back(spec.name);
        e.secret_specs.push_back(std::move(spec));
      }
    }
    // Strict allowlist entry: an unknown key (e.g. a typo like `host` instead
    // of `hosts` inside a secret spec) is a configuration error, not a silent
    // widening to the plugin net_allowlist.
    {
      static const char* kAllowedKeys[] = {
          "id", "path", "factory_id", "sha256", "config", "granted_capabilities",
          "granted_capabilities_v2", "fail_policy", "priority", "kind", "net_allowlist",
          "allow_private",
          "secrets", "secret_env_prefix"};
      for (const auto& name : item.getMemberNames()) {
        bool known = false;
        for (const char* k : kAllowedKeys) {
          if (name == k) {
            known = true;
            break;
          }
        }
        if (!known) {
          throw ConfigError("plugins.allow unknown field: " + name);
        }
      }
    }
    e.secret_env_prefix = configString(item, "secret_env_prefix");
    if (e.path.empty()) throw ConfigError("plugins.allow entry requires path");
    {
      auto boundId = [](std::string id) {
        if (id.rfind("ns:", 0) == 0) id = id.substr(3);
        return id;
      };
      std::string myBound = boundId(e.id);
      if (!myBound.empty()) {
        for (const auto& prev : p.entries) {
          if (!boundId(prev.id).empty() && boundId(prev.id) == myBound) {
            throw ConfigError("plugins.allow duplicate id: " + e.id);
          }
        }
      }
    }
    p.entries.push_back(std::move(e));
  }
}

void loadRetention(const Json::Value& j, RetentionConfig& r) {
  if (!j.isObject()) return;
  r.usage_days = static_cast<int>(configInt64(j, "usage_days", r.usage_days));
  r.billing_days = static_cast<int>(configInt64(j, "billing_days", r.billing_days));
  r.audit_days = static_cast<int>(configInt64(j, "audit_days", r.audit_days));
}

} // namespace

void normalizeCompactionFields(Json::Value& j) {
  if (!j.isObject()) return;
  if (!j.isMember("timeout_ms")) {
    if (j.isMember("compact_timeout_ms")) j["timeout_ms"] = j["compact_timeout_ms"];
    else if (j.isMember("summary_timeout_ms")) j["timeout_ms"] = j["summary_timeout_ms"];
  }
  for (const auto* name : {"compact_timeout_ms", "summary_timeout_ms", "max_rounds",
                           "keep_recent_items", "summary_max_chars", "pack_item_max_chars",
                           "pack_total_max_chars", "compact_endpoint_provider"}) {
    j.removeMember(name);
  }
}

void applyCompactionFields(CompactionConfig& cfg, const Json::Value& fields) {
  if (!fields.isObject()) return;
  auto j = fields;
  normalizeCompactionFields(j);
  auto assign = [&](const char* key, auto& value) {
    if (!j.isMember(key)) return;
    const auto& v = j[key];
    using T = std::decay_t<decltype(value)>;
    if constexpr (std::is_same_v<T, int>) {
      if (v.isInt()) { value = v.asInt(); return; }
    } else if constexpr (std::is_same_v<T, bool>) {
      if (v.isBool()) { value = v.asBool(); return; }
    } else if constexpr (std::is_same_v<T, std::string>) {
      if (v.isString()) { value = v.asString(); return; }
    } else {
      if (v.isNumeric()) { value = v.asDouble(); return; }
    }
    throw ConfigError(std::string("Invalid type for session.") + key);
  };
  assign("max_items", cfg.max_items);
  assign("timeout_ms", cfg.timeout_ms);
  assign("max_requests", cfg.max_requests);
  assign("cache_ttl_hours", cfg.cache_ttl_hours);
  assign("native_trigger_enabled", cfg.native_trigger_enabled);
  assign("compact_endpoint_enabled", cfg.compact_endpoint_enabled);
  assign("summary_enabled", cfg.summary_enabled);
  assign("pack_enabled", cfg.pack_enabled);
  assign("compact_endpoint_path", cfg.compact_endpoint_path);
  assign("summary_model", cfg.summary_model);
  assign("summary_provider", cfg.summary_provider);
  assign("summary_prompt", cfg.summary_prompt);
  assign("target_ratio", cfg.target_ratio);
  if (j.isMember("max_ratio") && j["max_ratio"].isNull()) cfg.max_ratio.reset();
  else assign("max_ratio", cfg.max_ratio);
  validateCompactionConfig(cfg);
}

Json::Value compactionFields(const CompactionConfig& cfg) {
  Json::Value j(Json::objectValue);
  j["max_items"] = cfg.max_items;
  j["timeout_ms"] = cfg.timeout_ms;
  j["max_requests"] = cfg.max_requests;
  j["cache_ttl_hours"] = cfg.cache_ttl_hours;
  j["native_trigger_enabled"] = cfg.native_trigger_enabled;
  j["compact_endpoint_enabled"] = cfg.compact_endpoint_enabled;
  j["summary_enabled"] = cfg.summary_enabled;
  j["pack_enabled"] = cfg.pack_enabled;
  j["compact_endpoint_path"] = cfg.compact_endpoint_path;
  j["summary_model"] = cfg.summary_model;
  j["summary_provider"] = cfg.summary_provider;
  j["summary_prompt"] = cfg.summary_prompt;
  j["target_ratio"] = cfg.target_ratio;
  j["max_ratio"] = cfg.max_ratio ? Json::Value(*cfg.max_ratio) : Json::Value();
  return j;
}

void validateCompactionConfig(const CompactionConfig& cfg) {
  validateCompactionConfigImpl(cfg);
}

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

  for (const char* section : {"gateway", "session", "accounting", "admin", "plugins", "retention"}) {
    requireObject(root, section);
  }
  if (root.isMember("ca_bundle_path") && !root["ca_bundle_path"].isString() &&
      !root["ca_bundle_path"].isNull()) {
    throw ConfigError("config.ca_bundle_path must be a string or null");
  }
  if (root.isMember("previous_master_keys") && !root["previous_master_keys"].isArray()) {
    throw ConfigError("config.previous_master_keys must be an array");
  }

  cfg.listen = configString(root, "listen", cfg.listen);
  cfg.port = static_cast<int>(configInt64(root, "port", cfg.port));
  cfg.threads = static_cast<int>(configInt64(root, "threads", cfg.threads));
  cfg.database = configString(root, "database", cfg.database);
  cfg.master_key_env = configString(root, "master_key_env", cfg.master_key_env);
  cfg.master_key_file = configString(root, "master_key_file", cfg.master_key_file);
  cfg.log_level = toLower(configString(root, "log_level", cfg.log_level));
  cfg.insecure_skip_tls_verify =
      configBool(root, "insecure_skip_tls_verify", cfg.insecure_skip_tls_verify);
  cfg.migrations_dir = configString(root, "migrations_dir", cfg.migrations_dir);
  cfg.release_reservations_on_start =
      configBool(root, "release_reservations_on_start", cfg.release_reservations_on_start);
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
  if (root["session"].isObject()) {
    static const char* kRetired[] = {"compaction_threshold_tokens", "keep_recent_tokens",
                                     "summary_snippet_chars"};
    for (const char* key : kRetired) {
      if (root["session"].isMember(key)) {
        std::string dotted = std::string("session.") + key;
        cfg.deprecated_keys.push_back(dotted);
        std::fprintf(stderr,
                     "[config] warning: %s is deprecated and ignored; compaction now "
                     "triggers by IR item count (session.max_items)\n",
                     dotted.c_str());
      }
    }
  }
  cfg.accounting.default_currency =
      configString(root["accounting"], "default_currency", cfg.accounting.default_currency);
  cfg.accounting.catalog_url =
      configString(root["accounting"], "catalog_url", cfg.accounting.catalog_url);
  loadAdmin(root["admin"], cfg.admin);
  loadPlugins(root["plugins"], cfg.plugins);
  loadRetention(root["retention"], cfg.retention);

  // Report unrecognised keys (typos were previously ignored silently).
  warnUnknownKeys(root,
                  {"listen", "port", "threads", "database", "master_key_env",
                   "master_key_file", "log_level", "insecure_skip_tls_verify",
                   "migrations_dir", "release_reservations_on_start", "ca_bundle_path",
                   "previous_master_keys", "gateway", "session", "accounting", "admin",
                   "plugins", "retention"},
                  "", cfg.unknown_keys);
  warnUnknownKeys(root["gateway"],
                  {"max_request_bytes", "max_buffer_bytes", "max_upstream_chunk_bytes",
                   "max_upstream_response_bytes", "connect_timeout_ms", "request_timeout_ms",
                   "ttft_timeout_ms", "idle_timeout_ms", "worker_threads",
                   "max_concurrent_global", "max_concurrent_per_user", "default_max_attempts",
                   "retry_backoff_ms", "retry_backoff_multiplier", "retry_max_backoff_ms",
                   "protocol_failure_ttl_seconds", "capability_marker_ttl_seconds",
                   "default_output_tokens", "reserve_floor_micros", "cooldown_seconds",
                   "cooldown_max_seconds", "key_max_consecutive_failures",
                   "allow_ws_http_fallback", "max_sse_queue_chunks"},
                  "gateway.", cfg.unknown_keys);
  warnUnknownKeys(root["session"],
                  {"enabled", "ttl_hours", "cleanup_interval_seconds", "max_items",
                   "target_ratio", "max_ratio", "timeout_ms", "max_requests",
                   "keep_recent_items", "native_trigger_enabled", "compact_endpoint_enabled",
                   "compact_endpoint_path", "compact_endpoint_provider", "summary_enabled",
                   "summary_model", "summary_provider", "summary_prompt", "summary_max_chars",
                   "pack_enabled", "pack_item_max_chars", "pack_total_max_chars",
                   "cache_ttl_hours", "summary_timeout_ms", "compact_timeout_ms",
                   "max_rounds",
                   // retired keys are accepted and explicitly ignored
                   "compaction_threshold_tokens", "keep_recent_tokens", "summary_snippet_chars"},
                  "session.", cfg.unknown_keys);
  warnUnknownKeys(root["accounting"], {"default_currency", "catalog_url"}, "accounting.",
                  cfg.unknown_keys);
  warnUnknownKeys(root["admin"],
                  {"session_ttl_minutes", "invite_ttl_hours", "bootstrap_username",
                   "bootstrap_password_env", "login_rate_limit_per_minute",
                   "api_rate_limit_per_minute"},
                  "admin.", cfg.unknown_keys);
  warnUnknownKeys(root["plugins"],
                  {"enabled", "slow_hook_warn_ms", "timeout_ms", "js_timeout_ms",
                   "circuit_breaker_seconds", "error_budget", "error_budget_window_seconds",
                   "max_quickjs_plugins", "js_memory_mb", "js_stack_kb", "js_fetch_timeout_ms",
                   "plugin_call_max_timeout_ms", "max_sockets_per_plugin", "kv_max_bytes",
                   "timer_poll_ms", "timer_catch_up", "max_task_attempts",
                   "route_rate_limit_per_minute", "route_max_response_bytes",
                   "route_max_body_bytes", "observation_fail_policy", "allow"},
                  "plugins.", cfg.unknown_keys);
  warnUnknownKeys(root["retention"], {"usage_days", "billing_days", "audit_days"},
                  "retention.", cfg.unknown_keys);
  if (root["plugins"]["allow"].isArray()) {
    for (const auto& item : root["plugins"]["allow"]) {
      if (!item.isObject()) continue;
      warnUnknownKeys(item,
                      {"id", "path", "factory_id", "sha256", "config", "granted_capabilities",
                       "granted_capabilities_v2", "fail_policy", "priority", "kind", "net_allowlist", "allow_private",
                       "secrets", "secret_env_prefix"},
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
  if (cfg.gateway.max_request_bytes < 1024 ||
      cfg.gateway.max_request_bytes > 64 * 1024 * 1024) {
    throw ConfigError("gateway.max_request_bytes must be in 1024..67108864");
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
  if (cfg.gateway.default_max_attempts < 1 || cfg.gateway.default_max_attempts > 20) {
    throw ConfigError("gateway.default_max_attempts must be in 1..20");
  }
  if (cfg.gateway.retry_backoff_ms < 0 || cfg.gateway.retry_backoff_ms > 600000) {
    throw ConfigError("gateway.retry_backoff_ms must be in 0..600000");
  }
  if (cfg.gateway.retry_backoff_multiplier < 1.0 || cfg.gateway.retry_backoff_multiplier > 10.0) {
    throw ConfigError("gateway.retry_backoff_multiplier must be in 1..10");
  }
  if (cfg.gateway.retry_max_backoff_ms < 0 || cfg.gateway.retry_max_backoff_ms > 600000) {
    throw ConfigError("gateway.retry_max_backoff_ms must be in 0..600000");
  }
  if (cfg.gateway.protocol_failure_ttl_seconds < 1 ||
      cfg.gateway.protocol_failure_ttl_seconds > 86400) {
    throw ConfigError("gateway.protocol_failure_ttl_seconds must be in 1..86400");
  }
  if (cfg.gateway.capability_marker_ttl_seconds < 1 ||
      cfg.gateway.capability_marker_ttl_seconds > 2592000) {
    throw ConfigError("gateway.capability_marker_ttl_seconds must be in 1..2592000");
  }
  if (cfg.session.ttl_hours < 1) throw ConfigError("session.ttl_hours must be >= 1");
  try {
    validateCompactionConfig(cfg.session.compaction);
  } catch (const ConfigError& e) {
    throw ConfigError(std::string(e.what()));
  }
  if (cfg.admin.session_ttl_minutes < 1) {
    throw ConfigError("admin.session_ttl_minutes must be >= 1");
  }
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
  if (ca_bundle_path) root["ca_bundle_path"] = *ca_bundle_path;
  if (!migrations_dir.empty()) root["migrations_dir"] = migrations_dir;
  Json::Value previous(Json::arrayValue);
  for (const auto& key : previous_master_keys) previous.append(key);
  root["previous_master_keys"] = previous;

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
  gw["retry_backoff_ms"] = gateway.retry_backoff_ms;
  gw["retry_backoff_multiplier"] = gateway.retry_backoff_multiplier;
  gw["retry_max_backoff_ms"] = gateway.retry_max_backoff_ms;
  gw["protocol_failure_ttl_seconds"] = gateway.protocol_failure_ttl_seconds;
  gw["capability_marker_ttl_seconds"] = gateway.capability_marker_ttl_seconds;
  gw["default_output_tokens"] = gateway.default_output_tokens;
  gw["reserve_floor_micros"] = static_cast<Json::Int64>(gateway.reserve_floor_micros);
  gw["cooldown_seconds"] = gateway.cooldown_seconds;
  gw["cooldown_max_seconds"] = gateway.cooldown_max_seconds;
  gw["key_max_consecutive_failures"] = gateway.key_max_consecutive_failures;
  gw["allow_ws_http_fallback"] = gateway.allow_ws_http_fallback;
  gw["max_sse_queue_chunks"] = gateway.max_sse_queue_chunks;
  root["gateway"] = gw;

  Json::Value sess = compactionFields(session.compaction);
  sess["enabled"] = session.enabled;
  sess["ttl_hours"] = session.ttl_hours;
  sess["cleanup_interval_seconds"] = session.cleanup_interval_seconds;
  root["session"] = sess;

  root["accounting"]["default_currency"] = accounting.default_currency;
  root["accounting"]["catalog_url"] = accounting.catalog_url;
  root["admin"]["session_ttl_minutes"] = admin.session_ttl_minutes;
  root["admin"]["invite_ttl_hours"] = admin.invite_ttl_hours;
  root["admin"]["bootstrap_username"] = admin.bootstrap_username;
  root["admin"]["bootstrap_password_env"] = admin.bootstrap_password_env;
  root["admin"]["login_rate_limit_per_minute"] = admin.login_rate_limit_per_minute;
  root["admin"]["api_rate_limit_per_minute"] = admin.api_rate_limit_per_minute;
  root["plugins"]["enabled"] = plugins.enabled;
  root["plugins"]["slow_hook_warn_ms"] = plugins.slow_hook_warn_ms;
  root["plugins"]["timeout_ms"] = plugins.timeout_ms;
  root["plugins"]["js_timeout_ms"] = plugins.js_timeout_ms;
  root["plugins"]["plugin_call_max_timeout_ms"] = plugins.plugin_call_max_timeout_ms;
  root["plugins"]["max_sockets_per_plugin"] = plugins.max_sockets_per_plugin;
  root["plugins"]["circuit_breaker_seconds"] = plugins.circuit_breaker_seconds;
  root["plugins"]["error_budget"] = plugins.error_budget;
  root["plugins"]["max_quickjs_plugins"] = plugins.max_quickjs_plugins;
  root["plugins"]["observation_fail_policy"] = plugins.observation_fail_policy;
  root["retention"]["usage_days"] = retention.usage_days;
  root["retention"]["billing_days"] = retention.billing_days;
  root["retention"]["audit_days"] = retention.audit_days;
  return root;
}

void validateRuntimeConfig(const Config& cfg) {
  if (cfg.gateway.max_request_bytes < 1024 ||
      cfg.gateway.max_request_bytes > 64 * 1024 * 1024) {
    throw ConfigError("gateway.max_request_bytes must be in 1024..67108864");
  }
  if (cfg.gateway.max_buffer_bytes < 4096) {
    throw ConfigError("gateway.max_buffer_bytes must be >= 4096");
  }
  if (cfg.gateway.max_sse_queue_chunks < 1 || cfg.gateway.max_sse_queue_chunks > 1000000) {
    throw ConfigError("gateway.max_sse_queue_chunks must be in 1..1000000");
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
  if (cfg.gateway.default_max_attempts < 1 || cfg.gateway.default_max_attempts > 20) {
    throw ConfigError("gateway.default_max_attempts must be in 1..20");
  }
  if (cfg.gateway.retry_backoff_ms < 0 || cfg.gateway.retry_backoff_ms > 600000) {
    throw ConfigError("gateway.retry_backoff_ms must be in 0..600000");
  }
  if (cfg.gateway.retry_backoff_multiplier < 1.0 || cfg.gateway.retry_backoff_multiplier > 10.0) {
    throw ConfigError("gateway.retry_backoff_multiplier must be in 1..10");
  }
  if (cfg.gateway.retry_max_backoff_ms < 0 || cfg.gateway.retry_max_backoff_ms > 600000) {
    throw ConfigError("gateway.retry_max_backoff_ms must be in 0..600000");
  }
  if (cfg.gateway.protocol_failure_ttl_seconds < 1 ||
      cfg.gateway.protocol_failure_ttl_seconds > 86400) {
    throw ConfigError("gateway.protocol_failure_ttl_seconds must be in 1..86400");
  }
  if (cfg.gateway.capability_marker_ttl_seconds < 1 ||
      cfg.gateway.capability_marker_ttl_seconds > 2592000) {
    throw ConfigError("gateway.capability_marker_ttl_seconds must be in 1..2592000");
  }
  if (cfg.session.ttl_hours < 1) throw ConfigError("session.ttl_hours must be >= 1");
  validateCompactionConfig(cfg.session.compaction);
  if (cfg.admin.session_ttl_minutes < 1) {
    throw ConfigError("admin.session_ttl_minutes must be >= 1");
  }
  if (cfg.plugins.timeout_ms < 1) throw ConfigError("plugins.timeout_ms must be >= 1");
  if (cfg.plugins.js_timeout_ms < 1) throw ConfigError("plugins.js_timeout_ms must be >= 1");
  if (cfg.plugins.plugin_call_max_timeout_ms < 1) {
    throw ConfigError("plugins.plugin_call_max_timeout_ms must be >= 1");
  }
  if (cfg.plugins.max_sockets_per_plugin < 1) {
    throw ConfigError("plugins.max_sockets_per_plugin must be >= 1");
  }
  if (cfg.plugins.circuit_breaker_seconds < 1) {
    throw ConfigError("plugins.circuit_breaker_seconds must be >= 1");
  }
  if (cfg.plugins.error_budget < 1) throw ConfigError("plugins.error_budget must be >= 1");
  if (cfg.plugins.max_quickjs_plugins < 1) {
    throw ConfigError("plugins.max_quickjs_plugins must be >= 1");
  }
  if (cfg.plugins.js_memory_mb < 1) throw ConfigError("plugins.js_memory_mb must be >= 1");
  if (cfg.log_level != "debug" && cfg.log_level != "info" && cfg.log_level != "warn" &&
      cfg.log_level != "error") {
    throw ConfigError("log_level must be debug|info|warn|error");
  }
}

void applyRuntimeConfigFields(Config& cfg, const Json::Value& fields) {
  if (!fields.isObject()) throw ConfigError("runtime config must be a JSON object");
  for (const auto& name : fields.getMemberNames()) {
    if (name == "listen" || name == "port" || name == "threads" || name == "database" ||
        name == "master_key_env" || name == "master_key_file" ||
        name == "previous_master_keys" || name == "migrations_dir" ||
        name == "release_reservations_on_start") {
      throw ConfigError("startup-only config key cannot be changed at runtime: " + name);
    }
  }
  cfg.log_level = toLower(configString(fields, "log_level", cfg.log_level));
  if (fields.isMember("ca_bundle_path")) {
    if (fields["ca_bundle_path"].isNull() ||
        (fields["ca_bundle_path"].isString() && fields["ca_bundle_path"].asString().empty())) {
      cfg.ca_bundle_path.reset();
    } else {
      cfg.ca_bundle_path = configString(fields, "ca_bundle_path", "");
    }
  }
  cfg.insecure_skip_tls_verify =
      configBool(fields, "insecure_skip_tls_verify", cfg.insecure_skip_tls_verify);

  Json::Value gateway = fields["gateway"];
  if (gateway.isObject() && gateway.isMember("worker_threads")) {
    throw ConfigError("gateway.worker_threads is startup-only");
  }
  loadGateway(gateway, cfg.gateway);
  loadSession(fields["session"], cfg.session);
  if (fields["accounting"].isObject()) {
    cfg.accounting.default_currency =
        configString(fields["accounting"], "default_currency", cfg.accounting.default_currency);
    cfg.accounting.catalog_url =
        configString(fields["accounting"], "catalog_url", cfg.accounting.catalog_url);
  }
  Json::Value admin = fields["admin"];
  if (admin.isObject()) {
    if (admin.isMember("bootstrap_username") || admin.isMember("bootstrap_password_env")) {
      throw ConfigError("admin bootstrap settings are startup-only");
    }
    loadAdmin(admin, cfg.admin);
  }
  Json::Value plugins = fields["plugins"];
  if (plugins.isObject() && plugins.isMember("allow")) {
    throw ConfigError("plugins.allow is startup-only");
  }
  loadPlugins(plugins, cfg.plugins);
  loadRetention(fields["retention"], cfg.retention);
  validateRuntimeConfig(cfg);
}

Json::Value runtimeConfigFields(const Config& cfg) {
  Json::Value root = cfg.toJson();
  root.removeMember("listen");
  root.removeMember("port");
  root.removeMember("threads");
  root.removeMember("database");
  root.removeMember("master_key_env");
  root.removeMember("master_key_file");
  root.removeMember("migrations_dir");
  root.removeMember("previous_master_keys");
  root.removeMember("release_reservations_on_start");
  root["ca_bundle_path"] = cfg.ca_bundle_path.value_or("");
  root["gateway"].removeMember("worker_threads");
  root["admin"].removeMember("bootstrap_username");
  root["admin"].removeMember("bootstrap_password_env");
  root["plugins"].removeMember("allow");
  root["plugins"]["js_memory_mb"] = cfg.plugins.js_memory_mb;
  root["plugins"]["js_stack_kb"] = cfg.plugins.js_stack_kb;
  root["plugins"]["js_fetch_timeout_ms"] = cfg.plugins.js_fetch_timeout_ms;
  root["plugins"]["error_budget_window_seconds"] = cfg.plugins.error_budget_window_seconds;
  root["plugins"]["kv_max_bytes"] = static_cast<Json::UInt64>(cfg.plugins.kv_max_bytes);
  root["plugins"]["timer_poll_ms"] = cfg.plugins.timer_poll_ms;
  root["plugins"]["timer_catch_up"] = cfg.plugins.timer_catch_up;
  root["plugins"]["max_task_attempts"] = cfg.plugins.max_task_attempts;
  root["plugins"]["route_rate_limit_per_minute"] = cfg.plugins.route_rate_limit_per_minute;
  root["plugins"]["route_max_response_bytes"] =
      static_cast<Json::UInt64>(cfg.plugins.route_max_response_bytes);
  root["plugins"]["route_max_body_bytes"] =
      static_cast<Json::UInt64>(cfg.plugins.route_max_body_bytes);
  return root;
}

} // namespace mr
