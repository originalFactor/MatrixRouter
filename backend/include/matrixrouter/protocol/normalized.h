#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/protocol/ir.h"

namespace mr {

// Legacy message/part model used for session history persistence and
// compaction. The gateway protocol pipeline maps IR items <-> these types at
// the session boundary only.
enum class Role { User, Assistant, Tool };
enum class PartType { Text, Image, ToolUse, ToolResult, Thinking };

struct Part {
  PartType type = PartType::Text;
  std::string text;      // Text, Thinking
  std::string signature; // Anthropic thinking signature (preserved across sessions)
  std::string redactedData; // Anthropic redacted_thinking data
  std::string imageUrl;  // Image URL (http/https/data URI)
  std::string mediaType; // Image media type
  std::string imageData; // Image base64 payload
  std::string toolUseId;
  std::string toolName;
  Json::Value toolInput = Json::Value(Json::objectValue);
  std::string toolInputRaw;
  std::string toolResultText;
  bool isError = false;
};

struct Message {
  Role role = Role::User;
  std::vector<Part> parts;
};

struct ToolDef {
  std::string name;
  std::string description;
  Json::Value parameters = Json::Value(Json::objectValue);
  bool strict = false;
};

Json::Value partToJson(const Part& part);
Part partFromJson(const Json::Value& v);
Json::Value messageToJson(const Message& msg);
Message messageFromJson(const Json::Value& v);
Json::Value messagesToJsonArray(const std::vector<Message>& msgs);
std::vector<Message> messagesFromJsonArray(const Json::Value& arr);

// Session boundary conversions between IR items and the legacy message model.
std::vector<IRItem> irItemsFromMessages(const std::vector<Message>& msgs);
std::vector<Message> irItemsToMessages(const std::vector<IRItem>& items);
Message irResponseToAssistantMessage(const IRResponse& resp);

} // namespace mr
