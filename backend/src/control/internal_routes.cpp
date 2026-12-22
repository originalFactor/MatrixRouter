#include "control/internal_routes.h"

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <string>

#include <drogon/drogon.h>

#include "app/app_state.h"
#include "ingress/http_helpers.h"
#include "matrixrouter/audit/store.h"
#include "matrixrouter/core/crypto.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/provider/store.h"
#include "matrixrouter/sidecar/service.h"
#include "matrixrouter/sidecar/store.h"

namespace mr {
namespace {

using HttpCallback = std::function<void(const drogon::HttpResponsePtr&)>;

Json::Value bodyJson(const drogon::HttpRequestPtr& req) {
  std::string b = bodyString(req);
  if (trim(b).empty()) return Json::Value(Json::objectValue);
  Json::Value j = parseJson(b);
  if (!j.isObject()) throw ApiError(400, "invalid_json", "Request body must be a JSON object");
  return j;
}

drogon::HttpResponsePtr noContent() {
  auto resp = drogon::HttpResponse::newHttpResponse();
  resp->setStatusCode(drogon::k204NoContent);
  resp->setBody("");
  return resp;
}

bool authorizeSidecar(const drogon::HttpRequestPtr& req, const HttpCallback& reply) {
  AppState& state = appState();
  if (!state.cfg.sidecar.enabled) {
    reply(errorResponse(404, "not_found", "Not found"));
    return false;
  }
  if (!state.cfg.sidecar.allow_non_loopback && !isLoopbackPeer(req)) {
    reply(errorResponse(403, "forbidden", "Sidecar API is loopback-only"));
    return false;
  }
  std::string token = req->getHeader("x-sidecar-token");
  if (state.sidecarToken.empty() || !constantTimeEquals(token, state.sidecarToken)) {
    reply(errorResponse(401, "unauthorized", "Invalid sidecar token"));
    return false;
  }
  return true;
}

} // namespace

void registerInternalRoutes() {
  drogon::app().registerHandler(
      "/internal/sidecar/heartbeat",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        if (!authorizeSidecar(req, reply)) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          std::string version = body["version"].isString() ? body["version"].asString() : "";
          int queued = body["queued_tasks"].isIntegral() ? body["queued_tasks"].asInt() : 0;
          state.sidecar->heartbeat(version, queued);
          Json::Value out(Json::objectValue);
          out["ok"] = true;
          out["server_time"] = nowIso();
          out["server_version"] = "0.1.0";
          out["claim_lease_seconds"] = state.cfg.sidecar.lease_seconds;
          reply(jsonResponse(200, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/internal/sidecar/tasks/claim",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        HttpCallback reply = std::move(cb);
        if (!authorizeSidecar(req, reply)) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          std::string worker = body["worker_id"].isString() ? body["worker_id"].asString() : "";
          if (worker.empty()) worker = "sidecar";
          int lease = body["lease_seconds"].isIntegral()
                          ? body["lease_seconds"].asInt()
                          : state.cfg.sidecar.lease_seconds;
          lease = std::max(5, std::min(3600, lease));
          auto task = state.sidecar->claim(worker, lease);
          if (!task) {
            reply(noContent());
            return;
          }
          auto key = state.providers->getKey(task->providerKeyId);
          if (!key) {
            state.sidecar->completeTask(task->id, task->idempotencyKey, false, false, "{}",
                                        "provider key not found", nullptr);
            reply(noContent());
            return;
          }
          std::string secret;
          try {
            secret = state.masterKey->decrypt(key->keyCiphertext, "provider_key");
          } catch (const CryptoError&) {
            state.sidecar->completeTask(task->id, task->idempotencyKey, false, false, "{}",
                                        "provider key could not be decrypted", nullptr);
            reply(noContent());
            return;
          }
          Json::Value out(Json::objectValue);
          out["task_id"] = task->id;
          out["idempotency_key"] = task->idempotencyKey;
          out["task_type"] = task->taskType;
          out["account_id"] = task->accountId;
          out["provider_key_id"] = task->providerKeyId;
          out["attempts"] = task->attempts;
          Json::Value snap;
          if (tryParseJson(task->requestSnapshotJson, snap) && snap.isObject()) {
            out["request"] = snap;
          } else {
            out["request"] = Json::Value(Json::objectValue);
          }
          out["secret"] = secret;
          if (auto account = state.providers->getAccount(task->accountId)) {
            if (auto tpl = state.providers->getTemplate(account->templateId)) {
              out["auth_style"] = tpl->authStyle;
            }
          }
          if (!out.isMember("auth_style")) out["auth_style"] = "bearer";
          auto resp = jsonResponse(200, out);
          resp->addHeader("Cache-Control", "no-store");
          reply(resp);
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});

  drogon::app().registerHandler(
      "/internal/sidecar/tasks/{1}/result",
      [](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
         const std::string& taskId) {
        HttpCallback reply = std::move(cb);
        if (!authorizeSidecar(req, reply)) return;
        try {
          AppState& state = appState();
          Json::Value body = bodyJson(req);
          std::string idem = body["idempotency_key"].isString() ? body["idempotency_key"].asString() : "";
          if (idem.empty()) throw ApiError(400, "invalid_argument", "idempotency_key is required");
          bool ok = body["ok"].isBool() && body["ok"].asBool();
          bool retryable = body["retryable"].isBool() && body["retryable"].asBool();
          int httpStatus = body["http_status"].isIntegral() ? body["http_status"].asInt() : 0;
          Json::Value resultVal =
              body.isMember("result") && !body["result"].isNull() ? body["result"]
                                                                  : Json::Value(Json::objectValue);
          std::string error;
          if (body["error"].isString()) error = body["error"].asString();
          if (error.empty() && !ok && httpStatus > 0) {
            error = "upstream http status " + std::to_string(httpStatus);
          }
          std::string resultJson = dumpJson(resultVal);
          std::string now = nowIso();

          bool applied = state.sidecar->completeTask(
              taskId, idem, ok, retryable, resultJson, error,
              [&](SqliteDb& db, const SidecarTask& task) {
                if (ok) {
                  ProviderStore providers(db);
                  if (task.taskType == "checkin") {
                    providers.updateAccountHealth(task.accountId, std::nullopt, "", now, "");
                  } else if (task.taskType == "balance") {
                    std::optional<int64_t> balance;
                    std::string currency;
                    if (resultVal.isObject()) {
                      const Json::Value& b = resultVal["balance_micros"];
                      if (b.isIntegral()) {
                        balance = b.asInt64();
                      } else if (b.isString()) {
                        try {
                          balance = std::stoll(b.asString());
                        } catch (...) {
                        }
                      } else if (b.isDouble()) {
                        balance = static_cast<int64_t>(b.asDouble());
                      }
                      if (resultVal["currency"].isString()) {
                        currency = resultVal["currency"].asString();
                      } else if (resultVal["balance_currency"].isString()) {
                        currency = resultVal["balance_currency"].asString();
                      }
                    }
                    providers.updateAccountHealth(task.accountId, balance, currency, "", now);
                  }
                }
                Json::Value detail(Json::objectValue);
                detail["ok"] = ok;
                detail["retryable"] = retryable;
                detail["http_status"] = httpStatus;
                detail["task_type"] = task.taskType;
                detail["account_id"] = task.accountId;
                detail["status"] = task.status;
                if (!error.empty()) detail["error"] = sanitizeForLog(error, 200);
                AuditStore(db).record("sidecar", "sidecar", "sidecar_task_result", "sidecar_task",
                                      taskId, dumpJson(detail));
              });

          if (!applied) {
            reply(errorResponse(404, "task_not_found",
                                "Task not found or idempotency key mismatch"));
            return;
          }
          Json::Value out(Json::objectValue);
          out["ok"] = true;
          out["applied"] = true;
          out["task_id"] = taskId;
          reply(jsonResponse(200, out));
        } catch (const ApiError& e) {
          reply(errorResponse(e.status, e.code, e.what()));
        } catch (const std::exception&) {
          reply(errorResponse(500, "internal_error", "Internal error"));
        }
      },
      {drogon::Post});
}

} // namespace mr
