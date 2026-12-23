#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <map>
#include <vector>

namespace mr {

// Heuristic credential header detection: any header name carrying a credential
// word is treated as secret and never exposed to plugins (or allowed to be
// modified by them). Turned into a conservative deny-list: if the name
// contains one of these words the value is never handed to a plugin.
inline bool isCredentialHeaderName(const std::string& name) {
  static const char* kWords[] = {"auth", "token", "secret", "key", "credential",
                                 "session", "signature", "sign", "password", "passwd", "pwd",
                                 "cookie", "bearer", "passcode", "ticket"};
  for (char c : name) {
    (void)c;
  }
  for (const char* w : kWords) {
    if (name.find(w) != std::string::npos) return true;
  }
  return false;
}

inline bool credentialParamName(const std::string& raw) {
  // URL-decode the parameter name (bounded) before checking.
  std::string dec;
  dec.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '%' && i + 2 < raw.size() && std::isxdigit(static_cast<unsigned char>(raw[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(raw[i + 2]))) {
      auto hex = [](char c) {
        return static_cast<int>(std::isdigit(static_cast<unsigned char>(c))
                                    ? c - '0'
                                    : (std::tolower(static_cast<unsigned char>(c)) - 'a' + 10));
      };
      dec += static_cast<char>(hex(raw[i + 1]) * 16 + hex(raw[i + 2]));
      i += 2;
    } else if (raw[i] == '+') {
      dec += ' ';
    } else {
      dec += raw[i];
    }
  }
  std::string lower;
  lower.reserve(dec.size());
  for (char c : dec) lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return isCredentialHeaderName(lower);
}

// Redacts credential-looking values from a URL's query string, userinfo and
// fragment before the URL is exposed to plugins.
inline std::string redactUrlForPlugin(const std::string& url) {
  std::string out = url;
  // Strip userinfo (user:pass@host).
  size_t schemeEnd = out.find("://");
  size_t hostStart = schemeEnd == std::string::npos ? 0 : schemeEnd + 3;
  size_t slash = out.find_first_of("/?#", hostStart);
  std::string authority = out.substr(hostStart, slash == std::string::npos ? std::string::npos : slash - hostStart);
  size_t at = authority.rfind('@');
  if (at != std::string::npos) {
    std::string redactedAuthority = "REDACTED@" + authority.substr(at + 1);
    out.replace(hostStart, authority.size(), redactedAuthority);
  }
  // Redact query parameters whose names look credential-bearing.
  size_t q = out.find('?');
  if (q != std::string::npos) {
    size_t frag = out.find('#', q);
    std::string query = out.substr(q + 1, frag == std::string::npos ? std::string::npos : frag - q - 1);
    std::string built;
    size_t pos = 0;
    bool first = true;
    while (pos <= query.size()) {
      size_t amp = query.find('&', pos);
      std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
      if (!first) built += "&";
      first = false;
      size_t eq = pair.find('=');
      if (eq != std::string::npos) {
        std::string key = pair.substr(0, eq);
        if (credentialParamName(key)) built += key + "=REDACTED";
        else built += pair;
      } else {
        built += pair;
      }
      if (amp == std::string::npos) break;
      pos = amp + 1;
    }
    out = out.substr(0, q + 1) + built + (frag == std::string::npos ? std::string() : out.substr(frag));
  }
  // Drop any fragment (may carry tokens).
  size_t frag = out.find('#');
  if (frag != std::string::npos) out = out.substr(0, frag);
  return out;
}

// Headers a plugin may never set/remove through a decision (auth material and
// hop-by-hop framing headers). Empty string means allowed. Also covers
// secondary credential headers (x-api-key, x-goog-api-key, x-auth-token,
// x-access-token, x-amz-security-token, ocp-apim-subscription-key ...).
inline bool isForbiddenHeaderModification(const std::string& lname) {
  if (lname == "authorization" || lname == "x-api-key" || lname == "host" ||
      lname == "content-length" || lname == "connection" ||
      lname == "transfer-encoding" || lname == "cookie" ||
      lname == "proxy-authorization") {
    return true;
  }
  return isCredentialHeaderName(lname);
}

} // namespace mr
