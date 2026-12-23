#include "matrixrouter/plugins/ir_json.h"

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

const char* eventTypeName(IREventType t) {
  switch (t) {
    case IREventType::ResponseStarted:
      return "ResponseStarted";
    case IREventType::ItemStarted:
      return "ItemStarted";
    case IREventType::TextDelta:
      return "TextDelta";
    case IREventType::ReasoningDelta:
      return "ReasoningDelta";
    case IREventType::FunctionCallArgsDelta:
      return "FunctionCallArgsDelta";
    case IREventType::ItemCompleted:
      return "ItemCompleted";
    case IREventType::UsageUpdated:
      return "UsageUpdated";
    case IREventType::ResponseCompleted:
      return "ResponseCompleted";
    case IREventType::ResponseFailed:
      return "ResponseFailed";
    case IREventType::Ping:
      return "Ping";
  }
  return "Ping";
}

bool parseEventType(const std::string& s, IREventType& out) {
  static const std::pair<const char*, IREventType> kMap[] = {
      {"ResponseStarted", IREventType::ResponseStarted},
      {"ItemStarted", IREventType::ItemStarted},
      {"TextDelta", IREventType::TextDelta},
      {"ReasoningDelta", IREventType::ReasoningDelta},
      {"FunctionCallArgsDelta", IREventType::FunctionCallArgsDelta},
      {"ItemCompleted", IREventType::ItemCompleted},
      {"UsageUpdated", IREventType::UsageUpdated},
      {"ResponseCompleted", IREventType::ResponseCompleted},
      {"ResponseFailed", IREventType::ResponseFailed},
      {"Ping", IREventType::Ping},
      {"text", IREventType::TextDelta},
      {"reasoning", IREventType::ReasoningDelta},
      {"tool_call", IREventType::FunctionCallArgsDelta},
      {"finish", IREventType::ResponseCompleted},
  };
  for (const auto& kv : kMap) {
    if (s == kv.first) {
      out = kv.second;
      return true;
    }
  }
  return false;
}

} // namespace

Json::Value irUsageToJson(const Usage& usage) {
  Json::Value u(Json::objectValue);
  u["prompt_tokens"] = static_cast<Json::Int64>(usage.promptTokens);
  u["completion_tokens"] = static_cast<Json::Int64>(usage.completionTokens);
  u["cache_read_tokens"] = static_cast<Json::Int64>(usage.cacheReadTokens);
  u["cache_write_tokens"] = static_cast<Json::Int64>(usage.cacheWriteTokens);
  u["reasoning_tokens"] = static_cast<Json::Int64>(usage.reasoningTokens);
  u["has_prompt"] = usage.hasPrompt;
  u["has_completion"] = usage.hasCompletion;
  return u;
}

Json::Value irEventToJson(const IREvent& ev) {
  Json::Value j(Json::objectValue);
  j["type"] = eventTypeName(ev.type);
  j["response_id"] = ev.responseId;
  j["model"] = ev.model;
  j["item_id"] = ev.itemId;
  j["output_index"] = ev.outputIndex;
  j["content_index"] = ev.contentIndex;
  j["delta"] = ev.delta;
  j["signature"] = ev.signature;
  j["stop_reason"] = ev.stopReason;
  j["sequence"] = static_cast<Json::UInt64>(ev.sequence);
  j["usage"] = irUsageToJson(ev.usage);
  if (ev.type == IREventType::ResponseFailed) {
    Json::Value err(Json::objectValue);
    err["http_status"] = ev.error.httpStatus;
    err["type"] = ev.error.type;
    err["code"] = ev.error.code;
    err["message"] = ev.error.message;
    err["retryable"] = ev.error.retryable;
    j["error"] = err;
  }
  return j;
}

