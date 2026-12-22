#include "matrixrouter/protocol/stream.h"

#include <algorithm>
#include <cmath>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

std::string normalizeChatFinish(const std::string& reason) {
  if (reason == "stop") return "end_turn";
  if (reason == "length") return "max_tokens";
  if (reason == "tool_calls" || reason == "function_call") return "tool_use";
  if (reason == "content_filter") return "content_filter";
  return reason.empty() ? "end_turn" : reason;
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
  if (stopReason == "end_turn" || stopReason == "max_tokens" || stopReason == "tool_use" ||
      stopReason == "stop_sequence") {
    return stopReason;
  }
  if (stopReason == "content_filter") return "refusal";
  return "end_turn";
}

std::string parseAnthropicStop(const std::string& reason) {
  if (reason == "refusal") return "content_filter";
  if (reason == "pause_turn") return "end_turn";
  return reason.empty() ? "end_turn" : reason;
}

Usage parseChatUsageObj(const Json::Value& us) {
  Usage u;
  if (!us.isObject()) return u;
  if (us["prompt_tokens"].isNumeric() && !us["prompt_tokens"].isBool()) {
    u.promptTokens = us["prompt_tokens"].asInt64();
    u.hasPrompt = true;
  }
  if (us["completion_tokens"].isNumeric() && !us["completion_tokens"].isBool()) {
    u.completionTokens = us["completion_tokens"].asInt64();
    u.hasCompletion = true;
  }
  if (us["prompt_tokens_details"].isObject()) {
    const auto& d = us["prompt_tokens_details"];
    if (d["cached_tokens"].isNumeric() && !d["cached_tokens"].isBool()) {
      u.cacheReadTokens = d["cached_tokens"].asInt64();
      u.hasCacheRead = true;
    }
  }
  if (us["completion_tokens_details"].isObject()) {
    const auto& d = us["completion_tokens_details"];
    if (d["reasoning_tokens"].isNumeric() && !d["reasoning_tokens"].isBool()) {
      u.reasoningTokens = d["reasoning_tokens"].asInt64();
      u.hasReasoning = true;
    }
  }
  return u;
}

Usage parseResponsesUsageObj(const Json::Value& us) {
  Usage u;
  if (!us.isObject()) return u;
  if (us["input_tokens"].isNumeric() && !us["input_tokens"].isBool()) {
    u.promptTokens = us["input_tokens"].asInt64();
    u.hasPrompt = true;
  }
  if (us["output_tokens"].isNumeric() && !us["output_tokens"].isBool()) {
    u.completionTokens = us["output_tokens"].asInt64();
    u.hasCompletion = true;
  }
  if (us["input_tokens_details"].isObject()) {
    const auto& d = us["input_tokens_details"];
    if (d["cached_tokens"].isNumeric() && !d["cached_tokens"].isBool()) {
      u.cacheReadTokens = d["cached_tokens"].asInt64();
      u.hasCacheRead = true;
    }
  }
  if (us["output_tokens_details"].isObject()) {
    const auto& d = us["output_tokens_details"];
    if (d["reasoning_tokens"].isNumeric() && !d["reasoning_tokens"].isBool()) {
      u.reasoningTokens = d["reasoning_tokens"].asInt64();
      u.hasReasoning = true;
    }
  }
  return u;
}

