#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <json/json.h>

namespace mr {

enum class Protocol { OpenAIChat, OpenAIResponses, AnthropicMessages };

std::string protocolName(Protocol p);
Protocol parseProtocolName(const std::string& s);
bool tryParseProtocolName(const std::string& s, Protocol& out);

enum class Role { User, Assistant, Tool };
enum class PartType { Text, Image, ToolUse, ToolResult, Thinking };

struct Part {
  PartType type = PartType::Text;
  std::string text;      // Text, Thinking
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

struct Usage {
  int64_t promptTokens = 0;
  int64_t completionTokens = 0;
  int64_t cacheReadTokens = 0;
  int64_t cacheWriteTokens = 0;
  int64_t reasoningTokens = 0;
  bool hasPrompt = false;
  bool hasCompletion = false;
  bool hasCacheRead = false;
  bool hasCacheWrite = false;
  bool hasReasoning = false;

  bool hasAnyProviderUsage() const {
    return hasPrompt || hasCompletion || hasCacheRead || hasCacheWrite || hasReasoning;
  }
  int64_t totalTokens() const { return promptTokens + completionTokens; }
};

struct NormalizedRequest {
  Protocol clientProtocol = Protocol::OpenAIChat;
  std::string model;
  std::string system;
  std::vector<Message> messages;
  std::vector<ToolDef> tools;
  std::string toolChoice; // "", "auto", "none", "required", or a tool name
  std::optional<int64_t> maxTokens;
  std::optional<double> temperature;
  std::optional<double> topP;
  std::vector<std::string> stop;
  std::string responseFormat; // "", "text", "json_object", "json_schema"
  Json::Value responseFormatSchema = Json::Value(Json::objectValue);
  bool stream = false;
  std::string reasoningEffort;
  Json::Value reasoningPassthrough; // protocol-native reasoning parameter for same-protocol upstream
  Json::Value metadata = Json::Value(Json::objectValue);
  std::string user;

  bool hasTools() const { return !tools.empty(); }
  bool hasToolParts() const;
  bool hasImages() const;
};

struct NormalizedResponse {
  std::string id;
  std::string model;
  std::vector<Part> parts;
  std::string stopReason = "end_turn";
  Usage usage;
};

enum class EventType {
  Start,
  TextDelta,
  ReasoningDelta,
  ToolCallStart,
  ToolCallDelta,
  ToolCallEnd,
  Finish,
  Error,
  Done
};

struct StreamEvent {
  EventType type = EventType::Start;
  std::string text;
  int toolIndex = 0;
  std::string toolCallId;
  std::string toolName;
  std::string stopReason;
  Usage usage;
  std::string errorCategory;
  std::string errorCode;
};

Json::Value partToJson(const Part& part);
Part partFromJson(const Json::Value& v);
Json::Value messageToJson(const Message& msg);
Message messageFromJson(const Json::Value& v);
Json::Value messagesToJsonArray(const std::vector<Message>& msgs);
std::vector<Message> messagesFromJsonArray(const Json::Value& arr);

} // namespace mr
