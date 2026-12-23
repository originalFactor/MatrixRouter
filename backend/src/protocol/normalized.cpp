#include "matrixrouter/protocol/normalized.h"

#include "matrixrouter/core/util.h"

namespace mr {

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
      if (!part.signature.empty()) v["signature"] = part.signature;
      if (!part.redactedData.empty()) v["redacted_data"] = part.redactedData;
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
    p.signature = jsonString(v, "signature");
    p.redactedData = jsonString(v, "redacted_data");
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
