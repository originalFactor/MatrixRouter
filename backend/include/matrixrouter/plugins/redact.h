#pragma once

#include <algorithm>
#include <cctype>
#include <string>

namespace mr {

inline std::string redactLowerAscii(const std::string& s) {
  std::string lower;
  lower.reserve(s.size());
  for (char c : s) lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return lower;
}

// Heuristic credential name detection: any (header / query / field) name
// carrying a credential word is treated as secret and never exposed to
// plugins (or allowed to be modified by them). List is shared by every
// redaction site in the gateway (upstream payload, route reqArg, task
// snapshot, header modification deny-list).
inline bool isCredentialName(const std::string& lowerName) {
  static const char* kWords[] = {
      "auth",       "token",    "secret",    "key",       "credential",
      "session",    "signature", "sign",     "password",  "passwd",
      "pwd",        "cookie",   "bearer",    "passcode",  "ticket",
      "code",       "sig",      "jwt",       "otp",       "csrf",
      "access_key", "api_key",  "private_key"};
  for (const char* w : kWords) {
    if (lowerName.find(w) != std::string::npos) return true;
  }
  return false;
}

// Name is lower-cased before checking.
inline bool isCredentialHeaderName(const std::string& name) {
  return isCredentialName(redactLowerAscii(name));
}

// True when a (possibly percent-encoded) URL parameter name looks credential.
inline bool credentialParamName(const std::string& raw) {
  std::string dec;
  dec.reserve(std::min<size_t>(raw.size(), 512));
  auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < raw.size() && dec.size() < 512; ++i) {
    if (raw[i] == '%' && i + 2 < raw.size()) {
      int hi = hex(raw[i + 1]);
      int lo = hex(raw[i + 2]);
      if (hi >= 0 && lo >= 0) {
        dec += static_cast<char>(hi * 16 + lo);
        i += 2;
        continue;
      }
    }
    if (raw[i] == '+') {
      dec += ' ';
    } else {
      dec += raw[i];
    }
  }
  return isCredentialName(redactLowerAscii(dec));
}

// Forward declaration (defined below) for nested-URL redaction.
inline std::string redactUrlForPlugin(const std::string& url);

// Redact credential-looking parameter values in a query string.
inline std::string redactQueryStringCredentials(const std::string& query) {
  auto redactOne = [&](const std::string& pair) -> std::string {
    size_t eq = pair.find('=');
    if (eq == std::string::npos) {
      if (pair.find("://") != std::string::npos) return redactUrlForPlugin(pair);
      return pair;
    }
    std::string key = pair.substr(0, eq);
    if (credentialParamName(key)) return key + "=REDACTED";
    std::string val = pair.substr(eq + 1);
    if (redactLowerAscii(val).find("://") != std::string::npos) {
      return key + "=" + redactUrlForPlugin(val);
    }
    return pair;
  };
  std::string built;
  size_t pos = 0;
  bool first = true;
  while (pos <= query.size()) {
    size_t amp = query.find('&', pos);
    std::string pair =
        query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
    // Split on ';' as a legacy parameter separator too.
    size_t semi = pair.find(';');
    if (semi != std::string::npos) {
      size_t p2 = 0;
      bool f2 = true;
      while (p2 <= pair.size()) {
        size_t s2 = pair.find(';', p2);
        std::string part =
            pair.substr(p2, s2 == std::string::npos ? std::string::npos : s2 - p2);
        if (!first || !f2) built += "&";
        first = false;
        f2 = false;
        built += redactOne(part);
        if (s2 == std::string::npos) break;
        p2 = s2 + 1;
      }
    } else {
      if (!first) built += "&";
      first = false;
      built += redactOne(pair);
    }
    if (amp == std::string::npos) break;
    pos = amp + 1;
  }
  return built;
}

