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

int64_t optionalPositiveInt(const Json::Value& obj, const char* key, bool& present) {
  present = false;
  if (!obj.isObject() || !obj.isMember(key) || obj[key].isNull()) return 0;
  const Json::Value& v = obj[key];
  if (!v.isIntegral() && !(v.isDouble() && std::floor(v.asDouble()) == v.asDouble())) {
    badRequest(std::string("Field '") + key + "' must be a positive integer");
  }
  int64_t n = v.isIntegral() ? v.asInt64() : static_cast<int64_t>(v.asDouble());
  if (n <= 0) badRequest(std::string("Field '") + key + "' must be > 0");
  present = true;
  return n;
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

void validateImageUrl(const std::string& url, Part& part) {
  if (startsWith(url, "data:")) {
    std::string media, data;
    if (!parseDataUri(url, media, data) || !startsWith(media, "image/")) {
      badRequest("Invalid image data URI", "invalid_image_url");
    }
    part.imageUrl = url;
    part.mediaType = media;
    part.imageData = data;
  } else if (startsWith(url, "http://") || startsWith(url, "https://")) {
    part.imageUrl = url;
  } else {
    badRequest("Image URL must be http(s) or an image data URI", "invalid_image_url");
  }
}

Json::Value parseToolArguments(const std::string& raw) {
  Json::Value v;
  if (raw.empty()) return Json::Value(Json::objectValue);
  if (tryParseJson(raw, v) && (v.isObject() || v.isArray())) return v;
  return Json::Value(Json::objectValue);
}

Part makeToolUsePart(const std::string& id, const std::string& name, const std::string& rawArgs) {
  Part p;
  p.type = PartType::ToolUse;
  p.toolUseId = id;
  p.toolName = name;
  p.toolInputRaw = rawArgs;
  p.toolInput = parseToolArguments(rawArgs);
  return p;
}

void appendSystem(std::string& system, const std::string& text) {
  if (text.empty()) return;
  if (!system.empty()) system += "\n";
  system += text;
}

std::vector<Part> parseChatContent(const Json::Value& content, bool allowImages,
                                   const std::string& context) {
  std::vector<Part> parts;
  if (content.isString()) {
    Part p;
    p.type = PartType::Text;
    p.text = content.asString();
    parts.push_back(std::move(p));
    return parts;
  }
  if (content.isNull()) return parts;
  if (!content.isArray()) badRequest("Message content must be a string or array (" + context + ")");
  for (const auto& item : content) {
    if (!item.isObject() || !item["type"].isString()) {
      badRequest("Content part must be an object with type (" + context + ")");
    }
    std::string type = item["type"].asString();
    if (type == "text") {
      if (!item["text"].isString()) badRequest("text content part requires string 'text'");
      Part p;
      p.type = PartType::Text;
      p.text = item["text"].asString();
      parts.push_back(std::move(p));
    } else if (type == "image_url") {
      if (!allowImages) unsupported("Image content is not allowed here (" + context + ")");
      std::string url;
      if (item["image_url"].isString()) {
        url = item["image_url"].asString();
      } else if (item["image_url"].isObject() && item["image_url"]["url"].isString()) {
        url = item["image_url"]["url"].asString();
      } else {
        badRequest("image_url content part requires image_url.url", "invalid_image_url");
      }
      Part p;
      p.type = PartType::Image;
      validateImageUrl(url, p);
      parts.push_back(std::move(p));
    } else {
      unsupported("Unsupported content part type: " + type, "unsupported_content_part");
    }
  }
  return parts;
}

std::string anthropicSystemText(const Json::Value& system) {
  if (system.isString()) return system.asString();
  if (!system.isArray()) badRequest("system must be a string or array of text blocks");
  std::string out;
  for (const auto& block : system) {
    if (!block.isObject() || !block["type"].isString() || block["type"].asString() != "text" ||
        !block["text"].isString()) {
      unsupported("Only text blocks are supported in system", "unsupported_content_part");
    }
    appendSystem(out, block["text"].asString());
  }
  return out;
}

std::string anthropicToolResultContent(const Json::Value& content) {
  if (content.isString()) return content.asString();
  if (content.isNull()) return std::string();
  if (!content.isArray()) badRequest("tool_result content must be a string or array");
  std::string out;
  for (const auto& block : content) {
    if (!block.isObject() || !block["type"].isString()) {
      badRequest("tool_result content block must be an object");
    }
    std::string type = block["type"].asString();
    if (type == "text" && block["text"].isString()) {
      if (!out.empty()) out += "\n";
      out += block["text"].asString();
    } else {
      unsupported("Only text blocks are supported in tool_result", "unsupported_content_part");
    }
  }
  return out;
}

std::string joinTextParts(const std::vector<Part>& parts, const std::string& sep = "\n") {
  std::string out;
  bool first = true;
  for (const auto& p : parts) {
    if (p.type != PartType::Text) continue;
    if (!first) out += sep;
    out += p.text;
    first = false;
  }
  return out;
}

// ---------- Chat Completions parsing ----------

NormalizedRequest parseChatRequest(const Json::Value& body) {
  NormalizedRequest req;
  req.clientProtocol = Protocol::OpenAIChat;
  req.model = requireStringField(body, "model");

  if (body.isMember("n") && !body["n"].isNull()) {
    if (!body["n"].isIntegral() || body["n"].asInt() != 1) {
      unsupported("Only n=1 is supported", "unsupported_parameter");
    }
  }
  if (jsonBool(body, "logprobs", false) ||
      (body.isMember("top_logprobs") && !body["top_logprobs"].isNull())) {
    unsupported("logprobs/top_logprobs are not supported");
  }
  if ((body.isMember("audio") && !body["audio"].isNull()) ||
      (body.isMember("prediction") && !body["prediction"].isNull()) ||
      (body.isMember("functions") && !body["functions"].isNull()) ||
      (body.isMember("function_call") && !body["function_call"].isNull())) {
    unsupported("Unsupported request field");
  }
  if (body.isMember("modalities") && !body["modalities"].isNull()) {
    const auto& mods = body["modalities"];
    bool onlyText = mods.isArray() && mods.size() == 1 && mods[0].isString() &&
                    mods[0].asString() == "text";
    if (!onlyText) unsupported("Only text modality is supported");
  }

  bool present = false;
  int64_t maxCompletion = optionalPositiveInt(body, "max_completion_tokens", present);
  if (present) {
    req.maxTokens = maxCompletion;
  } else {
    int64_t maxTokens = optionalPositiveInt(body, "max_tokens", present);
    if (present) req.maxTokens = maxTokens;
  }

  if (body.isMember("temperature") && !body["temperature"].isNull()) {
    if (!body["temperature"].isNumeric() || body["temperature"].isBool()) {
      badRequest("temperature must be a number");
    }
    double t = body["temperature"].asDouble();
    if (t < 0.0 || t > 2.0) badRequest("temperature must be between 0 and 2");
    req.temperature = t;
  }
  if (body.isMember("top_p") && !body["top_p"].isNull()) {
    if (!body["top_p"].isNumeric() || body["top_p"].isBool()) badRequest("top_p must be a number");
    double p = body["top_p"].asDouble();
    if (p < 0.0 || p > 1.0) badRequest("top_p must be between 0 and 1");
    req.topP = p;
  }
  if (body.isMember("stop") && !body["stop"].isNull()) {
    if (body["stop"].isString()) {
      req.stop.push_back(body["stop"].asString());
    } else if (body["stop"].isArray()) {
      for (const auto& s : body["stop"]) {
        if (!s.isString()) badRequest("stop must be a string or array of strings");
        req.stop.push_back(s.asString());
      }
    } else {
      badRequest("stop must be a string or array of strings");
    }
  }
  req.stream = jsonBool(body, "stream", false);
  if (body.isMember("user") && body["user"].isString()) req.user = body["user"].asString();
  if (body.isMember("metadata") && body["metadata"].isObject()) req.metadata = body["metadata"];
  if (body.isMember("reasoning_effort") && body["reasoning_effort"].isString()) {
    req.reasoningEffort = body["reasoning_effort"].asString();
  }

  if (body.isMember("response_format") && !body["response_format"].isNull()) {
    const auto& rf = body["response_format"];
    if (!rf.isObject() || !rf["type"].isString()) badRequest("response_format must be an object");
    std::string type = rf["type"].asString();
    if (type == "text") {
      req.responseFormat = "text";
    } else if (type == "json_object") {
      req.responseFormat = "json_object";
    } else if (type == "json_schema") {
      if (!rf["json_schema"].isObject()) badRequest("response_format.json_schema is required");
      const auto& js = rf["json_schema"];
      if (!js["name"].isString() || js["name"].asString().empty() ||
          !js["schema"].isObject()) {
        badRequest("response_format.json_schema requires name and schema");
      }
      req.responseFormat = "json_schema";
      req.responseFormatSchema = js;
    } else {
      unsupported("Unsupported response_format type: " + type);
    }
  }

  if (!body.isMember("messages") || !body["messages"].isArray() || body["messages"].empty()) {
    badRequest("messages must be a non-empty array");
  }
  for (const auto& m : body["messages"]) {
    if (!m.isObject() || !m["role"].isString()) {
      badRequest("Each message must be an object with role");
    }
    std::string role = m["role"].asString();
    if (role == "system" || role == "developer") {
      auto parts = parseChatContent(m["content"], false, "system message");
      std::string text = joinTextParts(parts);
      appendSystem(req.system, text);
    } else if (role == "user") {
      Message msg;
      msg.role = Role::User;
      msg.parts = parseChatContent(m["content"], true, "user message");
      if (msg.parts.empty()) badRequest("user message content must not be empty");
      req.messages.push_back(std::move(msg));
    } else if (role == "assistant") {
      Message msg;
      msg.role = Role::Assistant;
      auto parts = parseChatContent(m["content"], false, "assistant message");
      for (auto& p : parts) msg.parts.push_back(std::move(p));
      if (m.isMember("tool_calls") && !m["tool_calls"].isNull()) {
        if (!m["tool_calls"].isArray()) badRequest("tool_calls must be an array");
        for (const auto& tc : m["tool_calls"]) {
          if (!tc.isObject() || !tc["type"].isString() ||
              tc["type"].asString() != "function" || !tc["function"].isObject()) {
            unsupported("Only function tool calls are supported", "unsupported_tool_type");
          }
          const auto& fn = tc["function"];
          std::string id = tc["id"].isString() ? tc["id"].asString() : std::string();
          if (id.empty()) badRequest("tool_call.id is required");
          std::string name = fn["name"].isString() ? fn["name"].asString() : std::string();
          if (name.empty()) badRequest("tool_call.function.name is required");
          std::string args = fn["arguments"].isString() ? fn["arguments"].asString() : std::string();
          msg.parts.push_back(makeToolUsePart(id, name, args));
        }
      }
      if (msg.parts.empty()) badRequest("assistant message must contain content or tool_calls");
      req.messages.push_back(std::move(msg));
    } else if (role == "tool") {
      Message msg;
      msg.role = Role::Tool;
      std::string callId = requireStringField(m, "tool_call_id", "tool message");
      auto parts = parseChatContent(m["content"], false, "tool message");
      Part p;
      p.type = PartType::ToolResult;
      p.toolUseId = callId;
      p.toolResultText = joinTextParts(parts);
      msg.parts.push_back(std::move(p));
      req.messages.push_back(std::move(msg));
    } else {
      badRequest("Unsupported message role: " + role, "invalid_role");
    }
  }

  if (body.isMember("tools") && !body["tools"].isNull()) {
    if (!body["tools"].isArray()) badRequest("tools must be an array");
    for (const auto& t : body["tools"]) {
      if (!t.isObject() || !t["type"].isString() || t["type"].asString() != "function") {
        unsupported("Only function tools are supported", "unsupported_tool_type");
      }
      if (!t["function"].isObject()) badRequest("function tool requires function object");
      const auto& fn = t["function"];
      ToolDef def;
      def.name = requireStringField(fn, "name", "tool.function");
      if (def.name.size() > 128) badRequest("tool name too long");
      if (fn.isMember("description") && fn["description"].isString()) {
        def.description = fn["description"].asString();
      }
      if (fn.isMember("parameters") && !fn["parameters"].isNull()) {
        if (!fn["parameters"].isObject()) badRequest("tool parameters must be an object");
        def.parameters = fn["parameters"];
      } else {
        def.parameters = Json::Value(Json::objectValue);
        def.parameters["type"] = "object";
        def.parameters["properties"] = Json::Value(Json::objectValue);
      }
      def.strict = jsonBool(fn, "strict", false);
      req.tools.push_back(std::move(def));
    }
  }

  if (body.isMember("tool_choice") && !body["tool_choice"].isNull()) {
    const auto& tc = body["tool_choice"];
    if (tc.isString()) {
      std::string s = tc.asString();
      if (s != "auto" && s != "none" && s != "required") {
        badRequest("Invalid tool_choice", "invalid_tool_choice");
      }
      req.toolChoice = s;
    } else if (tc.isObject() && tc["type"].isString() && tc["type"].asString() == "function" &&
               tc["function"].isObject() && tc["function"]["name"].isString()) {
      req.toolChoice = tc["function"]["name"].asString();
    } else {
      unsupported("Unsupported tool_choice", "unsupported_tool_type");
    }
  }
  if (!req.toolChoice.empty() && req.toolChoice != "auto" && req.toolChoice != "none") {
    if (req.tools.empty()) badRequest("tool_choice requires tools");
    if (req.toolChoice != "required") {
      bool found = false;
      for (const auto& t : req.tools) {
        if (t.name == req.toolChoice) found = true;
      }
      if (!found) badRequest("tool_choice references an unknown tool", "invalid_tool_choice");
    }
  }
  return req;
}

// ---------- Responses parsing ----------

std::vector<Part> parseResponsesContent(const Json::Value& content, bool allowImages) {
  std::vector<Part> parts;
  if (content.isString()) {
    Part p;
    p.type = PartType::Text;
    p.text = content.asString();
    parts.push_back(std::move(p));
    return parts;
  }
  if (!content.isArray()) badRequest("Responses content must be a string or array");
  for (const auto& item : content) {
    if (!item.isObject() || !item["type"].isString()) {
      badRequest("Responses content part must be an object with type");
    }
    std::string type = item["type"].asString();
    if (type == "input_text" || type == "output_text" || type == "text") {
      if (!item["text"].isString()) badRequest("Text content part requires string text");
      Part p;
      p.type = PartType::Text;
      p.text = item["text"].asString();
      parts.push_back(std::move(p));
    } else if (type == "input_image") {
      if (!allowImages) unsupported("Image content is not allowed here");
      std::string url;
      if (item["image_url"].isString()) {
        url = item["image_url"].asString();
      } else if (item["image_url"].isObject() && item["image_url"]["url"].isString()) {
        url = item["image_url"]["url"].asString();
      } else if (item["url"].isString()) {
        url = item["url"].asString();
      } else {
        badRequest("input_image requires image_url", "invalid_image_url");
      }
      Part p;
      p.type = PartType::Image;
      validateImageUrl(url, p);
      parts.push_back(std::move(p));
    } else if (type == "refusal") {
      unsupported("refusal content is not supported", "unsupported_content_part");
    } else {
      unsupported("Unsupported Responses content part: " + type, "unsupported_content_part");
    }
  }
  return parts;
}

NormalizedRequest parseResponsesRequest(const Json::Value& body) {
  NormalizedRequest req;
  req.clientProtocol = Protocol::OpenAIResponses;
  req.model = requireStringField(body, "model");

  if ((body.isMember("previous_response_id") && !body["previous_response_id"].isNull()) ||
      (body.isMember("conversation") && !body["conversation"].isNull()) ||
      jsonBool(body, "background", false) ||
      (body.isMember("prompt") && !body["prompt"].isNull()) ||
      (body.isMember("stop") && !body["stop"].isNull())) {
    unsupported("Unsupported Responses request field");
  }

  if (body.isMember("instructions") && body["instructions"].isString()) {
    appendSystem(req.system, body["instructions"].asString());
  }
  bool present = false;
  int64_t maxOut = optionalPositiveInt(body, "max_output_tokens", present);
  if (present) req.maxTokens = maxOut;

  if (body.isMember("temperature") && !body["temperature"].isNull()) {
    if (!body["temperature"].isNumeric() || body["temperature"].isBool()) {
      badRequest("temperature must be a number");
    }
    req.temperature = body["temperature"].asDouble();
  }
  if (body.isMember("top_p") && !body["top_p"].isNull()) {
    if (!body["top_p"].isNumeric() || body["top_p"].isBool()) badRequest("top_p must be a number");
    req.topP = body["top_p"].asDouble();
  }
  req.stream = jsonBool(body, "stream", false);
  if (body.isMember("user") && body["user"].isString()) req.user = body["user"].asString();
  if (body.isMember("metadata") && body["metadata"].isObject()) req.metadata = body["metadata"];

  if (body.isMember("reasoning") && !body["reasoning"].isNull()) {
    if (!body["reasoning"].isObject()) badRequest("reasoning must be an object");
    req.reasoningPassthrough = body["reasoning"];
    if (body["reasoning"]["effort"].isString()) {
      req.reasoningEffort = body["reasoning"]["effort"].asString();
    }
  }

  if (body.isMember("text") && !body["text"].isNull()) {
    if (!body["text"].isObject()) badRequest("text must be an object");
    if (body["text"].isMember("format") && !body["text"]["format"].isNull()) {
      const auto& fmt = body["text"]["format"];
      if (!fmt.isObject() || !fmt["type"].isString()) badRequest("text.format must be an object");
      std::string type = fmt["type"].asString();
      if (type == "text") {
        req.responseFormat = "text";
      } else if (type == "json_object") {
        req.responseFormat = "json_object";
      } else if (type == "json_schema") {
        if (!fmt["name"].isString() || fmt["name"].asString().empty() ||
            !fmt["schema"].isObject()) {
          badRequest("text.format json_schema requires name and schema");
        }
        req.responseFormat = "json_schema";
        req.responseFormatSchema = fmt;
      } else {
        unsupported("Unsupported text.format type: " + type);
      }
    }
  }

  if (!body.isMember("input")) badRequest("input is required");
  const auto& input = body["input"];
  if (input.isString()) {
    Message msg;
    msg.role = Role::User;
    Part p;
    p.type = PartType::Text;
    p.text = input.asString();
    msg.parts.push_back(std::move(p));
    req.messages.push_back(std::move(msg));
  } else if (input.isArray()) {
    if (input.empty()) badRequest("input must not be empty");
    for (const auto& item : input) {
      if (item.isString()) {
        Message msg;
        msg.role = Role::User;
        Part p;
        p.type = PartType::Text;
        p.text = item.asString();
        msg.parts.push_back(std::move(p));
        req.messages.push_back(std::move(msg));
        continue;
      }
      if (!item.isObject()) badRequest("input items must be objects");
      std::string type = item["type"].isString() ? item["type"].asString() : std::string();
      if (type == "message" || (type.empty() && item.isMember("role"))) {
        if (!item["role"].isString()) badRequest("message item requires role");
        std::string role = item["role"].asString();
        auto parts = parseResponsesContent(item["content"], role == "user");
        if (role == "system" || role == "developer") {
          appendSystem(req.system, joinTextParts(parts));
        } else if (role == "user") {
          if (parts.empty()) badRequest("message content must not be empty");
          Message msg;
          msg.role = Role::User;
          msg.parts = std::move(parts);
          req.messages.push_back(std::move(msg));
        } else if (role == "assistant") {
          if (parts.empty()) badRequest("message content must not be empty");
          Message msg;
          msg.role = Role::Assistant;
          msg.parts = std::move(parts);
          req.messages.push_back(std::move(msg));
        } else {
          badRequest("Unsupported message role: " + role, "invalid_role");
        }
      } else if (type == "function_call") {
        std::string callId = requireStringField(item, "call_id", "function_call");
        std::string name = requireStringField(item, "name", "function_call");
        std::string args = item["arguments"].isString() ? item["arguments"].asString() : std::string();
        Message msg;
        msg.role = Role::Assistant;
        msg.parts.push_back(makeToolUsePart(callId, name, args));
        req.messages.push_back(std::move(msg));
      } else if (type == "function_call_output") {
        std::string callId = requireStringField(item, "call_id", "function_call_output");
        std::string output;
        const auto& out = item["output"];
        if (out.isString()) {
          output = out.asString();
        } else if (out.isArray()) {
          for (const auto& part : out) {
            if (part.isObject() && part["text"].isString()) {
              if (!output.empty()) output += "\n";
              output += part["text"].asString();
            } else if (part.isString()) {
              if (!output.empty()) output += "\n";
              output += part.asString();
            } else {
              unsupported("Unsupported function_call_output content",
                          "unsupported_content_part");
            }
          }
        } else if (!out.isNull()) {
          badRequest("function_call_output.output must be a string or array");
        }
        Message msg;
        msg.role = Role::Tool;
        Part p;
        p.type = PartType::ToolResult;
        p.toolUseId = callId;
        p.toolResultText = output;
        msg.parts.push_back(std::move(p));
        req.messages.push_back(std::move(msg));
      } else {
        unsupported("Unsupported input item type: " + type, "unsupported_input_item");
      }
    }
  } else {
    badRequest("input must be a string or array");
  }
  if (req.messages.empty()) badRequest("input must contain at least one message");

  if (body.isMember("tools") && !body["tools"].isNull()) {
    if (!body["tools"].isArray()) badRequest("tools must be an array");
    for (const auto& t : body["tools"]) {
      if (!t.isObject() || !t["type"].isString() || t["type"].asString() != "function") {
        unsupported("Only function tools are supported", "unsupported_tool_type");
      }
      ToolDef def;
      def.name = requireStringField(t, "name", "tool");
      if (t.isMember("description") && t["description"].isString()) {
        def.description = t["description"].asString();
      }
      if (t.isMember("parameters") && !t["parameters"].isNull()) {
        if (!t["parameters"].isObject()) badRequest("tool parameters must be an object");
        def.parameters = t["parameters"];
      } else {
        def.parameters = Json::Value(Json::objectValue);
        def.parameters["type"] = "object";
        def.parameters["properties"] = Json::Value(Json::objectValue);
      }
      def.strict = jsonBool(t, "strict", false);
      req.tools.push_back(std::move(def));
    }
  }

  if (body.isMember("tool_choice") && !body["tool_choice"].isNull()) {
    const auto& tc = body["tool_choice"];
    if (tc.isString()) {
      std::string s = tc.asString();
      if (s != "auto" && s != "none" && s != "required") {
        badRequest("Invalid tool_choice", "invalid_tool_choice");
      }
      req.toolChoice = s;
    } else if (tc.isObject() && tc["type"].isString() && tc["type"].asString() == "function" &&
               tc["name"].isString()) {
      req.toolChoice = tc["name"].asString();
    } else {
      unsupported("Unsupported tool_choice", "unsupported_tool_type");
    }
  }
  if (!req.toolChoice.empty() && req.toolChoice != "auto" && req.toolChoice != "none") {
    if (req.tools.empty()) badRequest("tool_choice requires tools");
    if (req.toolChoice != "required") {
      bool found = false;
      for (const auto& t : req.tools) {
        if (t.name == req.toolChoice) found = true;
      }
      if (!found) badRequest("tool_choice references an unknown tool", "invalid_tool_choice");
    }
  }
  return req;
}

// ---------- Anthropic parsing ----------

NormalizedRequest parseAnthropicRequest(const Json::Value& body) {
  NormalizedRequest req;
  req.clientProtocol = Protocol::AnthropicMessages;
  req.model = requireStringField(body, "model");
  if (body.isMember("mcp_servers") && !body["mcp_servers"].isNull()) {
    unsupported("mcp_servers are not supported");
  }
  if (body.isMember("container") && !body["container"].isNull()) {
    unsupported("container is not supported");
  }
  if (body.isMember("system") && !body["system"].isNull()) {
    req.system = anthropicSystemText(body["system"]);
  }
  bool present = false;
  int64_t maxTokens = optionalPositiveInt(body, "max_tokens", present);
  if (!present) badRequest("max_tokens is required for Anthropic Messages");
  req.maxTokens = maxTokens;

  if (body.isMember("temperature") && !body["temperature"].isNull()) {
    if (!body["temperature"].isNumeric() || body["temperature"].isBool()) {
      badRequest("temperature must be a number");
    }
    double t = body["temperature"].asDouble();
    if (t < 0.0 || t > 1.0) badRequest("temperature must be between 0 and 1");
    req.temperature = t;
  }
  if (body.isMember("top_p") && !body["top_p"].isNull()) {
    if (!body["top_p"].isNumeric() || body["top_p"].isBool()) badRequest("top_p must be a number");
    req.topP = body["top_p"].asDouble();
  }
  if (body.isMember("stop_sequences") && !body["stop_sequences"].isNull()) {
    if (!body["stop_sequences"].isArray()) badRequest("stop_sequences must be an array");
    for (const auto& s : body["stop_sequences"]) {
      if (!s.isString()) badRequest("stop_sequences must contain strings");
      req.stop.push_back(s.asString());
    }
  }
  req.stream = jsonBool(body, "stream", false);
  if (body.isMember("metadata") && body["metadata"].isObject()) req.metadata = body["metadata"];
  if (body.isMember("thinking") && !body["thinking"].isNull()) {
    if (!body["thinking"].isObject()) badRequest("thinking must be an object");
    req.reasoningPassthrough = body["thinking"];
    if (body["thinking"]["effort"].isString()) {
      req.reasoningEffort = body["thinking"]["effort"].asString();
    }
  }

  if (!body.isMember("messages") || !body["messages"].isArray() || body["messages"].empty()) {
    badRequest("messages must be a non-empty array");
  }
  for (const auto& m : body["messages"]) {
    if (!m.isObject() || !m["role"].isString()) badRequest("message requires role");
    std::string role = m["role"].asString();
    if (role != "user" && role != "assistant") {
      badRequest("Anthropic messages support only user and assistant roles", "invalid_role");
    }
    Message msg;
    msg.role = role == "assistant" ? Role::Assistant : Role::User;
    const auto& content = m["content"];
    if (content.isString()) {
      Part p;
      p.type = PartType::Text;
      p.text = content.asString();
      msg.parts.push_back(std::move(p));
    } else if (content.isArray()) {
      for (const auto& block : content) {
        if (!block.isObject() || !block["type"].isString()) {
          badRequest("content block must be an object with type");
        }
        std::string type = block["type"].asString();
        if (type == "text") {
          if (!block["text"].isString()) badRequest("text block requires text");
          Part p;
          p.type = PartType::Text;
          p.text = block["text"].asString();
          msg.parts.push_back(std::move(p));
        } else if (type == "image") {
          if (!block["source"].isObject() || !block["source"]["type"].isString()) {
            badRequest("image block requires source", "invalid_image_url");
          }
          const auto& src = block["source"];
          std::string st = src["type"].asString();
          Part p;
          p.type = PartType::Image;
          if (st == "base64") {
            if (!src["media_type"].isString() || !src["data"].isString() ||
                src["data"].asString().empty()) {
              badRequest("base64 image source requires media_type and data",
                         "invalid_image_url");
            }
            p.mediaType = src["media_type"].asString();
            p.imageData = src["data"].asString();
            p.imageUrl = "data:" + p.mediaType + ";base64," + p.imageData;
          } else if (st == "url") {
            if (!src["url"].isString()) badRequest("url image source requires url", "invalid_image_url");
            validateImageUrl(src["url"].asString(), p);
          } else {
            unsupported("Unsupported image source type: " + st, "unsupported_image_source");
          }
          msg.parts.push_back(std::move(p));
        } else if (type == "tool_use") {
          if (msg.role != Role::Assistant) badRequest("tool_use blocks must be in assistant messages");
          std::string id = requireStringField(block, "id", "tool_use");
          std::string name = requireStringField(block, "name", "tool_use");
          if (!block["input"].isObject()) badRequest("tool_use.input must be an object");
          Part p;
          p.type = PartType::ToolUse;
          p.toolUseId = id;
          p.toolName = name;
          p.toolInput = block["input"];
          p.toolInputRaw = dumpJson(block["input"]);
          msg.parts.push_back(std::move(p));
        } else if (type == "tool_result") {
          if (msg.role != Role::User) badRequest("tool_result blocks must be in user messages");
          std::string toolUseId = requireStringField(block, "tool_use_id", "tool_result");
          Part p;
          p.type = PartType::ToolResult;
          p.toolUseId = toolUseId;
          p.toolResultText = anthropicToolResultContent(block["content"]);
          p.isError = jsonBool(block, "is_error", false);
          msg.parts.push_back(std::move(p));
        } else {
          unsupported("Unsupported Anthropic content block: " + type, "unsupported_content_part");
        }
      }
    } else {
      badRequest("message content must be a string or array");
    }
    if (msg.parts.empty()) badRequest("message content must not be empty");
    req.messages.push_back(std::move(msg));
  }

  if (body.isMember("tools") && !body["tools"].isNull()) {
    if (!body["tools"].isArray()) badRequest("tools must be an array");
    for (const auto& t : body["tools"]) {
      if (!t.isObject()) badRequest("tool must be an object");
      if (t.isMember("type") && t["type"].isString() && t["type"].asString() != "custom") {
        unsupported("Only custom function tools are supported", "unsupported_tool_type");
      }
      ToolDef def;
      def.name = requireStringField(t, "name", "tool");
      if (t.isMember("description") && t["description"].isString()) {
        def.description = t["description"].asString();
      }
      if (!t["input_schema"].isObject()) badRequest("tool input_schema must be an object");
      def.parameters = t["input_schema"];
      req.tools.push_back(std::move(def));
    }
  }

  if (body.isMember("tool_choice") && !body["tool_choice"].isNull()) {
    const auto& tc = body["tool_choice"];
    if (!tc.isObject() || !tc["type"].isString()) badRequest("tool_choice must be an object");
    std::string type = tc["type"].asString();
    if (type == "auto") req.toolChoice = "auto";
    else if (type == "any") req.toolChoice = "required";
    else if (type == "none") req.toolChoice = "none";
    else if (type == "tool") {
      if (!tc["name"].isString() || tc["name"].asString().empty()) {
        badRequest("tool_choice type tool requires name");
      }
      req.toolChoice = tc["name"].asString();
    } else {
      badRequest("Unsupported tool_choice type", "invalid_tool_choice");
    }
  }
  if (!req.toolChoice.empty() && req.toolChoice != "auto" && req.toolChoice != "none") {
    if (req.tools.empty()) badRequest("tool_choice requires tools");
    if (req.toolChoice != "required") {
      bool found = false;
      for (const auto& t : req.tools) {
        if (t.name == req.toolChoice) found = true;
      }
      if (!found) badRequest("tool_choice references an unknown tool", "invalid_tool_choice");
    }
  }
  return req;
}

// ---------- Encoding requests ----------

Json::Value imageToChat(const Part& p) {
  Json::Value out(Json::objectValue);
  out["type"] = "image_url";
  Json::Value iu(Json::objectValue);
  if (!p.imageUrl.empty()) {
    iu["url"] = p.imageUrl;
  } else {
    iu["url"] = "data:" + p.mediaType + ";base64," + p.imageData;
  }
  out["image_url"] = iu;
  return out;
}

std::string imageToDataUrl(const Part& p) {
  if (!p.imageUrl.empty()) return p.imageUrl;
  return "data:" + p.mediaType + ";base64," + p.imageData;
}

std::string toolArgumentsFor(const Part& p) {
  if (!p.toolInputRaw.empty()) return p.toolInputRaw;
  return dumpJson(p.toolInput);
}

Json::Value encodeChatRequest(const NormalizedRequest& req, const std::string& upstreamModel,
                              bool stream) {
  Json::Value out(Json::objectValue);
  out["model"] = upstreamModel;
  Json::Value msgs(Json::arrayValue);
  if (!req.system.empty()) {
    Json::Value sys(Json::objectValue);
    sys["role"] = "system";
    sys["content"] = req.system;
    msgs.append(sys);
  }

  auto flushUser = [&](std::vector<Part>& pending) {
    if (pending.empty()) return;
    bool allText = true;
    for (const auto& p : pending) {
      if (p.type != PartType::Text) allText = false;
    }
    Json::Value m(Json::objectValue);
    m["role"] = "user";
    if (allText) {
      std::string text;
      for (size_t i = 0; i < pending.size(); ++i) {
        if (i) text += "\n";
        text += pending[i].text;
      }
      m["content"] = text;
    } else {
      Json::Value arr(Json::arrayValue);
      for (const auto& p : pending) {
        if (p.type == PartType::Text) {
          Json::Value part(Json::objectValue);
          part["type"] = "text";
          part["text"] = p.text;
          arr.append(part);
        } else if (p.type == PartType::Image) {
          arr.append(imageToChat(p));
        }
      }
      m["content"] = arr;
    }
    msgs.append(m);
    pending.clear();
  };

  for (const auto& msg : req.messages) {
    if (msg.role == Role::Tool) {
      for (const auto& p : msg.parts) {
        if (p.type != PartType::ToolResult) continue;
        Json::Value tm(Json::objectValue);
        tm["role"] = "tool";
        tm["tool_call_id"] = p.toolUseId;
        tm["content"] = p.toolResultText;
        msgs.append(tm);
      }
      continue;
    }
    if (msg.role == Role::User) {
      std::vector<Part> pending;
      for (const auto& p : msg.parts) {
        if (p.type == PartType::ToolResult) {
          flushUser(pending);
          Json::Value tm(Json::objectValue);
          tm["role"] = "tool";
          tm["tool_call_id"] = p.toolUseId;
          tm["content"] = p.toolResultText;
          msgs.append(tm);
        } else if (p.type == PartType::Text || p.type == PartType::Image) {
          pending.push_back(p);
        }
      }
      flushUser(pending);
      continue;
    }
    // Assistant
    Json::Value am(Json::objectValue);
    am["role"] = "assistant";
    std::string text;
    bool hasText = false;
    Json::Value toolCalls(Json::arrayValue);
    for (const auto& p : msg.parts) {
      if (p.type == PartType::Text) {
        if (hasText) text += "\n";
        text += p.text;
        hasText = true;
      } else if (p.type == PartType::ToolUse) {
        Json::Value tc(Json::objectValue);
        tc["id"] = p.toolUseId;
        tc["type"] = "function";
        Json::Value fn(Json::objectValue);
        fn["name"] = p.toolName;
        fn["arguments"] = toolArgumentsFor(p);
        tc["function"] = fn;
        toolCalls.append(tc);
      }
    }
    if (hasText) {
      am["content"] = text;
    } else if (!toolCalls.empty()) {
      am["content"] = Json::Value(Json::nullValue);
    } else {
      am["content"] = "";
    }
    if (!toolCalls.empty()) am["tool_calls"] = toolCalls;
    msgs.append(am);
  }
  out["messages"] = msgs;

  if (!req.tools.empty()) {
    Json::Value tools(Json::arrayValue);
    for (const auto& t : req.tools) {
      Json::Value tool(Json::objectValue);
      tool["type"] = "function";
      Json::Value fn(Json::objectValue);
      fn["name"] = t.name;
      if (!t.description.empty()) fn["description"] = t.description;
      fn["parameters"] = t.parameters;
      if (t.strict) fn["strict"] = true;
      tool["function"] = fn;
      tools.append(tool);
    }
    out["tools"] = tools;
  }
  if (!req.toolChoice.empty()) {
    if (req.toolChoice == "auto" || req.toolChoice == "none" || req.toolChoice == "required") {
      out["tool_choice"] = req.toolChoice;
    } else {
      Json::Value tc(Json::objectValue);
      tc["type"] = "function";
      Json::Value fn(Json::objectValue);
      fn["name"] = req.toolChoice;
      tc["function"] = fn;
      out["tool_choice"] = tc;
    }
  }
  if (req.maxTokens) out["max_tokens"] = static_cast<Json::Int64>(*req.maxTokens);
  if (req.temperature) out["temperature"] = *req.temperature;
  if (req.topP) out["top_p"] = *req.topP;
  if (!req.stop.empty()) {
    Json::Value stop(Json::arrayValue);
    for (const auto& s : req.stop) stop.append(s);
    out["stop"] = stop;
  }
  out["stream"] = stream;
  if (stream) {
    Json::Value so(Json::objectValue);
    so["include_usage"] = true;
    out["stream_options"] = so;
  }
  if (req.responseFormat == "json_object") {
    Json::Value rf(Json::objectValue);
    rf["type"] = "json_object";
    out["response_format"] = rf;
  } else if (req.responseFormat == "json_schema") {
    Json::Value rf(Json::objectValue);
    rf["type"] = "json_schema";
    Json::Value js(Json::objectValue);
    js["name"] = req.responseFormatSchema["name"].isString()
                     ? req.responseFormatSchema["name"].asString()
                     : "response";
    if (req.responseFormatSchema["schema"].isObject()) {
      js["schema"] = req.responseFormatSchema["schema"];
    } else if (req.responseFormatSchema.isObject() &&
               req.responseFormatSchema["json_schema"].isObject()) {
      js = req.responseFormatSchema;
    }
    if (req.responseFormatSchema.isMember("strict")) {
      js["strict"] = req.responseFormatSchema["strict"];
    }
    rf["json_schema"] = js;
    out["response_format"] = rf;
  }
  if (!req.reasoningEffort.empty()) out["reasoning_effort"] = req.reasoningEffort;
  if (req.clientProtocol == Protocol::OpenAIChat && req.reasoningPassthrough.isObject()) {
    for (const auto& k : req.reasoningPassthrough.getMemberNames()) {
      if (k == "reasoning_effort" && !out.isMember(k)) out[k] = req.reasoningPassthrough[k];
    }
  }
  if (!req.user.empty()) out["user"] = req.user;
  return out;
}

Json::Value encodeResponsesRequest(const NormalizedRequest& req,
                                   const std::string& upstreamModel, bool stream) {
  Json::Value out(Json::objectValue);
  out["model"] = upstreamModel;
  if (!req.system.empty()) out["instructions"] = req.system;

  Json::Value input(Json::arrayValue);
  auto flushUserMessage = [&](std::vector<Part>& pending) {
    if (pending.empty()) return;
    Json::Value item(Json::objectValue);
    item["type"] = "message";
    item["role"] = "user";
    Json::Value content(Json::arrayValue);
    for (const auto& p : pending) {
      if (p.type == PartType::Text) {
        Json::Value c(Json::objectValue);
        c["type"] = "input_text";
        c["text"] = p.text;
        content.append(c);
      } else if (p.type == PartType::Image) {
        Json::Value c(Json::objectValue);
        c["type"] = "input_image";
        c["image_url"] = imageToDataUrl(p);
        content.append(c);
      }
    }
    item["content"] = content;
    input.append(item);
    pending.clear();
  };
  auto flushAssistantMessage = [&](std::vector<Part>& pending) {
    if (pending.empty()) return;
    Json::Value item(Json::objectValue);
    item["type"] = "message";
    item["role"] = "assistant";
    Json::Value content(Json::arrayValue);
    for (const auto& p : pending) {
      if (p.type == PartType::Text) {
        Json::Value c(Json::objectValue);
        c["type"] = "output_text";
        c["text"] = p.text;
        content.append(c);
      }
    }
    item["content"] = content;
    input.append(item);
    pending.clear();
  };
  auto appendToolResult = [&](const Part& p) {
    Json::Value item(Json::objectValue);
    item["type"] = "function_call_output";
    item["call_id"] = p.toolUseId;
    item["output"] = p.toolResultText;
    input.append(item);
  };

  for (const auto& msg : req.messages) {
    if (msg.role == Role::Tool) {
      for (const auto& p : msg.parts) {
        if (p.type == PartType::ToolResult) appendToolResult(p);
      }
      continue;
    }
    if (msg.role == Role::User) {
      std::vector<Part> pending;
      for (const auto& p : msg.parts) {
        if (p.type == PartType::ToolResult) {
          flushUserMessage(pending);
          appendToolResult(p);
        } else if (p.type == PartType::Text || p.type == PartType::Image) {
          pending.push_back(p);
        }
      }
      flushUserMessage(pending);
      continue;
    }
    std::vector<Part> pending;
    for (const auto& p : msg.parts) {
      if (p.type == PartType::Text) {
        pending.push_back(p);
      } else if (p.type == PartType::ToolUse) {
        flushAssistantMessage(pending);
        Json::Value item(Json::objectValue);
        item["type"] = "function_call";
        item["call_id"] = p.toolUseId;
        item["name"] = p.toolName;
        item["arguments"] = toolArgumentsFor(p);
        input.append(item);
      }
    }
    flushAssistantMessage(pending);
  }
  out["input"] = input;

  if (!req.tools.empty()) {
    Json::Value tools(Json::arrayValue);
    for (const auto& t : req.tools) {
      Json::Value tool(Json::objectValue);
      tool["type"] = "function";
      tool["name"] = t.name;
      if (!t.description.empty()) tool["description"] = t.description;
      tool["parameters"] = t.parameters;
      if (t.strict) tool["strict"] = true;
      tools.append(tool);
    }
    out["tools"] = tools;
  }
  if (!req.toolChoice.empty()) {
    if (req.toolChoice == "auto" || req.toolChoice == "none" || req.toolChoice == "required") {
      out["tool_choice"] = req.toolChoice;
    } else {
      Json::Value tc(Json::objectValue);
      tc["type"] = "function";
      tc["name"] = req.toolChoice;
      out["tool_choice"] = tc;
    }
  }
  if (req.maxTokens) out["max_output_tokens"] = static_cast<Json::Int64>(*req.maxTokens);
  if (req.temperature) out["temperature"] = *req.temperature;
  if (req.topP) out["top_p"] = *req.topP;
  out["stream"] = stream;

  if (req.responseFormat == "json_object") {
    Json::Value text(Json::objectValue);
    Json::Value fmt(Json::objectValue);
    fmt["type"] = "json_object";
    text["format"] = fmt;
    out["text"] = text;
  } else if (req.responseFormat == "json_schema") {
    Json::Value text(Json::objectValue);
    Json::Value fmt(Json::objectValue);
    fmt["type"] = "json_schema";
    fmt["name"] = req.responseFormatSchema["name"].isString()
                      ? req.responseFormatSchema["name"].asString()
                      : "response";
    if (req.responseFormatSchema["schema"].isObject()) {
      fmt["schema"] = req.responseFormatSchema["schema"];
    } else if (req.responseFormatSchema.isObject() &&
               req.responseFormatSchema["json_schema"].isObject()) {
      fmt["name"] = req.responseFormatSchema["json_schema"]["name"].isString()
                        ? req.responseFormatSchema["json_schema"]["name"].asString()
                        : fmt["name"];
      fmt["schema"] = req.responseFormatSchema["json_schema"]["schema"];
      if (req.responseFormatSchema["json_schema"].isMember("strict")) {
        fmt["strict"] = req.responseFormatSchema["json_schema"]["strict"];
      }
    }
    if (req.responseFormatSchema.isMember("strict")) {
      fmt["strict"] = req.responseFormatSchema["strict"];
    }
    text["format"] = fmt;
    out["text"] = text;
  }

  if (req.clientProtocol == Protocol::OpenAIResponses && req.reasoningPassthrough.isObject() &&
      !req.reasoningPassthrough.empty()) {
    out["reasoning"] = req.reasoningPassthrough;
  } else if (!req.reasoningEffort.empty()) {
    Json::Value r(Json::objectValue);
    r["effort"] = req.reasoningEffort;
    out["reasoning"] = r;
  }
  if (!req.user.empty()) out["user"] = req.user;
  if (req.metadata.isObject() && !req.metadata.empty()) out["metadata"] = req.metadata;
  return out;
}

Json::Value encodeAnthropicRequest(const NormalizedRequest& req,
                                   const std::string& upstreamModel, bool stream) {
  Json::Value out(Json::objectValue);
  out["model"] = upstreamModel;
  if (!req.system.empty()) out["system"] = req.system;
  out["max_tokens"] = static_cast<Json::Int64>(req.maxTokens.value_or(4096));

  // Anthropic requires alternating user/assistant roles; merge consecutive same-role messages.
  struct RoleMsg {
    std::string role;
    std::vector<Part> parts;
  };
  std::vector<RoleMsg> merged;
  for (const auto& msg : req.messages) {
    std::string role = msg.role == Role::Assistant ? "assistant" : "user";
    if (!merged.empty() && merged.back().role == role) {
      for (const auto& p : msg.parts) merged.back().parts.push_back(p);
    } else {
      RoleMsg rm;
      rm.role = role;
      rm.parts = msg.parts;
      merged.push_back(std::move(rm));
    }
  }

  Json::Value msgs(Json::arrayValue);
  for (const auto& rm : merged) {
    Json::Value m(Json::objectValue);
    m["role"] = rm.role;
    Json::Value content(Json::arrayValue);
    for (const auto& p : rm.parts) {
      if (p.type == PartType::Text) {
        Json::Value b(Json::objectValue);
        b["type"] = "text";
        b["text"] = p.text;
        content.append(b);
      } else if (p.type == PartType::Image) {
        Json::Value b(Json::objectValue);
        b["type"] = "image";
        Json::Value src(Json::objectValue);
        if (!p.imageData.empty() && !p.mediaType.empty()) {
          src["type"] = "base64";
          src["media_type"] = p.mediaType;
          src["data"] = p.imageData;
        } else {
          std::string url = p.imageUrl;
          std::string media, data;
          if (parseDataUri(url, media, data)) {
            src["type"] = "base64";
            src["media_type"] = media;
            src["data"] = data;
          } else {
            src["type"] = "url";
            src["url"] = url;
          }
        }
        b["source"] = src;
        content.append(b);
      } else if (p.type == PartType::ToolUse) {
        Json::Value b(Json::objectValue);
        b["type"] = "tool_use";
        b["id"] = p.toolUseId;
        b["name"] = p.toolName;
        Json::Value inputObj = p.toolInput;
        if (!p.toolInputRaw.empty()) {
          Json::Value parsed;
          if (tryParseJson(p.toolInputRaw, parsed) && parsed.isObject()) {
            inputObj = parsed;
          } else if (!p.toolInput.isObject()) {
            throw ApiError(400, "invalid_tool_arguments",
                           "Tool call arguments must be a JSON object");
          }
        }
        if (!inputObj.isObject()) inputObj = Json::Value(Json::objectValue);
        b["input"] = inputObj;
        content.append(b);
      } else if (p.type == PartType::ToolResult) {
        Json::Value b(Json::objectValue);
        b["type"] = "tool_result";
        b["tool_use_id"] = p.toolUseId;
        b["content"] = p.toolResultText;
        if (p.isError) b["is_error"] = true;
        content.append(b);
      }
      // Thinking blocks from request history are not forwarded.
    }
    m["content"] = content;
    msgs.append(m);
  }
  out["messages"] = msgs;

  if (!req.tools.empty()) {
    Json::Value tools(Json::arrayValue);
    for (const auto& t : req.tools) {
      Json::Value tool(Json::objectValue);
      tool["name"] = t.name;
      if (!t.description.empty()) tool["description"] = t.description;
      tool["input_schema"] = t.parameters.isObject()
                                 ? t.parameters
                                 : Json::Value(Json::objectValue);
      if (!tool["input_schema"].isMember("type")) {
        tool["input_schema"]["type"] = "object";
      }
      tools.append(tool);
    }
    out["tools"] = tools;
  }
  if (!req.toolChoice.empty()) {
    Json::Value tc(Json::objectValue);
    if (req.toolChoice == "auto") tc["type"] = "auto";
    else if (req.toolChoice == "none") tc["type"] = "none";
    else if (req.toolChoice == "required") tc["type"] = "any";
    else {
      tc["type"] = "tool";
      tc["name"] = req.toolChoice;
    }
    out["tool_choice"] = tc;
  }
  if (req.temperature) out["temperature"] = *req.temperature;
  if (req.topP) out["top_p"] = *req.topP;
  if (!req.stop.empty()) {
    Json::Value stop(Json::arrayValue);
    for (const auto& s : req.stop) stop.append(s);
    out["stop_sequences"] = stop;
  }
  out["stream"] = stream;
  if (req.clientProtocol == Protocol::AnthropicMessages && req.reasoningPassthrough.isObject() &&
      !req.reasoningPassthrough.empty()) {
    out["thinking"] = req.reasoningPassthrough;
  }
  if (!req.user.empty()) {
    Json::Value md = req.metadata.isObject() ? req.metadata : Json::Value(Json::objectValue);
    md["user_id"] = req.user;
    out["metadata"] = md;
  } else if (req.metadata.isObject() && !req.metadata.empty()) {
    out["metadata"] = req.metadata;
  }
  return out;
}

// ---------- Response parsing ----------

std::string normalizeChatFinishReason(const std::string& reason) {
  if (reason == "stop") return "end_turn";
  if (reason == "length") return "max_tokens";
  if (reason == "tool_calls" || reason == "function_call") return "tool_use";
  if (reason == "content_filter") return "content_filter";
  return reason;
}

std::string chatFinishReason(const std::string& stopReason) {
  if (stopReason == "end_turn") return "stop";
  if (stopReason == "max_tokens") return "length";
  if (stopReason == "tool_use") return "tool_calls";
  if (stopReason == "stop_sequence") return "stop";
  if (stopReason == "content_filter") return "content_filter";
  return "stop";
}

std::string anthropicStopReason(const std::string& stopReason) {
  if (stopReason == "end_turn") return "end_turn";
  if (stopReason == "max_tokens") return "max_tokens";
  if (stopReason == "tool_use") return "tool_use";
  if (stopReason == "stop_sequence") return "stop_sequence";
  if (stopReason == "content_filter") return "refusal";
  return "end_turn";
}

std::string parseAnthropicStopReason(const std::string& reason) {
  if (reason == "end_turn" || reason == "max_tokens" || reason == "tool_use" ||
      reason == "stop_sequence") {
    return reason;
  }
  if (reason == "refusal") return "content_filter";
  if (reason == "pause_turn") return "end_turn";
  return reason.empty() ? "end_turn" : reason;
}

Usage parseChatUsage(const Json::Value& body) {
  Usage u;
  if (!body.isObject() || !body.isMember("usage") || !body["usage"].isObject()) return u;
  const auto& us = body["usage"];
  if (us["prompt_tokens"].isNumeric() && !us["prompt_tokens"].isBool()) {
    u.promptTokens = us["prompt_tokens"].asInt64();
    u.hasPrompt = true;
  }
  if (us["completion_tokens"].isNumeric() && !us["completion_tokens"].isBool()) {
    u.completionTokens = us["completion_tokens"].asInt64();
    u.hasCompletion = true;
  }
  if (us.isMember("prompt_tokens_details") && us["prompt_tokens_details"].isObject()) {
    const auto& d = us["prompt_tokens_details"];
    if (d["cached_tokens"].isNumeric() && !d["cached_tokens"].isBool()) {
      u.cacheReadTokens = d["cached_tokens"].asInt64();
      u.hasCacheRead = true;
    }
  }
  if (us.isMember("completion_tokens_details") && us["completion_tokens_details"].isObject()) {
    const auto& d = us["completion_tokens_details"];
    if (d["reasoning_tokens"].isNumeric() && !d["reasoning_tokens"].isBool()) {
      u.reasoningTokens = d["reasoning_tokens"].asInt64();
      u.hasReasoning = true;
    }
  }
  return u;
}

Usage parseResponsesUsage(const Json::Value& body) {
  Usage u;
  if (!body.isObject() || !body.isMember("usage") || !body["usage"].isObject()) return u;
  const auto& us = body["usage"];
  if (us["input_tokens"].isNumeric() && !us["input_tokens"].isBool()) {
    u.promptTokens = us["input_tokens"].asInt64();
    u.hasPrompt = true;
  }
  if (us["output_tokens"].isNumeric() && !us["output_tokens"].isBool()) {
    u.completionTokens = us["output_tokens"].asInt64();
    u.hasCompletion = true;
  }
  if (us.isMember("input_tokens_details") && us["input_tokens_details"].isObject()) {
    const auto& d = us["input_tokens_details"];
    if (d["cached_tokens"].isNumeric() && !d["cached_tokens"].isBool()) {
      u.cacheReadTokens = d["cached_tokens"].asInt64();
      u.hasCacheRead = true;
    }
  }
  if (us.isMember("output_tokens_details") && us["output_tokens_details"].isObject()) {
    const auto& d = us["output_tokens_details"];
    if (d["reasoning_tokens"].isNumeric() && !d["reasoning_tokens"].isBool()) {
      u.reasoningTokens = d["reasoning_tokens"].asInt64();
      u.hasReasoning = true;
    }
  }
  return u;
}

Usage parseAnthropicUsage(const Json::Value& us) {
  Usage u;
  if (!us.isObject()) return u;
  bool anyInput = false;
  if (us["input_tokens"].isNumeric() && !us["input_tokens"].isBool()) {
    u.promptTokens += us["input_tokens"].asInt64();
    anyInput = true;
  }
  if (us["cache_read_input_tokens"].isNumeric() && !us["cache_read_input_tokens"].isBool()) {
    u.cacheReadTokens = us["cache_read_input_tokens"].asInt64();
    u.promptTokens += u.cacheReadTokens;
    u.hasCacheRead = true;
    anyInput = true;
  }
  if (us["cache_creation_input_tokens"].isNumeric() &&
      !us["cache_creation_input_tokens"].isBool()) {
    u.cacheWriteTokens = us["cache_creation_input_tokens"].asInt64();
    u.promptTokens += u.cacheWriteTokens;
    u.hasCacheWrite = true;
    anyInput = true;
  }
  if (anyInput) u.hasPrompt = true;
  if (us["output_tokens"].isNumeric() && !us["output_tokens"].isBool()) {
    u.completionTokens = us["output_tokens"].asInt64();
    u.hasCompletion = true;
  }
  return u;
}

NormalizedResponse parseChatResponse(const Json::Value& body, const std::string& fallbackModel) {
  if (!body.isObject() || !body["choices"].isArray() || body["choices"].empty()) {
    throw ApiError(502, "upstream_invalid_response", "Upstream Chat response has no choices");
  }
  NormalizedResponse resp;
  resp.id = body["id"].isString() ? body["id"].asString() : newId();
  resp.model = body["model"].isString() ? body["model"].asString() : fallbackModel;
  const auto& choice = body["choices"][0];
  const auto& msg = choice["message"];
  if (msg.isObject()) {
    if (msg["content"].isString() && !msg["content"].asString().empty()) {
      Part p;
      p.type = PartType::Text;
      p.text = msg["content"].asString();
      resp.parts.push_back(std::move(p));
    }
    if (msg["reasoning_content"].isString() && !msg["reasoning_content"].asString().empty()) {
      Part p;
      p.type = PartType::Thinking;
      p.text = msg["reasoning_content"].asString();
      resp.parts.push_back(std::move(p));
    }
    if (msg["tool_calls"].isArray()) {
      for (const auto& tc : msg["tool_calls"]) {
        if (!tc.isObject() || !tc["function"].isObject()) continue;
        const auto& fn = tc["function"];
        std::string id = tc["id"].isString() ? tc["id"].asString() : newId();
        std::string name = fn["name"].isString() ? fn["name"].asString() : std::string();
        std::string args = fn["arguments"].isString() ? fn["arguments"].asString() : std::string();
        resp.parts.push_back(makeToolUsePart(id, name, args));
      }
    }
  }
  std::string finish = choice["finish_reason"].isString() ? choice["finish_reason"].asString() : "";
  resp.stopReason = finish.empty() ? "end_turn" : normalizeChatFinishReason(finish);
  resp.usage = parseChatUsage(body);
  normalizeStopReasonForParts(resp.parts, resp.stopReason);
  return resp;
}

NormalizedResponse parseResponsesResponse(const Json::Value& body,
                                          const std::string& fallbackModel) {
  if (!body.isObject()) throw ApiError(502, "upstream_invalid_response", "Invalid Responses body");
  std::string status = body["status"].isString() ? body["status"].asString() : "completed";
  if (status == "failed") {
    std::string msg = "Upstream response failed";
    if (body["error"].isObject() && body["error"]["message"].isString()) {
      msg = sanitizeForLog(body["error"]["message"].asString(), 300);
    }
    throw ApiError(502, "upstream_failed", msg);
  }
  NormalizedResponse resp;
  resp.id = body["id"].isString() ? body["id"].asString() : newId();
  resp.model = body["model"].isString() ? body["model"].asString() : fallbackModel;
  if (body["output"].isArray()) {
    for (const auto& item : body["output"]) {
      if (!item.isObject()) continue;
      std::string type = item["type"].isString() ? item["type"].asString() : "";
      if (type == "message") {
        if (item["content"].isArray()) {
          for (const auto& c : item["content"]) {
            if (c.isObject() && c["text"].isString() &&
                (c["type"].isString() ? c["type"].asString() == "output_text" ||
                                            c["type"].asString() == "text"
                                      : true)) {
              Part p;
              p.type = PartType::Text;
              p.text = c["text"].asString();
              resp.parts.push_back(std::move(p));
            }
          }
        }
      } else if (type == "function_call") {
        std::string callId = item["call_id"].isString() ? item["call_id"].asString() : newId();
        std::string name = item["name"].isString() ? item["name"].asString() : "";
        std::string args = item["arguments"].isString() ? item["arguments"].asString() : "";
        resp.parts.push_back(makeToolUsePart(callId, name, args));
      } else if (type == "reasoning") {
        if (item["summary"].isArray()) {
          std::string text;
          for (const auto& s : item["summary"]) {
            if (s.isObject() && s["text"].isString()) {
              if (!text.empty()) text += "\n";
              text += s["text"].asString();
            }
          }
          if (!text.empty()) {
            Part p;
            p.type = PartType::Thinking;
            p.text = text;
            resp.parts.push_back(std::move(p));
          }
        }
      } else if (type == "item_reference" || type.empty()) {
        // ignore
      } else {
        throw ApiError(502, "unsupported_upstream_output",
                       "Upstream returned unsupported output item type: " + type);
      }
    }
  }
  resp.stopReason = "end_turn";
  if (status == "incomplete" && body["incomplete_details"].isObject() &&
      body["incomplete_details"]["reason"].isString()) {
    std::string reason = body["incomplete_details"]["reason"].asString();
    if (reason == "max_output_tokens") resp.stopReason = "max_tokens";
    else if (reason == "content_filter") resp.stopReason = "content_filter";
  }
  resp.usage = parseResponsesUsage(body);
  normalizeStopReasonForParts(resp.parts, resp.stopReason);
  return resp;
}

NormalizedResponse parseAnthropicResponse(const Json::Value& body,
                                          const std::string& fallbackModel) {
  if (!body.isObject()) throw ApiError(502, "upstream_invalid_response", "Invalid Anthropic body");
  if (body["type"].isString() && body["type"].asString() == "error") {
    std::string msg = "Upstream error";
    if (body["error"].isObject() && body["error"]["message"].isString()) {
      msg = sanitizeForLog(body["error"]["message"].asString(), 300);
    }
    throw ApiError(502, "upstream_error", msg);
  }
  NormalizedResponse resp;
  resp.id = body["id"].isString() ? body["id"].asString() : newId();
  resp.model = body["model"].isString() ? body["model"].asString() : fallbackModel;
  if (body["content"].isArray()) {
    for (const auto& block : body["content"]) {
      if (!block.isObject() || !block["type"].isString()) continue;
      std::string type = block["type"].asString();
      if (type == "text") {
        Part p;
        p.type = PartType::Text;
        p.text = block["text"].isString() ? block["text"].asString() : "";
        resp.parts.push_back(std::move(p));
      } else if (type == "tool_use") {
        std::string id = block["id"].isString() ? block["id"].asString() : newId();
        std::string name = block["name"].isString() ? block["name"].asString() : "";
        Part p;
        p.type = PartType::ToolUse;
        p.toolUseId = id;
        p.toolName = name;
        p.toolInput = block["input"].isObject() ? block["input"] : Json::Value(Json::objectValue);
        p.toolInputRaw = dumpJson(p.toolInput);
        resp.parts.push_back(std::move(p));
      } else if (type == "thinking") {
        Part p;
        p.type = PartType::Thinking;
        p.text = block["thinking"].isString() ? block["thinking"].asString() : "";
        resp.parts.push_back(std::move(p));
      } else if (type == "redacted_thinking") {
        // opaque; ignore
      } else {
        throw ApiError(502, "unsupported_upstream_block",
                       "Upstream returned unsupported content block: " + type);
      }
    }
  }
  resp.stopReason = parseAnthropicStopReason(
      body["stop_reason"].isString() ? body["stop_reason"].asString() : "end_turn");
  resp.usage = parseAnthropicUsage(body["usage"]);
  normalizeStopReasonForParts(resp.parts, resp.stopReason);
  return resp;
}

// ---------- Response encoding ----------

Json::Value usageToChat(const Usage& u) {
  Json::Value v(Json::objectValue);
  v["prompt_tokens"] = static_cast<Json::Int64>(u.promptTokens);
  v["completion_tokens"] = static_cast<Json::Int64>(u.completionTokens);
  v["total_tokens"] = static_cast<Json::Int64>(u.totalTokens());
  Json::Value pd(Json::objectValue);
  pd["cached_tokens"] = static_cast<Json::Int64>(u.cacheReadTokens);
  v["prompt_tokens_details"] = pd;
  Json::Value cd(Json::objectValue);
  cd["reasoning_tokens"] = static_cast<Json::Int64>(u.reasoningTokens);
  v["completion_tokens_details"] = cd;
  return v;
}

Json::Value usageToResponses(const Usage& u) {
  Json::Value v(Json::objectValue);
  v["input_tokens"] = static_cast<Json::Int64>(u.promptTokens);
  v["output_tokens"] = static_cast<Json::Int64>(u.completionTokens);
  v["total_tokens"] = static_cast<Json::Int64>(u.totalTokens());
  Json::Value id(Json::objectValue);
  id["cached_tokens"] = static_cast<Json::Int64>(u.cacheReadTokens);
  v["input_tokens_details"] = id;
  Json::Value od(Json::objectValue);
  od["reasoning_tokens"] = static_cast<Json::Int64>(u.reasoningTokens);
  v["output_tokens_details"] = od;
  return v;
}

Json::Value usageToAnthropic(const Usage& u) {
  Json::Value v(Json::objectValue);
  int64_t uncached = u.promptTokens - u.cacheReadTokens - u.cacheWriteTokens;
  if (uncached < 0) uncached = 0;
  v["input_tokens"] = static_cast<Json::Int64>(uncached);
  v["output_tokens"] = static_cast<Json::Int64>(u.completionTokens);
  if (u.cacheReadTokens > 0) v["cache_read_input_tokens"] = static_cast<Json::Int64>(u.cacheReadTokens);
  if (u.cacheWriteTokens > 0) {
    v["cache_creation_input_tokens"] = static_cast<Json::Int64>(u.cacheWriteTokens);
  }
  return v;
}

Json::Value encodeChatResponse(const NormalizedResponse& resp, const std::string& clientModel,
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
  std::string reasoning;
  Json::Value toolCalls(Json::arrayValue);
  for (const auto& p : resp.parts) {
    if (p.type == PartType::Text) text += p.text;
    else if (p.type == PartType::Thinking) reasoning += p.text;
    else if (p.type == PartType::ToolUse) {
      Json::Value tc(Json::objectValue);
      tc["id"] = p.toolUseId.empty() ? newId() : p.toolUseId;
      tc["type"] = "function";
      Json::Value fn(Json::objectValue);
      fn["name"] = p.toolName;
      fn["arguments"] = toolArgumentsFor(p);
      tc["function"] = fn;
      toolCalls.append(tc);
    }
  }
  if (!text.empty() || toolCalls.empty()) {
    msg["content"] = text;
  } else {
    msg["content"] = Json::Value(Json::nullValue);
  }
  if (!reasoning.empty()) msg["reasoning_content"] = reasoning;
  if (!toolCalls.empty()) msg["tool_calls"] = toolCalls;
  choice["message"] = msg;
  choice["finish_reason"] = chatFinishReason(resp.stopReason);
  choices.append(choice);
  out["choices"] = choices;
  out["usage"] = usageToChat(resp.usage);
  return out;
}

Json::Value encodeResponsesResponse(const NormalizedResponse& resp,
                                    const std::string& clientModel,
                                    const std::string& responseId) {
  Json::Value out(Json::objectValue);
  out["id"] = "resp_" + responseId;
  out["object"] = "response";
  out["created_at"] = static_cast<Json::Int64>(nowMs() / 1000);
  bool incomplete = resp.stopReason == "max_tokens" || resp.stopReason == "content_filter";
  out["status"] = incomplete ? "incomplete" : "completed";
  if (incomplete) {
    Json::Value det(Json::objectValue);
    det["reason"] = resp.stopReason == "max_tokens" ? "max_output_tokens" : "content_filter";
    out["incomplete_details"] = det;
  } else {
    out["incomplete_details"] = Json::Value(Json::nullValue);
  }
  out["model"] = clientModel;
  Json::Value output(Json::arrayValue);
  std::string pendingText;
  auto flushText = [&]() {
    if (pendingText.empty()) return;
    Json::Value item(Json::objectValue);
    item["type"] = "message";
    item["id"] = "msg_" + newId();
    item["status"] = "completed";
    item["role"] = "assistant";
    Json::Value content(Json::arrayValue);
    Json::Value c(Json::objectValue);
    c["type"] = "output_text";
    c["text"] = pendingText;
    Json::Value ann(Json::arrayValue);
    c["annotations"] = ann;
    content.append(c);
    item["content"] = content;
    output.append(item);
    pendingText.clear();
  };
  for (const auto& p : resp.parts) {
    if (p.type == PartType::Text) {
      pendingText += p.text;
    } else if (p.type == PartType::Thinking) {
      flushText();
      Json::Value item(Json::objectValue);
      item["type"] = "reasoning";
      item["id"] = "rs_" + newId();
      item["status"] = "completed";
      Json::Value summary(Json::arrayValue);
      Json::Value s(Json::objectValue);
      s["type"] = "summary_text";
      s["text"] = p.text;
      summary.append(s);
      item["summary"] = summary;
      output.append(item);
    } else if (p.type == PartType::ToolUse) {
      flushText();
      Json::Value item(Json::objectValue);
      item["type"] = "function_call";
      item["id"] = "fc_" + newId();
      item["call_id"] = p.toolUseId.empty() ? newId() : p.toolUseId;
      item["name"] = p.toolName;
      item["arguments"] = toolArgumentsFor(p);
      item["status"] = "completed";
      output.append(item);
    }
  }
  flushText();
  out["output"] = output;
  out["usage"] = usageToResponses(resp.usage);
  return out;
}

Json::Value encodeAnthropicResponse(const NormalizedResponse& resp,
                                    const std::string& clientModel,
                                    const std::string& responseId) {
  Json::Value out(Json::objectValue);
  out["id"] = "msg_" + responseId;
  out["type"] = "message";
  out["role"] = "assistant";
  out["model"] = clientModel;
  Json::Value content(Json::arrayValue);
  for (const auto& p : resp.parts) {
    if (p.type == PartType::Text) {
      Json::Value b(Json::objectValue);
      b["type"] = "text";
      b["text"] = p.text;
      content.append(b);
    } else if (p.type == PartType::Thinking) {
      Json::Value b(Json::objectValue);
      b["type"] = "thinking";
      b["thinking"] = p.text;
      content.append(b);
    } else if (p.type == PartType::ToolUse) {
      Json::Value b(Json::objectValue);
      b["type"] = "tool_use";
      b["id"] = p.toolUseId.empty() ? newId() : p.toolUseId;
      b["name"] = p.toolName;
      b["input"] = p.toolInput.isObject() ? p.toolInput : Json::Value(Json::objectValue);
      content.append(b);
    }
  }
  out["content"] = content;
  out["stop_reason"] = anthropicStopReason(resp.stopReason);
  out["stop_sequence"] = Json::Value(Json::nullValue);
  out["usage"] = usageToAnthropic(resp.usage);
  return out;
}

} // namespace