bool irEventFromJson(const Json::Value& j, IREvent& out, std::string& errorMessage) {
  if (!j.isObject()) {
    errorMessage = "event must be an object";
    return false;
  }
  std::string type = j.isMember("type") && j["type"].isString() ? j["type"].asString() : "";
  if (!parseEventType(type, out.type)) {
    errorMessage = "unknown event type: " + type;
    return false;
  }
  out.responseId = j.isMember("response_id") && j["response_id"].isString()
                       ? j["response_id"].asString()
                       : "";
  out.model = j.isMember("model") && j["model"].isString() ? j["model"].asString() : "";
  out.itemId = j.isMember("item_id") && j["item_id"].isString() ? j["item_id"].asString() : "";
  out.outputIndex = j.isMember("output_index") && j["output_index"].isNumeric()
                        ? j["output_index"].asInt()
                        : -1;
  out.contentIndex = j.isMember("content_index") && j["content_index"].isNumeric()
                         ? j["content_index"].asInt()
                         : 0;
  out.delta = j.isMember("delta") && j["delta"].isString() ? j["delta"].asString() : "";
  out.signature =
      j.isMember("signature") && j["signature"].isString() ? j["signature"].asString() : "";
  out.stopReason = j.isMember("stop_reason") && j["stop_reason"].isString()
                       ? j["stop_reason"].asString()
                       : "";
  out.sequence = j.isMember("sequence") && j["sequence"].isNumeric()
                     ? static_cast<uint64_t>(j["sequence"].asUInt64())
                     : 0;
  if (j.isMember("usage") && j["usage"].isObject()) {
    const Json::Value& u = j["usage"];
    // Clamp every usage counter: a plugin provider must not be able to report
    // negative or absurd token counts (free requests or gross overcharging).
    auto clampUsage = [](int64_t v) {
      constexpr int64_t kMax = 100000000LL; // 100M tokens per counter
      if (v < 0) return static_cast<int64_t>(0);
      if (v > kMax) return kMax;
      return v;
    };
    if (u.isMember("prompt_tokens") && u["prompt_tokens"].isNumeric()) {
      out.usage.promptTokens = clampUsage(u["prompt_tokens"].asInt64());
      out.usage.hasPrompt = true;
    }
    if (u.isMember("completion_tokens") && u["completion_tokens"].isNumeric()) {
      out.usage.completionTokens = clampUsage(u["completion_tokens"].asInt64());
      out.usage.hasCompletion = true;
    }
    if (u.isMember("cache_read_tokens") && u["cache_read_tokens"].isNumeric()) {
      out.usage.cacheReadTokens = clampUsage(u["cache_read_tokens"].asInt64());
      out.usage.hasCacheRead = true;
    }
    if (u.isMember("cache_write_tokens") && u["cache_write_tokens"].isNumeric()) {
      out.usage.cacheWriteTokens = clampUsage(u["cache_write_tokens"].asInt64());
      out.usage.hasCacheWrite = true;
    }
    if (u.isMember("reasoning_tokens") && u["reasoning_tokens"].isNumeric()) {
      out.usage.reasoningTokens = clampUsage(u["reasoning_tokens"].asInt64());
      out.usage.hasReasoning = true;
    }
  }
  if (j.isMember("error") && j["error"].isObject()) {
    const Json::Value& e = j["error"];
    out.error.httpStatus = e.isMember("http_status") ? e["http_status"].asInt() : 500;
    out.error.type = e.isMember("type") && e["type"].isString() ? e["type"].asString() : "api_error";
    out.error.code = e.isMember("code") && e["code"].isString() ? e["code"].asString() : "";
    out.error.message =
        e.isMember("message") && e["message"].isString() ? e["message"].asString() : "";
    out.error.retryable = e.isMember("retryable") && e["retryable"].isBool()
                              ? e["retryable"].asBool()
                              : false;
  }
  return true;
}

Json::Value irRequestSummaryToJson(const IRRequest& req) {
  Json::Value j(Json::objectValue);
  j["model"] = req.model;
  j["stream"] = req.stream;
  Json::Value input(Json::arrayValue);
  for (const auto& item : req.input) {
    Json::Value it(Json::objectValue);
    it["type"] = "message";
    Json::Value parts(Json::arrayValue);
    for (const auto& p : item.parts) {
      Json::Value pj(Json::objectValue);
      pj["type"] = p.type;
      if (!p.text.empty()) pj["text"] = p.text;
      parts.append(pj);
    }
    it["parts"] = parts;
    input.append(it);
  }
  j["input"] = input;
  return j;
}

} // namespace mr
