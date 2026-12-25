#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <json/json.h>

namespace mr {

enum class Protocol { OpenAIChat, OpenAIResponses, AnthropicMessages };

std::string protocolName(Protocol p);
bool tryParseProtocolName(const std::string& s, Protocol& out);
Protocol parseProtocolName(const std::string& s);

// Arbitrary extension data. Keys follow "<protocol>.<field path>" so a
// same-protocol round trip can restore fields the IR does not model.
using Extensions = std::map<std::string, Json::Value>;

inline void extSet(Extensions& ext, const std::string& key, const Json::Value& value) {
  ext[key] = value;
}

inline const Json::Value* extFind(const Extensions& ext, const std::string& key) {
  auto it = ext.find(key);
  if (it == ext.end()) return nullptr;
  return &it->second;
}

struct Usage {
  int64_t promptTokens = 0;      // total input tokens including cache read/write
  int64_t completionTokens = 0;
  int64_t cacheReadTokens = 0;
  int64_t cacheWriteTokens = 0;
  int64_t reasoningTokens = 0;
  bool hasPrompt = false;
  bool hasCompletion = false;
  bool hasCacheRead = false;
  bool hasCacheWrite = false;
  bool hasReasoning = false;
  // Provider-native usage object, kept for reconciliation/billing audits.
  Json::Value raw = Json::Value(Json::objectValue);

  bool hasAnyProviderUsage() const {
    return hasPrompt || hasCompletion || hasCacheRead || hasCacheWrite || hasReasoning;
  }
  int64_t totalTokens() const { return promptTokens + completionTokens; }
};

// Unified content part: text / image / audio / file / refusal. Unknown
// protocol-specific parts keep their raw JSON and source protocol in `raw`
// + `rawProtocol` so same-protocol conversion can emit them unchanged.
struct IRPart {
  std::string type = "text"; // text | image | audio | file | refusal
  std::string text;
  std::string url;       // image/audio/file URL or data URI
  std::string mediaType; // image/file media type
  std::string data;      // base64 payload
  std::string detail;    // image detail (auto/low/high/original)
  std::string fileName;
  std::string fileId;
  std::string audioFormat;
  Json::Value cacheControl = Json::Value(Json::objectValue);
  Json::Value raw = Json::Value(Json::objectValue);
  std::string rawProtocol;
  Extensions ext;

  bool hasCacheControl() const { return cacheControl.isObject() && !cacheControl.empty(); }
};

struct IRInstruction {
  std::string role = "system"; // system | developer
  std::vector<IRPart> parts;
  Json::Value raw = Json::Value(Json::objectValue);
  std::string rawProtocol;
  Extensions ext;
};

enum class IRItemType {
  Message,
  Reasoning,
  FunctionCall,
  FunctionCallOutput,
  BuiltinToolCall,
  BuiltinToolOutput,
  Compaction,
  Unknown
};

struct IRItem {
  IRItemType type = IRItemType::Message;
  std::string id;   // provider item id (msg_..., fc_..., rs_..., ...)
  std::string role; // message role: system | developer | user | assistant
  std::vector<IRPart> parts; // message content or structured tool output
  // Reasoning / thinking.
  std::string text;
  std::string signature;        // Anthropic thinking signature
  std::string redactedData;     // Anthropic redacted_thinking data
  std::string encryptedContent; // Responses reasoning encrypted_content
  std::vector<std::string> summary; // Responses reasoning summary texts
  // Tool call / output.
  std::string callId;
  std::string name;
  std::string toolType; // function | custom | protocol builtin type
  std::string arguments; // JSON string (function) or raw input (custom)
  std::string output;    // string output for function_call_output
  bool isError = false;
  std::string status;
  Json::Value raw = Json::Value(Json::objectValue);
  std::string rawProtocol;
  Extensions ext;
};

enum class IRToolKind { Function, Custom, Builtin };

struct IRTool {
  IRToolKind kind = IRToolKind::Function;
  std::string name;
  std::string typeName; // native custom/builtin type when kind != Function
  std::string description;
  Json::Value parameters = Json::Value(Json::objectValue);
  bool strict = false;
  Json::Value raw = Json::Value(Json::objectValue);
  std::string rawProtocol;
  Extensions ext;
};

struct IRToolChoice {
  std::string mode; // "" | auto | none | required | tool
  std::string name;
  bool disableParallel = false;
  bool hasDisableParallel = false;
  Json::Value raw = Json::Value(Json::objectValue);
  std::string rawProtocol;
};

struct IRSampling {
  std::optional<double> temperature;
  std::optional<double> topP;
  std::optional<double> topK;
  std::optional<double> frequencyPenalty;
  std::optional<double> presencePenalty;
  std::optional<int64_t> seed;
  std::vector<std::string> stop;
};

struct IRResponseFormat {
  std::string type; // text | json_object | json_schema
  std::string name;
  std::string description;
  Json::Value schema = Json::Value(Json::objectValue);
  bool strict = false;
  bool hasStrict = false;
  Json::Value raw = Json::Value(Json::objectValue);
  std::string rawProtocol;
};

struct IRReasoning {
  std::string effort; // none | minimal | low | medium | high | xhigh | max
  std::string type;   // Anthropic thinking: enabled | adaptive | disabled | between_tools
  std::optional<int64_t> budgetTokens;
  std::string summary; // Responses reasoning.summary
  std::string display; // Anthropic thinking.display
  Json::Value raw = Json::Value(Json::objectValue);
  std::string rawProtocol;
};

struct IRRequest {
  Protocol sourceProtocol = Protocol::OpenAIChat;
  std::string model;
  std::vector<IRItem> input;
  std::string instructions;
  std::vector<IRInstruction> instructionBlocks;
  std::vector<IRTool> tools;
  IRToolChoice toolChoice;
  std::optional<bool> parallelToolCalls;
  std::optional<IRResponseFormat> responseFormat;
  IRSampling sampling;
  std::optional<int64_t> maxOutputTokens;
  std::optional<IRReasoning> reasoning;
  bool stream = false;
  bool streamIncludeUsage = false; // Chat stream_options.include_usage
  bool store = true;
  bool generate = true; // Responses WS warmup flag; false = no model output
  std::optional<std::string> previousResponseId;
  Json::Value metadata = Json::Value(Json::objectValue);
  Json::Value cacheControl = Json::Value(Json::objectValue);
  std::string user;
  Json::Value raw = Json::Value(Json::objectValue);
  Extensions ext;

