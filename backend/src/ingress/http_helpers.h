#pragma once

#include <map>
#include <string>

#include <drogon/drogon.h>

#include "matrixrouter/identity/store.h"

namespace mr {

std::map<std::string, std::string> lowerHeaders(const drogon::HttpRequestPtr& req);
std::string peerIp(const drogon::HttpRequestPtr& req);
bool isLoopbackPeer(const drogon::HttpRequestPtr& req);

drogon::HttpResponsePtr jsonResponse(int status, const Json::Value& body);
drogon::HttpResponsePtr jsonResponse(int status, const std::string& body);
drogon::HttpResponsePtr errorResponse(int status, const std::string& code,
                                      const std::string& message,
                                      const std::string& protocol = "openai_chat");
void addHeaders(const drogon::HttpResponsePtr& resp,
                const std::map<std::string, std::string>& headers);

std::string cookieValue(const drogon::HttpRequestPtr& req, const std::string& name);
void setCookie(const drogon::HttpResponsePtr& resp, const std::string& name,
               const std::string& value, int maxAgeSeconds, bool httpOnly = true);
void clearCookie(const drogon::HttpResponsePtr& resp, const std::string& name);

struct SessionAuth {
  bool ok = false;
  User user;
  std::string tokenHash;
};

// Resolves the admin/user web session from the session cookie or Bearer token.
SessionAuth authenticateSession(const drogon::HttpRequestPtr& req);
Json::Value userToJson(const User& u);

std::string bodyString(const drogon::HttpRequestPtr& req);

} // namespace mr