Usage parseAnthropicUsageObj(const Json::Value& us) {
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

Json::Value usageToChatJson(const Usage& u) {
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

Json::Value usageToResponsesJson(const Usage& u) {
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

Json::Value usageToAnthropicJson(const Usage& u) {
  Json::Value v(Json::objectValue);
  int64_t uncached = u.promptTokens - u.cacheReadTokens - u.cacheWriteTokens;
  if (uncached < 0) uncached = 0;
  v["input_tokens"] = static_cast<Json::Int64>(uncached);
  v["output_tokens"] = static_cast<Json::Int64>(u.completionTokens);
  if (u.cacheReadTokens > 0) {
    v["cache_read_input_tokens"] = static_cast<Json::Int64>(u.cacheReadTokens);
  }
  if (u.cacheWriteTokens > 0) {
    v["cache_creation_input_tokens"] = static_cast<Json::Int64>(u.cacheWriteTokens);
  }
  return v;
}

} // namespace

// ============================== StreamDecoder ==============================

StreamDecoder::StreamDecoder(Protocol upstreamProtocol)
    : protocol_(upstreamProtocol), sse_(2 * 1024 * 1024) {}

void StreamDecoder::mergeUsage(const Usage& src) {
  if (src.hasPrompt) {
    usage_.promptTokens = src.promptTokens;
    usage_.hasPrompt = true;
  }
  if (src.hasCompletion) {
    usage_.completionTokens = src.completionTokens;
    usage_.hasCompletion = true;
  }
  if (src.hasCacheRead) {
    usage_.cacheReadTokens = src.cacheReadTokens;
    usage_.hasCacheRead = true;
  }
  if (src.hasCacheWrite) {
    usage_.cacheWriteTokens = src.cacheWriteTokens;
    usage_.hasCacheWrite = true;
  }
  if (src.hasReasoning) {
    usage_.reasoningTokens = src.reasoningTokens;
    usage_.hasReasoning = true;
  }
}

void StreamDecoder::ensureStarted(std::vector<StreamEvent>& out) {
  if (startedEmitted_) return;
  startedEmitted_ = true;
  StreamEvent s;
  s.type = EventType::Start;
  s.usage = usage_;
  out.push_back(s);
}

std::vector<StreamEvent> StreamDecoder::emitError(const std::string& message,
                                                  const std::string& category,
                                                  const std::string& code) {
  if (failed_) return {};
  failed_ = true;
  errorMessage_ = sanitizeForLog(message, 400);
  errorCategory_ = category;
  StreamEvent e;
  e.type = EventType::Error;
  e.text = errorMessage_;
  e.errorCategory = category;
  e.errorCode = code;
  return {e};
}

std::vector<StreamEvent> StreamDecoder::emitFinish() {
  std::vector<StreamEvent> out;
  if (finishEmitted_) return out;
  finishEmitted_ = true;
  terminated_ = true;
  StreamEvent fin;
  fin.type = EventType::Finish;
  fin.usage = usage_;
  if (protocol_ == Protocol::OpenAIChat) {
    if (!chatFinishReason_.empty()) {
      fin.stopReason = normalizeChatFinish(chatFinishReason_);
    } else {
      fin.stopReason = chatToolsStarted_.empty() ? "end_turn" : "tool_use";
    }
  } else if (protocol_ == Protocol::OpenAIResponses) {
    if (!stopReason_.empty()) fin.stopReason = stopReason_;
    else fin.stopReason = nextResponsesTool_ > 0 ? "tool_use" : "end_turn";
  } else {
    if (!stopReason_.empty()) fin.stopReason = stopReason_;
    else fin.stopReason = nextAnthropicTool_ > 0 ? "tool_use" : "end_turn";
  }
  if (fin.stopReason == "end_turn") {
    if (protocol_ == Protocol::OpenAIChat && !chatToolsStarted_.empty()) {
      fin.stopReason = "tool_use";
    } else if (protocol_ == Protocol::OpenAIResponses && nextResponsesTool_ > 0) {
      fin.stopReason = "tool_use";
    } else if (protocol_ == Protocol::AnthropicMessages && nextAnthropicTool_ > 0) {
      fin.stopReason = "tool_use";
    }
  }
  out.push_back(fin);
  StreamEvent done;
  done.type = EventType::Done;
  out.push_back(done);
  return out;
}

std::vector<StreamEvent> StreamDecoder::processChatJson(const Json::Value& j) {
  std::vector<StreamEvent> out;
  if (j.isMember("error") && !j["error"].isNull()) {
    std::string msg = "Upstream stream error";
    std::string code;
    if (j["error"].isObject()) {
      if (j["error"]["message"].isString()) msg = j["error"]["message"].asString();
      if (j["error"]["code"].isString()) code = j["error"]["code"].asString();
    } else if (j["error"].isString()) {
      msg = j["error"].asString();
    }
    terminated_ = true;
    return emitError(msg, "upstream_error", code);
  }
  if (j["usage"].isObject()) mergeUsage(parseChatUsageObj(j["usage"]));
  ensureStarted(out);
  if (j["choices"].isArray() && !j["choices"].empty()) {
    const auto& choice = j["choices"][0];
    const auto& delta = choice["delta"];
    if (delta.isObject()) {
      if (delta["content"].isString() && !delta["content"].asString().empty()) {
        StreamEvent e;
        e.type = EventType::TextDelta;
        e.text = delta["content"].asString();
        accumulatedText_ += e.text;
        out.push_back(e);
      }
      std::string reasoning;
      if (delta["reasoning_content"].isString()) reasoning = delta["reasoning_content"].asString();
      else if (delta["reasoning"].isString()) reasoning = delta["reasoning"].asString();
      if (!reasoning.empty()) {
        StreamEvent e;
        e.type = EventType::ReasoningDelta;
        e.text = reasoning;
        accumulatedText_ += reasoning;
        out.push_back(e);
      }
      if (delta["tool_calls"].isArray()) {
        for (const auto& tc : delta["tool_calls"]) {
          if (!tc.isObject()) continue;
          int index = 0;
          if (tc["index"].isIntegral()) index = tc["index"].asInt();
          if (index < 0) index = 0;
          std::string id = tc["id"].isString() ? tc["id"].asString() : "";
          std::string name;
          std::string args;
          if (tc["function"].isObject()) {
            if (tc["function"]["name"].isString()) name = tc["function"]["name"].asString();
            if (tc["function"]["arguments"].isString()) {
              args = tc["function"]["arguments"].asString();
            }
          }
          if (!chatToolsStarted_.count(index) && (!id.empty() || !name.empty())) {
            chatToolsStarted_.insert(index);
            StreamEvent s;
            s.type = EventType::ToolCallStart;
            s.toolIndex = index;
            s.toolCallId = id;
            s.toolName = name;
            out.push_back(s);
          }
          if (!args.empty()) {
            if (!chatToolsStarted_.count(index)) {
              chatToolsStarted_.insert(index);
              StreamEvent s;
              s.type = EventType::ToolCallStart;
              s.toolIndex = index;
              s.toolCallId = id;
              s.toolName = name;
              out.push_back(s);
            }
            accumulatedText_ += args;
            StreamEvent d;
            d.type = EventType::ToolCallDelta;
            d.toolIndex = index;
            d.text = args;
            out.push_back(d);
          }
        }
      }
    }
    if (choice["finish_reason"].isString() && !choice["finish_reason"].asString().empty()) {
      chatFinishReason_ = choice["finish_reason"].asString();
    }
  }
  return out;
}

std::vector<StreamEvent> StreamDecoder::processResponsesJson(const std::string& eventName,
                                                             const Json::Value& j) {
  std::vector<StreamEvent> out;
  if (eventName == "response.created" || eventName == "response.in_progress") {
    if (j["response"].isObject()) {
      const auto& r = j["response"];
      if (r["id"].isString()) responseId_ = r["id"].asString();
      if (r["model"].isString()) model_ = r["model"].asString();
      if (r["usage"].isObject()) mergeUsage(parseResponsesUsageObj(r["usage"]));
    }
    ensureStarted(out);
    return out;
  }
  ensureStarted(out);

  if (eventName == "response.output_text.delta" || eventName == "response.refusal.delta") {
    std::string delta = j["delta"].isString() ? j["delta"].asString() : "";
    if (!delta.empty()) {
      StreamEvent e;
      e.type = EventType::TextDelta;
      e.text = delta;
      accumulatedText_ += delta;
      out.push_back(e);
    }
  } else if (eventName == "response.reasoning_summary_text.delta" ||
             eventName == "response.reasoning_text.delta") {
    std::string delta = j["delta"].isString() ? j["delta"].asString() : "";
    if (!delta.empty()) {
      StreamEvent e;
      e.type = EventType::ReasoningDelta;
      e.text = delta;
      accumulatedText_ += delta;
      out.push_back(e);
    }
  } else if (eventName == "response.output_item.added") {
    const auto& item = j["item"];
    if (item.isObject() && item["type"].isString() &&
        item["type"].asString() == "function_call") {
      int toolIdx = nextResponsesTool_++;
      std::string itemId = item["id"].isString() ? item["id"].asString() : "";
      std::string callId =
          item["call_id"].isString() ? item["call_id"].asString() : itemId;
      std::string name = item["name"].isString() ? item["name"].asString() : "";
      if (!itemId.empty()) responsesToolByItem_[itemId] = toolIdx;
      if (!callId.empty()) responsesToolByItem_[callId] = toolIdx;
      int outputIndex = j["output_index"].isIntegral() ? j["output_index"].asInt() : toolIdx;
      responsesToolByOutputIndex_[outputIndex] = toolIdx;
      StreamEvent s;
      s.type = EventType::ToolCallStart;
      s.toolIndex = toolIdx;
      s.toolCallId = callId;
      s.toolName = name;
      out.push_back(s);
    }
  } else if (eventName == "response.function_call_arguments.delta") {
    int toolIdx = -1;
    if (j["item_id"].isString()) {
      auto it = responsesToolByItem_.find(j["item_id"].asString());
      if (it != responsesToolByItem_.end()) toolIdx = it->second;
    }
    if (toolIdx < 0 && j["output_index"].isIntegral()) {
      auto it = responsesToolByOutputIndex_.find(j["output_index"].asInt());
      if (it != responsesToolByOutputIndex_.end()) toolIdx = it->second;
    }
    if (toolIdx < 0) {
      toolIdx = nextResponsesTool_++;
      if (j["item_id"].isString() && !j["item_id"].asString().empty()) {
        responsesToolByItem_[j["item_id"].asString()] = toolIdx;
      }
      if (j["output_index"].isIntegral()) {
        responsesToolByOutputIndex_[j["output_index"].asInt()] = toolIdx;
      }
      StreamEvent s;
      s.type = EventType::ToolCallStart;
      s.toolIndex = toolIdx;
      out.push_back(s);
    }
    std::string delta = j["delta"].isString() ? j["delta"].asString() : "";
    if (!delta.empty()) {
      responsesToolArgsSeen_.insert(toolIdx);
      accumulatedText_ += delta;
      StreamEvent d;
      d.type = EventType::ToolCallDelta;
      d.toolIndex = toolIdx;
      d.text = delta;
      out.push_back(d);
    }
  } else if (eventName == "response.output_item.done") {
    const auto& item = j["item"];
    if (item.isObject() && item["type"].isString() &&
        item["type"].asString() == "function_call") {
      int toolIdx = -1;
      std::string itemId = item["id"].isString() ? item["id"].asString() : "";
      std::string callId = item["call_id"].isString() ? item["call_id"].asString() : itemId;
      auto it = responsesToolByItem_.find(itemId);
      if (it == responsesToolByItem_.end()) it = responsesToolByItem_.find(callId);
      if (it != responsesToolByItem_.end()) {
        toolIdx = it->second;
      } else {
        toolIdx = nextResponsesTool_++;
        if (!itemId.empty()) responsesToolByItem_[itemId] = toolIdx;
        if (!callId.empty()) responsesToolByItem_[callId] = toolIdx;
        StreamEvent s;
        s.type = EventType::ToolCallStart;
        s.toolIndex = toolIdx;
        s.toolCallId = callId;
        s.toolName = item["name"].isString() ? item["name"].asString() : "";
        out.push_back(s);
      }
      if (!responsesToolArgsSeen_.count(toolIdx) && item["arguments"].isString() &&
          !item["arguments"].asString().empty()) {
        std::string args = item["arguments"].asString();
        responsesToolArgsSeen_.insert(toolIdx);
        accumulatedText_ += args;
        StreamEvent d;
        d.type = EventType::ToolCallDelta;
        d.toolIndex = toolIdx;
        d.text = args;
        out.push_back(d);
      }
      StreamEvent end;
      end.type = EventType::ToolCallEnd;
      end.toolIndex = toolIdx;
      out.push_back(end);
    }
  } else if (eventName == "response.completed" || eventName == "response.incomplete") {
    if (j["response"].isObject()) {
      const auto& r = j["response"];
      if (r["id"].isString()) responseId_ = r["id"].asString();
      if (r["model"].isString()) model_ = r["model"].asString();
      if (r["usage"].isObject()) mergeUsage(parseResponsesUsageObj(r["usage"]));
      if (r["incomplete_details"].isObject() &&
          r["incomplete_details"]["reason"].isString()) {
        std::string reason = r["incomplete_details"]["reason"].asString();
        if (reason == "max_output_tokens") stopReason_ = "max_tokens";
        else if (reason == "content_filter") stopReason_ = "content_filter";
      }
    }
    auto fin = emitFinish();
    out.insert(out.end(), fin.begin(), fin.end());
  } else if (eventName == "response.failed" || eventName == "error") {
    std::string msg = "Upstream stream error";
    std::string code;
    const Json::Value* err = nullptr;
    if (j["response"].isObject() && j["response"]["error"].isObject()) {
      err = &j["response"]["error"];
    } else if (j["error"].isObject()) {
      err = &j["error"];
    }
    if (err) {
      if ((*err)["message"].isString()) msg = (*err)["message"].asString();
      if ((*err)["code"].isString()) code = (*err)["code"].asString();
    } else if (j["message"].isString()) {
      msg = j["message"].asString();
      if (j["code"].isString()) code = j["code"].asString();
    }
    terminated_ = true;
    auto e = emitError(msg, "upstream_error", code);
    out.insert(out.end(), e.begin(), e.end());
  }
  // Other events (content_part.added, .done, etc.) are ignored.
  return out;
}

std::vector<StreamEvent> StreamDecoder::processAnthropicJson(const std::string& eventName,
                                                              const Json::Value& j) {
  std::vector<StreamEvent> out;
  if (eventName == "message_start") {
    if (j["message"].isObject()) {
      const auto& m = j["message"];
      if (m["id"].isString()) responseId_ = m["id"].asString();
      if (m["model"].isString()) model_ = m["model"].asString();
      if (m["usage"].isObject()) mergeUsage(parseAnthropicUsageObj(m["usage"]));
    }
    ensureStarted(out);
    return out;
  }
  ensureStarted(out);
  if (eventName == "content_block_start") {
    int idx = j["index"].isIntegral() ? j["index"].asInt() : 0;
    const auto& cb = j["content_block"];
    if (cb.isObject() && cb["type"].isString() && cb["type"].asString() == "tool_use") {
      int toolIdx = nextAnthropicTool_++;
      anthropicToolByBlock_[idx] = toolIdx;
      StreamEvent s;
      s.type = EventType::ToolCallStart;
      s.toolIndex = toolIdx;
      s.toolCallId = cb["id"].isString() ? cb["id"].asString() : "";
      s.toolName = cb["name"].isString() ? cb["name"].asString() : "";
      out.push_back(s);
    }
  } else if (eventName == "content_block_delta") {
    int idx = j["index"].isIntegral() ? j["index"].asInt() : 0;
    const auto& d = j["delta"];
    if (d.isObject() && d["type"].isString()) {
      std::string dt = d["type"].asString();
      if (dt == "text_delta" && d["text"].isString()) {
        std::string text = d["text"].asString();
        if (!text.empty()) {
          StreamEvent e;
          e.type = EventType::TextDelta;
          e.text = text;
          accumulatedText_ += text;
          out.push_back(e);
        }
      } else if (dt == "thinking_delta" && d["thinking"].isString()) {
        std::string text = d["thinking"].asString();
        if (!text.empty()) {
          StreamEvent e;
          e.type = EventType::ReasoningDelta;
          e.text = text;
          accumulatedText_ += text;
          out.push_back(e);
        }
      } else if (dt == "input_json_delta" && d["partial_json"].isString()) {
        int toolIdx = -1;
        auto it = anthropicToolByBlock_.find(idx);
        if (it != anthropicToolByBlock_.end()) {
          toolIdx = it->second;
        } else {
          toolIdx = nextAnthropicTool_++;
          anthropicToolByBlock_[idx] = toolIdx;
          StreamEvent s;
          s.type = EventType::ToolCallStart;
          s.toolIndex = toolIdx;
          out.push_back(s);
        }
        std::string partial = d["partial_json"].asString();
        if (!partial.empty()) {
          anthropicToolArgsSeen_.insert(toolIdx);
          accumulatedText_ += partial;
          StreamEvent e;
          e.type = EventType::ToolCallDelta;
          e.toolIndex = toolIdx;
          e.text = partial;
          out.push_back(e);
        }
      }
    }
  } else if (eventName == "content_block_stop") {
    int idx = j["index"].isIntegral() ? j["index"].asInt() : 0;
    auto it = anthropicToolByBlock_.find(idx);
    if (it != anthropicToolByBlock_.end()) {
      StreamEvent e;
      e.type = EventType::ToolCallEnd;
      e.toolIndex = it->second;
      out.push_back(e);
    }
  } else if (eventName == "message_delta") {
    if (j["delta"].isObject() && j["delta"]["stop_reason"].isString()) {
      stopReason_ = parseAnthropicStop(j["delta"]["stop_reason"].asString());
    }
    if (j["usage"].isObject()) mergeUsage(parseAnthropicUsageObj(j["usage"]));
  } else if (eventName == "message_stop") {
    auto fin = emitFinish();
    out.insert(out.end(), fin.begin(), fin.end());
  } else if (eventName == "error") {
    std::string msg = "Upstream stream error";
    std::string code;
    if (j["error"].isObject()) {
      if (j["error"]["message"].isString()) msg = j["error"]["message"].asString();
      if (j["error"]["type"].isString()) code = j["error"]["type"].asString();
    }
    terminated_ = true;
    auto e = emitError(msg, "upstream_error", code);
    out.insert(out.end(), e.begin(), e.end());
  } else if (eventName == "ping") {
    // ignore
  }
  return out;
}

std::vector<StreamEvent> StreamDecoder::processEvent(const SseEvent& ev) {
  std::vector<StreamEvent> out;
  if (failed_ || finishEmitted_) return out;
  if (protocol_ == Protocol::OpenAIChat) {
    std::string data = trim(ev.data);
    if (data.empty()) return out;
    if (data == "[DONE]") {
      sawDone_ = true;
      auto fin = emitFinish();
      out.insert(out.end(), fin.begin(), fin.end());
      return out;
    }
    Json::Value j;
    if (!tryParseJson(data, j) || !j.isObject()) {
      return emitError("Invalid JSON in upstream stream", "upstream_invalid_stream");
    }
    return processChatJson(j);
  }
  Json::Value j;
  if (!tryParseJson(ev.data, j) || !j.isObject()) {
    return emitError("Invalid JSON in upstream stream", "upstream_invalid_stream");
  }
  std::string name = ev.event;
  if (name.empty() && j["type"].isString()) name = j["type"].asString();
  if (protocol_ == Protocol::OpenAIResponses) return processResponsesJson(name, j);
  return processAnthropicJson(name, j);
}

std::vector<StreamEvent> StreamDecoder::feed(const char* data, size_t len) {
  std::vector<StreamEvent> out;
  if (failed_ || finishEmitted_) return out;
  std::vector<SseEvent> events;
  try {
    events = sse_.feed(data, len);
  } catch (const std::exception& e) {
    return emitError(e.what(), "upstream_invalid_stream");
  }
  for (const auto& ev : events) {
    auto sub = processEvent(ev);
    out.insert(out.end(), sub.begin(), sub.end());
  }
  return out;
}

std::vector<StreamEvent> StreamDecoder::feedFrame(const std::string& frame) {
  if (failed_ || finishEmitted_) return {};
  std::string trimmed = trim(frame);
  if (trimmed == "[DONE]") {
    SseEvent ev;
    ev.data = "[DONE]";
    return processEvent(ev);
  }
  Json::Value j;
  if (!tryParseJson(trimmed, j) || !j.isObject()) {
    return emitError("Invalid JSON upstream WS frame", "upstream_invalid_stream");
  }
  std::string eventName = j["type"].isString() ? j["type"].asString() : "";
  SseEvent ev;
  ev.event = eventName;
  ev.data = trimmed;
  return processEvent(ev);
}

std::vector<StreamEvent> StreamDecoder::finish() {
  std::vector<StreamEvent> out;
  if (failed_ || finishEmitted_) return out;
  std::vector<SseEvent> events;
  try {
    events = sse_.finish();
  } catch (const std::exception& e) {
    return emitError(e.what(), "upstream_invalid_stream");
  }
  for (const auto& ev : events) {
    auto sub = processEvent(ev);
    out.insert(out.end(), sub.begin(), sub.end());
  }
  if (failed_ || finishEmitted_) return out;
  if (protocol_ == Protocol::OpenAIChat) {
    auto err = emitError("Upstream stream ended before [DONE]", "stream_interrupted");
    out.insert(out.end(), err.begin(), err.end());
  } else if (protocol_ == Protocol::OpenAIResponses) {
    auto err = emitError("Upstream stream ended without a terminal response event",
                         "stream_interrupted");
    out.insert(out.end(), err.begin(), err.end());
  } else {
    auto err = emitError("Upstream stream ended before message_stop", "stream_interrupted");
    out.insert(out.end(), err.begin(), err.end());
  }
  return out;
}

// ============================== StreamEncoder ==============================

StreamEncoder::StreamEncoder(Protocol clientProtocol, std::string model, std::string responseId)
    : protocol_(clientProtocol), model_(std::move(model)), responseId_(std::move(responseId)) {}

StreamEncoder::Output StreamEncoder::make(const std::string& eventName,
                                          const Json::Value& payload) const {
  std::string data = dumpJson(payload);
  Output o;
  o.sse = eventName.empty() ? encodeSseData(data) : encodeSse(eventName, data);
  o.wsFrame = data;
  return o;
}

StreamEncoder::Output StreamEncoder::makeData(const std::string& data) const {
  Output o;
  o.sse = encodeSseData(data);
  o.wsFrame = data;
  return o;
}

std::vector<StreamEncoder::Output> StreamEncoder::encode(const StreamEvent& ev) {
  std::vector<Output> out;
  if (!started_ && ev.type != EventType::Start && ev.type != EventType::Done &&
      ev.type != EventType::Error) {
    StreamEvent start;
    start.type = EventType::Start;
    auto pre = encode(start);
    out.insert(out.end(), pre.begin(), pre.end());
  }
  switch (protocol_) {
    case Protocol::OpenAIChat: {
      auto sub = encodeChat(ev);
      out.insert(out.end(), sub.begin(), sub.end());
      return out;
    }
    case Protocol::OpenAIResponses: {
      auto sub = encodeResponses(ev);
      out.insert(out.end(), sub.begin(), sub.end());
      return out;
    }
    case Protocol::AnthropicMessages: {
      auto sub = encodeAnthropic(ev);
      out.insert(out.end(), sub.begin(), sub.end());
      return out;
    }
  }
  return out;
}

std::vector<StreamEncoder::Output> StreamEncoder::encodeChat(const StreamEvent& ev) {
  std::vector<Output> out;
  auto base = [&]() {
    Json::Value j(Json::objectValue);
    j["id"] = "chatcmpl-" + responseId_;
    j["object"] = "chat.completion.chunk";
    j["created"] = static_cast<Json::Int64>(nowMs() / 1000);
    j["model"] = model_;
    return j;
  };
  switch (ev.type) {
    case EventType::Start: {
      if (started_) return out;
      started_ = true;
      Json::Value j = base();
      Json::Value choices(Json::arrayValue);
      Json::Value c(Json::objectValue);
      c["index"] = 0;
      Json::Value d(Json::objectValue);
      d["role"] = "assistant";
      c["delta"] = d;
      c["finish_reason"] = Json::Value(Json::nullValue);
      choices.append(c);
      j["choices"] = choices;
      out.push_back(make("", j));
      return out;
    }
    case EventType::TextDelta: {
      Json::Value j = base();
      Json::Value choices(Json::arrayValue);
      Json::Value c(Json::objectValue);
      c["index"] = 0;
      Json::Value d(Json::objectValue);
      d["content"] = ev.text;
      c["delta"] = d;
      c["finish_reason"] = Json::Value(Json::nullValue);
      choices.append(c);
      j["choices"] = choices;
      out.push_back(make("", j));
      return out;
    }
    case EventType::ReasoningDelta: {
      Json::Value j = base();
      Json::Value choices(Json::arrayValue);
      Json::Value c(Json::objectValue);
      c["index"] = 0;
      Json::Value d(Json::objectValue);
      d["reasoning_content"] = ev.text;
      c["delta"] = d;
      c["finish_reason"] = Json::Value(Json::nullValue);
      choices.append(c);
      j["choices"] = choices;
      out.push_back(make("", j));
      return out;
    }
    case EventType::ToolCallStart: {
      std::string id = ev.toolCallId;
      if (id.empty()) {
        auto it = chatToolIds_.find(ev.toolIndex);
        if (it == chatToolIds_.end()) {
          id = "call_" + newId().substr(0, 20);
          chatToolIds_[ev.toolIndex] = id;
        } else {
          id = it->second;
        }
      } else {
        chatToolIds_[ev.toolIndex] = id;
      }
      Json::Value j = base();
      Json::Value choices(Json::arrayValue);
      Json::Value c(Json::objectValue);
      c["index"] = 0;
      Json::Value d(Json::objectValue);
      Json::Value tcs(Json::arrayValue);
      Json::Value tc(Json::objectValue);
      tc["index"] = ev.toolIndex;
      tc["id"] = id;
      tc["type"] = "function";
      Json::Value fn(Json::objectValue);
      fn["name"] = ev.toolName;
      fn["arguments"] = "";
      tc["function"] = fn;
      tcs.append(tc);
      d["tool_calls"] = tcs;
      c["delta"] = d;
      c["finish_reason"] = Json::Value(Json::nullValue);
      choices.append(c);
      j["choices"] = choices;
      out.push_back(make("", j));
      return out;
    }
    case EventType::ToolCallDelta: {
      Json::Value j = base();
      Json::Value choices(Json::arrayValue);
      Json::Value c(Json::objectValue);
      c["index"] = 0;
      Json::Value d(Json::objectValue);
      Json::Value tcs(Json::arrayValue);
      Json::Value tc(Json::objectValue);
      tc["index"] = ev.toolIndex;
      Json::Value fn(Json::objectValue);
      fn["arguments"] = ev.text;
      tc["function"] = fn;
      tcs.append(tc);
      d["tool_calls"] = tcs;
      c["delta"] = d;
      c["finish_reason"] = Json::Value(Json::nullValue);
      choices.append(c);
      j["choices"] = choices;
      out.push_back(make("", j));
      return out;
    }
    case EventType::ToolCallEnd:
      return out;
    case EventType::Finish: {
      Json::Value j1 = base();
      Json::Value choices(Json::arrayValue);
      Json::Value c(Json::objectValue);
      c["index"] = 0;
      c["delta"] = Json::Value(Json::objectValue);
      c["finish_reason"] = chatFinishReason(ev.stopReason);
      choices.append(c);
      j1["choices"] = choices;
      out.push_back(make("", j1));
      Json::Value j2 = base();
      j2["choices"] = Json::Value(Json::arrayValue);
      j2["usage"] = usageToChatJson(ev.usage);
      out.push_back(make("", j2));
      finished_ = true;
      return out;
    }
    case EventType::Done: {
      if (!doneSent_) {
        doneSent_ = true;
        out.push_back(makeData("[DONE]"));
      }
      return out;
    }
    case EventType::Error: {
      Json::Value root(Json::objectValue);
      Json::Value err(Json::objectValue);
      err["message"] = ev.text;
      err["type"] = "api_error";
      err["param"] = Json::Value(Json::nullValue);
      err["code"] = ev.errorCode.empty() ? "upstream_error" : ev.errorCode;
      root["error"] = err;
      out.push_back(make("", root));
      if (!doneSent_) {
        doneSent_ = true;
        out.push_back(makeData("[DONE]"));
      }
      return out;
    }
  }
  return out;
}

std::vector<StreamEncoder::Output> StreamEncoder::encodeResponses(const StreamEvent& ev) {
  std::vector<Output> out;
  auto evt = [&](const std::string& type, Json::Value payload) {
    payload["type"] = type;
    out.push_back(make(type, payload));
  };
  switch (ev.type) {
    case EventType::Start: {
      if (started_) return out;
      started_ = true;
      responseCreatedEmitted_ = true;
      Json::Value response(Json::objectValue);
      response["id"] = "resp_" + responseId_;
      response["object"] = "response";
      response["created_at"] = static_cast<Json::Int64>(nowMs() / 1000);
      response["status"] = "in_progress";
      response["model"] = model_;
      response["output"] = Json::Value(Json::arrayValue);
      response["usage"] = Json::Value(Json::nullValue);
      Json::Value p1(Json::objectValue);
      p1["response"] = response;
      evt("response.created", p1);
      Json::Value p2(Json::objectValue);
      p2["response"] = response;
      evt("response.in_progress", p2);
      return out;
    }
    case EventType::TextDelta: {
      if (openTextItem_ < 0) {
        OutputItem item;
        item.outputIndex = nextOutputIndex_++;
        item.kind = 0;
        item.itemId = "msg_" + newId();
        item.text = ev.text;
        outputItems_.push_back(item);
        openTextItem_ = static_cast<int>(outputItems_.size()) - 1;
        openReasoningItem_ = -1;
        Json::Value added(Json::objectValue);
        added["output_index"] = item.outputIndex;
        Json::Value obj(Json::objectValue);
        obj["type"] = "message";
        obj["id"] = item.itemId;
        obj["status"] = "in_progress";
        obj["role"] = "assistant";
        obj["content"] = Json::Value(Json::arrayValue);
        added["item"] = obj;
        evt("response.output_item.added", added);
        Json::Value part(Json::objectValue);
        part["type"] = "output_text";
        part["text"] = "";
        part["annotations"] = Json::Value(Json::arrayValue);
        Json::Value cp(Json::objectValue);
        cp["item_id"] = item.itemId;
        cp["output_index"] = item.outputIndex;
        cp["content_index"] = 0;
        cp["part"] = part;
        evt("response.content_part.added", cp);
      } else {
        outputItems_[static_cast<size_t>(openTextItem_)].text += ev.text;
      }
      const auto& item = outputItems_[static_cast<size_t>(openTextItem_)];
      Json::Value delta(Json::objectValue);
      delta["item_id"] = item.itemId;
      delta["output_index"] = item.outputIndex;
      delta["content_index"] = 0;
      delta["delta"] = ev.text;
      delta["logprobs"] = Json::Value(Json::arrayValue);
      evt("response.output_text.delta", delta);
      return out;
    }
    case EventType::ReasoningDelta: {
      if (openReasoningItem_ < 0) {
        openTextItem_ = -1;
        OutputItem item;
        item.outputIndex = nextOutputIndex_++;
        item.kind = 1;
        item.itemId = "rs_" + newId();
        item.text = ev.text;
        outputItems_.push_back(item);
        openReasoningItem_ = static_cast<int>(outputItems_.size()) - 1;
        Json::Value added(Json::objectValue);
        added["output_index"] = item.outputIndex;
        Json::Value obj(Json::objectValue);
        obj["type"] = "reasoning";
        obj["id"] = item.itemId;
        obj["summary"] = Json::Value(Json::arrayValue);
        added["item"] = obj;
        evt("response.output_item.added", added);
        Json::Value part(Json::objectValue);
        part["type"] = "summary_text";
        part["text"] = "";
        Json::Value spa(Json::objectValue);
        spa["item_id"] = item.itemId;
        spa["output_index"] = item.outputIndex;
        spa["summary_index"] = 0;
        spa["part"] = part;
        evt("response.reasoning_summary_part.added", spa);
      } else {
        outputItems_[static_cast<size_t>(openReasoningItem_)].text += ev.text;
      }
      const auto& item = outputItems_[static_cast<size_t>(openReasoningItem_)];
      Json::Value delta(Json::objectValue);
      delta["item_id"] = item.itemId;
      delta["output_index"] = item.outputIndex;
      delta["summary_index"] = 0;
      delta["delta"] = ev.text;
      evt("response.reasoning_summary_text.delta", delta);
      return out;
    }
    case EventType::ToolCallStart: {
      openTextItem_ = -1;
      openReasoningItem_ = -1;
      ToolState& st = tools_[ev.toolIndex];
      if (!st.added) {
        st.itemId = "fc_" + newId();
        st.callId = ev.toolCallId.empty() ? ("call_" + newId().substr(0, 20)) : ev.toolCallId;
        st.name = ev.toolName;
        st.outputIndex = nextOutputIndex_++;
        st.added = true;
        OutputItem item;
        item.outputIndex = st.outputIndex;
        item.kind = 2;
        item.itemId = st.itemId;
        item.toolIndex = ev.toolIndex;
        outputItems_.push_back(item);
        Json::Value added(Json::objectValue);
        added["output_index"] = st.outputIndex;
        Json::Value obj(Json::objectValue);
        obj["type"] = "function_call";
        obj["id"] = st.itemId;
        obj["call_id"] = st.callId;
        obj["name"] = st.name;
        obj["arguments"] = "";
        obj["status"] = "in_progress";
        added["item"] = obj;
        evt("response.output_item.added", added);
      }
      return out;
    }
    case EventType::ToolCallDelta: {
      ToolState& st = tools_[ev.toolIndex];
      if (!st.added) {
        openTextItem_ = -1;
        openReasoningItem_ = -1;
        st.itemId = "fc_" + newId();
        st.callId = "call_" + newId().substr(0, 20);
        st.outputIndex = nextOutputIndex_++;
        st.added = true;
        OutputItem item;
        item.outputIndex = st.outputIndex;
        item.kind = 2;
        item.itemId = st.itemId;
        item.toolIndex = ev.toolIndex;
        outputItems_.push_back(item);
        Json::Value added(Json::objectValue);
        added["output_index"] = st.outputIndex;
        Json::Value obj(Json::objectValue);
        obj["type"] = "function_call";
        obj["id"] = st.itemId;
        obj["call_id"] = st.callId;
        obj["name"] = st.name;
        obj["arguments"] = "";
        obj["status"] = "in_progress";
        added["item"] = obj;
        evt("response.output_item.added", added);
      }
      st.args += ev.text;
      Json::Value delta(Json::objectValue);
      delta["item_id"] = st.itemId;
      delta["output_index"] = st.outputIndex;
      delta["delta"] = ev.text;
      evt("response.function_call_arguments.delta", delta);
      return out;
    }
    case EventType::ToolCallEnd:
      return out;
    case EventType::Finish: {
      if (finished_) return out;
      finished_ = true;
      for (const auto& item : outputItems_) {
        if (item.kind == 0) {
          Json::Value done(Json::objectValue);
          done["item_id"] = item.itemId;
          done["output_index"] = item.outputIndex;
          done["content_index"] = 0;
          done["text"] = item.text;
          done["logprobs"] = Json::Value(Json::arrayValue);
          evt("response.output_text.done", done);
          Json::Value part(Json::objectValue);
          part["type"] = "output_text";
          part["text"] = item.text;
          part["annotations"] = Json::Value(Json::arrayValue);
          Json::Value cpd(Json::objectValue);
          cpd["item_id"] = item.itemId;
          cpd["output_index"] = item.outputIndex;
          cpd["content_index"] = 0;
          cpd["part"] = part;
          evt("response.content_part.done", cpd);
          Json::Value oid(Json::objectValue);
          oid["output_index"] = item.outputIndex;
          Json::Value obj(Json::objectValue);
          obj["type"] = "message";
          obj["id"] = item.itemId;
          obj["status"] = "completed";
          obj["role"] = "assistant";
          Json::Value content(Json::arrayValue);
          Json::Value c(Json::objectValue);
          c["type"] = "output_text";
          c["text"] = item.text;
          c["annotations"] = Json::Value(Json::arrayValue);
          content.append(c);
          obj["content"] = content;
          oid["item"] = obj;
          evt("response.output_item.done", oid);
        } else if (item.kind == 1) {
          Json::Value done(Json::objectValue);
          done["item_id"] = item.itemId;
          done["output_index"] = item.outputIndex;
          done["summary_index"] = 0;
          done["text"] = item.text;
          evt("response.reasoning_summary_text.done", done);
          Json::Value oid(Json::objectValue);
          oid["output_index"] = item.outputIndex;
          Json::Value obj(Json::objectValue);
          obj["type"] = "reasoning";
          obj["id"] = item.itemId;
          Json::Value summary(Json::arrayValue);
          Json::Value s(Json::objectValue);
          s["type"] = "summary_text";
          s["text"] = item.text;
          summary.append(s);
          obj["summary"] = summary;
          oid["item"] = obj;
          evt("response.output_item.done", oid);
        } else if (item.kind == 2) {
          auto it = tools_.find(item.toolIndex);
          if (it == tools_.end()) continue;
          const ToolState& st = it->second;
          Json::Value argDone(Json::objectValue);
          argDone["item_id"] = st.itemId;
          argDone["output_index"] = st.outputIndex;
          argDone["arguments"] = st.args;
          evt("response.function_call_arguments.done", argDone);
          Json::Value oid(Json::objectValue);
          oid["output_index"] = st.outputIndex;
          Json::Value obj(Json::objectValue);
          obj["type"] = "function_call";
          obj["id"] = st.itemId;
          obj["call_id"] = st.callId;
          obj["name"] = st.name;
          obj["arguments"] = st.args;
          obj["status"] = "completed";
          oid["item"] = obj;
          evt("response.output_item.done", oid);
        }
      }
      // Final response object.
      bool incomplete = ev.stopReason == "max_tokens" || ev.stopReason == "content_filter";
      Json::Value response(Json::objectValue);
      response["id"] = "resp_" + responseId_;
      response["object"] = "response";
      response["created_at"] = static_cast<Json::Int64>(nowMs() / 1000);
      response["status"] = incomplete ? "incomplete" : "completed";
      if (incomplete) {
        Json::Value det(Json::objectValue);
        det["reason"] = ev.stopReason == "max_tokens" ? "max_output_tokens" : "content_filter";
        response["incomplete_details"] = det;
      } else {
        response["incomplete_details"] = Json::Value(Json::nullValue);
      }
      response["model"] = model_;
      Json::Value output(Json::arrayValue);
      for (const auto& item : outputItems_) {
        if (item.kind == 0) {
          Json::Value obj(Json::objectValue);
          obj["type"] = "message";
          obj["id"] = item.itemId;
          obj["status"] = "completed";
          obj["role"] = "assistant";
          Json::Value content(Json::arrayValue);
          Json::Value c(Json::objectValue);
          c["type"] = "output_text";
          c["text"] = item.text;
          c["annotations"] = Json::Value(Json::arrayValue);
          content.append(c);
          obj["content"] = content;
          output.append(obj);
        } else if (item.kind == 1) {
          Json::Value obj(Json::objectValue);
          obj["type"] = "reasoning";
          obj["id"] = item.itemId;
          Json::Value summary(Json::arrayValue);
          Json::Value s(Json::objectValue);
          s["type"] = "summary_text";
          s["text"] = item.text;
          summary.append(s);
          obj["summary"] = summary;
          output.append(obj);
        } else if (item.kind == 2) {
          auto it = tools_.find(item.toolIndex);
          if (it == tools_.end()) continue;
          const ToolState& st = it->second;
          Json::Value obj(Json::objectValue);
          obj["type"] = "function_call";
          obj["id"] = st.itemId;
          obj["call_id"] = st.callId;
          obj["name"] = st.name;
          obj["arguments"] = st.args;
          obj["status"] = "completed";
          output.append(obj);
        }
      }
      response["output"] = output;
      response["usage"] = usageToResponsesJson(ev.usage);
      Json::Value payload(Json::objectValue);
      payload["response"] = response;
      evt(incomplete ? "response.incomplete" : "response.completed", payload);
      return out;
    }
    case EventType::Done:
      return out;
    case EventType::Error: {
      Json::Value payload(Json::objectValue);
      payload["code"] = ev.errorCode.empty() ? "upstream_error" : ev.errorCode;
      payload["message"] = ev.text;
      payload["param"] = Json::Value(Json::nullValue);
      evt("error", payload);
      finished_ = true;
      return out;
    }
  }
  return out;
}

std::vector<StreamEncoder::Output> StreamEncoder::encodeAnthropic(const StreamEvent& ev) {
  std::vector<Output> out;
  auto evt = [&](const std::string& type, Json::Value payload) {
    payload["type"] = type;
    out.push_back(make(type, payload));
  };
  auto closeBlock = [&](int index) {
    if (index < 0) return;
    if (!openBlocks_.count(index)) return;
    openBlocks_.erase(index);
    Json::Value p(Json::objectValue);
    p["index"] = index;
    evt("content_block_stop", p);
  };
  switch (ev.type) {
    case EventType::Start: {
      if (started_) return out;
      started_ = true;
      Json::Value message(Json::objectValue);
      message["id"] = "msg_" + responseId_;
      message["type"] = "message";
      message["role"] = "assistant";
      message["model"] = model_;
      message["content"] = Json::Value(Json::arrayValue);
      message["stop_reason"] = Json::Value(Json::nullValue);
      message["stop_sequence"] = Json::Value(Json::nullValue);
      Json::Value usage(Json::objectValue);
      int64_t inputTokens = 0;
      if (ev.usage.hasPrompt) {
        inputTokens = ev.usage.promptTokens - ev.usage.cacheReadTokens - ev.usage.cacheWriteTokens;
        if (inputTokens < 0) inputTokens = 0;
      }
      usage["input_tokens"] = static_cast<Json::Int64>(inputTokens);
      usage["output_tokens"] = 0;
      if (ev.usage.cacheReadTokens > 0) {
        usage["cache_read_input_tokens"] = static_cast<Json::Int64>(ev.usage.cacheReadTokens);
      }
      if (ev.usage.cacheWriteTokens > 0) {
        usage["cache_creation_input_tokens"] =
            static_cast<Json::Int64>(ev.usage.cacheWriteTokens);
      }
      message["usage"] = usage;
      Json::Value p(Json::objectValue);
      p["message"] = message;
      evt("message_start", p);
      return out;
    }
    case EventType::TextDelta: {
      if (thinkingBlockIndex_ >= 0) {
        closeBlock(thinkingBlockIndex_);
        thinkingBlockIndex_ = -1;
      }
      if (textBlockIndex_ < 0) {
        textBlockIndex_ = nextBlockIndex_++;
        openBlocks_.insert(textBlockIndex_);
        Json::Value cb(Json::objectValue);
        cb["type"] = "text";
        cb["text"] = "";
        Json::Value p(Json::objectValue);
        p["index"] = textBlockIndex_;
        p["content_block"] = cb;
        evt("content_block_start", p);
      }
      Json::Value d(Json::objectValue);
      d["type"] = "text_delta";
      d["text"] = ev.text;
      Json::Value p(Json::objectValue);
      p["index"] = textBlockIndex_;
      p["delta"] = d;
      evt("content_block_delta", p);
      return out;
    }
    case EventType::ReasoningDelta: {
      if (textBlockIndex_ >= 0) {
        closeBlock(textBlockIndex_);
        textBlockIndex_ = -1;
      }
      if (thinkingBlockIndex_ < 0) {
        thinkingBlockIndex_ = nextBlockIndex_++;
        openBlocks_.insert(thinkingBlockIndex_);
        Json::Value cb(Json::objectValue);
        cb["type"] = "thinking";
        cb["thinking"] = "";
        Json::Value p(Json::objectValue);
        p["index"] = thinkingBlockIndex_;
        p["content_block"] = cb;
        evt("content_block_start", p);
      }
      Json::Value d(Json::objectValue);
      d["type"] = "thinking_delta";
      d["thinking"] = ev.text;
      Json::Value p(Json::objectValue);
      p["index"] = thinkingBlockIndex_;
      p["delta"] = d;
      evt("content_block_delta", p);
      return out;
    }
    case EventType::ToolCallStart: {
      if (textBlockIndex_ >= 0) {
        closeBlock(textBlockIndex_);
        textBlockIndex_ = -1;
      }
      if (thinkingBlockIndex_ >= 0) {
        closeBlock(thinkingBlockIndex_);
        thinkingBlockIndex_ = -1;
      }
      auto it = toolBlockIndex_.find(ev.toolIndex);
      if (it != toolBlockIndex_.end()) return out;
      int idx = nextBlockIndex_++;
      toolBlockIndex_[ev.toolIndex] = idx;
      openBlocks_.insert(idx);
      Json::Value cb(Json::objectValue);
      cb["type"] = "tool_use";
      cb["id"] = ev.toolCallId.empty() ? ("toolu_" + newId().substr(0, 20)) : ev.toolCallId;
      cb["name"] = ev.toolName;
      cb["input"] = Json::Value(Json::objectValue);
      Json::Value p(Json::objectValue);
      p["index"] = idx;
      p["content_block"] = cb;
      evt("content_block_start", p);
      return out;
    }
    case EventType::ToolCallDelta: {
      auto it = toolBlockIndex_.find(ev.toolIndex);
      if (it == toolBlockIndex_.end()) {
        StreamEvent start;
        start.type = EventType::ToolCallStart;
        start.toolIndex = ev.toolIndex;
        auto pre = encodeAnthropic(start);
        out.insert(out.end(), pre.begin(), pre.end());
        it = toolBlockIndex_.find(ev.toolIndex);
      }
      Json::Value d(Json::objectValue);
      d["type"] = "input_json_delta";
      d["partial_json"] = ev.text;
      Json::Value p(Json::objectValue);
      p["index"] = it->second;
      p["delta"] = d;
      evt("content_block_delta", p);
      return out;
    }
    case EventType::ToolCallEnd: {
      auto it = toolBlockIndex_.find(ev.toolIndex);
      if (it != toolBlockIndex_.end()) {
        closeBlock(it->second);
        toolBlockIndex_.erase(it);
      }
      return out;
    }
    case EventType::Finish: {
      if (finished_) return out;
      finished_ = true;
      for (auto idx : openBlocks_) {
        Json::Value p(Json::objectValue);
        p["index"] = idx;
        evt("content_block_stop", p);
      }
      openBlocks_.clear();
      Json::Value delta(Json::objectValue);
      delta["stop_reason"] = anthropicStopReason(ev.stopReason);
      delta["stop_sequence"] = Json::Value(Json::nullValue);
      Json::Value usage = usageToAnthropicJson(ev.usage);
      Json::Value p(Json::objectValue);
      p["delta"] = delta;
      p["usage"] = usage;
      evt("message_delta", p);
      Json::Value stop(Json::objectValue);
      evt("message_stop", stop);
      return out;
    }
    case EventType::Done:
      return out;
    case EventType::Error: {
      Json::Value err(Json::objectValue);
      err["type"] = "api_error";
      err["message"] = ev.text;
      Json::Value p(Json::objectValue);
      p["error"] = err;
      evt("error", p);
      finished_ = true;
      return out;
    }
  }
  return out;
}

std::vector<StreamEncoder::Output> StreamEncoder::encodeError(int status,
                                                              const std::string& message,
                                                              const std::string& code) {
  std::vector<Output> out;
  if (protocol_ == Protocol::OpenAIChat) {
    Json::Value root(Json::objectValue);
    Json::Value err(Json::objectValue);
    err["message"] = message;
    err["type"] = status >= 500 ? "api_error" : "invalid_request_error";
    err["param"] = Json::Value(Json::nullValue);
    err["code"] = code;
    root["error"] = err;
    out.push_back(make("", root));
    if (!doneSent_) {
      doneSent_ = true;
      out.push_back(makeData("[DONE]"));
    }
    return out;
  }
  if (protocol_ == Protocol::OpenAIResponses) {
    Json::Value payload(Json::objectValue);
    payload["type"] = "error";
    payload["code"] = code;
    payload["message"] = message;
    payload["param"] = Json::Value(Json::nullValue);
    out.push_back(make("error", payload));
    finished_ = true;
    return out;
  }
  Json::Value err(Json::objectValue);
  err["type"] = status >= 500 ? "api_error" : "invalid_request_error";
  err["message"] = message;
  Json::Value payload(Json::objectValue);
  payload["type"] = "error";
  payload["error"] = err;
  out.push_back(make("error", payload));
  finished_ = true;
  return out;
}

} // namespace mr
