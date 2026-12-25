#include "matrixrouter/routing/upstream_errors.h"

#include <algorithm>
#include <cctype>

#include <json/json.h>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

std::string lowerCopy(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string redact(std::string text, const std::string& secret) {
  if (secret.empty()) return text;
  size_t pos = 0;
  while ((pos = text.find(secret, pos)) != std::string::npos) {
    text.replace(pos, secret.size(), "[redacted]");
    pos += 10;
  }
  return text;
}

bool contains(const std::string& hay, const std::string& needle) {
  return !needle.empty() && hay.find(needle) != std::string::npos;
}

bool containsToken(const std::string& hay, const std::string& token) {
  if (token.empty()) return false;
  size_t pos = 0;
  while ((pos = hay.find(token, pos)) != std::string::npos) {
    bool leftOk = pos == 0 ||
                  !std::isalnum(static_cast<unsigned char>(hay[pos - 1]));
    size_t end = pos + token.size();
    bool rightOk = end >= hay.size() ||
                   !std::isalnum(static_cast<unsigned char>(hay[end]));
    if (leftOk && rightOk) return true;
    pos = end;
  }
  return false;
}

std::string detectFeature(const std::string& text) {
  // Specific features first. Tokens are boundary-checked so words such as
  // "upstream" do not match "stream".
  if (contains(text, "compaction_trigger") || contains(text, "native_compaction") ||
      contains(text, "compaction trigger") || containsToken(text, "compaction")) {
    return "native_compaction";
  }
  if (containsToken(text, "websocket") || contains(text, "ws upgrade") ||
      contains(text, "upgrade: websocket")) {
    return "websocket";
  }
  if (contains(text, "stream_options") || contains(text, "stream=true") ||
      contains(text, "stream false") || contains(text, "streaming") ||
      containsToken(text, "stream") || containsToken(text, "sse")) {
    return "streaming";
  }
  if (contains(text, "json_schema") || contains(text, "json schema") ||
      contains(text, "structured output") ||
      (contains(text, "response_format") && contains(text, "schema"))) {
    return "json_schema";
  }
  if (contains(text, "json_mode") || contains(text, "json_object") ||
      contains(text, "json mode") || contains(text, "response_format")) {
    return "json_mode";
  }
  if (contains(text, "reasoning") || contains(text, "thinking") ||
      contains(text, "budget_tokens") || contains(text, "output_config")) {
    return "reasoning";
  }
  if (containsToken(text, "vision") || containsToken(text, "image") ||
      containsToken(text, "images") || contains(text, "image_url") ||
      contains(text, "multimodal") || contains(text, "multi-modal")) {
    return "vision";
  }
  if (containsToken(text, "audio") || contains(text, "transcription") ||
      contains(text, "text-to-speech")) {
    return "audio";
  }
  if (containsToken(text, "tool") || containsToken(text, "tools") ||
      contains(text, "tool_choice") || contains(text, "function_call") ||
      contains(text, "function call") || contains(text, "function calling") ||
      containsToken(text, "functions")) {
    return "tools";
  }
  return std::string();
}

bool hasUnsupportedPhrase(const std::string& text) {
  static const char* kPhrases[] = {
      "not support",      "unsupported",     "does not support",
      "doesn't support",  "not available",   "not implemented",
      "not allowed",      "only supports",   "cannot be used",
      "not enabled",      "unknown parameter", "unrecognized",
      "not valid for",    "does not accept", "can't use",
  };
  for (const char* p : kPhrases) {
    if (contains(text, p)) return true;
  }
  return false;
}

bool hasStructuralClientError(const std::string& text) {
  static const char* kPhrases[] = {
      "invalid json",        "malformed",          "parse error",
      "unexpected token",    "missing required",   "is required",
      "required parameter",  "unknown tool",       "tool_choice references",
      "tool_choice requires", "must be an array",  "must be a string",
      "must be an object",   "must be a number",   "must be one of",
      "invalid schema",      "schema is not valid", "schema must be",
      "at least one message", "content must be",   "messages must be",
      "cannot be empty",     "invalid type",       "invalid value",
      "invalid response_format", "too many tokens", "context length",
      "maximum context",     "exceeds the maximum",
  };
  for (const char* p : kPhrases) {
    if (contains(text, p)) return true;
  }
  return false;
}

bool explicitFeatureRejection(const std::string& text, const std::string& feature,
                              const std::string& param) {
  if (feature == "streaming") {
    std::string lp = lowerCopy(trim(param));
    if (lp == "stream" || lp == "stream_options" || lp == "streaming") return true;
    static const char* kPhrases[] = {
        "stream must be false",   "stream=false",         "stream: false",
        "stream is not allowed",  "streaming is not allowed", "streaming not allowed",
        "not allowed for this model", "invalid value for 'stream'",
        "invalid value for \"stream\"", "invalid value for stream",
        "stream parameter is not", "stream_options is not", "stream_options not",
        "does not allow streaming", "does not allow stream",
    };
    for (const char* p : kPhrases) {
      if (contains(text, p)) return true;
    }
  }
  return false;
}

} // namespace

