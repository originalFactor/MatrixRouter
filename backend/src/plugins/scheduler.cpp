#include "plugins/scheduler.h"

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "app/app_state.h"
#include "app/log.h"
#include "matrixrouter/audit/store.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/plugins/plugin_store.h"
#include "matrixrouter/plugins/redact.h"
#include "matrixrouter/provider/config.h"
#include "matrixrouter/provider/store.h"

namespace mr {
namespace {

std::optional<ProviderKey> firstActiveKey(AppState& state, const std::string& accountId) {
  for (const auto& k : state.providers->listKeys(accountId)) {
    if (k.status == "active") return k;
  }
  return std::nullopt;
}

std::string firstActiveKeyId(AppState& state, const std::string& accountId) {
  auto key = firstActiveKey(state, accountId);
  return key ? key->id : std::string();
}

// Builds the task payload snapshot from an account's task_config (new model;
// legacy nonsecret_config.sidecar/checkin/balance is read as fallback).
Json::Value buildTaskPayload(AppState& state, const ProviderAccount& account,
                             const ProviderTemplate& tpl, const std::string& taskType) {
  Json::Value cfg(Json::objectValue);
  if (!tryParseJson(account.taskConfigJson, cfg) || !cfg.isObject() || cfg.empty()) {
    tryParseJson(account.nonsecretConfigJson, cfg);
  }
  const Json::Value* cfgNode = nullptr;
  if (cfg.isObject() && cfg["sidecar"].isObject() && cfg["sidecar"][taskType].isObject()) {
    cfgNode = &cfg["sidecar"][taskType];
  } else if (cfg.isObject() && cfg[taskType].isObject()) {
    cfgNode = &cfg[taskType];
  }
  auto key = firstActiveKey(state, account.id);
  std::string effectiveProtocol = tpl.protocol;
  std::string effectiveBaseUrl = tpl.baseUrl;
  std::string effectiveAuth = tpl.authStyle.empty() ? "bearer" : tpl.authStyle;
  if (key) {
    EffectiveProviderConfig eff;
    bool resolved = false;
    try {
      auto catalog = getProviderCatalog(*state.db, state.cfg);
      auto it = catalog->keys.find(key->id);
      if (it != catalog->keys.end()) {
        eff = it->second;
        resolved = true;
      }
    } catch (...) {
      resolved = false;
    }
    if (!resolved) {
      try {
        resolved = resolveEffectiveProviderConfig(*state.db, state.cfg, account.id, key->id, eff);
      } catch (...) {
        resolved = false;
      }
    }
    if (resolved) {
      if (!eff.protocols.empty()) {
        Protocol wire;
        if (parseProtocolChoice(eff.protocols.front(), wire))
          effectiveProtocol = protocolName(wire);
        else effectiveProtocol = eff.protocols.front();
      }
      if (!eff.baseUrls.empty()) effectiveBaseUrl = eff.baseUrls.front();
      if (!eff.authStyle.empty()) effectiveAuth = eff.authStyle;
    }
  }
  if (trim(effectiveBaseUrl).empty()) {
    if (!account.baseUrls.empty()) effectiveBaseUrl = account.baseUrls.front();
    else if (!account.endpoint.empty()) effectiveBaseUrl = account.endpoint;
  }
  Json::Value snapshot(Json::objectValue);
  snapshot["task_type"] = taskType;
  snapshot["account_id"] = account.id;
  snapshot["provider_id"] = account.id;
  snapshot["key_id"] = key ? key->id : std::string();
  snapshot["provider_key_id"] = key ? key->id : std::string();
  snapshot["auth_style"] = effectiveAuth;
  // Legacy key names are kept for compatibility; values are the candidate's
  // actual effective outbound protocol and base URL (never secret material).
  snapshot["template_protocol"] = effectiveProtocol;
  snapshot["template_base_url"] = redactUrlForPlugin(effectiveBaseUrl);
  snapshot["inbound_protocol"] = effectiveProtocol;
  snapshot["outbound_protocol"] = effectiveProtocol;
  if (cfgNode) {
    const Json::Value& n = *cfgNode;
    if (n["url"].isString()) snapshot["url"] = redactUrlForPlugin(n["url"].asString());
    if (n["method"].isString()) snapshot["method"] = n["method"];
    if (n["headers"].isObject()) {
      Json::Value sh(Json::objectValue);
      for (const auto& name : n["headers"].getMemberNames()) {
        if (isSecretName(toLower(name))) continue;
        sh[name] = n["headers"][name];
      }
      snapshot["headers"] = sh;
    }
    if (n["body"].isObject() || n["body"].isString()) {
      if (n["body"].isString()) {
        // Body may embed a URL with credential query params; redact those.
        std::string b = redactUrlForPlugin(n["body"].asString());
        snapshot["body"] = b;
      } else {
        Json::Value sb(Json::objectValue);
        for (const auto& name : n["body"].getMemberNames()) {
          if (isSecretName(toLower(name))) continue;
          const auto& v = n["body"][name];
          if (v.isString()) sb[name] = redactUrlForPlugin(v.asString());
          else sb[name] = v;
        }
        snapshot["body"] = sb;
      }
    }
    if (n["response_path"].isString()) snapshot["response_path"] = n["response_path"];
    if (n["scale"].isNumeric()) snapshot["scale"] = n["scale"];
    if (n["currency"].isString()) snapshot["currency"] = n["currency"];
  }
  if (!snapshot.isMember("url")) {
    throw ApiError(400, "plugin_config_missing",
                   "Account task_config." + taskType + ".url is required");
  }
  std::string url = snapshot["url"].asString();
  if (!startsWith(url, "http://") && !startsWith(url, "https://")) {
    throw ApiError(400, "invalid_url", "plugin task url must be http(s)");
  }
  // Deep redaction of the whole snapshot: nested header/body values may embed
  // credential-bearing URLs, and nested objects may carry credential-named
  // fields that the top-level scan above does not see. Preserve the scheduler
  // metadata keys (provider_key_id is an opaque id, not a secret) so
  // runPluginTask can still resolve the provider key after redaction.
  Json::Value redacted = redactJsonForPlugin(snapshot);
  if (redacted.isObject()) {
    // Restore metadata whose name contains a credential word (so the deep
    // redaction nulled it) but which the plugin needs and which is not secret
    // (provider_key_id is an opaque key id). url/template_base_url values are
    // already redacted above and survive because their names are not
    // credential words.
    for (const char* key : {"provider_key_id", "key_id", "provider_id", "auth_style",
                            "task_type", "account_id", "template_protocol",
                            "inbound_protocol", "outbound_protocol"}) {
      if (snapshot.isMember(key)) redacted[key] = snapshot[key];
    }
  }
  return redacted;
}

void applyTaskOutcome(AppState& state, const PluginTask& task, const PluginTaskOutcome& outcome) {
  if (!outcome.ok) return;
  auto account = state.providers->getAccount(task.accountId);
  if (!account) return;
  std::optional<int64_t> balanceMicros;
  std::string currency;
  std::string lastCheckin;
  std::string lastBalance;
  if (outcome.result.isObject()) {
    if (outcome.result.isMember("balance_micros") && outcome.result["balance_micros"].isNumeric()) {
      balanceMicros = outcome.result["balance_micros"].asInt64();
      lastBalance = nowIso();
    }
    if (outcome.result.isMember("currency") && outcome.result["currency"].isString()) {
      currency = outcome.result["currency"].asString();
    }
    if (outcome.result.isMember("checked_in") && outcome.result["checked_in"].isBool() &&
        outcome.result["checked_in"].asBool()) {
      lastCheckin = nowIso();
    }
  }
  if (balanceMicros || !currency.empty() || !lastCheckin.empty() || !lastBalance.empty()) {
    state.providers->updateAccountHealth(task.accountId, balanceMicros, currency, lastCheckin,
                                         lastBalance);
  }
}

} // namespace

std::string enqueuePluginTask(AppState& state, const std::string& accountId,
                              const std::string& type, const std::string& actorId,
                              const std::string& customIdempotencyKey,
                              const std::string& pluginId) {
  if (type != "checkin" && type != "balance") {
    throw ApiError(400, "invalid_argument", "Task type must be checkin or balance");
  }
  auto account = state.providers->getAccount(accountId);
  if (!account) throw ApiError(404, "account_not_found", "Provider account not found");
  auto tpl = state.providers->getTemplate(account->templateId);
  if (!tpl) throw ApiError(404, "template_not_found", "Provider template not found");
  std::string keyId = firstActiveKeyId(state, accountId);
  if (keyId.empty()) {
    throw ApiError(400, "provider_key_required", "Provider account has no active key");
  }
  if (!state.plugins || !state.plugins->hasTaskHandler(type)) {
    throw ApiError(404, "plugin_task_unavailable",
                   "No plugin is loaded that can handle plugin tasks");
  }
  Json::Value snapshot = buildTaskPayload(state, *account, *tpl, type);
  std::string targetPlugin = pluginId;
  if (targetPlugin.empty()) {
    // No implicit fallback: the task must name the plugin that will receive the
    // account's provider key. When exactly one plugin can handle the task type
    // it is inferred; otherwise the caller must pass pluginId explicitly.
    targetPlugin = state.plugins->taskPluginId(type);
    if (targetPlugin.empty()) {
      throw ApiError(400, "plugin_id_required",
                     "Multiple plugins handle plugin tasks; specify plugin_id");
    }
  }
  std::string idem = type + ":" + accountId + ":" +
                     (customIdempotencyKey.empty() ? newId() : customIdempotencyKey);
  // PluginTaskStore lives in PluginManager's Impl; expose via appState helper.
  std::string taskId = state.pluginTasks->enqueue(targetPlugin, accountId, type, idem,
                                                  dumpJson(snapshot), nowIso(),
                                                  state.cfg.plugins.max_task_attempts);
  Json::Value detail(Json::objectValue);
  detail["type"] = type;
  detail["account_id"] = accountId;
  state.audit->record("admin", actorId.empty() ? "admin" : actorId, "plugin_task_enqueued",
                      "plugin_task", taskId, dumpJson(detail));
  return taskId;
}

void runPluginTaskScheduler(AppState& state) {
  if (!state.plugins || !state.pluginTasks) return;
  // 1. Run due queued tasks.
  int budget = 8;
  while (budget-- > 0) {
    auto task = state.pluginTasks->claim("plugin-scheduler", 60);
    if (!task) break;
    PluginTaskContext ctx;
    ctx.pluginId = task->pluginId;
    ctx.taskId = task->id;
    ctx.taskType = task->taskType;
    ctx.accountId = task->accountId;
    ctx.requestSnapshot = Json::Value(Json::objectValue);
    tryParseJson(task->payloadJson, ctx.requestSnapshot);
    if (ctx.providerKeyId.empty() && ctx.requestSnapshot.isObject() &&
        ctx.requestSnapshot["provider_key_id"].isString()) {
      ctx.providerKeyId = ctx.requestSnapshot["provider_key_id"].asString();
    }
    if (ctx.requestSnapshot.isObject() && ctx.requestSnapshot["auth_style"].isString()) {
      ctx.authStyle = ctx.requestSnapshot["auth_style"].asString();
    }
    if (!ctx.providerKeyId.empty()) {
      auto pk = state.providers->getKey(ctx.providerKeyId);
      if (pk) {
        try {
          ctx.providerKey = state.masterKey->decrypt(pk->keyCiphertext);
        } catch (...) {
          ctx.providerKey.clear();
        }
      }
    }
    PluginTaskOutcome outcome;
    try {
      // Executes on the plugin's JS worker thread (blocking wait here).
      outcome = state.plugins->runPluginTask(ctx);
    } catch (const std::exception& e) {
      outcome.ok = false;
      outcome.retryable = true;
      outcome.error = std::string("task execution error: ") + e.what();
    }
    if (outcome.ok) {
      applyTaskOutcome(state, *task, outcome);
    }
    state.pluginTasks->completeTask(task->id, outcome.ok, outcome.retryable,
                                    dumpJson(outcome.result), outcome.error);
    if (!outcome.ok && !outcome.error.empty()) {
      logWarn("plugin task " + task->id + " failed: " + sanitizeForLog(outcome.error, 200));
    }
  }

  // 2. Periodic account scanning: enqueue tasks from nonsecret_config's
  //    checkin/balance config with interval_minutes bucket de-duplication
  //    (same rule the removed sidecar scheduler used).
  if (!state.cfg.plugins.enabled) return;
  std::string now = nowIso();
  int64_t nowMs = mr::nowMs();
  for (const auto& account : state.providers->listAccounts()) {
    if (account.status != "active") continue;
    Json::Value cfg;
    if (!tryParseJson(account.taskConfigJson, cfg) || !cfg.isObject() || cfg.empty()) {
      if (!tryParseJson(account.nonsecretConfigJson, cfg) || !cfg.isObject()) continue;
    }
    const Json::Value* sc = cfg["sidecar"].isObject() ? &cfg["sidecar"] : &cfg;
    for (const std::string taskType : {"checkin", "balance"}) {
      const Json::Value& typeCfg = (*sc)[taskType];
      if (!typeCfg.isObject() || !jsonBool(typeCfg, "enabled", false) ||
          !typeCfg["url"].isString()) {
        continue;
      }
      int intervalMinutes = static_cast<int>(jsonInt64(typeCfg, "interval_minutes", 0));
      if (intervalMinutes < 1) intervalMinutes = 360;
      int64_t intervalMs = static_cast<int64_t>(intervalMinutes) * 60 * 1000;
      int64_t bucket = nowMs / intervalMs;
      bool already = false;
      for (const auto& t : state.pluginTasks->listTasks(200, "", "")) {
        if (t.accountId != account.id || t.taskType != taskType) continue;
        if (t.status == "pending" || t.status == "running") {
          already = true;
          break;
        }
        if (t.idempotencyKey.find(":" + std::to_string(bucket)) != std::string::npos) {
          already = true;
          break;
        }
      }
      if (already) continue;
      auto tpl = state.providers->getTemplate(account.templateId);
      if (!tpl) continue;
      if (firstActiveKeyId(state, account.id).empty()) continue;
      Json::Value snapshot;
      try {
        snapshot = buildTaskPayload(state, account, *tpl, taskType);
      } catch (const std::exception&) {
        continue;
      }
      // The task must name the plugin that will receive the account's provider
      // key; when exactly one plugin handles the task type it is inferred,
      // otherwise the periodic scan skips (no implicit fallback).
      std::string targetPlugin = state.plugins ? state.plugins->taskPluginId(taskType)
                                               : std::string();
      if (targetPlugin.empty()) continue;
      std::string idem = taskType + ":" + account.id + ":" + std::to_string(bucket);
      try {
        std::string taskId = state.pluginTasks->enqueue(targetPlugin, account.id, taskType,
                                                        idem, dumpJson(snapshot), now, 5);
        Json::Value detail(Json::objectValue);
        detail["type"] = taskType;
        detail["account_id"] = account.id;
        state.audit->record("system", "scheduler", "plugin_task_enqueued", "plugin_task", taskId,
                            dumpJson(detail));
      } catch (const ApiError&) {
        // duplicate bucket task already exists
      }
    }
  }
}

} // namespace mr
