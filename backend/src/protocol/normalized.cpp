#include "matrixrouter/protocol/normalized.h"

#include "matrixrouter/core/util.h"

namespace mr {

std::string protocolName(Protocol p) {
  switch (p) {
    case Protocol::OpenAIChat:
      return "openai_chat";
    case Protocol::OpenAIResponses:
      return "openai_responses";
    case Protocol::AnthropicMessages:
      return "anthropic_messages";
  }
  return "openai_chat";
}

bool tryParseProtocolName(const std::string& s, Protocol& out) {
  if (s == "openai_chat" || s == "openai-chat" || s == "chat") {
    out = Protocol::OpenAIChat;
    return true;
  }
  if (s == "openai_responses" || s == "openai-responses" || s == "responses") {
    out = Protocol::OpenAIResponses;
    return true;
  }
  if (s == "anthropic_messages" || s == "anthropic-messages" || s == "anthropic") {
    out = Protocol::AnthropicMessages;
    return true;
  }
  return false;
}

Protocol parseProtocolName(const std::string& s) {
  Protocol p;
  if (!tryParseProtocolName(s, p)) {
    throw ApiError(400, "invalid_protocol", "Unsupported protocol: " + s);
  }
  return p;
}

bool NormalizedRequest::hasToolParts() const {
  for (const auto& m : messages) {
    for (const auto& p : m.parts) {
      if (p.type == PartType::ToolUse || p.type == PartType::ToolResult) return true;
    }
  }
  return false;
}

bool NormalizedRequest::hasImages() const {
  for (const auto& m : messages) {
    for (const auto& p : m.parts) {
      if (p.type == PartType::Image) return true;
    }
  }
  return false;
}

Json::Value partToJson(const Part& part) {
  Json::Value v(Json::objectValue);
  switch (part.type) {
    case PartType::Text:
      v["type"] = "text";
      v["text"] = part.text;
      break;
    case PartType::Thinking:
      v["type"] = "thinking";
      v["text"] = part.text;
      break;
    case PartType::Image:
      v["type"] = "image";
      if (!part.imageUrl.empty()) v["image_url"] = part.imageUrl;
      if (!part.mediaType.empty()) v["media_type"] = part.mediaType;
      if (!part.imageData.empty()) v["image_data"] = part.imageData;
      break;
    case PartType::ToolUse:
      v["type"] = "tool_use";
      v["id"] = part.toolUseId;
      v["name"] = part.toolName;
      v["input"] = part.toolInput;
      if (!part.toolInputRaw.empty()) v["input_raw"] = part.toolInputRaw;
      break;
    case PartType::ToolResult:
      v["type"] = "tool_result";
      v["tool_use_id"] = part.toolUseId;
      v["content"] = part.toolResultText;
      v["is_error"] = part.isError;
      break;
  }
  return v;
}

Part partFromJson(const Json::Value& v) {
  Part p;
  std::string type = jsonString(v, "type", "text");
  if (type == "text") {
    p.type = PartType::Text;
    p.text = jsonString(v, "text");
  } else if (type == "thinking") {
    p.type = PartType::Thinking;
    p.text = jsonString(v, "text");
  } else if (type == "image") {
    p.type = PartType::Image;
    p.imageUrl = jsonString(v, "image_url");
    p.mediaType = jsonString(v, "media_type");
    p.imageData = jsonString(v, "image_data");
  } else if (type == "tool_use") {
    p.type = PartType::ToolUse;
    p.toolUseId = jsonString(v, "id");
    p.toolName = jsonString(v, "name");
    if (v.isMember("input") && v["input"].isObject()) p.toolInput = v["input"];
    p.toolInputRaw = jsonString(v, "input_raw");
  } else if (type == "tool_result") {
    p.type = PartType::ToolResult;
    p.toolUseId = jsonString(v, "tool_use_id");
    p.toolResultText = jsonString(v, "content");
    p.isError = jsonBool(v, "is_error", false);
  }
  return p;
}

Json::Value messageToJson(const Message& msg) {
  Json::Value v(Json::objectValue);
  switch (msg.role) {
    case Role::User:
      v["role"] = "user";
      break;
    case Role::Assistant:
      v["role"] = "assistant";
      break;
    case Role::Tool:
      v["role"] = "tool";
      break;
  }
  Json::Value parts(Json::arrayValue);
  for (const auto& p : msg.parts) parts.append(partToJson(p));
  v["parts"] = parts;
  return v;
}

Message messageFromJson(const Json::Value& v) {
  Message m;
  std::string role = jsonString(v, "role", "user");
  if (role == "assistant") m.role = Role::Assistant;
  else if (role == "tool") m.role = Role::Tool;
  else m.role = Role::User;
  if (v.isMember("parts") && v["parts"].isArray()) {
    for (const auto& p : v["parts"]) m.parts.push_back(partFromJson(p));
  }
  return m;
}

Json::Value messagesToJsonArray(const std::vector<Message>& msgs) {
  Json::Value arr(Json::arrayValue);
  for (const auto& m : msgs) arr.append(messageToJson(m));
  return arr;
}

std::vector<Message> messagesFromJsonArray(const Json::Value& arr) {
  std::vector<Message> out;
  if (!arr.isArray()) return out;
  for (const auto& v : arr) out.push_back(messageFromJson(v));
  return out;
}

} // namespace mr
