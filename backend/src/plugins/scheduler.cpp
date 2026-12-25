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

const Json::Value& taskRoot(const Json::Value& config) {
  return config.isObject() && config["sidecar"].isObject() ? config["sidecar"] : config;
}

std::string credentialContext(const std::string& account, const std::string& type,
                              const std::string& plugin) {
  return "provider_task:" + account + ":" + type + ":" + plugin;
}

std::string providerKeyTaskContext(const std::string& keyId) {
  return "provider_key_task:" + keyId;
}

Json::Value readCredentials(AppState& state, const Json::Value& action,
                            const std::string& context) {
  Json::Value values(Json::objectValue);
  if (action.isObject() && action["_sealed"].isString()) {
    if (!tryParseJson(state.masterKey->decrypt(action["_sealed"].asString(), context), values) ||
        !values.isObject()) throw ApiError(500, "task_credentials_invalid", "Invalid credentials");
  }
  return values;
}

void validateCredentials(const Json::Value& fields, const Json::Value& values) {
  if (!fields.isArray())
    throw ApiError(400, "plugin_task_unavailable", "Plugin has no form for this task");
  for (const auto& field : fields) {
    auto name = field["name"].asString();
    if (jsonBool(field, "required", false) && trim(jsonString(values, name.c_str())).empty())
      throw ApiError(400, "credential_required", "Required credential: " + name);
  }
  for (const auto& name : values.getMemberNames()) {
    if (std::none_of(fields.begin(), fields.end(), [&](const auto& field) {
          return field["name"].asString() == name;
        })) throw ApiError(400, "invalid_credential", "Unknown task credential");
  }
  for (const auto& field : fields) {
    if (!field.isObject() || !field["type"].isString() || field["type"].asString() != "enum")
      continue;
    const auto name = field["name"].asString();
    if (!values.isMember(name) || !values[name].isString() || values[name].asString().empty())
      continue;
    bool found = false;
    for (const auto& option : field["options"]) {
      const auto value = option.isString() ? option.asString() : jsonString(option, "value");
      if (value == values[name].asString()) {
        found = true;
        break;
      }
    }
    if (!found) throw ApiError(400, "invalid_credential", "Invalid enum value: " + name);
  }
}

Json::Value readProviderKeyTaskConfig(AppState& state, const ProviderKey& key,
                                      const std::string& ciphertext) {
  Json::Value cfg(Json::objectValue);
  if (!ciphertext.empty() &&
      (!tryParseJson(state.masterKey->decrypt(ciphertext, providerKeyTaskContext(key.id)), cfg) ||
       !cfg.isObject())) {
    throw ApiError(500, "key_task_config_invalid", "Invalid provider key task configuration");
  }
  return cfg;
}

const Json::Value& providerKeyTaskCredentials(const Json::Value& cfg,
                                              const std::string& type) {
  static const Json::Value empty(Json::objectValue);
  if (!cfg[type].isObject() || !cfg[type]["credentials"].isObject()) return empty;
  return cfg[type]["credentials"];
}

std::string keyTaskPlugin(AppState& state, const ProviderKey& key, const std::string& type) {
  auto account = state.providers->getAccount(key.accountId);
  if (!account) throw ApiError(400, "account_not_found", "Provider account not found");
  Json::Value cfg;
  if (!tryParseJson(account->taskConfigJson, cfg) || !cfg.isObject()) return {};
  return jsonString(taskRoot(cfg)[type], "plugin_id");
}

