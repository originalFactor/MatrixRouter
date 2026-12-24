#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

#include <json/json.h>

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
      "auth",       "token",    "secret",    "credential",
      "signature",  "password", "passwd",
      "pwd",        "cookie",   "bearer",    "passcode",  "ticket",
      "code",       "jwt",       "otp",       "csrf",
      "access_key", "api_key",  "private_key", "x-api",   "refresh",
      "subscription", "nonce",  "oauth"};
  for (const char* w : kWords) {
    if (lowerName.find(w) != std::string::npos) return true;
  }
  // Short/ambiguous words match only as a whole separator-delimited token so
  // ordinary names ("design", "monkey", "consider") are not false positives.
  auto tokenMatch = [&](const char* w) {
    size_t wl = std::char_traits<char>::length(w);
    size_t pos = 0;
    while ((pos = lowerName.find(w, pos)) != std::string::npos) {
      bool leftOk = pos == 0 || !std::isalnum(static_cast<unsigned char>(lowerName[pos - 1]));
      bool rightOk = pos + wl >= lowerName.size() ||
                     !std::isalnum(static_cast<unsigned char>(lowerName[pos + wl]));
      if (leftOk && rightOk) return true;
      pos += 1;
    }
    return false;
  };
  static const char* kShortWords[] = {"sid", "sign", "sig", "key"};
  for (const char* w : kShortWords) {
    if (tokenMatch(w)) return true;
  }
  return false;
}

// Session identifiers are NOT credentials: a session id is a visible routing
// / grouping handle that plugins and ctx() need to observe. Only fields that
// carry session *credential* material ("session token", "session cookie",
// "session secret", "session_key") are treated as secret. Returns true for
// names that look session-shaped but are not credentials (so they escape the
// credential heuristic in isCredentialName above).
inline bool isSessionIdentifierName(const std::string& lowerName) {
  if (lowerName == "session" || lowerName == "sessionid" || lowerName == "session_id") return true;
  if (lowerName.find("session") == std::string::npos) return false;
  static const char* kSecretSessionWords[] = {"token", "secret", "cookie", "password",
                                              "passwd", "credential", "key", "auth", "bearer"};
  for (const char* w : kSecretSessionWords) {
    if (lowerName.find(w) != std::string::npos) return false;
  }
  // Anything else that merely names a session field ("x-session-id",
  // "conversation_session", "session_name") is an identifier, not material.
  return true;
}

// Credential heuristic with session-identifier exclusion. Use this for
// header/field name checks everywhere a plugin or outbound surface sees names.
inline bool isSecretName(const std::string& lowerName) {
  if (isSessionIdentifierName(lowerName)) return false;
  return isCredentialName(lowerName);
}

// "apiKey" / "apikey" style glued spellings (no separator between api + key)
// plus "x-api-key" are common enough that the snake_case word list must also
// catch the glued lower-case form.
inline bool isGluedApiKeyName(const std::string& lowerName) {
  return lowerName.find("apikey") != std::string::npos ||
         lowerName.find("apisecret") != std::string::npos ||
         lowerName.find("apitoken") != std::string::npos ||
         lowerName.find("accesskey") != std::string::npos;
}

// Name is lower-cased before checking.
inline bool isCredentialHeaderName(const std::string& name) {
  std::string lower = redactLowerAscii(name);
  return isSecretName(lower);
}

// Percent-decodes `raw` (bounded to 512 bytes). Used by credential name
// checks so encoded spellings (`api%5Fkey`, double-encoded `%2561pi`) cannot
// smuggle a credential-bearing parameter past the heuristic.
inline std::string percentDecodeBounded(const std::string& raw) {
  auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::string dec;
  dec.reserve(std::min<size_t>(raw.size(), 512));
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
  return dec;
}

