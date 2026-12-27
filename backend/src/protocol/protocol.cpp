#include "matrixrouter/protocol/protocol.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

#include "matrixrouter/accounting/pricing.h"
#include "matrixrouter/core/util.h"

namespace mr {
namespace {

[[noreturn]] void unsupported(const std::string& message,
                              const std::string& code = "unsupported_parameter") {
  throw ApiError(400, code, message);
}

[[noreturn]] void badRequest(const std::string& message,
                             const std::string& code = "invalid_request_error") {
  throw ApiError(400, code, message);
}

std::string requireStringField(const Json::Value& obj, const char* key,
                               const std::string& context = "") {
  if (!obj.isObject() || !obj.isMember(key) || !obj[key].isString() ||
      obj[key].asString().empty()) {
    badRequest(std::string("Missing or invalid string field '") + key + "'" +
               (context.empty() ? "" : " in " + context));
  }
  return obj[key].asString();
}

bool isNumeric(const Json::Value& v) { return v.isNumeric() && !v.isBool(); }

// Text used when a Responses-native compaction item has to be degraded to a
// text item for Chat Completions / Anthropic upstreams.
std::string compactionFallbackText(const IRItem& item) {
  if (!item.text.empty()) return item.text;
  if (!item.summary.empty()) {
    std::string text;
    for (size_t i = 0; i < item.summary.size(); ++i) {
      if (i) text += "\n";
      text += item.summary[i];
    }
    if (!text.empty()) return text;
  }
  return "[Earlier conversation was compacted by the gateway]";
}

// Token counters from upstream usage objects: clamp to [0, 100M] and never
// trust a huge double cast (asInt64 on out-of-range doubles is UB).
constexpr int64_t kUsageCounterMax = 100000000LL;

int64_t clampUsageCount(const Json::Value& v) {
  constexpr int64_t kMax = kUsageCounterMax;
  if (!isNumeric(v)) return 0;
  if (v.isUInt64()) {
    // uint64 values above INT64_MAX would wrap/overflow in asInt64().
    uint64_t u = v.asUInt64();
    if (u > static_cast<uint64_t>(kMax)) return kMax;
    return static_cast<int64_t>(u);
  }
  if (v.isIntegral()) {
    int64_t n = v.asInt64();
    if (n < 0) return 0;
    if (n > kMax) return kMax;
    return n;
  }
  double d = v.asDouble();
  if (!(d > 0)) return 0; // NaN / negative / zero
  if (d > static_cast<double>(kMax)) return kMax;
  return static_cast<int64_t>(d);
}

int64_t parseIntegerValue(const Json::Value& v, const char* key) {
  if (v.isIntegral()) return v.asInt64();
  if (v.isDouble() && std::floor(v.asDouble()) == v.asDouble()) {
    return static_cast<int64_t>(v.asDouble());
  }
  badRequest(std::string("Field '") + key + "' must be an integer");
}

bool optionalIntField(const Json::Value& obj, const char* key, int64_t minValue, bool& present,
                      int64_t& out) {
  present = false;
  if (!obj.isObject() || !obj.isMember(key) || obj[key].isNull()) return false;
  int64_t n = parseIntegerValue(obj[key], key);
  if (n < minValue) {
    badRequest(std::string("Field '") + key + "' must be >= " + std::to_string(minValue));
  }
  out = n;
  present = true;
  return true;
}

bool optionalNumberField(const Json::Value& obj, const char* key, double minValue, double maxValue,
                         std::optional<double>& out) {
  if (!obj.isObject() || !obj.isMember(key) || obj[key].isNull()) return false;
  if (!isNumeric(obj[key])) badRequest(std::string("Field '") + key + "' must be a number");
  double v = obj[key].asDouble();
  if (v < minValue || v > maxValue) {
    badRequest(std::string("Field '") + key + "' is out of range");
  }
  out = v;
  return true;
}

void optionalStringList(const Json::Value& obj, const char* key, std::vector<std::string>& out) {
  if (!obj.isObject() || !obj.isMember(key) || obj[key].isNull()) return;
  const auto& v = obj[key];
  if (v.isString()) {
    out.push_back(v.asString());
    return;
  }
  if (!v.isArray()) badRequest(std::string("Field '") + key + "' must be a string or array");
  for (const auto& item : v) {
    if (!item.isString()) badRequest(std::string("Field '") + key + "' must contain strings");
    out.push_back(item.asString());
  }
}

bool parseDataUri(const std::string& uri, std::string& mediaType, std::string& data) {
  if (!startsWith(uri, "data:")) return false;
  size_t comma = uri.find(',');
  if (comma == std::string::npos) return false;
  std::string meta = uri.substr(5, comma - 5);
  size_t semi = meta.find(';');
  mediaType = semi == std::string::npos ? meta : meta.substr(0, semi);
  if (meta.find(";base64") == std::string::npos) return false;
  data = uri.substr(comma + 1);
  return !mediaType.empty() && !data.empty();
}

void applyImageUrl(IRPart& part, const std::string& url) {
  if (startsWith(url, "data:")) {
    std::string media, data;
    if (!parseDataUri(url, media, data) || !startsWith(media, "image/")) {
      badRequest("Invalid image data URI", "invalid_image_url");
    }
    part.url = url;
    part.mediaType = media;
    part.data = data;
  } else if (startsWith(url, "http://") || startsWith(url, "https://")) {
    part.url = url;
  } else {
    badRequest("Image URL must be http(s) or an image data URI", "invalid_image_url");
  }
}

std::string joinTextParts(const std::vector<IRPart>& parts, const std::string& sep = "\n") {
  std::string out;
  bool first = true;
  for (const auto& p : parts) {
    if (p.type != "text" && p.type != "refusal") continue;
    if (!first) out += sep;
    out += p.type == "refusal" ? (p.text.empty() ? p.data : p.text) : p.text;
    first = false;
  }
  return out;
}

IRPart makeTextPart(const std::string& text) {
  IRPart p;
  p.type = "text";
  p.text = text;
  return p;
}

bool isPlainTextPart(const IRPart& p) {
  if (p.type != "text") return false;
  if (p.rawProtocol == "openai_chat" && p.raw.isObject()) {
    if (p.raw.size() != 2 || !p.raw.isMember("type") || !p.raw.isMember("text")) return false;
  }
  if (p.rawProtocol == "openai_responses" && p.raw.isObject()) {
    if (p.raw.size() > 2) return false;
    if (p.raw.isMember("type") && p.raw["type"].isString() &&
        p.raw["type"].asString() == "output_text") {
      return true;
    }
  }
  if (p.rawProtocol == "anthropic_messages" && p.raw.isObject()) {
    if (p.raw.size() > 2 || p.hasCacheControl()) return false;
  }
  return true;
}

void appendInstruction(IRRequest& req, const std::string& role, std::vector<IRPart> parts,
                       const Json::Value& raw, const std::string& rawProto) {
  std::string text = joinTextParts(parts);
  if (!text.empty()) {
    if (!req.instructions.empty()) req.instructions += "\n";
    req.instructions += text;
  }
  IRInstruction ins;
  ins.role = role;
  ins.parts = std::move(parts);
  ins.raw = raw;
  ins.rawProtocol = rawProto;
  req.instructionBlocks.push_back(std::move(ins));
}

std::string dataUrlForPart(const IRPart& p, const std::string& defaultMedia) {
  if (!p.url.empty()) return p.url;
  if (!p.data.empty()) {
    return "data:" + (p.mediaType.empty() ? defaultMedia : p.mediaType) + ";base64," + p.data;
  }
  return std::string();
}

void passthroughUnknownFields(Json::Value& out, const Json::Value& src,
                              const std::set<std::string>& handled) {
  if (!src.isObject()) return;
  for (const auto& name : src.getMemberNames()) {
    if (handled.count(name)) continue;
    if (!out.isMember(name)) out[name] = src[name];
  }
}

// ============================== Parsing helpers ==============================

IRPart parseChatContentPart(const Json::Value& item, const std::string& context, bool allowImages,
                            bool allowAudio, bool allowFiles, bool allowRefusal) {
  if (!item.isObject() || !item["type"].isString()) {
    badRequest("Content part must be an object with type (" + context + ")");
  }
  const std::string type = item["type"].asString();
  IRPart p;
  p.raw = item;
  p.rawProtocol = "openai_chat";
  if (type == "text") {
    if (!item["text"].isString()) badRequest("text content part requires string 'text'");
    p.type = "text";
    p.text = item["text"].asString();
  } else if (type == "image_url") {
    if (!allowImages) unsupported("Image content is not allowed here (" + context + ")");
    p.type = "image";
    std::string url;
    if (item["image_url"].isString()) {
      url = item["image_url"].asString();
    } else if (item["image_url"].isObject() && item["image_url"]["url"].isString()) {
      url = item["image_url"]["url"].asString();
      if (item["image_url"]["detail"].isString()) {
        p.detail = item["image_url"]["detail"].asString();
      }
    } else {
      badRequest("image_url content part requires image_url.url", "invalid_image_url");
    }
    applyImageUrl(p, url);
  } else if (type == "input_audio") {
    if (!allowAudio) unsupported("Audio content is not allowed here (" + context + ")");
    const auto& audio = item["input_audio"];
    if (!audio.isObject() || !audio["data"].isString() || !audio["format"].isString()) {
      badRequest("input_audio requires data and format");
    }
    p.type = "audio";
    p.data = audio["data"].asString();
    p.audioFormat = audio["format"].asString();
  } else if (type == "file") {
    if (!allowFiles) unsupported("File content is not allowed here (" + context + ")");
    const auto& file = item["file"];
    if (!file.isObject()) badRequest("file content part requires file object");
    p.type = "file";
    if (file["filename"].isString()) p.fileName = file["filename"].asString();
    if (file["file_id"].isString()) p.fileId = file["file_id"].asString();
    if (file["file_data"].isString()) {
      const std::string fd = file["file_data"].asString();
      std::string media, data;
      if (parseDataUri(fd, media, data)) {
        p.mediaType = media;
        p.data = data;
      } else {
        p.data = fd;
      }
    }
    if (p.fileName.empty() && p.fileId.empty() && p.data.empty()) {
      badRequest("file content part requires file_data, file_id or filename");
    }
  } else if (type == "refusal") {
    if (!allowRefusal) unsupported("Refusal content is not allowed here (" + context + ")");
    if (!item["refusal"].isString()) badRequest("refusal content part requires string 'refusal'");
    p.type = "refusal";
    p.text = item["refusal"].asString();
  } else {
    unsupported("Unsupported content part type: " + type, "unsupported_content_part");
  }
  return p;
}

std::vector<IRPart> parseChatContent(const Json::Value& content, const std::string& context,
                                     bool allowImages, bool allowAudio, bool allowFiles,
                                     bool allowRefusal) {
  std::vector<IRPart> parts;
  if (content.isString()) {
    IRPart p = makeTextPart(content.asString());
    p.rawProtocol = "openai_chat";
    // A non-empty raw object marks an explicit protocol part. Without this
    // the default-constructed empty raw object would be emitted as `{}` and
    // lose the text content on the same-protocol round trip.
    p.raw = Json::Value(Json::objectValue);
    p.raw["type"] = "text";
    p.raw["text"] = content.asString();
    parts.push_back(std::move(p));
    return parts;
  }
  if (content.isNull()) return parts;
  if (!content.isArray()) badRequest("Message content must be a string or array (" + context + ")");
  for (const auto& item : content) {
    parts.push_back(parseChatContentPart(item, context, allowImages, allowAudio, allowFiles,
                                         allowRefusal));
  }
  return parts;
}

Json::Value parseResponseFormatChat(const Json::Value& rf) {
  const std::string type = rf["type"].asString();
  if (type == "text" || type == "json_object") return rf;
  if (type == "json_schema") {
    if (!rf["json_schema"].isObject()) badRequest("response_format.json_schema is required");
    const auto& js = rf["json_schema"];
    if (!js["name"].isString() || js["name"].asString().empty() || !js["schema"].isObject()) {
      badRequest("response_format.json_schema requires name and schema");
    }
    return rf;
  }
  unsupported("Unsupported response_format type: " + type);
}

IRResponseFormat parseResponseFormat(const std::string& type, const Json::Value& fmt,
                                     const std::string& rawProto, const Json::Value& raw) {
  IRResponseFormat out;
  out.type = type;
  out.raw = raw;
  out.rawProtocol = rawProto;
  if (type == "json_schema") {
    if (rawProto == "openai_chat") {
      const auto& js = fmt["json_schema"];
      if (js.isObject()) {
        out.name = js["name"].isString() ? js["name"].asString() : "response";
        out.description = js["description"].isString() ? js["description"].asString() : "";
        out.schema = js["schema"].isObject() ? js["schema"] : Json::Value(Json::objectValue);
        if (js.isMember("strict")) {
          out.hasStrict = true;
          out.strict = jsonBool(js, "strict", false);
        }
      }
    } else {
      const auto& f = rawProto == "openai_responses" ? fmt : fmt;
      out.name = f["name"].isString() ? f["name"].asString() : "response";
      out.description = f["description"].isString() ? f["description"].asString() : "";
      out.schema = f["schema"].isObject() ? f["schema"] : Json::Value(Json::objectValue);
      if (f.isMember("strict")) {
        out.hasStrict = true;
        out.strict = jsonBool(f, "strict", false);
      }
    }
  }
  return out;
}

void validateToolChoiceReference(const IRRequest& req) {
  if (req.toolChoice.mode != "tool" || req.toolChoice.name.empty()) return;
  if (req.tools.empty()) badRequest("tool_choice requires tools");
  bool found = false;
  for (const auto& t : req.tools) {
    if (t.name == req.toolChoice.name) found = true;
  }
  if (!found) badRequest("tool_choice references an unknown tool", "invalid_tool_choice");
}

// ============================== Chat parsing ==============================

IRRequest parseChatRequest(const Json::Value& body) {
  IRRequest req;
  req.sourceProtocol = Protocol::OpenAIChat;
  req.raw = body;
  req.model = requireStringField(body, "model");

  if (body.isMember("n") && !body["n"].isNull()) {
    if (!body["n"].isIntegral() || body["n"].asInt() != 1) {
      unsupported("Only n=1 is supported", "unsupported_parameter");
    }
  }
  if (body.isMember("modalities") && !body["modalities"].isNull()) {
    const auto& mods = body["modalities"];
    bool onlyText = mods.isArray() && mods.size() == 1 && mods[0].isString() &&
                    mods[0].asString() == "text";
    if (!onlyText) unsupported("Only text modality is supported");
  }
  if ((body.isMember("audio") && !body["audio"].isNull()) ||
      (body.isMember("prediction") && !body["prediction"].isNull())) {
    unsupported("Unsupported request field");
  }

  bool present = false;
  int64_t maxCompletion = 0;
  if (optionalIntField(body, "max_completion_tokens", 1, present, maxCompletion)) {
    req.maxOutputTokens = maxCompletion;
  } else if (optionalIntField(body, "max_tokens", 1, present, maxCompletion)) {
    req.maxOutputTokens = maxCompletion;
  }

  optionalNumberField(body, "temperature", 0.0, 2.0, req.sampling.temperature);
  optionalNumberField(body, "top_p", 0.0, 1.0, req.sampling.topP);
  optionalNumberField(body, "frequency_penalty", -2.0, 2.0, req.sampling.frequencyPenalty);
  optionalNumberField(body, "presence_penalty", -2.0, 2.0, req.sampling.presencePenalty);
  if (body.isMember("seed") && !body["seed"].isNull()) {
    int64_t seed = parseIntegerValue(body["seed"], "seed");
    req.sampling.seed = seed;
  }
  optionalStringList(body, "stop", req.sampling.stop);
  req.stream = jsonBool(body, "stream", false);
  if (body.isMember("stream_options") && body["stream_options"].isObject()) {
    req.streamIncludeUsage = jsonBool(body["stream_options"], "include_usage", false);
  }
  if (body.isMember("user") && body["user"].isString()) req.user = body["user"].asString();
  if (body.isMember("metadata") && body["metadata"].isObject()) req.metadata = body["metadata"];

  if (body.isMember("reasoning_effort") && body["reasoning_effort"].isString()) {
    IRReasoning reasoning;
    reasoning.effort = body["reasoning_effort"].asString();
    reasoning.raw = body["reasoning_effort"];
    reasoning.rawProtocol = "openai_chat";
    req.reasoning = reasoning;
  }
  if (body.isMember("response_format") && !body["response_format"].isNull()) {
    const auto& rf = parseResponseFormatChat(body["response_format"]);
    std::string type = rf["type"].asString();
    req.responseFormat = parseResponseFormat(type, rf, "openai_chat", rf);
  }
  if (body.isMember("parallel_tool_calls") && body["parallel_tool_calls"].isBool()) {
    req.parallelToolCalls = body["parallel_tool_calls"].asBool();
  }

  if (!body.isMember("messages") || !body["messages"].isArray() || body["messages"].empty()) {
    badRequest("messages must be a non-empty array");
  }
  for (const auto& m : body["messages"]) {
    if (!m.isObject() || !m["role"].isString()) {
      badRequest("Each message must be an object with role");
    }
    const std::string role = m["role"].asString();
    if (role == "system" || role == "developer") {
      auto parts = parseChatContent(m["content"], role + " message", false, false, false, false);
      appendInstruction(req, role, std::move(parts), m, "openai_chat");
    } else if (role == "user") {
      auto parts = parseChatContent(m["content"], "user message", true, true, true, false);
      if (parts.empty()) badRequest("user message content must not be empty");
      IRItem item;
      item.type = IRItemType::Message;
      item.role = "user";
      item.parts = std::move(parts);
      req.input.push_back(std::move(item));
    } else if (role == "assistant") {
      if (m.isMember("reasoning_content") && m["reasoning_content"].isString() &&
          !m["reasoning_content"].asString().empty()) {
        IRItem r;
        r.type = IRItemType::Reasoning;
        r.text = m["reasoning_content"].asString();
        r.raw = m["reasoning_content"];
        r.rawProtocol = "openai_chat";
        req.input.push_back(std::move(r));
      }
      std::vector<IRPart> parts;
      if (m.isMember("content")) {
        parts = parseChatContent(m["content"], "assistant message", false, false, false, true);
      }
      if (parts.empty() && m.isMember("refusal") && m["refusal"].isString()) {
        IRPart p;
        p.type = "refusal";
        p.text = m["refusal"].asString();
        parts.push_back(std::move(p));
      }
      const bool hasContentParts = !parts.empty();
      if (hasContentParts) {
        IRItem item;
        item.type = IRItemType::Message;
        item.role = "assistant";
        item.parts = std::move(parts);
        req.input.push_back(std::move(item));
      }
      if (m.isMember("tool_calls") && !m["tool_calls"].isNull()) {
        if (!m["tool_calls"].isArray()) badRequest("tool_calls must be an array");
        for (const auto& tc : m["tool_calls"]) {
          if (!tc.isObject() || !tc["type"].isString()) {
            badRequest("tool_call must be an object with type");
          }
          const std::string ttype = tc["type"].asString();
          IRItem item;
          item.type = IRItemType::FunctionCall;
          item.id = tc["id"].isString() ? tc["id"].asString() : std::string();
          item.callId = item.id;
          item.raw = tc;
          item.rawProtocol = "openai_chat";
          if (ttype == "function") {
            if (!tc["function"].isObject()) badRequest("function tool_call requires function");
            item.toolType = "function";
            item.name = requireStringField(tc["function"], "name", "tool_call.function");
            item.arguments =
                tc["function"]["arguments"].isString() ? tc["function"]["arguments"].asString() : "";
          } else if (ttype == "custom") {
            if (!tc["custom"].isObject()) badRequest("custom tool_call requires custom");
            item.toolType = "custom";
            item.name = requireStringField(tc["custom"], "name", "tool_call.custom");
            item.arguments =
                tc["custom"]["input"].isString() ? tc["custom"]["input"].asString() : "";
          } else {
            unsupported("Unsupported tool_call type: " + ttype, "unsupported_tool_type");
          }
          if (item.id.empty()) item.id = "call_" + newId().substr(0, 20);
          if (item.callId.empty()) item.callId = item.id;
          req.input.push_back(std::move(item));
        }
      }
      if (m.isMember("function_call") && !m["function_call"].isNull()) {
        const auto& fc = m["function_call"];
        if (!fc.isObject()) badRequest("function_call must be an object");
        IRItem item;
        item.type = IRItemType::FunctionCall;
        item.toolType = "function";
        item.name = requireStringField(fc, "name", "function_call");
        item.arguments = fc["arguments"].isString() ? fc["arguments"].asString() : "";
        item.callId = "function:" + item.name;
        item.id = item.callId;
        item.raw = fc;
        item.rawProtocol = "openai_chat";
        req.input.push_back(std::move(item));
      }
      if (!hasContentParts && !(m.isMember("tool_calls") && m["tool_calls"].isArray() &&
                                !m["tool_calls"].empty()) &&
          !(m.isMember("function_call") && !m["function_call"].isNull())) {
        badRequest("assistant message must contain content or tool_calls");
      }
    } else if (role == "tool") {
      IRItem item;
      item.type = IRItemType::FunctionCallOutput;
      item.callId = requireStringField(m, "tool_call_id", "tool message");
      auto parts = parseChatContent(m["content"], "tool message", false, false, false, false);
      item.parts = parts;
      item.output = joinTextParts(parts);
      item.raw = m;
      item.rawProtocol = "openai_chat";
      req.input.push_back(std::move(item));
    } else if (role == "function") {
      IRItem item;
      item.type = IRItemType::FunctionCallOutput;
      item.callId = "function:" + requireStringField(m, "name", "function message");
      item.output = m["content"].isString() ? m["content"].asString() : "";
      item.raw = m;
      item.rawProtocol = "openai_chat";
      req.input.push_back(std::move(item));
    } else {
      badRequest("Unsupported message role: " + role, "invalid_role");
    }
  }

  if (body.isMember("tools") && !body["tools"].isNull()) {
    if (!body["tools"].isArray()) badRequest("tools must be an array");
    for (const auto& t : body["tools"]) {
      if (!t.isObject() || !t["type"].isString()) {
        badRequest("tool must be an object with type");
      }
      const std::string ttype = t["type"].asString();
      IRTool def;
      def.raw = t;
      def.rawProtocol = "openai_chat";
      if (ttype == "function") {
        if (!t["function"].isObject()) badRequest("function tool requires function object");
        const auto& fn = t["function"];
        def.kind = IRToolKind::Function;
        def.name = requireStringField(fn, "name", "tool.function");
        if (def.name.size() > 128) badRequest("tool name too long");
        if (fn["description"].isString()) def.description = fn["description"].asString();
        if (fn.isMember("parameters") && !fn["parameters"].isNull()) {
          if (!fn["parameters"].isObject()) badRequest("tool parameters must be an object");
          def.parameters = fn["parameters"];
        } else {
          def.parameters = Json::Value(Json::objectValue);
          def.parameters["type"] = "object";
          def.parameters["properties"] = Json::Value(Json::objectValue);
        }
        def.strict = jsonBool(fn, "strict", false);
      } else if (ttype == "custom") {
        if (!t["custom"].isObject()) badRequest("custom tool requires custom object");
        const auto& custom = t["custom"];
        def.kind = IRToolKind::Custom;
        def.typeName = "custom";
        def.name = requireStringField(custom, "name", "tool.custom");
        if (custom["description"].isString()) def.description = custom["description"].asString();
      } else {
        unsupported("Unsupported tool type: " + ttype, "unsupported_tool_type");
      }
      req.tools.push_back(std::move(def));
    }
  } else if (body.isMember("functions") && body["functions"].isArray()) {
    for (const auto& fn : body["functions"]) {
      if (!fn.isObject()) badRequest("functions entries must be objects");
      IRTool def;
      def.kind = IRToolKind::Function;
      def.name = requireStringField(fn, "name", "function");
      if (fn["description"].isString()) def.description = fn["description"].asString();
      if (fn["parameters"].isObject()) def.parameters = fn["parameters"];
      def.raw = fn;
      def.rawProtocol = "openai_chat";
      req.tools.push_back(std::move(def));
    }
  }

  if (body.isMember("tool_choice") && !body["tool_choice"].isNull()) {
    const auto& tc = body["tool_choice"];
    req.toolChoice.raw = tc;
    req.toolChoice.rawProtocol = "openai_chat";
    if (tc.isString()) {
      const std::string s = tc.asString();
      if (s != "auto" && s != "none" && s != "required") {
        badRequest("Invalid tool_choice", "invalid_tool_choice");
      }
      req.toolChoice.mode = s;
    } else if (tc.isObject() && tc["type"].isString()) {
      const std::string type = tc["type"].asString();
      if (type == "function" && tc["function"].isObject() && tc["function"]["name"].isString()) {
        req.toolChoice.mode = "tool";
        req.toolChoice.name = tc["function"]["name"].asString();
      } else if (type == "custom" && tc["custom"].isObject() && tc["custom"]["name"].isString()) {
        req.toolChoice.mode = "tool";
        req.toolChoice.name = tc["custom"]["name"].asString();
      } else if (type == "allowed_tools" && tc["allowed_tools"].isObject()) {
        const auto& at = tc["allowed_tools"];
        req.toolChoice.mode = at["mode"].isString() ? at["mode"].asString() : "auto";
        if (req.toolChoice.mode != "auto" && req.toolChoice.mode != "required") {
          req.toolChoice.mode = "auto";
        }
      } else {
        unsupported("Unsupported tool_choice", "unsupported_tool_type");
      }
    } else {
      unsupported("Unsupported tool_choice", "unsupported_tool_type");
    }
  }
  validateToolChoiceReference(req);
  return req;
}

// ============================== Responses parsing ==============================

std::vector<IRPart> parseResponsesContentParts(const Json::Value& content) {
  std::vector<IRPart> parts;
  if (content.isString()) {
    parts.push_back(makeTextPart(content.asString()));
    return parts;
  }
  if (content.isNull()) return parts;
  if (!content.isArray()) badRequest("Responses content must be a string or array");
  for (const auto& item : content) {
    if (!item.isObject() || !item["type"].isString()) {
      badRequest("Responses content part must be an object with type");
    }
    const std::string type = item["type"].asString();
    IRPart p;
    p.raw = item;
    p.rawProtocol = "openai_responses";
    if (type == "input_text" || type == "output_text" || type == "text") {
      if (!item["text"].isString()) badRequest("Text content part requires string text");
      p.type = "text";
      p.text = item["text"].asString();
    } else if (type == "refusal") {
      if (!item["refusal"].isString()) badRequest("Refusal content part requires refusal");
      p.type = "refusal";
      p.text = item["refusal"].asString();
    } else if (type == "input_image") {
      p.type = "image";
      std::string url;
      if (item["image_url"].isString()) {
        url = item["image_url"].asString();
      } else if (item["image_url"].isObject() && item["image_url"]["url"].isString()) {
        url = item["image_url"]["url"].asString();
      } else if (item["url"].isString()) {
        url = item["url"].asString();
      }
      if (item["detail"].isString()) p.detail = item["detail"].asString();
      if (!url.empty()) {
        applyImageUrl(p, url);
      } else if (item["file_id"].isString()) {
        p.fileId = item["file_id"].asString();
      } else {
        badRequest("input_image requires image_url or file_id", "invalid_image_url");
      }
    } else if (type == "input_file") {
      p.type = "file";
      if (item["file_id"].isString()) p.fileId = item["file_id"].asString();
      if (item["file_url"].isString()) p.url = item["file_url"].asString();
      if (item["filename"].isString()) p.fileName = item["filename"].asString();
      if (item["file_data"].isString()) {
        const std::string fd = item["file_data"].asString();
        std::string media, data;
        if (parseDataUri(fd, media, data)) {
          p.mediaType = media;
          p.data = data;
        } else {
          p.data = fd;
        }
      }
      if (item["mime_type"].isString()) p.mediaType = item["mime_type"].asString();
    } else if (type == "input_audio") {
      p.type = "audio";
      if (item["audio_url"].isString()) {
        const std::string au = item["audio_url"].asString();
        p.url = au;
        std::string media, data;
        if (parseDataUri(au, media, data)) {
          p.mediaType = media;
          p.data = data;
        }
      } else if (item["file_id"].isString()) {
        p.fileId = item["file_id"].asString();
      } else if (item["data"].isString()) {
        p.data = item["data"].asString();
      }
      if (item["format"].isString()) p.audioFormat = item["format"].asString();
    } else {
      // Unknown / newer content part: preserve raw for same-protocol round trip.
      p.type = type;
    }
    parts.push_back(std::move(p));
  }
  return parts;
}

IRItem parseResponsesItem(const Json::Value& item) {
  if (!item.isObject()) badRequest("input items must be objects");
  const std::string type = item["type"].isString() ? item["type"].asString() : std::string();

  IRItem out;
  out.raw = item;
  out.rawProtocol = "openai_responses";

  if (type == "message" || (type.empty() && item.isMember("role"))) {
    if (!item["role"].isString()) badRequest("message item requires role");
    const std::string role = item["role"].asString();
    if (role != "user" && role != "assistant" && role != "system" && role != "developer") {
      badRequest("Unsupported message role: " + role, "invalid_role");
    }
    out.type = IRItemType::Message;
    out.role = role;
    if (item.isMember("content")) {
      out.parts = parseResponsesContentParts(item["content"]);
    }
    if (item["id"].isString()) out.id = item["id"].asString();
    if (item["status"].isString()) out.status = item["status"].asString();
    return out;
  }
  if (type == "function_call") {
    out.type = IRItemType::FunctionCall;
    out.toolType = "function";
    out.id = item["id"].isString() ? item["id"].asString() : std::string();
    out.callId = requireStringField(item, "call_id", "function_call");
    out.name = requireStringField(item, "name", "function_call");
    out.arguments = item["arguments"].isString() ? item["arguments"].asString() : std::string();
    if (item["status"].isString()) out.status = item["status"].asString();
    return out;
  }
  if (type == "custom_tool_call") {
    out.type = IRItemType::FunctionCall;
    out.toolType = "custom";
    out.id = item["id"].isString() ? item["id"].asString() : std::string();
    out.callId = requireStringField(item, "call_id", "custom_tool_call");
    out.name = requireStringField(item, "name", "custom_tool_call");
    out.arguments = item["input"].isString() ? item["input"].asString() : std::string();
    if (item["status"].isString()) out.status = item["status"].asString();
    return out;
  }
  if (type == "function_call_output" || type == "custom_tool_call_output") {
    out.type = IRItemType::FunctionCallOutput;
    out.toolType = type == "custom_tool_call_output" ? "custom" : "function";
    out.callId = requireStringField(item, "call_id", type);
    const auto& output = item["output"];
    if (output.isString()) {
      out.output = output.asString();
      out.output = out.output;
      IRPart tp = makeTextPart(output.asString());
      out.parts.push_back(std::move(tp));
    } else if (output.isArray()) {
      out.parts = parseResponsesContentParts(output);
      out.output = joinTextParts(out.parts);
    } else if (!output.isNull()) {
      badRequest("function_call_output.output must be a string or array");
    }
    return out;
  }
  if (type == "reasoning") {
    out.type = IRItemType::Reasoning;
    out.id = item["id"].isString() ? item["id"].asString() : std::string();
    if (item["summary"].isArray()) {
      for (const auto& s : item["summary"]) {
        if (s.isString()) out.summary.push_back(s.asString());
        else if (s.isObject() && s["text"].isString()) out.summary.push_back(s["text"].asString());
      }
    }
    if (item["content"].isArray()) {
      std::string text;
      for (const auto& c : item["content"]) {
        if (c.isObject() && c["text"].isString()) {
          if (!text.empty()) text += "\n";
          text += c["text"].asString();
        }
      }
      out.text = text;
    }
    if (item["encrypted_content"].isString()) {
      out.encryptedContent = item["encrypted_content"].asString();
    }
    if (item["status"].isString()) out.status = item["status"].asString();
    return out;
  }
  if (type == "compaction") {
    out.type = IRItemType::Compaction;
    out.toolType = "compaction";
    out.id = item["id"].isString() ? item["id"].asString() : std::string();
    out.encryptedContent =
        item["encrypted_content"].isString() ? item["encrypted_content"].asString() : "";
    out.raw = item;
    out.rawProtocol = "openai_responses";
    return out;
  }
  if (type == "compaction_trigger") {
    out.type = IRItemType::Unknown;
    out.toolType = "compaction_trigger";
    out.id = item["id"].isString() ? item["id"].asString() : std::string();
    out.raw = item;
    out.rawProtocol = "openai_responses";
    return out;
  }
  if (type == "item_reference") {
    out.type = IRItemType::Unknown;
    out.id = item["id"].isString() ? item["id"].asString() : std::string();
    out.toolType = "item_reference";
    return out;
  }
  if (!type.empty()) {
    const bool isOutput = type.find("output") != std::string::npos ||
                          type == "mcp_approval_response";
    out.type = isOutput ? IRItemType::BuiltinToolOutput : IRItemType::BuiltinToolCall;
    out.toolType = type;
    out.id = item["id"].isString() ? item["id"].asString() : std::string();
    out.callId = item["call_id"].isString() ? item["call_id"].asString() : out.id;
    out.name = item["name"].isString() ? item["name"].asString() : std::string();
    if (item["arguments"].isString()) out.arguments = item["arguments"].asString();
    if (item["status"].isString()) out.status = item["status"].asString();
    return out;
  }
  badRequest("input item type is required");
}

IRRequest parseResponsesRequest(const Json::Value& body) {
  IRRequest req;
  req.sourceProtocol = Protocol::OpenAIResponses;
  req.raw = body;
  if (body.isMember("model") && body["model"].isString() &&
      !body["model"].asString().empty()) {
    req.model = body["model"].asString();
  } else if (body.isMember("model") && !body["model"].isNull()) {
    badRequest("Invalid model field");
  }

  if (body.isMember("conversation") && !body["conversation"].isNull()) {
    unsupported("conversation is not supported");
  }
  if (body.isMember("background") && !body["background"].isNull() && body["background"].asBool()) {
    unsupported("background is not supported");
  }
  if (body.isMember("store") && body["store"].isBool()) req.store = body["store"].asBool();
  if (body.isMember("generate") && body["generate"].isBool()) {
    req.generate = body["generate"].asBool();
  }
  if (body.isMember("previous_response_id") && body["previous_response_id"].isString() &&
      !body["previous_response_id"].asString().empty()) {
    req.previousResponseId = body["previous_response_id"].asString();
  }

  if (body.isMember("instructions") && body["instructions"].isString()) {
    appendInstruction(req, "system", {makeTextPart(body["instructions"].asString())},
                      body["instructions"], "openai_responses");
  }

  bool present = false;
  int64_t maxOut = 0;
  if (optionalIntField(body, "max_output_tokens", 1, present, maxOut)) {
    req.maxOutputTokens = maxOut;
  }
  optionalNumberField(body, "temperature", 0.0, 2.0, req.sampling.temperature);
  optionalNumberField(body, "top_p", 0.0, 1.0, req.sampling.topP);
  req.stream = jsonBool(body, "stream", false);
  if (body.isMember("user") && body["user"].isString()) req.user = body["user"].asString();
  if (body.isMember("metadata") && body["metadata"].isObject()) req.metadata = body["metadata"];
  if (body.isMember("parallel_tool_calls") && body["parallel_tool_calls"].isBool()) {
    req.parallelToolCalls = body["parallel_tool_calls"].asBool();
  }

  if (body.isMember("reasoning") && !body["reasoning"].isNull()) {
    if (!body["reasoning"].isObject()) badRequest("reasoning must be an object");
    IRReasoning reasoning;
    reasoning.raw = body["reasoning"];
    reasoning.rawProtocol = "openai_responses";
    if (body["reasoning"]["effort"].isString()) {
      reasoning.effort = body["reasoning"]["effort"].asString();
    }
    if (body["reasoning"]["summary"].isString()) {
      reasoning.summary = body["reasoning"]["summary"].asString();
    } else if (body["reasoning"]["generate_summary"].isString()) {
      reasoning.summary = body["reasoning"]["generate_summary"].asString();
    }
    req.reasoning = reasoning;
  }

  if (body.isMember("text") && !body["text"].isNull()) {
    if (!body["text"].isObject()) badRequest("text must be an object");
    if (body["text"].isMember("format") && !body["text"]["format"].isNull()) {
      const auto& fmt = body["text"]["format"];
      if (!fmt.isObject() || !fmt["type"].isString()) badRequest("text.format must be an object");
      const std::string type = fmt["type"].asString();
      if (type == "text" || type == "json_object") {
        req.responseFormat = parseResponseFormat(type, fmt, "openai_responses", fmt);
      } else if (type == "json_schema") {
        req.responseFormat = parseResponseFormat(type, fmt, "openai_responses", fmt);
      } else {
        unsupported("Unsupported text.format type: " + type);
      }
    }
  }

  if (body.isMember("input")) {
    const auto& input = body["input"];
    if (input.isString()) {
      IRItem item;
      item.type = IRItemType::Message;
      item.role = "user";
      item.parts.push_back(makeTextPart(input.asString()));
      req.input.push_back(std::move(item));
    } else if (input.isArray()) {
      for (const auto& rawItem : input) {
        if (rawItem.isString()) {
          IRItem item;
          item.type = IRItemType::Message;
          item.role = "user";
          item.parts.push_back(makeTextPart(rawItem.asString()));
          req.input.push_back(std::move(item));
          continue;
        }
        IRItem item = parseResponsesItem(rawItem);
        if (item.type == IRItemType::Message &&
            (item.role == "system" || item.role == "developer")) {
          appendInstruction(req, item.role, std::move(item.parts), rawItem, "openai_responses");
        } else {
          req.input.push_back(std::move(item));
        }
      }
    } else if (!input.isNull()) {
      badRequest("input must be a string or array");
    }
  }
  if (req.input.empty() && !req.previousResponseId.has_value() && req.generate) {
    badRequest("input is required");
  }
  if (req.model.empty() && req.generate && !req.stream) {
    badRequest("model is required");
  }
  if (req.model.empty() && req.generate) {
    badRequest("model is required");
  }

  if (body.isMember("tools") && !body["tools"].isNull()) {
    if (!body["tools"].isArray()) badRequest("tools must be an array");
    for (const auto& t : body["tools"]) {
      if (!t.isObject() || !t["type"].isString()) {
        badRequest("tool must be an object with type");
      }
      const std::string ttype = t["type"].asString();
      IRTool def;
      def.raw = t;
      def.rawProtocol = "openai_responses";
      if (ttype == "function") {
        def.kind = IRToolKind::Function;
        def.name = requireStringField(t, "name", "tool");
        if (t["description"].isString()) def.description = t["description"].asString();
        if (t.isMember("parameters") && !t["parameters"].isNull()) {
          if (!t["parameters"].isObject()) badRequest("tool parameters must be an object");
          def.parameters = t["parameters"];
        } else {
          def.parameters = Json::Value(Json::objectValue);
          def.parameters["type"] = "object";
          def.parameters["properties"] = Json::Value(Json::objectValue);
        }
        def.strict = jsonBool(t, "strict", false);
      } else if (ttype == "custom") {
        def.kind = IRToolKind::Custom;
        def.typeName = "custom";
        def.name = requireStringField(t, "name", "custom tool");
        if (t["description"].isString()) def.description = t["description"].asString();
      } else {
        def.kind = IRToolKind::Builtin;
        def.typeName = ttype;
        def.name = t["name"].isString() ? t["name"].asString() : ttype;
        if (t["description"].isString()) def.description = t["description"].asString();
      }
      req.tools.push_back(std::move(def));
    }
  }

  if (body.isMember("tool_choice") && !body["tool_choice"].isNull()) {
    const auto& tc = body["tool_choice"];
    req.toolChoice.raw = tc;
    req.toolChoice.rawProtocol = "openai_responses";
    if (tc.isString()) {
      const std::string s = tc.asString();
      if (s != "auto" && s != "none" && s != "required") {
        badRequest("Invalid tool_choice", "invalid_tool_choice");
      }
      req.toolChoice.mode = s;
    } else if (tc.isObject() && tc["type"].isString()) {
      const std::string type = tc["type"].asString();
      if ((type == "function" || type == "custom") && tc["name"].isString()) {
        req.toolChoice.mode = "tool";
        req.toolChoice.name = tc["name"].asString();
      } else if (type == "allowed_tools") {
        req.toolChoice.mode = tc["mode"].isString() ? tc["mode"].asString() : "auto";
      } else {
        // Builtin tool choices (web_search, file_search, ...) stay raw.
        req.toolChoice.mode = "auto";
      }
    } else {
      unsupported("Unsupported tool_choice", "unsupported_tool_type");
    }
  }
  validateToolChoiceReference(req);
  return req;
}

// ============================== Anthropic parsing ==============================

IRPart parseAnthropicImageBlock(const Json::Value& block) {
  if (!block["source"].isObject() || !block["source"]["type"].isString()) {
    badRequest("image block requires source", "invalid_image_url");
  }
  const auto& src = block["source"];
  const std::string st = src["type"].asString();
  IRPart p;
  p.type = "image";
  p.raw = block;
  p.rawProtocol = "anthropic_messages";
  if (block["cache_control"].isObject()) p.cacheControl = block["cache_control"];
  if (st == "base64") {
    if (!src["media_type"].isString() || !src["data"].isString() || src["data"].asString().empty()) {
      badRequest("base64 image source requires media_type and data", "invalid_image_url");
    }
    p.mediaType = src["media_type"].asString();
    p.data = src["data"].asString();
    p.url = "data:" + p.mediaType + ";base64," + p.data;
  } else if (st == "url") {
    if (!src["url"].isString()) badRequest("url image source requires url", "invalid_image_url");
    applyImageUrl(p, src["url"].asString());
  } else if (st == "file") {
    if (!src["file_id"].isString()) badRequest("file image source requires file_id");
    p.fileId = src["file_id"].asString();
  } else {
    unsupported("Unsupported image source type: " + st, "unsupported_image_source");
  }
  return p;
}

IRPart parseAnthropicDocumentBlock(const Json::Value& block) {
  IRPart p;
  p.type = "file";
  p.raw = block;
  p.rawProtocol = "anthropic_messages";
  if (block["cache_control"].isObject()) p.cacheControl = block["cache_control"];
  const auto& src = block["source"];
  if (!src.isObject() || !src["type"].isString()) {
    badRequest("document block requires source");
  }
  const std::string st = src["type"].asString();
  if (st == "base64") {
    if (src["data"].isString()) p.data = src["data"].asString();
    p.mediaType = src["media_type"].isString() ? src["media_type"].asString() : "application/pdf";
    if (!p.data.empty()) p.url = "data:" + p.mediaType + ";base64," + p.data;
  } else if (st == "text") {
    if (src["data"].isString()) {
      p.text = src["data"].asString();
      p.data = src["data"].asString();
    }
    p.mediaType = src["media_type"].isString() ? src["media_type"].asString() : "text/plain";
  } else if (st == "content") {
    const auto& content = src["content"];
    if (content.isString()) {
      p.text = content.asString();
      p.data = p.text;
    } else if (content.isArray()) {
      std::string text;
      for (const auto& c : content) {
        if (c.isObject() && c["type"].isString() && c["type"].asString() == "text" &&
            c["text"].isString()) {
          if (!text.empty()) text += "\n";
          text += c["text"].asString();
        }
      }
      p.text = text;
      p.data = text;
    }
    p.mediaType = "text/plain";
  } else if (st == "url") {
    if (src["url"].isString()) p.url = src["url"].asString();
  } else if (st == "file") {
    if (src["file_id"].isString()) p.fileId = src["file_id"].asString();
  } else {
    unsupported("Unsupported document source type: " + st, "unsupported_content_part");
  }
  if (block["title"].isString()) p.fileName = block["title"].asString();
  return p;
}

std::vector<IRPart> parseAnthropicToolResultContent(const Json::Value& content, std::string& output) {
  std::vector<IRPart> parts;
  output.clear();
  if (content.isString()) {
    output = content.asString();
    return parts;
  }
  if (content.isNull()) return parts;
  if (!content.isArray()) badRequest("tool_result content must be a string or array");
  for (const auto& block : content) {
    if (!block.isObject() || !block["type"].isString()) {
      badRequest("tool_result content block must be an object");
    }
    const std::string type = block["type"].asString();
    if (type == "text") {
      if (!block["text"].isString()) badRequest("tool_result text block requires text");
      IRPart p;
      p.type = "text";
      p.text = block["text"].asString();
      p.raw = block;
      p.rawProtocol = "anthropic_messages";
      if (block["cache_control"].isObject()) p.cacheControl = block["cache_control"];
      if (!output.empty()) output += "\n";
      output += p.text;
      parts.push_back(std::move(p));
    } else if (type == "image") {
      parts.push_back(parseAnthropicImageBlock(block));
    } else if (type == "document") {
      parts.push_back(parseAnthropicDocumentBlock(block));
    } else if (type == "search_result") {
      std::string text = block["title"].isString() ? block["title"].asString() : "";
      if (block["content"].isArray()) {
        std::string body;
        for (const auto& c : block["content"]) {
          if (c.isObject() && c["text"].isString()) {
            if (!body.empty()) body += "\n";
            body += c["text"].asString();
          }
        }
        if (!text.empty() && !body.empty()) text += "\n";
        text += body;
      }
      IRPart p;
      p.type = "text";
      p.text = text;
      p.raw = block;
      p.rawProtocol = "anthropic_messages";
      if (!output.empty() && !text.empty()) output += "\n";
      output += text;
      parts.push_back(std::move(p));
    } else {
      IRPart p;
      p.type = type;
      p.raw = block;
      p.rawProtocol = "anthropic_messages";
      parts.push_back(std::move(p));
    }
  }
  return parts;
}

std::vector<IRItem> anthropicContentToItems(const Json::Value& content, const std::string& role) {
  std::vector<IRItem> out;
  std::vector<IRPart> pending;
  auto flush = [&]() {
    if (pending.empty()) return;
    IRItem item;
    item.type = IRItemType::Message;
    item.role = role;
    item.parts = std::move(pending);
    pending.clear();
    out.push_back(std::move(item));
  };
  if (content.isString()) {
    IRItem item;
    item.type = IRItemType::Message;
    item.role = role;
    item.parts.push_back(makeTextPart(content.asString()));
    out.push_back(std::move(item));
    return out;
  }
  if (content.isNull()) return out;
  if (!content.isArray()) badRequest("Anthropic message content must be a string or array");
  for (const auto& block : content) {
    if (!block.isObject() || !block["type"].isString()) {
      badRequest("content block must be an object with type");
    }
    const std::string type = block["type"].asString();
    if (type == "text") {
      if (!block["text"].isString()) badRequest("text block requires text");
      IRPart p;
      p.type = "text";
      p.text = block["text"].asString();
      p.raw = block;
      p.rawProtocol = "anthropic_messages";
      if (block["cache_control"].isObject()) p.cacheControl = block["cache_control"];
      pending.push_back(std::move(p));
    } else if (type == "image") {
      pending.push_back(parseAnthropicImageBlock(block));
    } else if (type == "document") {
      pending.push_back(parseAnthropicDocumentBlock(block));
    } else if (type == "search_result") {
      std::string text = block["title"].isString() ? block["title"].asString() : "";
      if (block["content"].isArray()) {
        std::string body;
        for (const auto& c : block["content"]) {
          if (c.isObject() && c["text"].isString()) {
            if (!body.empty()) body += "\n";
            body += c["text"].asString();
          }
        }
        if (!text.empty() && !body.empty()) text += "\n";
        text += body;
      }
      IRPart p;
      p.type = "text";
      p.text = text;
      p.raw = block;
      p.rawProtocol = "anthropic_messages";
      pending.push_back(std::move(p));
    } else if (type == "thinking") {
      flush();
      IRItem item;
      item.type = IRItemType::Reasoning;
      item.text = block["thinking"].isString() ? block["thinking"].asString() : "";
      item.signature = block["signature"].isString() ? block["signature"].asString() : "";
      item.raw = block;
      item.rawProtocol = "anthropic_messages";
      out.push_back(std::move(item));
    } else if (type == "redacted_thinking") {
      flush();
      IRItem item;
      item.type = IRItemType::Reasoning;
      item.redactedData = block["data"].isString() ? block["data"].asString() : "";
      item.raw = block;
      item.rawProtocol = "anthropic_messages";
      out.push_back(std::move(item));
    } else if (type == "tool_use") {
      flush();
      IRItem item;
      item.type = IRItemType::FunctionCall;
      item.toolType = "function";
      item.id = requireStringField(block, "id", "tool_use");
      item.callId = item.id;
      item.name = requireStringField(block, "name", "tool_use");
      if (!block["input"].isObject()) badRequest("tool_use.input must be an object");
      item.arguments = dumpJson(block["input"]);
      item.raw = block;
      item.rawProtocol = "anthropic_messages";
      out.push_back(std::move(item));
    } else if (type == "server_tool_use") {
      flush();
      IRItem item;
      item.type = IRItemType::BuiltinToolCall;
      item.toolType = block["name"].isString() ? block["name"].asString() : "server_tool_use";
      item.id = block["id"].isString() ? block["id"].asString() : std::string();
      item.callId = item.id;
      item.name = block["name"].isString() ? block["name"].asString() : std::string();
      item.arguments = block["input"].isObject() ? dumpJson(block["input"]) : "{}";
      item.raw = block;
      item.rawProtocol = "anthropic_messages";
      out.push_back(std::move(item));
    } else if (type == "tool_result") {
      flush();
      IRItem item;
      item.type = IRItemType::FunctionCallOutput;
      item.callId = requireStringField(block, "tool_use_id", "tool_result");
      item.isError = jsonBool(block, "is_error", false);
      item.parts = parseAnthropicToolResultContent(block["content"], item.output);
      item.raw = block;
      item.rawProtocol = "anthropic_messages";
      out.push_back(std::move(item));
    } else if (type.find("_tool_result") != std::string::npos ||
               type == "mcp_tool_result" || type == "compaction") {
      flush();
      IRItem item;
      item.type = IRItemType::BuiltinToolOutput;
      item.toolType = type;
      item.callId = block["tool_use_id"].isString() ? block["tool_use_id"].asString() : "";
      item.raw = block;
      item.rawProtocol = "anthropic_messages";
      out.push_back(std::move(item));
    } else if (type == "container_upload" || type == "mcp_tool_use") {
      flush();
      IRItem item;
      item.type = IRItemType::BuiltinToolCall;
      item.toolType = type;
      item.id = block["id"].isString() ? block["id"].asString() : std::string();
      item.callId = item.id;
      item.name = block["name"].isString() ? block["name"].asString() : type;
      item.raw = block;
      item.rawProtocol = "anthropic_messages";
      out.push_back(std::move(item));
    } else {
      IRPart p;
      p.type = type;
      p.raw = block;
      p.rawProtocol = "anthropic_messages";
      if (block["cache_control"].isObject()) p.cacheControl = block["cache_control"];
      pending.push_back(std::move(p));
    }
  }
  flush();
  return out;
}

IRRequest parseAnthropicRequest(const Json::Value& body) {
  IRRequest req;
  req.sourceProtocol = Protocol::AnthropicMessages;
  req.raw = body;
  req.model = requireStringField(body, "model");

  bool present = false;
  int64_t maxTokens = 0;
  if (!optionalIntField(body, "max_tokens", 1, present, maxTokens)) {
    badRequest("max_tokens is required for Anthropic Messages");
  }
  req.maxOutputTokens = maxTokens;

  if (body.isMember("system") && !body["system"].isNull()) {
    const auto& system = body["system"];
    if (system.isString()) {
      appendInstruction(req, "system", {makeTextPart(system.asString())}, system,
                        "anthropic_messages");
    } else if (system.isArray()) {
      for (const auto& block : system) {
        if (!block.isObject() || !block["type"].isString() ||
            block["type"].asString() != "text" || !block["text"].isString()) {
          unsupported("Only text blocks are supported in system", "unsupported_content_part");
        }
        IRPart p;
        p.type = "text";
        p.text = block["text"].asString();
        p.raw = block;
        p.rawProtocol = "anthropic_messages";
        if (block["cache_control"].isObject()) p.cacheControl = block["cache_control"];
        appendInstruction(req, "system", {std::move(p)}, block, "anthropic_messages");
      }
    } else {
      badRequest("system must be a string or array of text blocks");
    }
  }
  if (body.isMember("cache_control") && body["cache_control"].isObject()) {
    req.cacheControl = body["cache_control"];
  }

  optionalNumberField(body, "temperature", 0.0, 1.0, req.sampling.temperature);
  optionalNumberField(body, "top_p", 0.0, 1.0, req.sampling.topP);
  optionalNumberField(body, "top_k", 0.0, 1.0e9, req.sampling.topK);
  if (body.isMember("stop_sequences") && !body["stop_sequences"].isNull()) {
    if (!body["stop_sequences"].isArray()) badRequest("stop_sequences must be an array");
    for (const auto& s : body["stop_sequences"]) {
      if (!s.isString()) badRequest("stop_sequences must contain strings");
      req.sampling.stop.push_back(s.asString());
    }
  }
  req.stream = jsonBool(body, "stream", false);
  if (body.isMember("metadata") && body["metadata"].isObject()) {
    req.metadata = body["metadata"];
    if (body["metadata"]["user_id"].isString()) {
      req.user = body["metadata"]["user_id"].asString();
    }
  }

  if (body.isMember("thinking") && !body["thinking"].isNull()) {
    if (!body["thinking"].isObject()) badRequest("thinking must be an object");
    const auto& th = body["thinking"];
    IRReasoning reasoning;
    reasoning.raw = th;
    reasoning.rawProtocol = "anthropic_messages";
    if (th["type"].isString()) reasoning.type = th["type"].asString();
    if (th["budget_tokens"].isNumeric() && !th["budget_tokens"].isBool()) {
      reasoning.budgetTokens = th["budget_tokens"].asInt64();
    }
    if (th["display"].isString()) reasoning.display = th["display"].asString();
    if (th["effort"].isString()) reasoning.effort = th["effort"].asString();
    req.reasoning = reasoning;
  }
  if (body.isMember("output_config") && !body["output_config"].isNull()) {
    if (!body["output_config"].isObject()) badRequest("output_config must be an object");
    const auto& oc = body["output_config"];
    if (oc["format"].isObject()) {
      const auto& fmt = oc["format"];
      if (!fmt["type"].isString() || fmt["type"].asString() != "json_schema") {
        unsupported("Unsupported output_config.format type");
      }
      if (!fmt["schema"].isObject()) badRequest("output_config.format.schema must be an object");
      IRResponseFormat rf;
      rf.type = "json_schema";
      rf.name = "response";
      rf.schema = fmt["schema"];
      rf.raw = fmt;
      rf.rawProtocol = "anthropic_messages";
      req.responseFormat = rf;
    }
    if (oc["effort"].isString()) {
      if (!req.reasoning) req.reasoning = IRReasoning();
      if (req.reasoning->effort.empty()) req.reasoning->effort = oc["effort"].asString();
    }
    extSet(req.ext, "anthropic_messages.output_config", oc);
  }

  if (!body.isMember("messages") || !body["messages"].isArray() || body["messages"].empty()) {
    badRequest("messages must be a non-empty array");
  }
  for (const auto& m : body["messages"]) {
    if (!m.isObject() || !m["role"].isString()) badRequest("message requires role");
    const std::string role = m["role"].asString();
    if (role != "user" && role != "assistant" && role != "system") {
      badRequest("Anthropic messages support only user and assistant roles", "invalid_role");
    }
    auto items = anthropicContentToItems(m["content"], role);
    if (items.empty()) badRequest("message content must not be empty");
    for (auto& item : items) req.input.push_back(std::move(item));
  }

  if (body.isMember("tools") && !body["tools"].isNull()) {
    if (!body["tools"].isArray()) badRequest("tools must be an array");
    for (const auto& t : body["tools"]) {
      if (!t.isObject()) badRequest("tool must be an object");
      IRTool def;
      def.raw = t;
      def.rawProtocol = "anthropic_messages";
      const std::string type =
          t["type"].isString() ? t["type"].asString() : std::string("custom");
      if (type.empty() || type == "custom") {
        def.kind = IRToolKind::Function;
        def.name = requireStringField(t, "name", "tool");
        if (t["description"].isString()) def.description = t["description"].asString();
        if (!t["input_schema"].isObject()) badRequest("tool input_schema must be an object");
        def.parameters = t["input_schema"];
        def.strict = jsonBool(t, "strict", false);
      } else {
        def.kind = IRToolKind::Builtin;
        def.typeName = type;
        def.name = t["name"].isString() && !t["name"].asString().empty() ? t["name"].asString()
                                                                        : type;
        if (t["description"].isString()) def.description = t["description"].asString();
      }
      req.tools.push_back(std::move(def));
    }
  }

  if (body.isMember("tool_choice") && !body["tool_choice"].isNull()) {
    const auto& tc = body["tool_choice"];
    if (!tc.isObject() || !tc["type"].isString()) badRequest("tool_choice must be an object");
    req.toolChoice.raw = tc;
    req.toolChoice.rawProtocol = "anthropic_messages";
    const std::string type = tc["type"].asString();
    if (type == "auto") {
      req.toolChoice.mode = "auto";
    } else if (type == "any") {
      req.toolChoice.mode = "required";
    } else if (type == "none") {
      req.toolChoice.mode = "none";
    } else if (type == "tool") {
      if (!tc["name"].isString() || tc["name"].asString().empty()) {
        badRequest("tool_choice type tool requires name");
      }
      req.toolChoice.mode = "tool";
      req.toolChoice.name = tc["name"].asString();
    } else {
      badRequest("Unsupported tool_choice type", "invalid_tool_choice");
    }
    if (tc.isMember("disable_parallel_tool_use") && tc["disable_parallel_tool_use"].isBool()) {
      req.toolChoice.hasDisableParallel = true;
      req.toolChoice.disableParallel = tc["disable_parallel_tool_use"].asBool();
    }
  }
  validateToolChoiceReference(req);
  return req;
}

// ============================== Request encoding ==============================

bool chatPartToJson(const IRPart& p, Json::Value& out) {
  if (p.rawProtocol == "openai_chat" && p.raw.isObject()) {
    out = p.raw;
    return true;
  }
  if (p.type == "text") {
    out = Json::Value(Json::objectValue);
    out["type"] = "text";
    out["text"] = p.text;
    return true;
  }
  if (p.type == "refusal") {
    out = Json::Value(Json::objectValue);
    out["type"] = "refusal";
    out["refusal"] = p.text.empty() ? p.data : p.text;
    return true;
  }
  if (p.type == "image") {
    out = Json::Value(Json::objectValue);
    out["type"] = "image_url";
    Json::Value iu(Json::objectValue);
    iu["url"] = dataUrlForPart(p, "image/png");
    if (!p.detail.empty()) iu["detail"] = p.detail;
    out["image_url"] = iu;
    return true;
  }
  if (p.type == "audio") {
    out = Json::Value(Json::objectValue);
    out["type"] = "input_audio";
    Json::Value ia(Json::objectValue);
    ia["data"] = p.data;
    ia["format"] = p.audioFormat.empty() ? "wav" : p.audioFormat;
    out["input_audio"] = ia;
    return true;
  }
  if (p.type == "file") {
    out = Json::Value(Json::objectValue);
    out["type"] = "file";
    Json::Value file(Json::objectValue);
    if (!p.fileName.empty()) file["filename"] = p.fileName;
    if (!p.fileId.empty()) file["file_id"] = p.fileId;
    if (!p.data.empty()) {
      file["file_data"] = p.data;
    } else if (!p.url.empty()) {
      file["file_data"] = p.url;
    }
    out["file"] = file;
    return true;
  }
  // Unknown part types: only round-trip raw JSON from the same source
  // protocol. A raw block from another protocol (e.g. Anthropic thinking)
  // would be invalid here and must not leak through.
  if (p.raw.isObject() && p.rawProtocol == "openai_chat") {
    out = p.raw;
    return true;
  }
  return false;
}

Json::Value buildChatContent(const std::vector<IRPart>& parts, const std::string& context) {
  Json::Value arr(Json::arrayValue);
  for (const auto& p : parts) {
    Json::Value j;
    if (chatPartToJson(p, j)) arr.append(j);
  }
  if (arr.empty()) return Json::Value("");
  if (arr.size() == 1 && parts.size() == 1 && isPlainTextPart(parts[0])) {
    return Json::Value(parts[0].text);
  }
  if (arr.size() == 1 && parts.size() == 1 && parts[0].type == "text" &&
      !(parts[0].rawProtocol == "openai_chat" && parts[0].raw.isObject())) {
    return Json::Value(parts[0].text);
  }
  return arr;
}

struct PendingAssistant {
  bool active = false;
  std::vector<IRPart> parts;
  std::string reasoning;
  Json::Value toolCalls = Json::Value(Json::arrayValue);
};

void flushChatAssistant(Json::Value& msgs, PendingAssistant& pending) {
  if (!pending.active) return;
  Json::Value am(Json::objectValue);
  am["role"] = "assistant";
  if (pending.parts.empty()) {
    if (pending.toolCalls.empty()) {
      am["content"] = "";
    } else {
      am["content"] = Json::Value(Json::nullValue);
    }
  } else {
    am["content"] = buildChatContent(pending.parts, "assistant message");
  }
  if (!pending.reasoning.empty()) am["reasoning_content"] = pending.reasoning;
  if (!pending.toolCalls.empty()) am["tool_calls"] = pending.toolCalls;
  msgs.append(am);
  pending = PendingAssistant();
}

Json::Value chatToolCallJson(const IRItem& item) {
  if (item.rawProtocol == "openai_chat" && item.raw.isObject() && item.raw["type"].isString()) {
    return item.raw;
  }
  Json::Value tc(Json::objectValue);
  std::string id = item.callId.empty() ? item.id : item.callId;
  if (id.empty()) id = "call_" + newId().substr(0, 20);
  tc["id"] = id;
  if (item.toolType == "custom") {
    tc["type"] = "custom";
    Json::Value custom(Json::objectValue);
    custom["name"] = item.name;
    custom["input"] = item.arguments;
    tc["custom"] = custom;
  } else {
    tc["type"] = "function";
    Json::Value fn(Json::objectValue);
    fn["name"] = item.name;
    fn["arguments"] = item.arguments;
    tc["function"] = fn;
  }
  return tc;
}

std::string toolOutputText(const IRItem& item) {
  if (!item.output.empty()) return item.output;
  return joinTextParts(item.parts);
}

std::string inferReasoningEffort(const IRReasoning& reasoning) {
  if (!reasoning.effort.empty()) return reasoning.effort;
  if (reasoning.type == "disabled") return "none";
  if (reasoning.type == "adaptive") return "medium";
  if (reasoning.budgetTokens) {
    const int64_t budget = *reasoning.budgetTokens;
    if (budget >= 16384) return "xhigh";
    if (budget >= 8192) return "high";
    if (budget >= 4096) return "medium";
    if (budget >= 1024) return "low";
  }
  if (reasoning.type == "enabled") return "medium";
  return "";
}

Json::Value encodeChatRequest(const IRRequest& req, const std::string& upstreamModel,
                              bool stream, bool allowUnknownFields) {
  Json::Value out(Json::objectValue);
  out["model"] = upstreamModel;
  Json::Value msgs(Json::arrayValue);

  for (const auto& ins : req.instructionBlocks) {
    if (ins.rawProtocol == "openai_chat" && ins.raw.isObject() && ins.raw["role"].isString() &&
        ins.raw.isMember("content")) {
      msgs.append(ins.raw);
      continue;
    }
    Json::Value m(Json::objectValue);
    m["role"] = ins.role.empty() ? "system" : ins.role;
    m["content"] = buildChatContent(ins.parts, "system message");
    msgs.append(m);
  }
  if (req.instructionBlocks.empty() && !req.instructions.empty()) {
    Json::Value m(Json::objectValue);
    m["role"] = "system";
    m["content"] = req.instructions;
    msgs.append(m);
  }

  PendingAssistant pending;
  for (const auto& item : req.input) {
    switch (item.type) {
      case IRItemType::Message: {
        if (item.role == "assistant") {
          pending.active = true;
          for (const auto& p : item.parts) pending.parts.push_back(p);
        } else {
          flushChatAssistant(msgs, pending);
          if (item.rawProtocol == "openai_chat" && item.raw.isObject() && item.raw["role"].isString() &&
              item.raw.isMember("content")) {
            msgs.append(item.raw);
          } else {
            Json::Value m(Json::objectValue);
            m["role"] = item.role.empty() ? "user" : item.role;
            m["content"] = buildChatContent(item.parts, "user message");
            msgs.append(m);
          }
        }
        break;
      }
      case IRItemType::Reasoning: {
        pending.active = true;
        std::string text = item.text;
        if (text.empty()) {
          for (size_t i = 0; i < item.summary.size(); ++i) {
            if (i) text += "\n";
            text += item.summary[i];
          }
        }
        if (!pending.reasoning.empty() && !text.empty()) pending.reasoning += "\n";
        pending.reasoning += text;
        break;
      }
      case IRItemType::FunctionCall: {
        pending.active = true;
        pending.toolCalls.append(chatToolCallJson(item));
        break;
      }
      case IRItemType::FunctionCallOutput: {
        flushChatAssistant(msgs, pending);
        if (item.rawProtocol == "openai_chat" && item.raw.isObject() && item.raw["role"].isString()) {
          msgs.append(item.raw);
        } else {
          Json::Value tm(Json::objectValue);
          tm["role"] = "tool";
          tm["tool_call_id"] = item.callId;
          tm["content"] = toolOutputText(item);
          msgs.append(tm);
        }
        break;
      }
      case IRItemType::Compaction: {
        flushChatAssistant(msgs, pending);
        if (item.rawProtocol == "openai_chat" && item.raw.isObject() &&
            item.raw["role"].isString()) {
          msgs.append(item.raw);
        } else {
          // Non-Responses upstreams cannot express compaction items; degrade
          // to a summary text message instead of failing the request.
          Json::Value msg(Json::objectValue);
          msg["role"] = "user";
          msg["content"] = compactionFallbackText(item);
          msgs.append(msg);
        }
        break;
      }
      case IRItemType::BuiltinToolCall:
      case IRItemType::BuiltinToolOutput: {
        flushChatAssistant(msgs, pending);
        if (item.rawProtocol == "openai_chat" && item.raw.isObject() && item.raw["role"].isString()) {
          msgs.append(item.raw);
        } else if (item.rawProtocol == "openai_chat" && item.raw.isObject()) {
          msgs.append(item.raw);
        } else {
          throw ApiError(400, "unsupported_input_item",
                         "Chat Completions upstream cannot express builtin tool items");
        }
        break;
      }
      case IRItemType::Unknown: {
        if (item.rawProtocol == "openai_chat" && item.raw.isObject() && item.raw["role"].isString()) {
          msgs.append(item.raw);
        }
        break;
      }
    }
  }
  flushChatAssistant(msgs, pending);
  out["messages"] = msgs;

  if (!req.tools.empty()) {
    Json::Value tools(Json::arrayValue);
    for (const auto& t : req.tools) {
      if (t.rawProtocol == "openai_chat" && t.raw.isObject() && t.raw["type"].isString()) {
        tools.append(t.raw);
        continue;
      }
      Json::Value tool(Json::objectValue);
      if (t.kind == IRToolKind::Builtin) {
        throw ApiError(400, "unsupported_tool_type",
                       "Chat Completions upstream cannot express builtin tools");
      }
      if (t.kind == IRToolKind::Custom) {
        tool["type"] = "custom";
        Json::Value custom(Json::objectValue);
        custom["name"] = t.name;
        if (!t.description.empty()) custom["description"] = t.description;
        if (t.raw.isObject() && t.raw["custom"].isObject() &&
            t.raw["custom"]["format"].isObject()) {
          custom["format"] = t.raw["custom"]["format"];
        } else if (t.raw.isObject() && t.raw["format"].isObject()) {
          custom["format"] = t.raw["format"];
        }
        tool["custom"] = custom;
      } else {
        tool["type"] = "function";
        Json::Value fn(Json::objectValue);
        fn["name"] = t.name;
        if (!t.description.empty()) fn["description"] = t.description;
        fn["parameters"] = t.parameters;
        if (t.strict) fn["strict"] = true;
        tool["function"] = fn;
      }
      tools.append(tool);
    }
    out["tools"] = tools;
  }
  if (!req.toolChoice.mode.empty()) {
    if (req.toolChoice.rawProtocol == "openai_chat" && req.toolChoice.raw.isObject()) {
      out["tool_choice"] = req.toolChoice.raw;
    } else if (req.toolChoice.mode == "auto" || req.toolChoice.mode == "none" ||
               req.toolChoice.mode == "required") {
      out["tool_choice"] = req.toolChoice.mode;
    } else if (req.toolChoice.mode == "tool") {
      Json::Value tc(Json::objectValue);
      bool isCustom = false;
      for (const auto& t : req.tools) {
        if (t.name == req.toolChoice.name && t.kind == IRToolKind::Custom) isCustom = true;
      }
      if (isCustom) {
        tc["type"] = "custom";
        Json::Value custom(Json::objectValue);
        custom["name"] = req.toolChoice.name;
        tc["custom"] = custom;
      } else {
        tc["type"] = "function";
        Json::Value fn(Json::objectValue);
        fn["name"] = req.toolChoice.name;
        tc["function"] = fn;
      }
      out["tool_choice"] = tc;
    }
  }
  if (req.toolChoice.hasDisableParallel && req.toolChoice.disableParallel &&
      !req.parallelToolCalls.has_value()) {
    out["parallel_tool_calls"] = false;
  } else if (req.parallelToolCalls.has_value()) {
    out["parallel_tool_calls"] = *req.parallelToolCalls;
  }
  if (req.maxOutputTokens) {
    out["max_completion_tokens"] = static_cast<Json::Int64>(*req.maxOutputTokens);
  }
  if (req.sampling.temperature) out["temperature"] = *req.sampling.temperature;
  if (req.sampling.topP) out["top_p"] = *req.sampling.topP;
  if (req.sampling.frequencyPenalty) {
    out["frequency_penalty"] = *req.sampling.frequencyPenalty;
  }
  if (req.sampling.presencePenalty) out["presence_penalty"] = *req.sampling.presencePenalty;
  if (req.sampling.seed) out["seed"] = static_cast<Json::Int64>(*req.sampling.seed);
  if (!req.sampling.stop.empty()) {
    Json::Value stop(Json::arrayValue);
    for (const auto& s : req.sampling.stop) stop.append(s);
    out["stop"] = stop;
  }
  out["stream"] = stream;
  if (stream) {
    Json::Value so(Json::objectValue);
    so["include_usage"] = true;
    out["stream_options"] = so;
  }
  if (req.responseFormat) {
    const auto& rf = *req.responseFormat;
    if (rf.type == "json_object") {
      Json::Value j(Json::objectValue);
      j["type"] = "json_object";
      out["response_format"] = j;
    } else if (rf.type == "json_schema") {
      Json::Value j(Json::objectValue);
      if (rf.rawProtocol == "openai_chat" && rf.raw.isObject()) {
        j = rf.raw;
      } else {
        j["type"] = "json_schema";
        Json::Value js(Json::objectValue);
        js["name"] = rf.name.empty() ? "response" : rf.name;
        if (!rf.description.empty()) js["description"] = rf.description;
        js["schema"] = rf.schema;
        if (rf.hasStrict) js["strict"] = rf.strict;
        j["json_schema"] = js;
      }
      out["response_format"] = j;
    } else if (rf.type == "text") {
      Json::Value j(Json::objectValue);
      j["type"] = "text";
      out["response_format"] = j;
    }
  }
  if (req.reasoning) {
    if (req.reasoning->rawProtocol == "openai_chat" && req.reasoning->raw.isString()) {
      out["reasoning_effort"] = req.reasoning->raw;
    } else {
      const std::string effort = inferReasoningEffort(*req.reasoning);
      if (!effort.empty()) out["reasoning_effort"] = effort;
    }
  }
  if (!req.user.empty()) out["user"] = req.user;
  if (req.metadata.isObject() && !req.metadata.empty()) out["metadata"] = req.metadata;
  if (allowUnknownFields && req.sourceProtocol == Protocol::OpenAIChat) {
    passthroughUnknownFields(
        out, req.raw,
        {"model", "messages", "tools", "functions", "tool_choice", "function_call",
         "parallel_tool_calls", "max_completion_tokens", "max_tokens", "temperature", "top_p",
         "frequency_penalty", "presence_penalty", "seed", "stop", "response_format",
         "reasoning_effort", "stream", "stream_options", "metadata", "user", "n", "modalities",
         "audio", "prediction"});
  }
  return out;
}

bool responsesPartToJson(const IRPart& part, const std::string& role, Json::Value& out) {
  if (part.rawProtocol == "openai_responses" && part.raw.isObject()) {
    out = part.raw;
    return true;
  }
  if (part.type == "text") {
    out = Json::Value(Json::objectValue);
    out["type"] = role == "assistant" ? "output_text" : "input_text";
    out["text"] = part.text;
    return true;
  }
  if (part.type == "refusal") {
    out = Json::Value(Json::objectValue);
    out["type"] = "output_text";
    out["text"] = part.text.empty() ? part.data : part.text;
    return true;
  }
  if (part.type == "image") {
    out = Json::Value(Json::objectValue);
    out["type"] = "input_image";
    if (!part.fileId.empty() && part.url.empty() && part.data.empty()) {
      out["file_id"] = part.fileId;
    } else {
      out["image_url"] = dataUrlForPart(part, "image/png");
    }
    if (!part.detail.empty()) out["detail"] = part.detail;
    return true;
  }
  if (part.type == "file") {
    out = Json::Value(Json::objectValue);
    out["type"] = "input_file";
    if (!part.fileId.empty()) out["file_id"] = part.fileId;
    if (!part.fileName.empty()) out["filename"] = part.fileName;
    if (!part.data.empty()) out["file_data"] = part.data;
    if (!part.url.empty() && startsWith(part.url, "http")) out["file_url"] = part.url;
    return true;
  }
  if (part.type == "audio") {
    out = Json::Value(Json::objectValue);
    out["type"] = "input_audio";
    if (!part.fileId.empty() && part.url.empty() && part.data.empty()) {
      out["file_id"] = part.fileId;
    } else {
      out["audio_url"] = dataUrlForPart(part, "audio/wav");
    }
    if (!part.audioFormat.empty()) out["format"] = part.audioFormat;
    return true;
  }
  if (part.raw.isObject() && part.rawProtocol == "openai_responses") {
    out = part.raw;
    return true;
  }
  return false;
}

Json::Value encodeResponsesRequest(const IRRequest& req, const std::string& upstreamModel,
                                   bool stream, bool allowUnknownFields) {
  Json::Value out(Json::objectValue);
  out["model"] = upstreamModel;
  if (!req.instructions.empty()) out["instructions"] = req.instructions;

  Json::Value input(Json::arrayValue);
  for (const auto& item : req.input) {
    switch (item.type) {
      case IRItemType::Message: {
        if (item.rawProtocol == "openai_responses" && item.raw.isObject() &&
            item.raw["role"].isString() && item.raw.isMember("content")) {
          input.append(item.raw);
          break;
        }
        Json::Value msg(Json::objectValue);
        msg["type"] = "message";
        msg["role"] = item.role.empty() ? "user" : item.role;
        Json::Value content(Json::arrayValue);
        for (const auto& p : item.parts) {
          Json::Value j;
          if (responsesPartToJson(p, item.role, j)) content.append(j);
        }
        if (item.role == "user" && content.empty()) {
          Json::Value j(Json::objectValue);
          j["type"] = "input_text";
          j["text"] = "";
          content.append(j);
        }
        msg["content"] = content;
        input.append(msg);
        break;
      }
      case IRItemType::Reasoning: {
        if (item.rawProtocol == "openai_responses" && item.raw.isObject() &&
            item.raw["type"].isString()) {
          input.append(item.raw);
          break;
        }
        Json::Value r(Json::objectValue);
        r["type"] = "reasoning";
        if (!item.id.empty()) r["id"] = item.id;
        Json::Value summary(Json::arrayValue);
        if (!item.summary.empty()) {
          for (const auto& s : item.summary) {
            Json::Value part(Json::objectValue);
            part["type"] = "summary_text";
            part["text"] = s;
            summary.append(part);
          }
        } else if (!item.text.empty()) {
          Json::Value part(Json::objectValue);
          part["type"] = "summary_text";
          part["text"] = item.text;
          summary.append(part);
        }
        r["summary"] = summary;
        if (!item.encryptedContent.empty()) r["encrypted_content"] = item.encryptedContent;
        input.append(r);
        break;
      }
      case IRItemType::FunctionCall: {
        if (item.rawProtocol == "openai_responses" && item.raw.isObject() &&
            item.raw["type"].isString()) {
          input.append(item.raw);
          break;
        }
        Json::Value fc(Json::objectValue);
        if (item.toolType == "custom") {
          fc["type"] = "custom_tool_call";
          fc["call_id"] = item.callId.empty() ? item.id : item.callId;
          fc["name"] = item.name;
          fc["input"] = item.arguments;
        } else {
          fc["type"] = "function_call";
          fc["call_id"] = item.callId.empty() ? item.id : item.callId;
          fc["name"] = item.name;
          fc["arguments"] = item.arguments;
        }
        if (!item.id.empty()) fc["id"] = item.id;
        input.append(fc);
        break;
      }
      case IRItemType::FunctionCallOutput: {
        if (item.rawProtocol == "openai_responses" && item.raw.isObject() &&
            item.raw["type"].isString()) {
          input.append(item.raw);
          break;
        }
        Json::Value fo(Json::objectValue);
        fo["type"] = item.toolType == "custom" ? "custom_tool_call_output"
                                               : "function_call_output";
        fo["call_id"] = item.callId;
        if (!item.parts.empty()) {
          Json::Value arr(Json::arrayValue);
          for (const auto& p : item.parts) {
            Json::Value j;
            if (responsesPartToJson(p, "user", j)) arr.append(j);
          }
          fo["output"] = arr;
        } else {
          fo["output"] = item.output;
        }
        input.append(fo);
        break;
      }
      case IRItemType::Compaction: {
        if (item.rawProtocol == "openai_responses" && item.raw.isObject() &&
            item.raw["type"].isString()) {
          input.append(item.raw);
        } else {
          Json::Value comp(Json::objectValue);
          comp["type"] = "compaction";
          if (!item.id.empty()) comp["id"] = item.id;
          if (!item.encryptedContent.empty()) {
            comp["encrypted_content"] = item.encryptedContent;
          } else if (item.raw.isObject() && item.raw["encrypted_content"].isString()) {
            comp["encrypted_content"] = item.raw["encrypted_content"].asString();
          } else {
            comp["encrypted_content"] = item.text;
          }
          input.append(comp);
        }
        break;
      }
      case IRItemType::BuiltinToolCall:
      case IRItemType::BuiltinToolOutput: {
        if (item.rawProtocol == "openai_responses" && item.raw.isObject() &&
            item.raw["type"].isString()) {
          input.append(item.raw);
        } else {
          throw ApiError(400, "unsupported_input_item",
                         "Responses upstream cannot express this builtin tool item");
        }
        break;
      }
      case IRItemType::Unknown: {
        if (item.rawProtocol == "openai_responses" && item.raw.isObject()) {
          input.append(item.raw);
        }
        break;
      }
    }
  }
  out["input"] = input;

  if (!req.tools.empty()) {
    Json::Value tools(Json::arrayValue);
    for (const auto& t : req.tools) {
      if (t.rawProtocol == "openai_responses" && t.raw.isObject() && t.raw["type"].isString()) {
        tools.append(t.raw);
        continue;
      }
      Json::Value tool(Json::objectValue);
      if (t.kind == IRToolKind::Builtin) {
        throw ApiError(400, "unsupported_tool_type",
                       "Responses upstream cannot express this builtin tool");
      }
      if (t.kind == IRToolKind::Custom) {
        tool["type"] = "custom";
        tool["name"] = t.name;
        if (!t.description.empty()) tool["description"] = t.description;
        if (t.raw.isObject() && t.raw["format"].isObject()) {
          tool["format"] = t.raw["format"];
        } else if (t.raw.isObject() && t.raw["custom"].isObject() &&
                   t.raw["custom"]["format"].isObject()) {
          tool["format"] = t.raw["custom"]["format"];
        }
      } else {
        tool["type"] = "function";
        tool["name"] = t.name;
        if (!t.description.empty()) tool["description"] = t.description;
        tool["parameters"] = t.parameters;
        if (t.strict) tool["strict"] = true;
      }
      tools.append(tool);
    }
    out["tools"] = tools;
  }
  if (!req.toolChoice.mode.empty()) {
    if (req.toolChoice.rawProtocol == "openai_responses" && req.toolChoice.raw.isObject()) {
      out["tool_choice"] = req.toolChoice.raw;
    } else if (req.toolChoice.mode == "auto" || req.toolChoice.mode == "none" ||
               req.toolChoice.mode == "required") {
      out["tool_choice"] = req.toolChoice.mode;
    } else if (req.toolChoice.mode == "tool") {
      Json::Value tc(Json::objectValue);
      bool isCustom = false;
      for (const auto& t : req.tools) {
        if (t.name == req.toolChoice.name && t.kind == IRToolKind::Custom) isCustom = true;
      }
      tc["type"] = isCustom ? "custom" : "function";
      tc["name"] = req.toolChoice.name;
      out["tool_choice"] = tc;
    }
  }
  if (req.toolChoice.hasDisableParallel && req.toolChoice.disableParallel &&
      !req.parallelToolCalls.has_value()) {
    out["parallel_tool_calls"] = false;
  } else if (req.parallelToolCalls.has_value()) {
    out["parallel_tool_calls"] = *req.parallelToolCalls;
  }
  if (req.maxOutputTokens) {
    out["max_output_tokens"] = static_cast<Json::Int64>(*req.maxOutputTokens);
  }
  if (req.sampling.temperature) out["temperature"] = *req.sampling.temperature;
  if (req.sampling.topP) out["top_p"] = *req.sampling.topP;
  out["stream"] = stream;

  if (req.responseFormat) {
    const auto& rf = *req.responseFormat;
    Json::Value text(Json::objectValue);
    if (rf.rawProtocol == "openai_responses" && rf.raw.isObject()) {
      text["format"] = rf.raw;
    } else if (rf.type == "json_object") {
      Json::Value fmt(Json::objectValue);
      fmt["type"] = "json_object";
      text["format"] = fmt;
    } else if (rf.type == "json_schema") {
      Json::Value fmt(Json::objectValue);
      fmt["type"] = "json_schema";
      fmt["name"] = rf.name.empty() ? "response" : rf.name;
      if (!rf.description.empty()) fmt["description"] = rf.description;
      fmt["schema"] = rf.schema;
      if (rf.hasStrict) fmt["strict"] = rf.strict;
      text["format"] = fmt;
    } else if (rf.type == "text") {
      Json::Value fmt(Json::objectValue);
      fmt["type"] = "text";
      text["format"] = fmt;
    }
    if (!text.empty()) out["text"] = text;
  }
  if (req.reasoning) {
    if (req.reasoning->rawProtocol == "openai_responses" && req.reasoning->raw.isObject()) {
      out["reasoning"] = req.reasoning->raw;
    } else {
      Json::Value r(Json::objectValue);
      const std::string effort = inferReasoningEffort(*req.reasoning);
      if (!effort.empty()) r["effort"] = effort;
      if (!req.reasoning->summary.empty()) r["summary"] = req.reasoning->summary;
      if (!r.empty()) out["reasoning"] = r;
    }
  }
  if (!req.user.empty()) out["user"] = req.user;
  if (req.metadata.isObject() && !req.metadata.empty()) out["metadata"] = req.metadata;
  if (allowUnknownFields && req.sourceProtocol == Protocol::OpenAIResponses) {
    passthroughUnknownFields(
        out, req.raw,
        {"model", "input", "instructions", "tools", "tool_choice", "parallel_tool_calls",
         "max_output_tokens", "temperature", "top_p", "text", "reasoning", "metadata", "user",
         "stream", "stream_options", "previous_response_id", "conversation", "background",
         "store", "generate"});
  }
  return out;
}

Json::Value anthropicBlockFromPart(const IRPart& part) {
  if (part.rawProtocol == "anthropic_messages" && part.raw.isObject()) return part.raw;
  if (part.type == "text" || part.type == "refusal") {
    Json::Value b(Json::objectValue);
    b["type"] = "text";
    b["text"] = part.type == "refusal" ? (part.text.empty() ? part.data : part.text) : part.text;
    if (part.hasCacheControl()) b["cache_control"] = part.cacheControl;
    return b;
  }
  if (part.type == "image") {
    Json::Value b(Json::objectValue);
    b["type"] = "image";
    Json::Value src(Json::objectValue);
    if (!part.fileId.empty() && part.url.empty() && part.data.empty()) {
      src["type"] = "file";
      src["file_id"] = part.fileId;
    } else if (!part.data.empty() && !part.mediaType.empty()) {
      src["type"] = "base64";
      src["media_type"] = part.mediaType;
      src["data"] = part.data;
    } else {
      std::string media, data;
      if (!part.url.empty() && parseDataUri(part.url, media, data)) {
        src["type"] = "base64";
        src["media_type"] = media;
        src["data"] = data;
      } else {
        src["type"] = "url";
        src["url"] = part.url;
      }
    }
    b["source"] = src;
    if (part.hasCacheControl()) b["cache_control"] = part.cacheControl;
    return b;
  }
  if (part.type == "file") {
    Json::Value b(Json::objectValue);
    b["type"] = "document";
    Json::Value src(Json::objectValue);
    if (!part.fileId.empty() && part.url.empty() && part.data.empty()) {
      src["type"] = "file";
      src["file_id"] = part.fileId;
    } else if (!part.data.empty() && !part.mediaType.empty() &&
               part.mediaType != "text/plain") {
      src["type"] = "base64";
      src["media_type"] = part.mediaType;
      src["data"] = part.data;
    } else if (!part.text.empty()) {
      src["type"] = "text";
      src["media_type"] = part.mediaType.empty() ? "text/plain" : part.mediaType;
      src["data"] = part.text;
    } else if (!part.url.empty() && startsWith(part.url, "http")) {
      src["type"] = "url";
      src["url"] = part.url;
    } else if (!part.data.empty()) {
      src["type"] = "base64";
      src["media_type"] = part.mediaType.empty() ? "application/pdf" : part.mediaType;
      src["data"] = part.data;
    } else {
      src["type"] = "text";
      src["media_type"] = "text/plain";
      src["data"] = "";
    }
    b["source"] = src;
    if (!part.fileName.empty()) b["title"] = part.fileName;
    if (part.hasCacheControl()) b["cache_control"] = part.cacheControl;
    return b;
  }
  throw ApiError(400, "unsupported_content_part",
                 "Anthropic Messages upstream cannot express content part type '" + part.type +
                     "'");
}

std::string mapEffortToAnthropic(const std::string& effort) {
  if (effort == "minimal" || effort == "low") return "low";
  if (effort == "medium" || effort.empty()) return "medium";
  if (effort == "high") return "high";
  if (effort == "xhigh") return "xhigh";
  if (effort == "max") return "max";
  if (effort == "none") return "low";
  return effort;
}

int64_t effortBudget(const std::string& effort) {
  if (effort == "minimal") return 1024;
  if (effort == "low") return 2048;
  if (effort == "medium") return 4096;
  if (effort == "high") return 8192;
  if (effort == "xhigh") return 16384;
  if (effort == "max") return 32000;
  return 0;
}

Json::Value encodeAnthropicRequest(const IRRequest& req, const std::string& upstreamModel,
                                   bool stream, bool allowUnknownFields) {
  Json::Value out(Json::objectValue);
  out["model"] = upstreamModel;

  if (!req.instructionBlocks.empty()) {
    bool allString = true;
    bool allPlainText = req.instructionBlocks.size() == 1 &&
                        req.instructionBlocks[0].parts.size() == 1 &&
                        req.instructionBlocks[0].parts[0].type == "text" &&
                        !req.instructionBlocks[0].parts[0].hasCacheControl() &&
                        req.instructionBlocks[0].rawProtocol != "anthropic_messages";
    for (const auto& ins : req.instructionBlocks) {
      if (ins.rawProtocol != "anthropic_messages" || !ins.raw.isString()) allString = false;
    }
    if (allString) {
      out["system"] = req.instructions;
    } else if (allPlainText) {
      out["system"] = joinTextParts(req.instructionBlocks[0].parts);
    } else {
      Json::Value blocks(Json::arrayValue);
      for (const auto& ins : req.instructionBlocks) {
        if (ins.rawProtocol == "anthropic_messages" && ins.raw.isObject() &&
            ins.raw["type"].isString()) {
          blocks.append(ins.raw);
          continue;
        }
        if (ins.rawProtocol == "anthropic_messages" && ins.raw.isString()) {
          Json::Value b(Json::objectValue);
          b["type"] = "text";
          b["text"] = ins.raw.asString();
          blocks.append(b);
          continue;
        }
        for (const auto& p : ins.parts) {
          if (p.type == "text") {
            blocks.append(anthropicBlockFromPart(p));
          }
        }
      }
      if (blocks.size() == 1 && blocks[0].isObject() && blocks[0]["type"].isString() &&
          blocks[0]["type"].asString() == "text" && !blocks[0].isMember("cache_control")) {
        out["system"] = blocks[0]["text"];
      } else {
        out["system"] = blocks;
      }
    }
  } else if (!req.instructions.empty()) {
    out["system"] = req.instructions;
  }

  struct AnthMsg {
    std::string role;
    Json::Value blocks = Json::Value(Json::arrayValue);
  };
  std::vector<AnthMsg> messages;
  auto appendBlock = [&](const std::string& role, const Json::Value& block) {
    if (!messages.empty() && messages.back().role == role) {
      messages.back().blocks.append(block);
    } else {
      AnthMsg m;
      m.role = role;
      m.blocks.append(block);
      messages.push_back(std::move(m));
    }
  };

  for (const auto& item : req.input) {
    switch (item.type) {
      case IRItemType::Message: {
        std::string role = item.role.empty() ? "user" : item.role;
        if (role == "developer") role = "system";
        for (const auto& p : item.parts) {
          if (p.type == "audio") {
            throw ApiError(400, "unsupported_content_part",
                           "Anthropic Messages does not support audio content");
          }
          if (p.rawProtocol == "anthropic_messages" && p.raw.isObject()) {
            appendBlock(role, p.raw);
          } else if (p.type == "text" || p.type == "refusal" || p.type == "image" ||
                     p.type == "file") {
            appendBlock(role, anthropicBlockFromPart(p));
          }
        }
        break;
      }
      case IRItemType::Reasoning: {
        Json::Value block(Json::objectValue);
        if (item.rawProtocol == "anthropic_messages" && item.raw.isObject() &&
            item.raw["type"].isString()) {
          block = item.raw;
        } else if (!item.redactedData.empty()) {
          block["type"] = "redacted_thinking";
          block["data"] = item.redactedData;
        } else {
          std::string text = item.text;
          if (text.empty()) {
            for (size_t i = 0; i < item.summary.size(); ++i) {
              if (i) text += "\n";
              text += item.summary[i];
            }
          }
          if (!item.signature.empty()) {
            block["type"] = "thinking";
            block["thinking"] = text;
            block["signature"] = item.signature;
          } else if (!text.empty()) {
            block["type"] = "text";
            block["text"] = text;
          }
        }
        if (!block.empty()) appendBlock("assistant", block);
        break;
      }
      case IRItemType::FunctionCall: {
        Json::Value block(Json::objectValue);
        if (item.rawProtocol == "anthropic_messages" && item.raw.isObject() &&
            item.raw["type"].isString()) {
          block = item.raw;
        } else {
          block["type"] = "tool_use";
          block["id"] = item.callId.empty() ? item.id : item.callId;
          if (block["id"].asString().empty()) block["id"] = "toolu_" + newId().substr(0, 20);
          block["name"] = item.name;
          Json::Value input(Json::objectValue);
          if (item.toolType == "custom") {
            input["input"] = item.arguments;
          } else {
            Json::Value parsed;
            if (!item.arguments.empty() && tryParseJson(item.arguments, parsed) &&
                parsed.isObject()) {
              input = parsed;
            } else if (!item.arguments.empty()) {
              throw ApiError(400, "invalid_tool_arguments",
                             "Tool call arguments must be a JSON object");
            }
          }
          block["input"] = input;
        }
        appendBlock("assistant", block);
        break;
      }
      case IRItemType::FunctionCallOutput: {
        Json::Value block(Json::objectValue);
        if (item.rawProtocol == "anthropic_messages" && item.raw.isObject() &&
            item.raw["type"].isString()) {
          block = item.raw;
        } else {
          block["type"] = "tool_result";
          block["tool_use_id"] = item.callId;
          if (!item.parts.empty()) {
            Json::Value arr(Json::arrayValue);
            bool hasNonText = false;
            for (const auto& p : item.parts) {
              if (p.type != "text" && p.type != "refusal") hasNonText = true;
            }
            if (hasNonText) {
              for (const auto& p : item.parts) {
                arr.append(anthropicBlockFromPart(p));
              }
              block["content"] = arr;
            } else {
              block["content"] = toolOutputText(item);
            }
          } else {
            block["content"] = item.output;
          }
          if (item.isError) block["is_error"] = true;
        }
        appendBlock("user", block);
        break;
      }
      case IRItemType::BuiltinToolCall:
      case IRItemType::BuiltinToolOutput: {
        if (item.rawProtocol == "anthropic_messages" && item.raw.isObject() &&
            item.raw["type"].isString()) {
          appendBlock("assistant", item.raw);
        } else {
          throw ApiError(400, "unsupported_input_item",
                         "Anthropic Messages upstream cannot express this builtin item");
        }
        break;
      }
      case IRItemType::Compaction: {
        if (item.rawProtocol == "anthropic_messages" && item.raw.isObject() &&
            item.raw["type"].isString()) {
          appendBlock("assistant", item.raw);
        } else {
          // Degrade Responses compaction items to summary text for Anthropic.
          Json::Value block(Json::objectValue);
          block["type"] = "text";
          block["text"] = compactionFallbackText(item);
          appendBlock("user", block);
        }
        break;
      }
      case IRItemType::Unknown: {
        if (item.rawProtocol == "anthropic_messages" && item.raw.isObject() &&
            item.raw["type"].isString()) {
          appendBlock("assistant", item.raw);
        }
        break;
      }
    }
  }

  Json::Value msgs(Json::arrayValue);
  for (const auto& m : messages) {
    if (m.blocks.empty()) continue;
    Json::Value jm(Json::objectValue);
    jm["role"] = m.role;
    jm["content"] = m.blocks;
    msgs.append(jm);
  }
  out["messages"] = msgs;

  int64_t maxTokens = req.maxOutputTokens.value_or(4096);
  Json::Value thinking(Json::objectValue);
  if (req.reasoning) {
    const auto& r = *req.reasoning;
    if (r.rawProtocol == "anthropic_messages" && r.raw.isObject()) {
      thinking = r.raw;
    } else {
      std::string type = r.type;
      if (type.empty()) {
        if (r.effort == "none" || r.effort == "disabled") type = "disabled";
        else if (!r.effort.empty() || r.budgetTokens.has_value()) type = "enabled";
      }
      if (!type.empty()) {
        thinking["type"] = type;
        if (type == "enabled") {
          int64_t budget = r.budgetTokens.value_or(effortBudget(r.effort));
          if (budget < 1024) budget = 1024;
          if (maxTokens <= budget) maxTokens = budget + 1024;
          thinking["budget_tokens"] = static_cast<Json::Int64>(budget);
        }
        if (!r.display.empty()) thinking["display"] = r.display;
      }
    }
  }
  if (thinking.isObject() && !thinking.empty()) out["thinking"] = thinking;
  out["max_tokens"] = static_cast<Json::Int64>(maxTokens);

  if (!req.tools.empty()) {
    Json::Value tools(Json::arrayValue);
    for (const auto& t : req.tools) {
      if (t.rawProtocol == "anthropic_messages" && t.raw.isObject()) {
        tools.append(t.raw);
        continue;
      }
      if (t.kind == IRToolKind::Builtin) {
        throw ApiError(400, "unsupported_tool_type",
                       "Anthropic Messages upstream cannot express this builtin tool");
      }
      Json::Value tool(Json::objectValue);
      tool["name"] = t.name;
      if (!t.description.empty()) tool["description"] = t.description;
      if (t.parameters.isObject() && !t.parameters.empty()) {
        tool["input_schema"] = t.parameters;
      } else {
        Json::Value schema(Json::objectValue);
        schema["type"] = "object";
        schema["properties"] = Json::Value(Json::objectValue);
        tool["input_schema"] = schema;
      }
      if (t.strict) tool["strict"] = true;
      tools.append(tool);
    }
    out["tools"] = tools;
  }

  if (!req.toolChoice.mode.empty() || req.parallelToolCalls.has_value()) {
    Json::Value tc(Json::objectValue);
    if (req.toolChoice.rawProtocol == "anthropic_messages" && req.toolChoice.raw.isObject()) {
      tc = req.toolChoice.raw;
    } else {
      if (req.toolChoice.mode == "none") {
        tc["type"] = "none";
      } else if (req.toolChoice.mode == "required") {
        tc["type"] = "any";
      } else if (req.toolChoice.mode == "tool") {
        tc["type"] = "tool";
        tc["name"] = req.toolChoice.name;
      } else if (!req.toolChoice.mode.empty()) {
        tc["type"] = "auto";
      }
    }
    if (req.toolChoice.hasDisableParallel) {
      tc["disable_parallel_tool_use"] = req.toolChoice.disableParallel;
    } else if (req.parallelToolCalls.has_value() && !*req.parallelToolCalls) {
      if (!tc.isMember("type")) tc["type"] = "auto";
      tc["disable_parallel_tool_use"] = true;
    }
    if (!tc.empty()) out["tool_choice"] = tc;
  }

  if (!req.sampling.stop.empty()) {
    Json::Value stop(Json::arrayValue);
    for (const auto& s : req.sampling.stop) stop.append(s);
    out["stop_sequences"] = stop;
  }
  // Sampling temperature/top_p/top_k are stripped for Anthropic Messages:
  // GA 2026-10-21 removed them and sending them returns 400.

  Json::Value outputConfig(Json::objectValue);
  const Json::Value* rawOc = extFind(req.ext, "anthropic_messages.output_config");
  if (rawOc && rawOc->isObject()) outputConfig = *rawOc;
  outputConfig.removeMember("format");
  if (req.responseFormat && req.responseFormat->type == "json_schema") {
    Json::Value fmt(Json::objectValue);
    if (req.responseFormat->rawProtocol == "anthropic_messages" &&
        req.responseFormat->raw.isObject()) {
      fmt = req.responseFormat->raw;
    } else {
      fmt["type"] = "json_schema";
      fmt["schema"] = req.responseFormat->schema;
    }
    outputConfig["format"] = fmt;
  }
  if (req.reasoning && !req.reasoning->effort.empty()) {
    const std::string& effort = req.reasoning->effort;
    const bool disabled = effort == "none" || effort == "disabled" ||
                          (req.reasoning->rawProtocol == "anthropic_messages" &&
                           req.reasoning->type == "disabled");
    if (disabled) {
      // thinking:{type:disabled} and output_config.effort are contradictory;
      // do not emit an effort when reasoning is turned off.
      outputConfig.removeMember("effort");
    } else {
      outputConfig["effort"] = mapEffortToAnthropic(effort);
    }
  }
  if (!outputConfig.empty()) out["output_config"] = outputConfig;

  if (req.cacheControl.isObject() && !req.cacheControl.empty()) {
    out["cache_control"] = req.cacheControl;
  }
  if (!req.user.empty() || (req.metadata.isObject() && !req.metadata.empty())) {
    Json::Value md = req.metadata.isObject() ? req.metadata : Json::Value(Json::objectValue);
    if (!req.user.empty()) md["user_id"] = req.user;
    out["metadata"] = md;
  }
  out["stream"] = stream;
  if (allowUnknownFields && req.sourceProtocol == Protocol::AnthropicMessages) {
    passthroughUnknownFields(
        out, req.raw,
        {"model", "max_tokens", "messages", "system", "tools", "tool_choice", "thinking",
         "output_config", "stream", "stop_sequences", "metadata", "cache_control",
         "temperature", "top_p", "top_k"});
  }
  return out;
}

// ============================== Usage conversions ==============================

} // namespace

Usage parseUsageForProtocol(Protocol protocol, const Json::Value& us) {
  Usage u;
  if (!us.isObject()) return u;
  u.raw = us;
  if (protocol == Protocol::OpenAIChat) {
    if (isNumeric(us["prompt_tokens"])) {
      u.promptTokens = clampUsageCount(us["prompt_tokens"]);
      u.hasPrompt = true;
    }
    if (isNumeric(us["completion_tokens"])) {
      u.completionTokens = clampUsageCount(us["completion_tokens"]);
      u.hasCompletion = true;
    }
    if (us["prompt_tokens_details"].isObject()) {
      const auto& d = us["prompt_tokens_details"];
      if (isNumeric(d["cached_tokens"])) {
        u.cacheReadTokens = clampUsageCount(d["cached_tokens"]);
        u.hasCacheRead = true;
      }
    }
    if (us["completion_tokens_details"].isObject()) {
      const auto& d = us["completion_tokens_details"];
      if (isNumeric(d["reasoning_tokens"])) {
        u.reasoningTokens = clampUsageCount(d["reasoning_tokens"]);
        u.hasReasoning = true;
      }
    }
  } else if (protocol == Protocol::OpenAIResponses) {
    if (isNumeric(us["input_tokens"])) {
      u.promptTokens = clampUsageCount(us["input_tokens"]);
      u.hasPrompt = true;
    }
    if (isNumeric(us["output_tokens"])) {
      u.completionTokens = clampUsageCount(us["output_tokens"]);
      u.hasCompletion = true;
    }
    if (us["input_tokens_details"].isObject()) {
      const auto& d = us["input_tokens_details"];
      if (isNumeric(d["cached_tokens"])) {
        u.cacheReadTokens = clampUsageCount(d["cached_tokens"]);
        u.hasCacheRead = true;
      }
    }
    if (us["output_tokens_details"].isObject()) {
      const auto& d = us["output_tokens_details"];
      if (isNumeric(d["reasoning_tokens"])) {
        u.reasoningTokens = clampUsageCount(d["reasoning_tokens"]);
        u.hasReasoning = true;
      }
    }
  } else {
    bool anyInput = false;
    if (isNumeric(us["input_tokens"])) {
      u.promptTokens += clampUsageCount(us["input_tokens"]);
      anyInput = true;
    }
    if (isNumeric(us["cache_read_input_tokens"])) {
      u.cacheReadTokens = clampUsageCount(us["cache_read_input_tokens"]);
      u.promptTokens += u.cacheReadTokens;
      u.hasCacheRead = true;
      anyInput = true;
    }
    if (isNumeric(us["cache_creation_input_tokens"])) {
      u.cacheWriteTokens = clampUsageCount(us["cache_creation_input_tokens"]);
      u.promptTokens += u.cacheWriteTokens;
      u.hasCacheWrite = true;
      anyInput = true;
    }
    // Anthropic reports input + cache_read + cache_creation separately; the
    // combined prompt total must obey the same per-counter cap as every
    // other protocol (no 300M total through three clamped 100M fields).
    if (u.promptTokens > kUsageCounterMax) u.promptTokens = kUsageCounterMax;
    if (anyInput) u.hasPrompt = true;
    if (isNumeric(us["output_tokens"])) {
      u.completionTokens = clampUsageCount(us["output_tokens"]);
      u.hasCompletion = true;
    }
    if (us["output_tokens_details"].isObject()) {
      const auto& d = us["output_tokens_details"];
      if (isNumeric(d["thinking_tokens"])) {
        u.reasoningTokens = clampUsageCount(d["thinking_tokens"]);
        u.hasReasoning = true;
      }
    }
  }
  return u;
}

Json::Value usageForProtocol(Protocol protocol, const Usage& usage) {
  Json::Value v(Json::objectValue);
  if (protocol == Protocol::OpenAIChat) {
    v["prompt_tokens"] = static_cast<Json::Int64>(usage.promptTokens);
    v["completion_tokens"] = static_cast<Json::Int64>(usage.completionTokens);
    v["total_tokens"] = static_cast<Json::Int64>(usage.totalTokens());
    Json::Value pd(Json::objectValue);
    pd["cached_tokens"] = static_cast<Json::Int64>(usage.cacheReadTokens);
    v["prompt_tokens_details"] = pd;
    Json::Value cd(Json::objectValue);
    cd["reasoning_tokens"] = static_cast<Json::Int64>(usage.reasoningTokens);
    v["completion_tokens_details"] = cd;
    return v;
  }
  if (protocol == Protocol::OpenAIResponses) {
    v["input_tokens"] = static_cast<Json::Int64>(usage.promptTokens);
    v["output_tokens"] = static_cast<Json::Int64>(usage.completionTokens);
    v["total_tokens"] = static_cast<Json::Int64>(usage.totalTokens());
    Json::Value id(Json::objectValue);
    id["cached_tokens"] = static_cast<Json::Int64>(usage.cacheReadTokens);
    v["input_tokens_details"] = id;
    Json::Value od(Json::objectValue);
    od["reasoning_tokens"] = static_cast<Json::Int64>(usage.reasoningTokens);
    v["output_tokens_details"] = od;
    return v;
  }
  int64_t uncached = usage.promptTokens - usage.cacheReadTokens - usage.cacheWriteTokens;
  if (uncached < 0) uncached = 0;
  v["input_tokens"] = static_cast<Json::Int64>(uncached);
  v["output_tokens"] = static_cast<Json::Int64>(usage.completionTokens);
  if (usage.cacheReadTokens > 0) {
    v["cache_read_input_tokens"] = static_cast<Json::Int64>(usage.cacheReadTokens);
  }
  if (usage.cacheWriteTokens > 0) {
    v["cache_creation_input_tokens"] = static_cast<Json::Int64>(usage.cacheWriteTokens);
  }
  if (usage.reasoningTokens > 0) {
    Json::Value od(Json::objectValue);
    od["thinking_tokens"] = static_cast<Json::Int64>(usage.reasoningTokens);
    v["output_tokens_details"] = od;
  }
  return v;
}

std::string finishReasonFromChat(const std::string& reason) {
  if (reason == "stop") return "end_turn";
  if (reason == "length") return "max_tokens";
  if (reason == "tool_calls" || reason == "function_call") return "tool_use";
  if (reason == "content_filter") return "content_filter";
  return reason;
}

std::string finishReasonFromAnthropic(const std::string& reason) {
  if (reason.empty()) return "end_turn";
  return reason;
}

std::string finishReasonToChat(const std::string& reason, bool hasToolCalls) {
  if (reason == "max_tokens" || reason == "model_context_window_exceeded") return "length";
  if (reason == "tool_use") return "tool_calls";
  if (reason == "content_filter" || reason == "refusal") return "content_filter";
  if (reason == "end_turn" || reason.empty()) return hasToolCalls ? "tool_calls" : "stop";
  if (reason == "stop_sequence" || reason == "pause_turn" ||
      reason == "schema_enforcement_failed") {
    return hasToolCalls ? "tool_calls" : "stop";
  }
  return "stop";
}

std::string finishReasonToAnthropic(const std::string& reason, bool hasToolCalls) {
  if (reason == "end_turn" || reason.empty()) return hasToolCalls ? "tool_use" : "end_turn";
  if (reason == "max_tokens") return "max_tokens";
  if (reason == "tool_use") return "tool_use";
  if (reason == "stop_sequence") return "stop_sequence";
  if (reason == "content_filter" || reason == "refusal") return "refusal";
  if (reason == "pause_turn") return "pause_turn";
  if (reason == "model_context_window_exceeded") return "model_context_window_exceeded";
  if (reason == "schema_enforcement_failed") return "schema_enforcement_failed";
  return "end_turn";
}

std::string finishReasonToResponsesStatus(const std::string& reason, bool& incomplete) {
  incomplete = reason == "max_tokens" || reason == "content_filter" ||
               reason == "model_context_window_exceeded";
  return incomplete ? "incomplete" : "completed";
}

std::string responsesIncompleteReason(const std::string& reason) {
  if (reason == "content_filter") return "content_filter";
  return "max_output_tokens";
}

bool hasToolCallItems(const std::vector<IRItem>& items) {
  for (const auto& item : items) {
    if (item.type == IRItemType::FunctionCall) return true;
  }
  return false;
}

void normalizeStopReasonForItems(const std::vector<IRItem>& items, std::string& stopReason) {
  if (stopReason == "stop") stopReason = "end_turn";
  if (stopReason.empty() || stopReason == "end_turn") {
    if (hasToolCallItems(items)) stopReason = "tool_use";
    else if (stopReason.empty()) stopReason = "end_turn";
  }
}

namespace {

// ============================== Response encoding ==============================

Json::Value encodeChatResponse(const IRResponse& resp, const std::string& clientModel,
                               const std::string& responseId) {
  Json::Value out(Json::objectValue);
  out["id"] = "chatcmpl-" + responseId;
  out["object"] = "chat.completion";
  out["created"] = static_cast<Json::Int64>(nowMs() / 1000);
  out["model"] = clientModel;
  Json::Value choices(Json::arrayValue);
  Json::Value choice(Json::objectValue);
  choice["index"] = 0;
  Json::Value msg(Json::objectValue);
  msg["role"] = "assistant";
  std::string text;
  std::string refusal;
  std::string reasoning;
  Json::Value toolCalls(Json::arrayValue);
  for (const auto& item : resp.output) {
    if (item.type == IRItemType::Message && (item.role.empty() || item.role == "assistant")) {
      for (const auto& p : item.parts) {
        if (p.type == "text") text += p.text;
        else if (p.type == "refusal") refusal += p.text.empty() ? p.data : p.text;
      }
    } else if (item.type == IRItemType::Reasoning) {
      std::string r = item.text;
      if (r.empty()) {
        for (size_t i = 0; i < item.summary.size(); ++i) {
          if (i) r += "\n";
          r += item.summary[i];
        }
      }
      if (!r.empty()) {
        if (!reasoning.empty()) reasoning += "\n";
        reasoning += r;
      }
    } else if (item.type == IRItemType::FunctionCall) {
      toolCalls.append(chatToolCallJson(item));
    }
  }
  if (!text.empty() || toolCalls.empty()) {
    msg["content"] = text;
  } else {
    msg["content"] = Json::Value(Json::nullValue);
  }
  if (!refusal.empty()) msg["refusal"] = refusal;
  if (!reasoning.empty()) msg["reasoning_content"] = reasoning;
  if (!toolCalls.empty()) msg["tool_calls"] = toolCalls;
  choice["message"] = msg;
  choice["finish_reason"] = finishReasonToChat(resp.finishReason, !toolCalls.empty());
  choices.append(choice);
  out["choices"] = choices;
  out["usage"] = usageForProtocol(Protocol::OpenAIChat, resp.usage);
  return out;
}

Json::Value responsesOutputItemToJson(const IRItem& item, bool& include) {
  include = true;
  if (item.rawProtocol == "openai_responses" && item.raw.isObject() &&
      item.raw["type"].isString()) {
    return item.raw;
  }
  Json::Value out(Json::objectValue);
  switch (item.type) {
    case IRItemType::Message: {
      out["type"] = "message";
      out["id"] = item.id.empty() ? "msg_" + newId() : item.id;
      out["status"] = "completed";
      out["role"] = "assistant";
      Json::Value content(Json::arrayValue);
      for (const auto& p : item.parts) {
        if (p.type == "text") {
          Json::Value c(Json::objectValue);
          c["type"] = "output_text";
          c["text"] = p.text;
          c["annotations"] = Json::Value(Json::arrayValue);
          content.append(c);
        } else if (p.type == "refusal") {
          Json::Value c(Json::objectValue);
          c["type"] = "refusal";
          c["refusal"] = p.text.empty() ? p.data : p.text;
          content.append(c);
        }
      }
      out["content"] = content;
      break;
    }
    case IRItemType::Reasoning: {
      out["type"] = "reasoning";
      out["id"] = item.id.empty() ? "rs_" + newId() : item.id;
      Json::Value summary(Json::arrayValue);
      if (!item.summary.empty()) {
        for (const auto& s : item.summary) {
          Json::Value part(Json::objectValue);
          part["type"] = "summary_text";
          part["text"] = s;
          summary.append(part);
        }
      } else if (!item.text.empty()) {
        Json::Value part(Json::objectValue);
        part["type"] = "summary_text";
        part["text"] = item.text;
        summary.append(part);
      }
      out["summary"] = summary;
      if (!item.encryptedContent.empty()) out["encrypted_content"] = item.encryptedContent;
      break;
    }
    case IRItemType::FunctionCall: {
      if (item.toolType == "custom") {
        out["type"] = "custom_tool_call";
        out["id"] = item.id.empty() ? "ctc_" + newId() : item.id;
        out["call_id"] = item.callId.empty() ? out["id"].asString() : item.callId;
        out["name"] = item.name;
        out["input"] = item.arguments;
        out["status"] = "completed";
      } else {
        out["type"] = "function_call";
        out["id"] = item.id.empty() ? "fc_" + newId() : item.id;
        out["call_id"] = item.callId.empty() ? out["id"].asString() : item.callId;
        out["name"] = item.name;
        out["arguments"] = item.arguments;
        out["status"] = "completed";
      }
      break;
    }
    case IRItemType::FunctionCallOutput: {
      out["type"] = item.toolType == "custom" ? "custom_tool_call_output"
                                             : "function_call_output";
      out["call_id"] = item.callId;
      out["output"] = toolOutputText(item);
      break;
    }
    case IRItemType::BuiltinToolCall:
    case IRItemType::BuiltinToolOutput:
    case IRItemType::Compaction:
    case IRItemType::Unknown: {
      if (item.raw.isObject() && !item.raw.empty()) {
        return item.raw;
      }
      include = false;
      break;
    }
  }
  return out;
}

Json::Value encodeResponsesResponse(const IRResponse& resp, const std::string& clientModel,
                                    const std::string& responseId) {
  Json::Value out(Json::objectValue);
  out["id"] = "resp_" + responseId;
  out["object"] = "response";
  out["created_at"] = static_cast<Json::Int64>(nowMs() / 1000);
  bool failed = resp.status == "failed";
  bool incomplete = false;
  std::string status = failed ? "failed"
                              : finishReasonToResponsesStatus(resp.finishReason, incomplete);
  out["status"] = status;
  if (failed) {
    out["error"] = resp.error.isObject() && !resp.error.empty()
                       ? resp.error
                       : Json::Value(Json::objectValue);
  } else {
    out["error"] = Json::Value(Json::nullValue);
  }
  if (incomplete) {
    Json::Value det(Json::objectValue);
    det["reason"] = responsesIncompleteReason(resp.finishReason);
    out["incomplete_details"] = det;
  } else {
    out["incomplete_details"] = Json::Value(Json::nullValue);
  }
  out["model"] = clientModel;
  Json::Value output(Json::arrayValue);
  std::string outputText;
  for (const auto& item : resp.output) {
    bool include = false;
    Json::Value j = responsesOutputItemToJson(item, include);
    if (!include) continue;
    if (item.type == IRItemType::Message && j.isObject() && j["content"].isArray()) {
      for (const auto& c : j["content"]) {
        if (c.isObject() && c["type"].isString() && c["type"].asString() == "output_text" &&
            c["text"].isString()) {
          outputText += c["text"].asString();
        }
      }
    }
    output.append(j);
  }
  out["output"] = output;
  out["output_text"] = outputText;
  out["usage"] = usageForProtocol(Protocol::OpenAIResponses, resp.usage);
  return out;
}

Json::Value anthropicResponseBlock(const IRItem& item, bool& include) {
  include = true;
  Json::Value out(Json::objectValue);
  if (item.type == IRItemType::Reasoning) {
    if (item.rawProtocol == "anthropic_messages" && item.raw.isObject() &&
        item.raw["type"].isString()) {
      return item.raw;
    }
    if (!item.redactedData.empty()) {
      out["type"] = "redacted_thinking";
      out["data"] = item.redactedData;
      return out;
    }
    std::string text = item.text;
    if (text.empty()) {
      for (size_t i = 0; i < item.summary.size(); ++i) {
        if (i) text += "\n";
        text += item.summary[i];
      }
    }
    if (!item.signature.empty()) {
      out["type"] = "thinking";
      out["thinking"] = text;
      out["signature"] = item.signature;
      return out;
    }
    if (!text.empty()) {
      out["type"] = "text";
      out["text"] = text;
      return out;
    }
    include = false;
    return out;
  }
  if (item.type == IRItemType::FunctionCall) {
    if (item.rawProtocol == "anthropic_messages" && item.raw.isObject() &&
        item.raw["type"].isString()) {
      return item.raw;
    }
    out["type"] = "tool_use";
    out["id"] = item.callId.empty() ? (item.id.empty() ? "toolu_" + newId() : item.id)
                                    : item.callId;
    out["name"] = item.name;
    Json::Value input(Json::objectValue);
    if (item.toolType == "custom") {
      input["input"] = item.arguments;
    } else if (!item.arguments.empty()) {
      Json::Value parsed;
      if (tryParseJson(item.arguments, parsed) && parsed.isObject()) input = parsed;
    }
    out["input"] = input;
    return out;
  }
  if (item.type == IRItemType::BuiltinToolCall || item.type == IRItemType::BuiltinToolOutput ||
      item.type == IRItemType::Compaction) {
    if (item.rawProtocol == "anthropic_messages" && item.raw.isObject() &&
        item.raw["type"].isString()) {
      return item.raw;
    }
    include = false;
    return out;
  }
  include = false;
  return out;
}

Json::Value encodeAnthropicResponse(const IRResponse& resp, const std::string& clientModel,
                                    const std::string& responseId) {
  Json::Value out(Json::objectValue);
  out["id"] = "msg_" + responseId;
  out["type"] = "message";
  out["role"] = "assistant";
  out["model"] = clientModel;
  Json::Value content(Json::arrayValue);
  for (const auto& item : resp.output) {
    if (item.type == IRItemType::Message) {
      if (!item.role.empty() && item.role != "assistant") continue;
      for (const auto& p : item.parts) {
        if (p.type == "text" || p.type == "refusal" || p.type == "image" || p.type == "file") {
          content.append(anthropicBlockFromPart(p));
        } else if (p.type == "audio") {
          // No Anthropic equivalent; skip in degraded output.
        } else if (p.raw.isObject() && p.rawProtocol == "anthropic_messages") {
          content.append(p.raw);
        }
      }
    } else {
      bool include = false;
      Json::Value block = anthropicResponseBlock(item, include);
      if (include) content.append(block);
    }
  }
  out["content"] = content;
  out["stop_reason"] = finishReasonToAnthropic(resp.finishReason, hasToolCallItems(resp.output));
  out["stop_sequence"] = Json::Value(Json::nullValue);
  out["usage"] = usageForProtocol(Protocol::AnthropicMessages, resp.usage);
  return out;
}

} // namespace

// ============================== Response parsing ==============================

namespace {

IRResponse parseChatResponseBody(const Json::Value& body, const std::string& fallbackModel) {
  if (!body.isObject() || !body["choices"].isArray() || body["choices"].empty()) {
    throw ApiError(502, "upstream_invalid_response", "Upstream Chat response has no choices");
  }
  IRResponse resp;
  resp.id = body["id"].isString() ? body["id"].asString() : newId();
  resp.model = body["model"].isString() ? body["model"].asString() : fallbackModel;
  const auto& choice = body["choices"][0];
  const auto& msg = choice["message"];
  if (msg.isObject()) {
    std::string reasoning;
    if (msg["reasoning_content"].isString()) reasoning = msg["reasoning_content"].asString();
    else if (msg["reasoning"].isString()) reasoning = msg["reasoning"].asString();
    if (!reasoning.empty()) {
      IRItem r;
      r.type = IRItemType::Reasoning;
      r.text = reasoning;
      r.rawProtocol = "openai_chat";
      resp.output.push_back(std::move(r));
    }
    IRItem m;
    m.type = IRItemType::Message;
    m.role = "assistant";
    m.rawProtocol = "openai_chat";
    if (msg["content"].isString() && !msg["content"].asString().empty()) {
      m.parts.push_back(makeTextPart(msg["content"].asString()));
    }
    if (msg["refusal"].isString() && !msg["refusal"].asString().empty()) {
      IRPart p;
      p.type = "refusal";
      p.text = msg["refusal"].asString();
      m.parts.push_back(std::move(p));
    }
    if (!m.parts.empty()) resp.output.push_back(std::move(m));
    if (msg["tool_calls"].isArray()) {
      for (const auto& tc : msg["tool_calls"]) {
        if (!tc.isObject()) continue;
        IRItem item;
        item.type = IRItemType::FunctionCall;
        item.raw = tc;
        item.rawProtocol = "openai_chat";
        item.id = tc["id"].isString() ? tc["id"].asString() : newId();
        item.callId = item.id;
        const std::string type = tc["type"].isString() ? tc["type"].asString() : "function";
        if (type == "custom" && tc["custom"].isObject()) {
          item.toolType = "custom";
          item.name = tc["custom"]["name"].isString() ? tc["custom"]["name"].asString() : "";
          item.arguments =
              tc["custom"]["input"].isString() ? tc["custom"]["input"].asString() : "";
        } else {
          item.toolType = "function";
          const auto& fn = tc["function"];
          if (fn.isObject()) {
            item.name = fn["name"].isString() ? fn["name"].asString() : "";
            item.arguments = fn["arguments"].isString() ? fn["arguments"].asString() : "";
          }
        }
        resp.output.push_back(std::move(item));
      }
    }
  }
  resp.finishReason =
      finishReasonFromChat(choice["finish_reason"].isString() ? choice["finish_reason"].asString()
                                                              : "");
  resp.usage = parseUsageForProtocol(Protocol::OpenAIChat, body["usage"]);
  normalizeStopReasonForItems(resp.output, resp.finishReason);
  return resp;
}

IRResponse parseResponsesResponseBody(const Json::Value& body, const std::string& fallbackModel) {
  if (!body.isObject()) throw ApiError(502, "upstream_invalid_response", "Invalid Responses body");
  const std::string status = body["status"].isString() ? body["status"].asString() : "completed";
  if (status == "failed") {
    std::string msg = "Upstream response failed";
    if (body["error"].isObject() && body["error"]["message"].isString()) {
      msg = sanitizeForLog(body["error"]["message"].asString(), 300);
    }
    throw ApiError(502, "upstream_failed", msg);
  }
  IRResponse resp;
  resp.id = body["id"].isString() ? body["id"].asString() : newId();
  resp.model = body["model"].isString() ? body["model"].asString() : fallbackModel;
  if (body["output"].isArray()) {
    for (const auto& rawItem : body["output"]) {
      if (!rawItem.isObject()) continue;
      IRItem item = parseResponsesItem(rawItem);
      resp.output.push_back(std::move(item));
    }
  }
  if (status == "incomplete" && body["incomplete_details"].isObject() &&
      body["incomplete_details"]["reason"].isString()) {
    const std::string reason = body["incomplete_details"]["reason"].asString();
    if (reason == "max_output_tokens") resp.finishReason = "max_tokens";
    else if (reason == "content_filter") resp.finishReason = "content_filter";
    else if (reason == "steered") resp.finishReason = "end_turn";
    else resp.finishReason = "max_tokens";
  } else {
    resp.finishReason = "end_turn";
  }
  resp.usage = parseUsageForProtocol(Protocol::OpenAIResponses, body["usage"]);
  normalizeStopReasonForItems(resp.output, resp.finishReason);
  resp.status = status == "incomplete" ? "incomplete" : "completed";
  return resp;
}

IRResponse parseAnthropicResponseBody(const Json::Value& body, const std::string& fallbackModel) {
  if (!body.isObject()) throw ApiError(502, "upstream_invalid_response", "Invalid Anthropic body");
  if (body["type"].isString() && body["type"].asString() == "error") {
    std::string msg = "Upstream error";
    if (body["error"].isObject() && body["error"]["message"].isString()) {
      msg = sanitizeForLog(body["error"]["message"].asString(), 300);
    }
    throw ApiError(502, "upstream_error", msg);
  }
  IRResponse resp;
  resp.id = body["id"].isString() ? body["id"].asString() : newId();
  resp.model = body["model"].isString() ? body["model"].asString() : fallbackModel;
  if (body["content"].isArray()) {
    resp.output = anthropicContentToItems(body["content"], "assistant");
  }
  resp.finishReason = finishReasonFromAnthropic(
      body["stop_reason"].isString() ? body["stop_reason"].asString() : "end_turn");
  resp.usage = parseUsageForProtocol(Protocol::AnthropicMessages, body["usage"]);
  normalizeStopReasonForItems(resp.output, resp.finishReason);
  return resp;
}

} // namespace

IRRequest parseRequest(Protocol protocol, const Json::Value& body) {
  if (!body.isObject()) badRequest("Request body must be a JSON object");
  switch (protocol) {
    case Protocol::OpenAIChat:
      return parseChatRequest(body);
    case Protocol::OpenAIResponses:
      return parseResponsesRequest(body);
    case Protocol::AnthropicMessages:
      return parseAnthropicRequest(body);
  }
  badRequest("Unsupported protocol");
}

Json::Value encodeRequest(Protocol protocol, const IRRequest& req,
                          const std::string& upstreamModel, bool stream,
                          bool allowUnknownFields) {
  switch (protocol) {
    case Protocol::OpenAIChat:
      return encodeChatRequest(req, upstreamModel, stream, allowUnknownFields);
    case Protocol::OpenAIResponses:
      return encodeResponsesRequest(req, upstreamModel, stream, allowUnknownFields);
    case Protocol::AnthropicMessages:
      return encodeAnthropicRequest(req, upstreamModel, stream, allowUnknownFields);
  }
  return Json::Value(Json::objectValue);
}

IRItem parseResponsesItemJson(const Json::Value& item) { return parseResponsesItem(item); }

Json::Value encodeIRItemForResponses(const IRItem& item, bool& include) {
  return responsesOutputItemToJson(item, include);
}

Json::Value encodeIRItemForAnthropic(const IRItem& item, bool& include) {
  return anthropicResponseBlock(item, include);
}

IRResponse parseResponse(Protocol protocol, const Json::Value& body,
                         const std::string& fallbackModel) {
  switch (protocol) {
    case Protocol::OpenAIChat:
      return parseChatResponseBody(body, fallbackModel);
    case Protocol::OpenAIResponses:
      return parseResponsesResponseBody(body, fallbackModel);
    case Protocol::AnthropicMessages:
      return parseAnthropicResponseBody(body, fallbackModel);
  }
  throw ApiError(502, "upstream_invalid_response", "Unsupported protocol");
}

Json::Value encodeResponse(Protocol protocol, const IRResponse& resp,
                           const std::string& clientModel, const std::string& responseId) {
  switch (protocol) {
    case Protocol::OpenAIChat:
      return encodeChatResponse(resp, clientModel, responseId);
    case Protocol::OpenAIResponses:
      return encodeResponsesResponse(resp, clientModel, responseId);
    case Protocol::AnthropicMessages:
      return encodeAnthropicResponse(resp, clientModel, responseId);
  }
  return Json::Value(Json::objectValue);
}

// ============================== Capabilities & estimation ==============================

CapabilityRequirements capabilityRequirements(const IRRequest& req) {
  CapabilityRequirements r;
  r.clientProtocol = req.sourceProtocol;
  r.streaming = req.stream;
  r.tools = req.hasTools() || req.hasToolParts();
  r.jsonMode = req.responseFormat && req.responseFormat->type == "json_object";
  r.jsonSchema = req.responseFormat && req.responseFormat->type == "json_schema";
  r.vision = req.hasImages();
  r.reasoning = req.reasoning.has_value() &&
                (!req.reasoning->effort.empty() || !req.reasoning->type.empty() ||
                 req.reasoning->budgetTokens.has_value());
  r.stopSequences = !req.sampling.stop.empty();
  r.builtinTools = req.hasBuiltinTools();
  r.audio = req.hasAudio();
  return r;
}

bool protocolSupportsRequirements(Protocol targetProtocol, const CapabilityRequirements& req) {
  if (req.stopSequences && targetProtocol == Protocol::OpenAIResponses) return false;
  if (req.jsonMode && targetProtocol == Protocol::AnthropicMessages) return false;
  if (req.audio && targetProtocol == Protocol::AnthropicMessages) return false;
  if (req.builtinTools && targetProtocol != req.clientProtocol) return false;
  return true;
}

std::string mapModelForTemplate(const Json::Value& modelMapping, const std::string& model) {
  if (modelMapping.isObject() && modelMapping.isMember(model) &&
      modelMapping[model].isString() && !modelMapping[model].asString().empty()) {
    return modelMapping[model].asString();
  }
  return model;
}

int64_t estimateMessagesTokens(const std::vector<Message>& messages) {
  int64_t total = 0;
  for (const auto& m : messages) {
    total += 4;
    for (const auto& p : m.parts) {
      switch (p.type) {
        case PartType::Text:
        case PartType::Thinking:
          total += estimateTokensForText(p.text);
          break;
        case PartType::Image:
          total += 256;
          break;
        case PartType::ToolUse:
          total += estimateTokensForText(p.toolName) +
                   estimateTokensForText(p.toolInputRaw.empty() ? dumpJson(p.toolInput)
                                                               : p.toolInputRaw) +
                   8;
          break;
        case PartType::ToolResult:
          total += estimateTokensForText(p.toolResultText) + 4;
          break;
      }
    }
  }
  return total;
}

int64_t estimatePromptTokens(const IRRequest& req) {
  int64_t total = 3 + estimateTokensForText(req.instructions);
  for (const auto& item : req.input) {
    total += 4;
    switch (item.type) {
      case IRItemType::Message:
        for (const auto& p : item.parts) {
          if (p.type == "text" || p.type == "refusal") {
            total += estimateTokensForText(p.text);
          } else if (p.type == "image") {
            total += 256;
          } else if (p.type == "audio") {
            total += estimateTokensForText(p.data.empty() ? p.url : p.data);
          } else if (p.type == "file") {
            total += estimateTokensForText(p.data.empty() ? (p.text.empty() ? p.url : p.text)
                                                          : p.data);
          } else {
            total += estimateTokensForText(dumpJson(p.raw));
          }
        }
        break;
      case IRItemType::Reasoning:
        total += estimateTokensForText(item.text);
        for (const auto& s : item.summary) total += estimateTokensForText(s);
        break;
      case IRItemType::FunctionCall:
        total += estimateTokensForText(item.name) + estimateTokensForText(item.arguments) + 8;
        break;
      case IRItemType::FunctionCallOutput:
        total += estimateTokensForText(item.output) + 4;
        for (const auto& p : item.parts) total += estimateTokensForText(p.text) + 1;
        break;
      case IRItemType::BuiltinToolCall:
      case IRItemType::BuiltinToolOutput:
      case IRItemType::Compaction:
      case IRItemType::Unknown:
        total += estimateTokensForText(dumpJson(item.raw));
        break;
    }
  }
  for (const auto& t : req.tools) {
    total += 8 + estimateTokensForText(t.name) + estimateTokensForText(t.description) +
             estimateTokensForText(dumpJson(t.parameters));
  }
  return total;
}

} // namespace mr
