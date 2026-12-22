#include "matrixrouter/sidecar/service.h"

#include <cmath>

#include "app/app_state.h"
#include "matrixrouter/audit/store.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/provider/store.h"
#include "matrixrouter/sidecar/store.h"

namespace mr {
namespace {

std::string firstActiveKeyId(AppState& state, const std::string& accountId) {
  for (const auto& k : state.providers->listKeys(accountId)) {
    if (k.status == "active") return k.id;
  }
  return std::string();
}

Json::Value buildSnapshot(const ProviderAccount& account, const ProviderTemplate& tpl,
                          const std::string& keyId, const std::string& taskType) {
  Json::Value cfg;
  if (!tryParseJson(account.nonsecretConfigJson, cfg) || !cfg.isObject()) {
    throw ApiError(400, "invalid_config", "Account nonsecret_config is not a JSON object");
  }
  if (!cfg["sidecar"].isObject()) {
    throw ApiError(400, "sidecar_config_missing",
                   "Account nonsecret_config.sidecar is required for sidecar tasks");
  }
  const Json::Value& sc = cfg["sidecar"];
  const Json::Value& typeCfg = sc[taskType];
  if (!typeCfg.isObject() || !typeCfg["url"].isString() || typeCfg["url"].asString().empty()) {
    throw ApiError(400, "sidecar_config_missing",
                   "Account nonsecret_config.sidecar." + taskType + ".url is required");
  }
  std::string url = typeCfg["url"].asString();
  if (!startsWith(url, "http://") && !startsWith(url, "https://")) {
    throw ApiError(400, "invalid_url", "sidecar task url must be http(s)");
  }
  Json::Value snap(Json::objectValue);
  snap["task_type"] = taskType;
  snap["account_id"] = account.id;
  snap["provider_key_id"] = keyId;
  snap["auth_style"] = tpl.authStyle;
  snap["url"] = url;
  snap["method"] = typeCfg["method"].isString() ? typeCfg["method"].asString()
                                                : (taskType == "checkin" ? "POST" : "GET");
  snap["headers"] = typeCfg["headers"].isObject() ? typeCfg["headers"]
                                                  : Json::Value(Json::objectValue);
  snap["body"] = typeCfg["body"].isObject() || typeCfg["body"].isString()
                     ? typeCfg["body"]
                     : Json::Value(Json::nullValue);
  if (typeCfg["response_path"].isString()) snap["response_path"] = typeCfg["response_path"];
  if (typeCfg["scale"].isNumeric()) snap["scale"] = typeCfg["scale"];
  return snap;
}

} // namespace

std::string enqueueSidecarTask(AppState& state, const std::string& accountId,
                               const std::string& taskType, const std::string& actorId,
                               const std::string& customIdempotencyKey) {
  if (taskType != "checkin" && taskType != "balance") {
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
  Json::Value snap = buildSnapshot(*account, *tpl, keyId, taskType);
  std::string idem = taskType + ":" + accountId + ":" +
                     (customIdempotencyKey.empty() ? newId() : customIdempotencyKey);
  std::string taskId = state.sidecar->enqueue(accountId, keyId, taskType, idem, dumpJson(snap),
                                              nowIso(), state.cfg.sidecar.max_attempts);
  Json::Value detail(Json::objectValue);
  detail["type"] = taskType;
  detail["account_id"] = accountId;
  state.audit->record("admin", actorId.empty() ? "admin" : actorId, "sidecar_task_enqueued",
                      "sidecar_task", taskId, dumpJson(detail));
  return taskId;
}

void runSidecarScheduler(AppState& state) {
  if (!state.cfg.sidecar.enabled) return;
  std::string now = nowIso();
  int64_t nowMs = mr::nowMs();
  for (const auto& account : state.providers->listAccounts()) {
    if (account.status != "active") continue;
    Json::Value cfg;
    if (!tryParseJson(account.nonsecretConfigJson, cfg) || !cfg.isObject() ||
        !cfg["sidecar"].isObject()) {
      continue;
    }
    const Json::Value& sc = cfg["sidecar"];
    for (const std::string taskType : {"checkin", "balance"}) {
      const Json::Value& typeCfg = sc[taskType];
      if (!typeCfg.isObject() || !jsonBool(typeCfg, "enabled", false) ||
          !typeCfg["url"].isString()) {
        continue;
      }
      int intervalMinutes = static_cast<int>(jsonInt64(typeCfg, "interval_minutes", 0));
      if (intervalMinutes < 1) intervalMinutes = 360;
      int64_t intervalMs = static_cast<int64_t>(intervalMinutes) * 60 * 1000;
      int64_t bucket = nowMs / intervalMs;
      // Check whether a task for this bucket or a pending/running task exists.
      bool already = false;
      for (const auto& t : state.sidecar->listTasks(200)) {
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
      try {
        auto tpl = state.providers->getTemplate(account.templateId);
        if (!tpl) continue;
        std::string keyId = firstActiveKeyId(state, account.id);
        if (keyId.empty()) continue;
        Json::Value snap = buildSnapshot(account, *tpl, keyId, taskType);
        std::string idem = taskType + ":" + account.id + ":" + keyId + ":" +
                           std::to_string(bucket);
        try {
          std::string taskId = state.sidecar->enqueue(account.id, keyId, taskType, idem,
                                                      dumpJson(snap), now,
                                                      state.cfg.sidecar.max_attempts);
          Json::Value detail(Json::objectValue);
          detail["type"] = taskType;
          detail["account_id"] = account.id;
          state.audit->record("system", "scheduler", "sidecar_task_enqueued", "sidecar_task",
                              taskId, dumpJson(detail));
        } catch (const ApiError&) {
          // duplicate bucket task already exists
        }
      } catch (const std::exception& e) {
        (void)e;
      }
    }
  }
}

} // namespace mr
