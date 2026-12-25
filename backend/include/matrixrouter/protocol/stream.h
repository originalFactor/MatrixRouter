#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/protocol/ir.h"
#include "matrixrouter/protocol/sse.h"

namespace mr {

// Decodes an upstream streaming response (SSE body chunks or WebSocket JSON
// frames) into IR stream events. The event stream follows the IR nesting rule:
// ResponseStarted -> (ItemStarted -> Delta* -> ItemCompleted)* -> ResponseCompleted/Failed.
class StreamDecoder {
 public:
  explicit StreamDecoder(Protocol upstreamProtocol);

  std::vector<IREvent> feed(const char* data, size_t len);
  std::vector<IREvent> finish();
  std::vector<IREvent> feedFrame(const std::string& frame);

  bool terminated() const { return terminated_; }
  bool failed() const { return failed_; }
  const Usage& usage() const { return usage_; }
  const std::string& stopReason() const { return stopReason_; }
  const std::string& accumulatedText() const { return accumulatedText_; }
  const std::string& errorMessage() const { return errorMessage_; }
  const std::string& errorCode() const { return errorCode_; }
  const std::string& responseId() const { return responseId_; }
  const std::string& model() const { return model_; }
  Protocol protocol() const { return protocol_; }

 private:
  struct ChatToolState {
    std::string itemId;
    std::string callId;
    std::string name;
    std::string args;
    int outputIndex = -1;
    bool started = false;
  };
  struct ResponsesItemState {
    std::string itemId;
    IRItem item;
    int outputIndex = -1;
    bool started = false;
    bool completed = false;
  };
  struct AnthropicBlockState {
    std::string itemId;
    std::string kind;
    IRItem item;
    int outputIndex = -1;
    bool started = false;
    bool completed = false;
  };

  std::vector<IREvent> processEvent(const SseEvent& ev);
  std::vector<IREvent> processChatJson(const Json::Value& j);
  std::vector<IREvent> processResponsesJson(const std::string& eventName, const Json::Value& j);
  std::vector<IREvent> processAnthropicJson(const std::string& eventName, const Json::Value& j);
  std::vector<IREvent> emitError(const std::string& message, const std::string& code,
                                 int status = 502);
  std::vector<IREvent> emitFinish();
  void ensureStarted(std::vector<IREvent>& out);
  void mergeUsage(const Usage& src);

  void chatCloseText(std::vector<IREvent>& out);
  void chatCloseReasoning(std::vector<IREvent>& out);
  void chatCloseTools(std::vector<IREvent>& out);
  void chatEnsureText(std::vector<IREvent>& out);
  void chatEnsureReasoning(std::vector<IREvent>& out);

  std::string responsesEnsureItem(const std::string& itemId, int outputIndex,
                                  const Json::Value* rawItem);
  void responsesCloseAllOpen(std::vector<IREvent>& out, const Json::Value* outputArray);

  void anthropicCloseBlock(int index, std::vector<IREvent>& out);
  void anthropicCloseAll(std::vector<IREvent>& out);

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
  std::string errorCode_;
  int nextItemIndex_ = 0;

  // Chat state.
  std::string chatTextItemId_;
  std::string chatReasoningItemId_;
  std::string chatText_;
  std::string chatReasoning_;
  int chatTextOutputIndex_ = -1;
  int chatReasoningOutputIndex_ = -1;
  bool chatTextOpen_ = false;
  bool chatReasoningOpen_ = false;
  bool sawToolCall_ = false;
  std::map<int, ChatToolState> chatTools_;

  // Responses state.
  std::map<std::string, ResponsesItemState> responsesItems_;
  std::map<int, std::string> responsesByOutputIndex_;
  std::vector<std::string> responsesOrder_;
  std::string responsesLastItemId_;
  int nextResponsesOutputIndex_ = 0;

  // Anthropic state.
  std::map<int, AnthropicBlockState> anthropicBlocks_;
  int nextAnthropicOutputIndex_ = 0;
};

// Encodes IR stream events into client protocol SSE frames and WebSocket text
// frames. One encoder instance serves one response. Responses events carry a
// per-response sequence_number and optional stream_id for WebSocket lanes.
class StreamEncoder {
 public:
  struct Output {
    std::string sse;
    std::string wsFrame;
  };

  StreamEncoder(Protocol clientProtocol, std::string model, std::string responseId,
                std::string streamId = std::string(), bool includeUsage = false);

  std::vector<Output> encode(const IREvent& ev);
  std::vector<Output> encodeError(int status, const std::string& message,
                                  const std::string& code);
  Protocol protocol() const { return protocol_; }
  void setStreamId(std::string streamId) { streamId_ = std::move(streamId); }
  void setIncludeUsage(bool includeUsage) { includeUsage_ = includeUsage; }

 private:
  struct ChatToolState {
    int toolIndex = 0;
    std::string id;
    std::string name;
    bool started = false;
  };
  struct ResponsesItemState {
    std::string itemId;
    int outputIndex = 0;
    IRItem item;
    bool started = false;
    bool added = false;
    bool done = false;
    std::string text;
    std::string reasoningText;
    std::string arguments;
  };

  std::vector<Output> encodeChat(const IREvent& ev);
  std::vector<Output> encodeResponses(const IREvent& ev);
  std::vector<Output> encodeAnthropic(const IREvent& ev);

  Output make(const std::string& eventName, const Json::Value& payload) const;
  Output makeData(const std::string& data) const;
  Json::Value responsesEvent(const std::string& type, Json::Value payload);
  Json::Value responsesInProgressObject() const;
  Json::Value responsesStreamItemJson(const IRItem& item, bool done, bool& include) const;
  void encodeResponsesItemStarted(const ResponsesItemState& st, std::vector<Output>& out);
  void encodeResponsesItemDone(ResponsesItemState& st, std::vector<Output>& out);

  Protocol protocol_;
  std::string model_;
  std::string responseId_;
  std::string streamId_;
  bool includeUsage_ = false;
  bool started_ = false;
  bool finished_ = false;
  bool doneSent_ = false;
  uint64_t nextSequence_ = 0;

  // Chat state.
  std::map<std::string, ChatToolState> chatTools_;
  int nextChatToolIndex_ = 0;

  // Responses state.
  std::map<std::string, ResponsesItemState> responsesItems_;
  std::vector<std::string> responsesOrder_;
  int nextResponsesOutputIndex_ = 0;

  // Anthropic state.
  struct AnthropicItemState {
    int blockIndex = -1;
    std::string kind;
    std::string text;
    std::string signature;
    std::string arguments;
    std::string callId;
    std::string name;
    bool blockOpen = false;
  };
  std::map<std::string, AnthropicItemState> anthropicItems_;
  int nextBlockIndex_ = 0;
  bool sawToolCall_ = false;
};

// Error frame/event used for Responses WebSocket request-scoped errors.
Json::Value responsesWsErrorEvent(int status, const std::string& code,
                                  const std::string& message,
                                  const std::string& streamId = std::string(),
                                  const std::string& param = std::string());

} // namespace mr