inline std::string redactUrlForPlugin(const std::string& url) {
  std::string out = url;
  // Strip userinfo (user:pass@host).
  size_t schemeEnd = out.find("://");
  size_t hostStart = schemeEnd == std::string::npos ? 0 : schemeEnd + 3;
  {
    size_t authorityEnd = out.find_first_of("/?#", hostStart);
    std::string authority =
        out.substr(hostStart, authorityEnd == std::string::npos ? std::string::npos
                                                                : authorityEnd - hostStart);
    size_t at = authority.rfind('@');
    if (at != std::string::npos) {
      std::string redactedAuthority = "REDACTED@" + authority.substr(at + 1);
      out.replace(hostStart, authority.size(), redactedAuthority);
    }
  }
  // Redact path segments whose previous segment is creditor-like (e.g.
  // /api/key/<value>, /token/<value>).
  {
    size_t qpos = out.find_first_of("?#");
    size_t pathStart = out.find('/', hostStart);
    if (pathStart != std::string::npos && (qpos == std::string::npos || pathStart < qpos)) {
      size_t pathEnd = (qpos == std::string::npos) ? out.size() : qpos;
      std::string path = out.substr(pathStart, pathEnd - pathStart);
      std::string rebuilt;
      size_t p = 0;
      bool redactNext = false;
      bool firstSeg = true;
      while (p <= path.size()) {
        size_t s = path.find('/', p);
        std::string seg = path.substr(p, s == std::string::npos ? std::string::npos : s - p);
        if (firstSeg) {
          rebuilt += seg; // leading empty segment before first '/'
          firstSeg = false;
        } else if (redactNext) {
          rebuilt += seg.empty() ? "" : "REDACTED";
          redactNext = false;
        } else if (!seg.empty() && credentialParamName(seg)) {
          rebuilt += seg;
          redactNext = true;
        } else {
          rebuilt += seg;
        }
        if (s == std::string::npos) break;
        rebuilt += "/";
        p = s + 1;
      }
      out.replace(pathStart, pathEnd - pathStart, rebuilt);
    }
  }
  // Redact query parameters whose names look credential-bearing.
  size_t q = out.find('?');
  if (q != std::string::npos) {
    size_t frag = out.find('#', q);
    std::string query =
        out.substr(q + 1, frag == std::string::npos ? std::string::npos : frag - q - 1);
    out = out.substr(0, q + 1) + redactQueryStringCredentials(query) +
          (frag == std::string::npos ? std::string() : out.substr(frag));
  }
  // Drop any fragment (may carry tokens).
  size_t frag = out.find('#');
  if (frag != std::string::npos) out = out.substr(0, frag);
  return out;
}

// Headers a plugin may never set/remove through a decision (auth material and
// hop-by-hop framing headers). Evaluated on a lower-cased name.
inline bool isForbiddenHeaderModification(const std::string& lname) {
  if (lname == "host" || lname == "content-length" || lname == "connection" ||
      lname == "proxy-connection" || lname == "keep-alive" || lname == "te" ||
      lname == "trailer" || lname == "transfer-encoding" || lname == "upgrade" ||
      lname == "proxy-authenticate") {
    return true;
  }
  return isCredentialName(lname);
}

// Response header deny-list shared by route responses and JS shortCircuit
// responses. Evaluated on a lower-cased header name; returns true when the
// header must not be set by a plugin.
inline bool isForbiddenResponseHeader(const std::string& lname) {
  static const char* kDeny[] = {
      "content-length",      "transfer-encoding",     "set-cookie",
      "connection",          "content-type",          "cache-control",
      "content-security-policy", "x-frame-options",   "x-content-type-options",
      "location",            "refresh",               "www-authenticate",
      "proxy-authenticate",  "access-control-allow-origin",
      "access-control-allow-credentials",             "access-control-allow-headers",
      "access-control-allow-methods",                 "access-control-expose-headers",
      "access-control-max-age",                       "strict-transport-security",
      "vary",                "clear-site-data",       "cross-origin-opener-policy",
      "cross-origin-resource-policy",                 "cross-origin-embedder-policy",
      "content-disposition", "public-key-pins",       "report-to",
      "nel",                 "permissions-policy",    "alt-svc",
      "service-worker-allowed", "timing-allow-origin", "expect-ct"};
  for (const char* d : kDeny) {
    if (lname == d) return true;
  }
  return false;
}

} // namespace mr