std::string buildProviderKeyTaskConfigImpl(AppState& state, const ProviderKey& key,
                                           const std::string& previousCiphertext,
                                           const std::string& configJson) {
  Json::Value input;
  if (!tryParseJson(configJson, input) || !input.isObject())
    throw ApiError(400, "invalid_argument", "task_config must be an object");
  Json::Value cfg = readProviderKeyTaskConfig(state, key, previousCiphertext);
  const auto forms = state.plugins ? state.plugins->taskForms() : Json::Value(Json::objectValue);
  for (const char* type : {"checkin", "balance"}) {
    if (!input.isMember(type)) continue;
    if (!input[type].isObject())
      throw ApiError(400, "invalid_argument", std::string(type) + " task_config must be an object");
    const auto plugin = keyTaskPlugin(state, key, type);
    if (plugin.empty()) throw ApiError(400, "plugin_id_required", "Select a task plugin first");
    const auto& fields = forms[type][plugin]["fields"];
    Json::Value values = providerKeyTaskCredentials(cfg, type);
    if (input[type].isMember("credentials")) {
      if (!input[type]["credentials"].isObject())
        throw ApiError(400, "invalid_credential", "Expected credentials object");
      for (const auto& name : input[type]["credentials"].getMemberNames()) {
        const auto& value = input[type]["credentials"][name];
        if (value.isNull()) values.removeMember(name);
        else if (!value.isString() || value.asString().find_first_of("\r\n\0", 0, 3) != std::string::npos)
          throw ApiError(400, "invalid_credential", "Expected single-line credential");
        else if (!value.asString().empty()) values[name] = value;
      }
    }
    validateCredentials(fields, values);
    cfg[type]["plugin_id"] = plugin;
    cfg[type]["credentials"] = values;
  }
  return state.masterKey->encrypt(dumpJson(cfg), providerKeyTaskContext(key.id));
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

Json::Value buildTelegramTaskPayload(const Json::Value& cfg) {
  const Json::Value& root = taskRoot(cfg);
  const auto& node = root["telegram"];
  if (!node.isObject())
    throw ApiError(400, "telegram_config_missing", "Telegram task configuration is missing");
  for (const char* field : {"account", "bot", "command"}) {
    if (!node[field].isString() || trim(node[field].asString()).empty())
      throw ApiError(400, "telegram_config_invalid", std::string("Telegram ") + field + " is required");
  }
  if (node.isMember("buttonText") && !node["buttonText"].isString())
    throw ApiError(400, "telegram_config_invalid", "Telegram buttonText must be a string");
  if (node.isMember("interval") &&
      (!node["interval"].isInt() || node["interval"].asInt() < 1))
    throw ApiError(400, "telegram_config_invalid", "Telegram interval must be at least 1 minute");
  Json::Value payload(Json::objectValue);
  payload["account"] = trim(node["account"].asString());
  payload["bot"] = trim(node["bot"].asString());
  payload["command"] = trim(node["command"].asString());
  if (node["buttonText"].isString() && !trim(node["buttonText"].asString()).empty())
    payload["buttonText"] = node["buttonText"];
  return payload;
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

std::string buildProviderKeyTaskConfig(AppState& state, const ProviderKey& key,
                                       const std::string& previousCiphertext,
                                       const std::string& configJson) {
  return buildProviderKeyTaskConfigImpl(state, key, previousCiphertext, configJson);
}

void prepareTaskConfig(AppState& state, ProviderAccount& account,
                       const std::string& previousConfig) {
  Json::Value cfg, old, legacy;
  if (!tryParseJson(account.taskConfigJson, cfg) || !cfg.isObject())
    throw ApiError(400, "invalid_argument", "Expected task_config object");
  tryParseJson(previousConfig, old);
  tryParseJson(account.nonsecretConfigJson, legacy);
  const auto& previous = taskRoot(old);
  bool migratedLegacy = false;
  const auto forms = state.plugins ? state.plugins->taskForms() : Json::Value(Json::objectValue);
  for (const char* type : {"checkin", "balance"}) {
    for (const auto* root : {&legacy, legacy.isObject() && legacy.isMember("sidecar")
                                         ? &legacy["sidecar"] : nullptr}) {
      if (root && root->isObject() && (*root)[type].isObject() &&
          ((*root)[type].isMember("credentials") || (*root)[type].isMember("_sealed")))
        throw ApiError(400, "invalid_argument", "Use task_config for credentials");
    }
    for (auto* root : {&cfg, cfg.isMember("sidecar") ? &cfg["sidecar"] : nullptr}) {
      if (!root || !root->isObject() || !root->isMember(type)) continue;
      auto& action = (*root)[type];
      if (!action.isObject()) continue;
      action.removeMember("_sealed");
      action.removeMember("_binding");
      action.removeMember("configured_credentials");
      if (!action.isMember("plugin_id") && !action.isMember("credentials")) continue;
      const auto plugin = jsonString(action, "plugin_id");
      if (plugin.empty() || root != &taskRoot(cfg))
        throw ApiError(400, "plugin_id_required", "Select a task plugin");
      if ((action.isMember("enabled") && !action["enabled"].isBool()) ||
          (action.isMember("interval_minutes") &&
           (!action["interval_minutes"].isInt() || action["interval_minutes"].asInt() < 1)))
        throw ApiError(400, "invalid_argument", "Invalid task schedule");
      // Retire the corresponding fallback so removing a binding cannot
      // silently re-enable a legacy scheduled request.
      if (legacy.isObject()) {
        Json::Value removed;
        if (legacy.removeMember(type, &removed)) migratedLegacy = true;
        if (legacy.isMember("sidecar") && legacy["sidecar"].isObject() &&
            legacy["sidecar"].removeMember(type, &removed)) migratedLegacy = true;
      }
      const auto& prior = previous[type];
      bool same = jsonString(prior, "plugin_id") == plugin;
      const auto context = credentialContext(account.id, type, plugin);
      auto values = same ? readCredentials(state, prior, context) : Json::Value(Json::objectValue);
      Json::Value input;
      if (action.removeMember("credentials", &input)) {
        if (!input.isObject()) throw ApiError(400, "invalid_credential", "Expected credentials object");
        for (const auto& name : input.getMemberNames()) {
          const auto& value = input[name];
          if (value.isNull()) values.removeMember(name);
          else if (!value.isString() || value.asString().find_first_of("\r\n\0", 0, 3) != std::string::npos)
            throw ApiError(400, "invalid_credential", "Expected single-line credential");
          else if (!value.asString().empty()) values[name] = value;
        }
      }
      const auto& fields = forms[type][plugin]["fields"];
      if (!same || !input.empty() || fields.isArray()) validateCredentials(fields, values);
      action["_binding"] = same && input.empty() && prior["_binding"].isString()
                               ? prior["_binding"].asString() : newId();
      action["_sealed"] = state.masterKey->encrypt(dumpJson(values), context);
      action["configured_credentials"] = Json::Value(Json::arrayValue);
      for (const auto& name : values.getMemberNames()) action["configured_credentials"].append(name);
    }
  }
  if (migratedLegacy) account.nonsecretConfigJson = dumpJson(legacy);
  account.taskConfigJson = dumpJson(cfg);
}

std::string enqueuePluginTask(AppState& state, const std::string& accountId,
                              const std::string& type, const std::string& actorId,
                              const std::string& customIdempotencyKey,
                              const std::string& pluginId) {
  if (type != "checkin" && type != "balance" && type != "telegram") {
    throw ApiError(400, "invalid_argument", "Task type must be checkin, balance, or telegram");
  }
  auto account = state.providers->getAccount(accountId);
  if (!account) throw ApiError(404, "account_not_found", "Provider account not found");
  Json::Value cfg;
  const bool parsedConfig = tryParseJson(account->taskConfigJson, cfg) && cfg.isObject();
  if (type == "telegram" && !parsedConfig)
    throw ApiError(400, "telegram_config_missing", "Telegram task configuration is missing");
  if (!parsedConfig) cfg = Json::Value(Json::objectValue);
  if (type == "telegram") {
    if (!pluginId.empty() && pluginId != "telegram")
      throw ApiError(400, "plugin_mismatch", "Telegram tasks must use the telegram plugin");
    if (!state.plugins || !state.plugins->taskForms()["checkin"].isMember("telegram"))
      throw ApiError(404, "telegram_plugin_unavailable",
                     "Telegram plugin is not installed or loaded");
    Json::Value snapshot = buildTelegramTaskPayload(cfg);
    const std::string idem = type + ":" + accountId + ":" +
                             (customIdempotencyKey.empty() ? newId() : customIdempotencyKey);
    const std::string taskId = state.pluginTasks->enqueue(
        "telegram", accountId, type, idem, dumpJson(snapshot), nowIso(),
        state.cfg.plugins.max_task_attempts);
    Json::Value detail(Json::objectValue);
    detail["type"] = type;
    detail["account_id"] = accountId;
    detail["plugin_id"] = "telegram";
    state.audit->record(actorId.empty() ? "system" : "admin",
                        actorId.empty() ? "scheduler" : actorId, "plugin_task_enqueued",
                        "plugin_task", taskId, dumpJson(detail));
    return taskId;
  }
  if (!state.plugins || !state.plugins->hasTaskHandler(type))
    throw ApiError(404, "plugin_task_unavailable", "No handler for this task");
  const auto& action = taskRoot(cfg)[type];
  auto targetPlugin = jsonString(action, "plugin_id");
  Json::Value snapshot(Json::objectValue);
  if (!targetPlugin.empty()) {
    if (!pluginId.empty() && pluginId != targetPlugin)
      throw ApiError(400, "plugin_mismatch", "Task is bound to a different plugin");
    const auto forms = state.plugins->taskForms();
    if (!forms[type][targetPlugin]["fields"].isArray() || !action["_binding"].isString())
      throw ApiError(400, "plugin_task_unavailable", "Configured task plugin unavailable");
    auto keys = state.providers->listKeys(account->id);
    std::vector<ProviderKey> activeKeys;
    for (const auto& key : keys) {
      if (key.status == "active") activeKeys.push_back(key);
    }
    if (activeKeys.empty()) throw ApiError(400, "provider_key_required", "Provider account has no active key");
    auto tpl = state.providers->getTemplate(account->templateId);
    const std::string defaultAuth = tpl && !tpl->authStyle.empty() ? tpl->authStyle : "bearer";
    std::string firstTaskId;
    const std::string baseUrl = redactUrlForPlugin(
        account->baseUrls.empty() ? account->endpoint : account->baseUrls.front());
    for (const auto& key : activeKeys) {
      snapshot = Json::Value(Json::objectValue);
      snapshot["binding_id"] = action["_binding"];
      snapshot["provider_key_id"] = key.id;
      snapshot["auth_style"] = key.authStyle.empty() ? defaultAuth : key.authStyle;
      snapshot["template_base_url"] = baseUrl;
      const auto keyIdem = type + ":" + accountId + ":" +
                           (customIdempotencyKey.empty() ? newId() : customIdempotencyKey) +
                           ":" + key.id;
      std::string taskId;
      try {
        taskId = state.pluginTasks->enqueue(targetPlugin, accountId, type, keyIdem,
                                            dumpJson(snapshot), nowIso(),
                                            state.cfg.plugins.max_task_attempts);
      } catch (const ApiError& error) {
        if (error.code == "duplicate_task") continue;
        throw;
      }
      if (firstTaskId.empty()) firstTaskId = taskId;
      Json::Value detail(Json::objectValue);
      detail["type"] = type;
      detail["account_id"] = accountId;
      detail["provider_key_id"] = key.id;
      detail["plugin_id"] = targetPlugin;
      state.audit->record(actorId.empty() ? "system" : "admin",
                          actorId.empty() ? "scheduler" : actorId, "plugin_task_enqueued",
                          "plugin_task", taskId, dumpJson(detail));
    }
    return firstTaskId;
  } else {
    auto tpl = state.providers->getTemplate(account->templateId);
    if (!tpl) throw ApiError(404, "template_not_found", "Provider template not found");
    snapshot = buildTaskPayload(state, *account, *tpl, type);
    if (jsonString(snapshot, "provider_key_id").empty())
      throw ApiError(400, "provider_key_required", "Provider account has no active key");
    targetPlugin = pluginId.empty() ? state.plugins->taskPluginId(type) : pluginId;
    if (targetPlugin.empty())
      throw ApiError(400, "plugin_id_required", "Specify plugin_id");
    if (!state.plugins->taskForms()[type].isMember(targetPlugin))
      throw ApiError(400, "plugin_task_unavailable", "Unsupported plugin task");
  }
  std::string idem = type + ":" + accountId + ":" +
                     (customIdempotencyKey.empty() ? newId() : customIdempotencyKey);
  std::string taskId = state.pluginTasks->enqueue(targetPlugin, accountId, type, idem,
                                                  dumpJson(snapshot), nowIso(),
                                                  state.cfg.plugins.max_task_attempts);
  Json::Value detail(Json::objectValue);
  detail["type"] = type;
  detail["account_id"] = accountId;
  detail["plugin_id"] = targetPlugin;
  state.audit->record(actorId.empty() ? "system" : "admin",
                      actorId.empty() ? "scheduler" : actorId, "plugin_task_enqueued",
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
      if (ctx.requestSnapshot.isMember("binding_id")) {
        auto account = state.providers->getAccount(ctx.accountId);
        Json::Value config;
        if (!account || !tryParseJson(account->taskConfigJson, config) || !config.isObject())
          throw ApiError(400, "task_changed", "Task account unavailable");
        const auto& action = taskRoot(config)[ctx.taskType];
        const auto url = account->baseUrls.empty() ? account->endpoint : account->baseUrls.front();
        if (jsonString(action, "plugin_id") != ctx.pluginId ||
            action["_binding"] != ctx.requestSnapshot["binding_id"] ||
            redactUrlForPlugin(url) != jsonString(ctx.requestSnapshot, "template_base_url"))
          throw ApiError(400, "task_changed", "Task binding changed");
        const auto forms = state.plugins->taskForms();
        if (ctx.providerKeyId.empty()) {
          ctx.credentials = readCredentials(state, action,
              credentialContext(ctx.accountId, ctx.taskType, ctx.pluginId));
        } else {
          auto key = state.providers->getKey(ctx.providerKeyId);
          if (!key || key->accountId != ctx.accountId || key->status != "active")
            throw ApiError(400, "task_changed", "Provider key unavailable");
          auto keyConfig = readProviderKeyTaskConfig(state, *key, key->pluginTaskConfigCiphertext);
          if (jsonString(keyConfig[ctx.taskType], "plugin_id") == ctx.pluginId) {
            ctx.credentials = providerKeyTaskCredentials(keyConfig, ctx.taskType);
          } else {
            ctx.credentials = readCredentials(state, action,
                credentialContext(ctx.accountId, ctx.taskType, ctx.pluginId));
          }
        }
        validateCredentials(forms[ctx.taskType][ctx.pluginId]["fields"], ctx.credentials);
      }
      // Executes on the plugin's JS worker thread (blocking wait here).
      outcome = state.plugins->runPluginTask(ctx);
    } catch (const ApiError& e) {
      outcome.error = e.code;
    } catch (const std::exception& e) {
      outcome.ok = false;
      outcome.retryable = true;
      outcome.error = std::string("task execution error: ") + e.what();
    }
    if (task->taskType == "telegram") {
      outcome.result = redactJsonForPlugin(outcome.result);
      if (!outcome.error.empty()) {
        outcome.error = redactUrlForPlugin(outcome.error);
      }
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

  // 2. Use the same plugin selection and validation for scheduled runs.
  if (!state.cfg.plugins.enabled) return;
  int64_t nowMs = mr::nowMs();
  for (const auto& account : state.providers->listAccounts()) {
    if (account.status != "active") continue;
    Json::Value cfg;
    if (!tryParseJson(account.taskConfigJson, cfg) || !cfg.isObject() || cfg.empty()) {
      if (!tryParseJson(account.nonsecretConfigJson, cfg) || !cfg.isObject()) continue;
    }
    const auto& root = taskRoot(cfg);
    for (const std::string taskType : {"checkin", "balance", "telegram"}) {
      const auto& typeCfg = root[taskType];
      const bool isTelegram = taskType == "telegram";
      if (!typeCfg.isObject() ||
          !jsonBool(typeCfg, "enabled", isTelegram) ||
          (isTelegram
               ? (!typeCfg["account"].isString() || !typeCfg["bot"].isString() ||
                  !typeCfg["command"].isString())
               : (!typeCfg["url"].isString() && !typeCfg["plugin_id"].isString()))) {
        continue;
      }
      int intervalMinutes = static_cast<int>(jsonInt64(
          typeCfg, isTelegram ? "interval" : "interval_minutes", 0));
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
        if (t.idempotencyKey == taskType + ":" + account.id + ":" + std::to_string(bucket)) {
          already = true;
          break;
        }
      }
      if (already) continue;
      try {
        enqueuePluginTask(state, account.id, taskType, "", std::to_string(bucket));
      } catch (const ApiError&) {
        // Duplicate bucket or unavailable task configuration.
      }
    }
  }
}

} // namespace mr
