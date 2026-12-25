#pragma once

#include <json/json.h>

#include <map>
#include <string>

namespace mr {

// Performs one plugin outbound HTTP request through libcurl-impersonate.
Json::Value performCurlImpersonateFetch(const std::string& method, const std::string& url,
                                        const std::map<std::string, std::string>& headers,
                                        const std::string& body, int timeoutMs,
                                        bool allowPrivate);

}  // namespace mr