// ---------- public API ----------

bool hasToolUseParts(const std::vector<Part>& parts) {
  for (const auto& p : parts) {
    if (p.type == PartType::ToolUse) return true;
  }
  return false;
}

void normalizeStopReasonForParts(const std::vector<Part>& parts, std::string& stopReason) {
  if (stopReason.empty()) {
    stopReason = hasToolUseParts(parts) ? "tool_use" : "end_turn";
  } else if (stopReason == "end_turn" && hasToolUseParts(parts)) {
    stopReason = "tool_use";
  }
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

int64_t estimatePromptTokens(const NormalizedRequest& req) {
  int64_t total = 3 + estimateMessagesTokens(req.messages);
  if (!req.system.empty()) total += estimateTokensForText(req.system) + 4;
  for (const auto& t : req.tools) {
    total += 8 + estimateTokensForText(t.name) + estimateTokensForText(t.description) +
             estimateTokensForText(dumpJson(t.parameters));
  }
  return total;
}

NormalizedRequest parseRequest(Protocol protocol, const Json::Value& body) {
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

Json::Value encodeRequest(Protocol protocol, const NormalizedRequest& req,
                          const std::string& upstreamModel, bool stream) {
  switch (protocol) {
    case Protocol::OpenAIChat:
      return encodeChatRequest(req, upstreamModel, stream);
    case Protocol::OpenAIResponses:
      return encodeResponsesRequest(req, upstreamModel, stream);
    case Protocol::AnthropicMessages:
      return encodeAnthropicRequest(req, upstreamModel, stream);
  }
  return Json::Value(Json::objectValue);
}

NormalizedResponse parseResponse(Protocol protocol, const Json::Value& body,
                                 const std::string& fallbackModel) {
  switch (protocol) {
    case Protocol::OpenAIChat:
      return parseChatResponse(body, fallbackModel);
    case Protocol::OpenAIResponses:
      return parseResponsesResponse(body, fallbackModel);
    case Protocol::AnthropicMessages:
      return parseAnthropicResponse(body, fallbackModel);
  }
  throw ApiError(502, "upstream_invalid_response", "Unsupported protocol");
}

Json::Value encodeResponse(Protocol protocol, const NormalizedResponse& resp,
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

CapabilityRequirements capabilityRequirements(const NormalizedRequest& req) {
  CapabilityRequirements r;
  r.clientProtocol = req.clientProtocol;
  r.streaming = req.stream;
  r.tools = req.hasTools() || req.hasToolParts();
  r.jsonMode = req.responseFormat == "json_object";
  r.jsonSchema = req.responseFormat == "json_schema";
  r.vision = req.hasImages();
  bool hasReasoningParam = !req.reasoningEffort.empty() ||
                           (req.reasoningPassthrough.isObject() &&
                            !req.reasoningPassthrough.empty());
  r.reasoning = hasReasoningParam;
  r.stopSequences = !req.stop.empty();
  return r;
}

bool protocolSupportsRequirements(Protocol targetProtocol, const CapabilityRequirements& req) {
  if (req.stopSequences && targetProtocol == Protocol::OpenAIResponses) return false;
  if ((req.jsonMode || req.jsonSchema) && targetProtocol == Protocol::AnthropicMessages) return false;
  if (req.reasoning && targetProtocol != req.clientProtocol) return false;
  return true;
}

std::string mapModelForTemplate(const Json::Value& modelMapping, const std::string& model) {
  if (modelMapping.isObject() && modelMapping.isMember(model) &&
      modelMapping[model].isString() && !modelMapping[model].asString().empty()) {
    return modelMapping[model].asString();
  }
  return model;
}

} // namespace mr
