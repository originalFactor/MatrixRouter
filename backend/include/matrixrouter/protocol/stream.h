#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <json/json.h>

#include "matrixrouter/protocol/normalized.h"
#include "matrixrouter/protocol/sse.h"

namespace mr {

// Decodes an upstream streaming response (SSE body chunks or WS JSON frames)
// into normalized events, accumulating provider usage and partial output for
// fallback estimation.
class StreamDecoder {
 public:
  explicit StreamDecoder(Protocol upstreamProtocol);

  std::vector<StreamEvent> feed(const char* data, size_t len);
  std::vector<StreamEvent> finish();
  std::vector<StreamEvent> feedFrame(const std::string& frame);

  bool terminated() const { return terminated_; }
  bool failed() const { return failed_; }
  const Usage& usage() const { return usage_; }
  const std::string& stopReason() const { return stopReason_; }
  const std::string& accumulatedText() const { return accumulatedText_; }
  const std::string& errorMessage() const { return errorMessage_; }
  const std::string& errorCategory() const { return errorCategory_; }
  const std::string& responseId() const { return responseId_; }
  const std::string& model() const { return model_; }
  Protocol protocol() const { return protocol_; }

 private:
  std::vector<StreamEvent> processEvent(const SseEvent& ev);
  std::vector<StreamEvent> processChatJson(const Json::Value& j);
  std::vector<StreamEvent> processResponsesJson(const std::string& eventName,
                                                const Json::Value& j);
  std::vector<StreamEvent> processAnthropicJson(const std::string& eventName,
                                                const Json::Value& j);
  std::vector<StreamEvent> emitFinish();
  std::vector<StreamEvent> emitError(const std::string& message, const std::string& category,
                                     const std::string& code = "");
  void mergeUsage(const Usage& src);
  void ensureStarted(std::vector<StreamEvent>& out);

  Protocol protocol_;
  SseParser sse_;
  bool terminated_ = false;
  bool failed_ = false;
  bool startedEmitted_ = false;
  bool finishEmitted_ = false;
  bool sawDone_ = false;
  std::string chatFinishReason_;
  std::string stopReason_;
  Usage usage_;
  std::string responseId_;
  std::string model_;
  std::string accumulatedText_;
  std::string errorMessage_;
  std::string errorCategory_;

  // Chat tool call state: upstream index -> started flag.
  std::set<int> chatToolsStarted_;
  // Responses tool mapping.
  std::unordered_map<std::string, int> responsesToolByItem_;
  std::unordered_map<int, int> responsesToolByOutputIndex_;
  std::set<int> responsesToolArgsSeen_;
  int nextResponsesTool_ = 0;
  // Anthropic block mapping.
  std::unordered_map<int, int> anthropicToolByBlock_;
  std::set<int> anthropicToolArgsSeen_;
  int nextAnthropicTool_ = 0;
};

// Encodes normalized stream events into client protocol SSE frames and WS text
// frames. One encoder instance serves one request.
class StreamEncoder {
 public:
  struct Output {
    std::string sse;
    std::string wsFrame;
  };

  StreamEncoder(Protocol clientProtocol, std::string model, std::string responseId);

  std::vector<Output> encode(const StreamEvent& ev);
  std::vector<Output> encodeError(int status, const std::string& message,
                                  const std::string& code);
  Protocol protocol() const { return protocol_; }

 private:
  struct ToolState {
    std::string itemId;
    std::string callId;
    std::string name;
    std::string args;
    int outputIndex = -1;
    int blockIndex = -1;
    bool added = false;
  };
  struct OutputItem {
    int outputIndex = 0;
    int kind = 0; // 0 message, 1 reasoning, 2 function_call
    std::string itemId;
    int toolIndex = -1;
    std::string text;
  };

  std::vector<Output> encodeChat(const StreamEvent& ev);
  std::vector<Output> encodeResponses(const StreamEvent& ev);
  std::vector<Output> encodeAnthropic(const StreamEvent& ev);
  std::vector<Output> finishResponses();
  std::vector<Output> finishAnthropic(const StreamEvent& ev);

  Output make(const std::string& eventName, const Json::Value& payload) const;
  Output makeData(const std::string& data) const;

  Protocol protocol_;
  std::string model_;
  std::string responseId_;
  bool started_ = false;
  bool finished_ = false;
  bool doneSent_ = false;

  // Chat state.
  std::unordered_map<int, std::string> chatToolIds_;

  // Responses state.
  std::vector<OutputItem> outputItems_;
  int nextOutputIndex_ = 0;
  int openTextItem_ = -1;
  int openReasoningItem_ = -1;
  std::map<int, ToolState> tools_;
  bool responseCreatedEmitted_ = false;

  // Anthropic state.
  int nextBlockIndex_ = 0;
  int textBlockIndex_ = -1;
  int thinkingBlockIndex_ = -1;
  std::unordered_map<int, int> toolBlockIndex_;
  std::set<int> openBlocks_;
};

} // namespace mr