UpstreamErrorInfo classifyUpstreamError(int httpStatus, const std::string& body,
                                        const std::string& secret) {
  UpstreamErrorInfo info;
  info.httpStatus = httpStatus;

  // Parse provider error envelope. OpenAI Chat/Responses use
  // {"error":{"message","type","code","param"}}; Anthropic uses
  // {"type":"error","error":{"type","message"}}; some providers use a flat
  // {"message","code","type"} shape.
  Json::Value j;
  if (tryParseJson(body, j) && j.isObject()) {
    const Json::Value* err = nullptr;
    if (j["error"].isObject()) err = &j["error"];
    if (err) {
      if ((*err)["message"].isString()) info.message = (*err)["message"].asString();
      else if ((*err)["error"].isString()) info.message = (*err)["error"].asString();
      if ((*err)["code"].isString()) info.code = (*err)["code"].asString();
      else if ((*err)["code"].isIntegral()) info.code = std::to_string((*err)["code"].asInt64());
      if ((*err)["type"].isString()) info.type = (*err)["type"].asString();
      if ((*err)["param"].isString()) info.param = (*err)["param"].asString();
    } else if (j["error"].isString()) {
      info.message = j["error"].asString();
    }
    if (info.message.empty() && j["message"].isString()) info.message = j["message"].asString();
    if (info.code.empty() && j["code"].isString()) info.code = j["code"].asString();
    if (info.type.empty() && j["type"].isString()) info.type = j["type"].asString();
    if (info.param.empty() && j["param"].isString()) info.param = j["param"].asString();
  }
  if (info.message.empty()) info.message = body;
  info.message = sanitizeForLog(redact(trim(info.message), secret), 2000);
  if (info.message.empty()) {
    info.message = "Upstream provider returned HTTP " + std::to_string(httpStatus);
  }
  info.code = sanitizeForLog(redact(trim(info.code), secret), 128);
  info.type = sanitizeForLog(redact(trim(info.type), secret), 128);
  info.param = sanitizeForLog(redact(trim(info.param), secret), 128);

  if (httpStatus == 401 || httpStatus == 403) {
    info.errorClass = UpstreamErrorClass::Auth;
    return info;
  }
  if (httpStatus == 408 || httpStatus == 429 || httpStatus >= 500) {
    info.errorClass = UpstreamErrorClass::Retryable;
    return info;
  }
  if (httpStatus == 413) {
    info.errorClass = UpstreamErrorClass::ClientInvalid;
    return info;
  }

  std::string combined = lowerCopy(info.message + " " + info.code + " " + info.type + " " +
                                   info.param);
  std::string feature = detectFeature(combined);
  bool unsupported = hasUnsupportedPhrase(combined);
  bool structural = hasStructuralClientError(combined);
  bool explicitFeature = explicitFeatureRejection(combined, feature, info.param);

  if (httpStatus == 400 || httpStatus == 404 || httpStatus == 409 || httpStatus == 422) {
    if (!feature.empty()) {
      // Structural client errors (unknown tool, invalid JSON, malformed schema)
      // are rejected by every upstream; do not mislabel them as capability
      // rejections unless the provider explicitly says the feature is
      // unsupported or rejects the feature parameter itself.
      if (structural && !unsupported && !explicitFeature) {
        info.errorClass = UpstreamErrorClass::ClientInvalid;
        return info;
      }
      info.errorClass = UpstreamErrorClass::CapabilityRejection;
      info.feature = feature;
      return info;
    }
    if (httpStatus == 404 || httpStatus == 405) {
      info.errorClass = UpstreamErrorClass::ProtocolUnavailable;
      return info;
    }
    if (structural) {
      info.errorClass = UpstreamErrorClass::ClientInvalid;
      return info;
    }
    info.errorClass = UpstreamErrorClass::AmbiguousInvalid;
    return info;
  }
  if (httpStatus == 405) {
    if (!feature.empty()) {
      info.errorClass = UpstreamErrorClass::CapabilityRejection;
      info.feature = feature;
      return info;
    }
    info.errorClass = UpstreamErrorClass::ProtocolUnavailable;
    return info;
  }
  // Remaining 4xx (e.g. 406/415) are ambiguous: try one alternative candidate
  // but never learn a capability marker from them.
  info.errorClass = UpstreamErrorClass::AmbiguousInvalid;
  return info;
}

bool featureHasFallback(const std::string& feature) {
  return feature == "streaming" || feature == "websocket" ||
         feature == "native_compaction";
}

} // namespace mr
