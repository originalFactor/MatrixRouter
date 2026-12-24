#include "ingress/http_helpers.h"

#include "app/app_state.h"
#include "matrixrouter/core/util.h"

namespace mr {

std::map<std::string, std::string> lowerHeaders(const drogon::HttpRequestPtr& req) {
  std::map<std::string, std::string> out;
  if (!req) return out;
  for (const auto& kv : req->headers()) {
    out[toLower(kv.first)] = kv.second;
  }
  return out;
}

std::string peerIp(const drogon::HttpRequestPtr& req) {
  if (!req) return std::string();
  return req->peerAddr().toIp();
}

bool isLoopbackPeer(const drogon::HttpRequestPtr& req) {
  std::string ip = peerIp(req);
  if (ip == "::1" || ip == "0:0:0:0:0:0:0:1") return true;
  if (startsWith(ip, "127.")) return true;
  if (startsWith(ip, "::ffff:127.")) return true;
  return false;
}

drogon::HttpResponsePtr jsonResponse(int status, const std::string& body) {
  auto resp = drogon::HttpResponse::newHttpResponse();
  resp->setStatusCode(static_cast<drogon::HttpStatusCode>(status));
  resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
  resp->addHeader("Cache-Control", "no-store");
  resp->setBody(body);
  return resp;
}

drogon::HttpResponsePtr jsonResponse(int status, const Json::Value& body) {
  return jsonResponse(status, dumpJson(body));
}

drogon::HttpResponsePtr errorResponse(int status, const std::string& code,
                                      const std::string& message,
                                      const std::string& protocol) {
  Json::Value root(Json::objectValue);
  root["error"] = Json::Value(Json::objectValue);
  root["error"]["code"] = code;
  root["error"]["message"] = message;
  if (protocol == "anthropic_messages") {
    return jsonResponse(status, protocolErrorBody(protocol, status, message, code));
  }
  return jsonResponse(status, root);
}

void addHeaders(const drogon::HttpResponsePtr& resp,
                const std::map<std::string, std::string>& headers) {
  if (!resp) return;
  for (const auto& kv : headers) {
    if (toLower(kv.first) == "content-type") {
      resp->setContentTypeCodeAndCustomString(drogon::CT_CUSTOM, kv.second.c_str());
    } else {
      resp->addHeader(kv.first, kv.second);
    }
  }
}

std::string cookieValue(const drogon::HttpRequestPtr& req, const std::string& name) {
  if (!req) return std::string();
  return req->getCookie(name);
}

void setCookie(const drogon::HttpResponsePtr& resp, const std::string& name,
               const std::string& value, int maxAgeSeconds, bool httpOnly) {
  std::string c = name + "=" + value + "; Path=/; SameSite=Strict; Max-Age=" +
                  std::to_string(maxAgeSeconds);
  if (httpOnly) c += "; HttpOnly";
  resp->addHeader("Set-Cookie", c);
}

void clearCookie(const drogon::HttpResponsePtr& resp, const std::string& name) {
  resp->addHeader("Set-Cookie", name + "=; Path=/; SameSite=Strict; Max-Age=0; HttpOnly");
}

SessionAuth authenticateSession(const drogon::HttpRequestPtr& req) {
  SessionAuth out;
  std::string token = cookieValue(req, "mr_admin_session");
  if (token.empty()) {
    std::string authz = req->getHeader("authorization");
    if (authz.size() > 7 && toLower(authz.substr(0, 7)) == "bearer ") {
      token = trim(authz.substr(7));
    }
  }
  if (token.empty()) return out;
  std::string hash = sha256Hex(token);
  auto& state = appState();
  auto session = state.identity->findAdminSessionByTokenHash(hash);
  if (!session || !session->revokedAt.empty()) return out;
  if (session->expiresAt <= nowIso()) return out;
  auto user = state.identity->findUserById(session->userId);
  if (!user || user->status != "active") return out;
  state.identity->touchAdminSession(session->id);
  out.ok = true;
  out.user = *user;
  out.tokenHash = hash;
  return out;
}

Json::Value userToJson(const User& u) {
  Json::Value j(Json::objectValue);
  j["id"] = u.id;
  j["username"] = u.username;
  j["email"] = u.email.empty() ? Json::Value(Json::nullValue) : Json::Value(u.email);
  j["role"] = u.role;
  j["status"] = u.status;
  j["created_at"] = u.createdAt;
  j["updated_at"] = u.updatedAt;
  return j;
}

std::string bodyString(const drogon::HttpRequestPtr& req) {
  if (!req) return std::string();
  auto view = req->body();
  return std::string(view.data(), view.size());
}

} // namespace mr