// True when a (possibly percent-encoded) URL parameter name looks credential.
// Double-encoded names are decoded up to three rounds.
inline bool credentialParamName(const std::string& raw) {
  std::string dec = raw;
  for (int round = 0; round < 3; ++round) {
    std::string next = percentDecodeBounded(dec);
    if (next == dec) break;
    dec = std::move(next);
  }
  std::string lower = redactLowerAscii(dec);
  return isSecretName(lower) || isGluedApiKeyName(lower);
}

// Forward declaration (defined below) for nested-URL redaction.
inline std::string redactUrlForPlugin(const std::string& url);

// True when a value looks like a URL even without an explicit scheme: a
// protocol-relative URL ("//host/path") counts too, since it resolves to a
// real URL in a browser/referer context.
inline bool isNestedUrl(const std::string& v) {
  if (v.find("://") != std::string::npos) return true;
  return v.size() >= 3 && v[0] == '/' && v[1] == '/';
}

// Redact credential-looking parameter values in a query string.
inline std::string redactQueryStringCredentials(const std::string& query) {
  auto redactOne = [&](const std::string& pair) -> std::string {
    size_t eq = pair.find('=');
    if (eq == std::string::npos) {
      if (isNestedUrl(pair)) return redactUrlForPlugin(pair);
      return pair;
    }
    std::string key = pair.substr(0, eq);
    if (credentialParamName(key)) return key + "=REDACTED";
    std::string val = pair.substr(eq + 1);
    // Nested URL: plain, percent-encoded, or up to two more decode rounds.
    std::string dec = val;
    for (int round = 0; round < 4; ++round) {
      if (isNestedUrl(dec)) {
        return key + "=" + redactUrlForPlugin(dec);
      }
      std::string next = percentDecodeBounded(dec);
      if (next == dec) break;
      dec = std::move(next);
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

// Redacts a path: segments whose name looks credential-bearing are followed by
// a redacted value segment. Matrix parameters (`;name=value` attached to a
// segment) are handled as their own query-like string, and percent-encoded
// segment names are decoded for the credential check.
inline std::string redactPathForPlugin(const std::string& path) {
  std::string rebuilt;
  size_t p = 0;
  bool redactNext = false;
  bool firstSeg = true;
  while (p <= path.size()) {
    size_t s = path.find('/', p);
    std::string seg = path.substr(p, s == std::string::npos ? std::string::npos : s - p);
    // Split matrix parameters (RFC 3986 §3.3): `seg;name=value`.
    std::string base = seg;
    std::string params;
    size_t semi = seg.find(';');
    if (semi != std::string::npos) {
      base = seg.substr(0, semi);
      params = seg.substr(semi);
    }
    std::string outSeg;
    if (firstSeg) {
      outSeg = seg; // leading empty segment before first '/'
      firstSeg = false;
    } else if (redactNext) {
      if (seg.empty()) {
        // Empty segment between the credential name and its value (e.g.
        // /token//abc): keep the slash and redact the next non-empty segment.
        outSeg = "";
      } else {
        outSeg = "REDACTED";
        redactNext = false;
      }
    } else if (!base.empty() && credentialParamName(base)) {
      outSeg = base + params;
      redactNext = true;
    } else {
      outSeg = seg;
    }
    // Redact credential-bearing matrix parameters (`;token=...`) in the
    // non-redacted branch.
    if (!params.empty() && outSeg == seg) {
      size_t semiPos = outSeg.find(';');
      std::string head = outSeg.substr(0, semiPos);
      std::string rest = outSeg.substr(semiPos + 1);
      // Split `;k=v;k2=v2` and redact credential keys.
      std::string red;
      size_t q = 0;
      while (q <= rest.size()) {
        size_t nextSemi = rest.find(';', q);
        std::string kv =
            rest.substr(q, nextSemi == std::string::npos ? std::string::npos : nextSemi - q);
        size_t eq = kv.find('=');
        if (eq != std::string::npos && credentialParamName(kv.substr(0, eq))) {
          kv = kv.substr(0, eq + 1) + "REDACTED";
        }
        if (!red.empty()) red += ";";
        red += kv;
        if (nextSemi == std::string::npos) break;
        q = nextSemi + 1;
      }
      outSeg = head + ";" + red;
    }
    rebuilt += outSeg;
    if (s == std::string::npos) break;
    rebuilt += "/";
    p = s + 1;
  }
  return rebuilt;
}

inline std::string redactUrlForPlugin(const std::string& url) {
  std::string out = url;
  // Strip userinfo (user:pass@host). Protocol-relative URLs ("//user:pass@h")
  // have an authority too; without the scheme they must not be left untouched.
  size_t schemeEnd = out.find("://");
  size_t hostStart = schemeEnd == std::string::npos ? 0 : schemeEnd + 3;
  const bool protocolRelative = schemeEnd == std::string::npos && out.size() >= 2 &&
                                out[0] == '/' && out[1] == '/';
  if (hostStart == 0 && !protocolRelative) {
    // Path without a host: still redact credential segments below, but the
    // authority/userinfo block does not apply.
  }
  if (protocolRelative) {
    hostStart = 2;
  }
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
  // /api/key/<value>, /token/<value>) and matrix parameters.
  {
    size_t qpos = out.find_first_of("?#");
    size_t pathStart = out.find('/', hostStart);
    if (pathStart != std::string::npos && (qpos == std::string::npos || pathStart < qpos)) {
      size_t pathEnd = (qpos == std::string::npos) ? out.size() : qpos;
      std::string path = out.substr(pathStart, pathEnd - pathStart);
      out.replace(pathStart, pathEnd - pathStart, redactPathForPlugin(path));
    }
  }
  // Query parameters whose names look credential-bearing (including glued
  // `apiKey`, percent-encoded, and multibyte-encoded names).
  {
    size_t q = out.find('?');
    if (q != std::string::npos) {
      size_t frag = out.find('#', q);
      std::string query =
          out.substr(q + 1, frag == std::string::npos ? std::string::npos : frag - q - 1);
      out = out.substr(0, q + 1) + redactQueryStringCredentials(query) +
            (frag == std::string::npos ? std::string() : out.substr(frag));
    }
  }
  // Drop any fragment (may carry tokens).
  size_t frag = out.find('#');
  if (frag != std::string::npos) out = out.substr(0, frag);
  return out;
}

// Deeply redacts a JSON value for plugin exposure: credential-named object
// keys are dropped (their values replaced with null so shape is preserved),
// strings are passed through redactUrlForPlugin, nested objects/arrays are
// walked. `key` is the containing member name (for header/field checks).
inline Json::Value redactJsonForPlugin(const Json::Value& v, int depth = 0) {
  if (depth > 32) return Json::Value(Json::nullValue);
  switch (v.type()) {
    case Json::objectValue: {
      Json::Value out(Json::objectValue);
      for (const auto& name : v.getMemberNames()) {
        std::string lower = redactLowerAscii(name);
        if (isSecretName(lower) || isGluedApiKeyName(lower)) {
          out[name] = Json::Value(Json::nullValue);
          continue;
        }
        out[name] = redactJsonForPlugin(v[name], depth + 1);
      }
      return out;
    }
    case Json::arrayValue: {
      Json::Value out(Json::arrayValue);
      for (const auto& item : v) out.append(redactJsonForPlugin(item, depth + 1));
      return out;
    }
    case Json::stringValue:
      return Json::Value(redactUrlForPlugin(v.asString()));
    default:
      return v;
  }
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
      "service-worker-allowed", "timing-allow-origin", "expect-ct",
      "set-cookie2",         "proxy-authentication-info", "authentication-info",
      "access-control-allow-private-network"};
  for (const char* d : kDeny) {
    if (lname == d) return true;
  }
  return false;
}

} // namespace mr