  bool hasTools() const { return !tools.empty(); }
  bool hasToolParts() const;
  bool hasImages() const;
  bool hasAudio() const;
  bool hasFiles() const;
  bool hasBuiltinTools() const;
  bool hasReasoning() const;
};

struct IRResponse {
  std::string id;
  std::string model;
  std::vector<IRItem> output;
  std::string finishReason = "end_turn";
  Usage usage;
  std::string status = "completed"; // completed | incomplete | failed
  Json::Value error = Json::Value(Json::objectValue);
};

struct IRError {
  int httpStatus = 500;
  std::string type; // e.g. invalid_request_error / api_error
  std::string code;
  std::string message;
  std::optional<std::string> param;
  Json::Value raw = Json::Value(Json::objectValue);
  bool retryable = false;
};

enum class IREventType {
  ResponseStarted,
  ItemStarted,
  TextDelta,
  ReasoningDelta,
  FunctionCallArgsDelta,
  ItemCompleted,
  UsageUpdated,
  ResponseCompleted,
  ResponseFailed,
  Ping
};

struct IREvent {
  IREventType type = IREventType::ResponseStarted;
  std::string responseId;
  std::string model;
  std::string itemId;
  int outputIndex = -1;
  int contentIndex = 0;
  IRItem item;
  std::string delta;
  std::string signature;
  std::string stopReason;
  Usage usage;
  IRError error;
  uint64_t sequence = 0;
  std::string streamId; // Responses WebSocket lane
};

std::string irEventDeltaType(const IREvent& ev);

std::string irItemTypeName(IRItemType type);
bool tryParseIRItemTypeName(const std::string& name, IRItemType& out);

// Full lossless JSON round-trip for an IR item (used by session persistence
// and the compaction cache; keeps raw protocol payloads such as compaction
// encrypted_content).
Json::Value irItemToJson(const IRItem& item);
IRItem irItemFromJson(const Json::Value& json);

// Accumulates a stream of IR events into a complete IRResponse. Non-streaming
// ingress and session/billing consumers use the same aggregation path.
class IRStreamAccumulator {
 public:
  void onEvent(const IREvent& ev);
  IRResponse response() const;
  bool failed() const { return failed_; }
  const IRError& error() const { return error_; }
  const std::string& accumulatedText() const { return accumulatedText_; }
  const std::string& finishReason() const { return finishReason_; }
  const Usage& usage() const { return usage_; }

 private:
  std::vector<IRItem> items_;
  std::vector<int> order_;
  std::map<std::string, size_t> itemById_;
  std::map<int, std::string> itemByOutputIndex_;
  int nextLocalIndex_ = 0;
  std::string responseId_;
  std::string model_;
  std::string finishReason_ = "end_turn";
  Usage usage_;
  bool failed_ = false;
  IRError error_;
  std::string accumulatedText_;
};

} // namespace mr
