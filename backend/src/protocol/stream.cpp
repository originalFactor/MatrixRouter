#include "matrixrouter/protocol/stream.h"

#include <algorithm>
#include <cmath>
#include <iterator>

#include "matrixrouter/core/util.h"
#include "matrixrouter/protocol/protocol.h"

namespace mr {
namespace {

std::string generateItemId(const char* prefix) {
  return std::string(prefix) + newId().substr(0, 12);
}

void mergeUsageInto(Usage& dst, const Usage& src) {
  if (src.hasPrompt) {
    dst.promptTokens = src.promptTokens;
    dst.hasPrompt = true;
  }
  if (src.hasCompletion) {
    dst.completionTokens = src.completionTokens;
    dst.hasCompletion = true;
  }
  if (src.hasCacheRead) {
    dst.cacheReadTokens = src.cacheReadTokens;
    dst.hasCacheRead = true;
  }
  if (src.hasCacheWrite) {
    dst.cacheWriteTokens = src.cacheWriteTokens;
    dst.hasCacheWrite = true;
  }
  if (src.hasReasoning) {
    dst.reasoningTokens = src.reasoningTokens;
    dst.hasReasoning = true;
  }
  if (src.raw.isObject() && !src.raw.empty()) dst.raw = src.raw;
}

std::string joinSummaries(const std::vector<std::string>& summary) {
  std::string out;
  for (size_t i = 0; i < summary.size(); ++i) {
    if (i) out += "\n";
    out += summary[i];
  }
  return out;
}

IRItem cloneItemForCompleted(const IRItem& src, const std::string& itemId) {
  IRItem item = src;
  if (item.id.empty()) item.id = itemId;
  if (item.type == IRItemType::FunctionCall && item.arguments.empty()) {
    item.arguments = "{}";
  }
  return item;
}

// The Responses raw item captured at output_item.added is an initial shell
// (empty arguments/content). When the stream never sent output_item.done,
// rebuild the raw item from the accumulated fields so same-protocol output
// is complete.
void rebuildResponsesRaw(IRItem& item) {
  if (item.rawProtocol != "openai_responses" || !item.raw.isObject()) return;
  if (item.type == IRItemType::FunctionCall) {
    Json::Value raw = item.raw;
    raw["arguments"] = item.arguments.empty() ? "{}" : item.arguments;
    raw["name"] = item.name;
    raw["call_id"] = item.callId.empty() ? raw["call_id"] : Json::Value(item.callId);
    item.raw = raw;
  } else if (item.type == IRItemType::Message) {
    Json::Value raw = item.raw;
    Json::Value content(Json::arrayValue);
    for (const auto& p : item.parts) {
      Json::Value c(Json::objectValue);
      if (p.type == "refusal") {
        c["type"] = "refusal";
        c["refusal"] = p.text;
      } else {
        c["type"] = "output_text";
        c["text"] = p.text;
        c["annotations"] = Json::Value(Json::arrayValue);
      }
      content.append(c);
    }
    raw["content"] = content;
    raw["status"] = "completed";
    item.raw = raw;
  } else if (item.type == IRItemType::Reasoning) {
    if (!item.text.empty() || !item.encryptedContent.empty()) {
      Json::Value raw = item.raw;
      if (!item.encryptedContent.empty()) raw["encrypted_content"] = item.encryptedContent;
      Json::Value summary(Json::arrayValue);
      if (!item.text.empty()) {
        Json::Value s(Json::objectValue);
        s["type"] = "summary_text";
        s["text"] = item.text;
        summary.append(s);
      }
      raw["summary"] = summary;
      item.raw = raw;
    }
  }
}

} // namespace

// ============================== StreamDecoder ==============================

StreamDecoder::StreamDecoder(Protocol upstreamProtocol)
    : protocol_(upstreamProtocol), sse_(2 * 1024 * 1024) {}

void StreamDecoder::mergeUsage(const Usage& src) { mergeUsageInto(usage_, src); }

void StreamDecoder::ensureStarted(std::vector<IREvent>& out) {
  if (startedEmitted_) return;
  startedEmitted_ = true;
  IREvent ev;
  ev.type = IREventType::ResponseStarted;
  ev.responseId = responseId_;
  ev.model = model_;
  ev.usage = usage_;
  out.push_back(std::move(ev));
}

std::vector<IREvent> StreamDecoder::emitError(const std::string& message, const std::string& code,
                                              int status) {
  if (failed_) return {};
  std::vector<IREvent> out;
  // Close any open items first so the event stream keeps its nesting
  // invariant (ItemStarted is always followed by ItemCompleted).
  if (protocol_ == Protocol::OpenAIChat) {
    chatCloseText(out);
    chatCloseReasoning(out);
    chatCloseTools(out);
  } else if (protocol_ == Protocol::OpenAIResponses) {
    responsesCloseAllOpen(out, nullptr);
  } else {
    anthropicCloseAll(out);
  }
  failed_ = true;
  terminated_ = true;
  errorMessage_ = sanitizeForLog(message, 400);
  errorCode_ = code;
  IREvent ev;
  ev.type = IREventType::ResponseFailed;
  ev.responseId = responseId_;
  ev.model = model_;
  ev.error.httpStatus = status;
  ev.error.type = status >= 500 ? "api_error" : "invalid_request_error";
  ev.error.code = code;
  ev.error.message = errorMessage_;
  ev.error.retryable = status >= 500;
  out.push_back(std::move(ev));
  return out;
}

std::vector<IREvent> StreamDecoder::emitFinish() {
  if (finishEmitted_) return {};
  finishEmitted_ = true;
  terminated_ = true;
  if (stopReason_.empty()) stopReason_ = "end_turn";
  IREvent ev;
  ev.type = IREventType::ResponseCompleted;
  ev.responseId = responseId_;
  ev.model = model_;
  ev.stopReason = stopReason_;
  ev.usage = usage_;
  return {std::move(ev)};
}

void StreamDecoder::chatEnsureText(std::vector<IREvent>& out) {
  if (chatTextOpen_) return;
  chatTextOpen_ = true;
  chatText_.clear();
  chatTextItemId_ = generateItemId("msg_");
  chatTextOutputIndex_ = nextItemIndex_++;
  IREvent s;
  s.type = IREventType::ItemStarted;
  s.itemId = chatTextItemId_;
  s.outputIndex = chatTextOutputIndex_;
  s.item.type = IRItemType::Message;
  s.item.role = "assistant";
  s.item.id = chatTextItemId_;
  s.item.rawProtocol = "openai_chat";
  out.push_back(std::move(s));
}

void StreamDecoder::chatCloseText(std::vector<IREvent>& out) {
  if (!chatTextOpen_) return;
  chatTextOpen_ = false;
  IREvent done;
  done.type = IREventType::ItemCompleted;
  done.itemId = chatTextItemId_;
  done.outputIndex = chatTextOutputIndex_;
  done.item.type = IRItemType::Message;
  done.item.role = "assistant";
  done.item.id = chatTextItemId_;
  if (!chatText_.empty()) {
    IRPart p;
    p.type = "text";
    p.text = chatText_;
    done.item.parts.push_back(std::move(p));
  }
  done.item.rawProtocol = "openai_chat";
  out.push_back(std::move(done));
  chatText_.clear();
}

void StreamDecoder::chatEnsureReasoning(std::vector<IREvent>& out) {
  if (chatReasoningOpen_) return;
  chatReasoningOpen_ = true;
  chatReasoning_.clear();
  chatReasoningItemId_ = generateItemId("rs_");
  chatReasoningOutputIndex_ = nextItemIndex_++;
  IREvent s;
  s.type = IREventType::ItemStarted;
  s.itemId = chatReasoningItemId_;
  s.outputIndex = chatReasoningOutputIndex_;
  s.item.type = IRItemType::Reasoning;
  s.item.id = chatReasoningItemId_;
  s.item.rawProtocol = "openai_chat";
  out.push_back(std::move(s));
}

void StreamDecoder::chatCloseReasoning(std::vector<IREvent>& out) {
  if (!chatReasoningOpen_) return;
  chatReasoningOpen_ = false;
  IREvent done;
  done.type = IREventType::ItemCompleted;
  done.itemId = chatReasoningItemId_;
  done.outputIndex = chatReasoningOutputIndex_;
  done.item.type = IRItemType::Reasoning;
  done.item.id = chatReasoningItemId_;
  done.item.text = chatReasoning_;
  done.item.rawProtocol = "openai_chat";
  out.push_back(std::move(done));
  chatReasoning_.clear();
}

void StreamDecoder::chatCloseTools(std::vector<IREvent>& out) {
  for (auto& kv : chatTools_) {
    ChatToolState& st = kv.second;
    if (!st.started) continue;
    IREvent done;
    done.type = IREventType::ItemCompleted;
    done.itemId = st.itemId;
    done.outputIndex = st.outputIndex;
    done.item.type = IRItemType::FunctionCall;
    done.item.id = st.itemId;
    done.item.callId = st.callId;
    done.item.name = st.name;
    done.item.toolType = "function";
    done.item.arguments = st.args.empty() ? "{}" : st.args;
    done.item.rawProtocol = "openai_chat";
    out.push_back(std::move(done));
    st.started = false;
  }
}

std::vector<IREvent> StreamDecoder::processChatJson(const Json::Value& j) {
  std::vector<IREvent> out;
  if (j.isMember("error") && !j["error"].isNull()) {
    std::string msg = "Upstream stream error";
    std::string code = "upstream_error";
    if (j["error"].isObject()) {
      if (j["error"]["message"].isString()) msg = j["error"]["message"].asString();
      if (j["error"]["code"].isString()) code = j["error"]["code"].asString();
    } else if (j["error"].isString()) {
      msg = j["error"].asString();
    }
    return emitError(msg, code);
  }
  ensureStarted(out);
  if (j["usage"].isObject()) {
    Usage us = parseUsageForProtocol(Protocol::OpenAIChat, j["usage"]);
    mergeUsage(us);
    IREvent u;
    u.type = IREventType::UsageUpdated;
    u.usage = usage_;
    out.push_back(std::move(u));
  }

  if (j["choices"].isArray() && !j["choices"].empty()) {
    const auto& choice = j["choices"][0];
    const auto& delta = choice["delta"];
    if (delta.isObject()) {
      if (delta["content"].isString() && !delta["content"].asString().empty()) {
        chatCloseReasoning(out);
        chatEnsureText(out);
        const std::string text = delta["content"].asString();
        chatText_ += text;
        accumulatedText_ += text;
        IREvent e;
        e.type = IREventType::TextDelta;
        e.itemId = chatTextItemId_;
        e.outputIndex = chatTextOutputIndex_;
        e.delta = text;
        out.push_back(std::move(e));
      }
      std::string reasoning;
      if (delta["reasoning_content"].isString()) reasoning = delta["reasoning_content"].asString();
      else if (delta["reasoning"].isString()) reasoning = delta["reasoning"].asString();
      if (!reasoning.empty()) {
        chatCloseText(out);
        chatEnsureReasoning(out);
        chatReasoning_ += reasoning;
        accumulatedText_ += reasoning;
        IREvent e;
        e.type = IREventType::ReasoningDelta;
        e.itemId = chatReasoningItemId_;
        e.outputIndex = chatReasoningOutputIndex_;
        e.delta = reasoning;
        out.push_back(std::move(e));
      }
      if (delta["tool_calls"].isArray()) {
        for (const auto& tc : delta["tool_calls"]) {
          if (!tc.isObject()) continue;
          int index = tc["index"].isIntegral() ? tc["index"].asInt() : 0;
          if (index < 0) index = 0;
          const std::string id = tc["id"].isString() ? tc["id"].asString() : "";
          std::string name;
          std::string args;
          std::string toolType = "function";
          if (tc["function"].isObject()) {
            if (tc["function"]["name"].isString()) name = tc["function"]["name"].asString();
            if (tc["function"]["arguments"].isString()) {
              args = tc["function"]["arguments"].asString();
            }
          }
          if (tc["custom"].isObject()) {
            toolType = "custom";
            if (tc["custom"]["name"].isString()) name = tc["custom"]["name"].asString();
            if (tc["custom"]["input"].isString()) args = tc["custom"]["input"].asString();
          }
          ChatToolState& st = chatTools_[index];
          if (!st.started && (!id.empty() || !name.empty() || !args.empty())) {
            chatCloseText(out);
            chatCloseReasoning(out);
            st.started = true;
            st.itemId = generateItemId("fc_");
            st.callId = id.empty() ? st.itemId : id;
            st.name = name;
            st.outputIndex = nextItemIndex_++;
            IREvent s;
            s.type = IREventType::ItemStarted;
            s.itemId = st.itemId;
            s.outputIndex = st.outputIndex;
            s.item.type = IRItemType::FunctionCall;
            s.item.id = st.itemId;
            s.item.callId = st.callId;
            s.item.name = st.name;
            s.item.toolType = toolType;
            s.item.rawProtocol = "openai_chat";
            out.push_back(std::move(s));
          } else if (st.started) {
            if (!id.empty() && st.callId.empty()) st.callId = id;
            if (!name.empty() && st.name.empty()) st.name = name;
          }
          if (!args.empty() && st.started) {
            st.args += args;
            accumulatedText_ += args;
            IREvent d;
            d.type = IREventType::FunctionCallArgsDelta;
            d.itemId = st.itemId;
            d.outputIndex = st.outputIndex;
            d.delta = args;
            out.push_back(std::move(d));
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

std::string StreamDecoder::responsesEnsureItem(const std::string& requestedId, int outputIndex,
                                               const Json::Value* rawItem) {
  std::string itemId = requestedId;
  IRItem parsed;
  if (rawItem) {
    parsed = parseResponsesItemJson(*rawItem);
    if (itemId.empty()) itemId = parsed.id;
  }
  if (itemId.empty() && outputIndex < 0 && !responsesLastItemId_.empty()) {
    return responsesLastItemId_;
  }
  if (itemId.empty()) itemId = generateItemId("item_");
  responsesLastItemId_ = itemId;
  auto it = responsesItems_.find(itemId);
  if (it != responsesItems_.end()) return itemId;
  // Match an existing entry created by an earlier delta via output_index.
  if (outputIndex >= 0) {
    auto oit = responsesByOutputIndex_.find(outputIndex);
    if (oit != responsesByOutputIndex_.end()) {
      auto existing = responsesItems_.find(oit->second);
      if (existing != responsesItems_.end()) {
        if (existing->second.itemId.empty()) existing->second.itemId = itemId;
        return existing->second.itemId;
      }
    }
  }
  ResponsesItemState st;
  st.itemId = itemId;
  if (rawItem) {
    st.item = std::move(parsed);
    if (st.item.id.empty()) st.item.id = itemId;
  } else {
    st.item.id = itemId;
    st.item.rawProtocol = "openai_responses";
  }
  if (outputIndex < 0) outputIndex = nextResponsesOutputIndex_++;
  else nextResponsesOutputIndex_ = std::max(nextResponsesOutputIndex_, outputIndex + 1);
  st.outputIndex = outputIndex;
  responsesByOutputIndex_[outputIndex] = itemId;
  responsesItems_[itemId] = std::move(st);
  responsesOrder_.push_back(itemId);
  return itemId;
}

void StreamDecoder::responsesCloseAllOpen(std::vector<IREvent>& out,
                                          const Json::Value* outputArray) {
  if (outputArray && outputArray->isArray()) {
    for (const auto& rawItem : *outputArray) {
      if (!rawItem.isObject()) continue;
      IRItem parsed = parseResponsesItemJson(rawItem);
      std::string itemId = parsed.id;
      int outputIndex = -1;
      if (itemId.empty() && rawItem.isMember("call_id") && rawItem["call_id"].isString()) {
        itemId = rawItem["call_id"].asString();
      }
      if (itemId.empty()) {
        // Find first uncompleted item when the provider omitted ids.
        for (const auto& key : responsesOrder_) {
          auto it = responsesItems_.find(key);
          if (it != responsesItems_.end() && !it->second.completed &&
              it->second.item.type == parsed.type) {
            itemId = key;
            break;
          }
        }
      }
      if (itemId.empty()) itemId = generateItemId("item_");
      auto it = responsesItems_.find(itemId);
      if (it == responsesItems_.end()) {
        // Item only appears in the terminal response object.
        ResponsesItemState st;
        st.itemId = itemId;
        st.item = parsed;
        if (st.item.id.empty()) st.item.id = itemId;
        st.outputIndex = nextResponsesOutputIndex_++;
        st.started = false;
        st.completed = false;
        responsesByOutputIndex_[st.outputIndex] = itemId;
        responsesItems_[itemId] = st;
        responsesOrder_.push_back(itemId);
        it = responsesItems_.find(itemId);
      }
      ResponsesItemState& st = it->second;
      if (st.completed) continue;
      if (!st.started) {
        st.started = true;
        IREvent s;
        s.type = IREventType::ItemStarted;
        s.itemId = itemId;
        s.outputIndex = st.outputIndex;
        s.item = st.item;
        s.item.raw = Json::Value(Json::objectValue);
        out.push_back(std::move(s));
      }
      st.item = parsed;
      if (st.item.id.empty()) st.item.id = itemId;
      if (st.item.type == IRItemType::FunctionCall) sawToolCall_ = true;
      IREvent done;
      done.type = IREventType::ItemCompleted;
      done.itemId = itemId;
      done.outputIndex = st.outputIndex;
      done.item = st.item;
      out.push_back(std::move(done));
      st.completed = true;
    }
  }
  for (const auto& key : responsesOrder_) {
    auto it = responsesItems_.find(key);
    if (it == responsesItems_.end()) continue;
    ResponsesItemState& st = it->second;
    if (st.completed) continue;
    if (st.started) {
      IREvent done;
      done.type = IREventType::ItemCompleted;
      done.itemId = key;
      done.outputIndex = st.outputIndex;
      done.item = cloneItemForCompleted(st.item, key);
      rebuildResponsesRaw(done.item);
      out.push_back(std::move(done));
    }
    st.completed = true;
  }
}

std::vector<IREvent> StreamDecoder::processResponsesJson(const std::string& eventName,
                                                         const Json::Value& j) {
  std::vector<IREvent> out;
  if (eventName == "response.created" || eventName == "response.in_progress") {
    if (j["response"].isObject()) {
      const auto& r = j["response"];
      if (r["id"].isString()) responseId_ = r["id"].asString();
      if (r["model"].isString()) model_ = r["model"].asString();
      if (r["usage"].isObject()) mergeUsage(parseUsageForProtocol(Protocol::OpenAIResponses, r["usage"]));
    }
    ensureStarted(out);
    return out;
  }
  if (eventName == "response.failed" || eventName == "error") {
    const Json::Value* err = nullptr;
    if (j["response"].isObject() && j["response"]["error"].isObject()) {
      err = &j["response"]["error"];
    } else if (j["error"].isObject()) {
      err = &j["error"];
    }
    std::string msg = "Upstream stream error";
    std::string code = "upstream_error";
    std::string type = "api_error";
    std::string param;
    if (err) {
      if ((*err)["message"].isString()) msg = (*err)["message"].asString();
      if ((*err)["code"].isString()) code = (*err)["code"].asString();
      if ((*err)["type"].isString()) type = (*err)["type"].asString();
      if ((*err)["param"].isString()) param = (*err)["param"].asString();
    } else if (j["message"].isString()) {
      msg = j["message"].asString();
      if (j["code"].isString()) code = j["code"].asString();
    }
    int status = j["status"].isIntegral() ? j["status"].asInt() : 502;
    ensureStarted(out);
    responsesCloseAllOpen(out, nullptr);
    failed_ = true;
    terminated_ = true;
    errorMessage_ = sanitizeForLog(msg, 400);
    errorCode_ = code;
    IREvent ev;
    ev.type = IREventType::ResponseFailed;
    ev.responseId = responseId_;
    ev.model = model_;
    ev.error.httpStatus = status;
    ev.error.type = type;
    ev.error.code = code;
    ev.error.message = errorMessage_;
    if (!param.empty()) ev.error.param = param;
    ev.error.raw = j;
    out.push_back(std::move(ev));
    return out;
  }
  ensureStarted(out);

  if (eventName == "response.output_item.added") {
    if (!j["item"].isObject()) return out;
    int outputIndex = j["output_index"].isIntegral() ? j["output_index"].asInt() : -1;
    IRItem parsed = parseResponsesItemJson(j["item"]);
    std::string itemId = parsed.id;
    if (itemId.empty() && j["item"].isMember("call_id") && j["item"]["call_id"].isString()) {
      itemId = j["item"]["call_id"].asString();
    }
    itemId = responsesEnsureItem(itemId, outputIndex, &j["item"]);
    ResponsesItemState& st = responsesItems_[itemId];
    if (parsed.type == IRItemType::FunctionCall) sawToolCall_ = true;
    if (!st.started) {
      st.started = true;
      IREvent s;
      s.type = IREventType::ItemStarted;
      s.itemId = itemId;
      s.outputIndex = st.outputIndex;
      s.item = parsed;
      if (s.item.id.empty()) s.item.id = itemId;
      out.push_back(std::move(s));
    }
  } else if (eventName == "response.output_text.delta" || eventName == "response.refusal.delta") {
    std::string itemId = j["item_id"].isString() ? j["item_id"].asString() : std::string();
    int outputIndex = j["output_index"].isIntegral() ? j["output_index"].asInt() : -1;
    itemId = responsesEnsureItem(itemId, outputIndex, nullptr);
    ResponsesItemState& st = responsesItems_[itemId];
    if (!st.started) {
      st.started = true;
      st.item.type = IRItemType::Message;
      st.item.role = "assistant";
      st.item.id = itemId;
      st.item.rawProtocol = "openai_responses";
      IREvent s;
      s.type = IREventType::ItemStarted;
      s.itemId = itemId;
      s.outputIndex = st.outputIndex;
      s.item = st.item;
      out.push_back(std::move(s));
    }
    std::string delta = j["delta"].isString() ? j["delta"].asString() : "";
    if (!delta.empty()) {
      const bool refusal = eventName == "response.refusal.delta";
      if (!refusal) {
        if (st.item.parts.empty() || st.item.parts.back().type != "text") {
          IRPart p;
          p.type = "text";
          st.item.parts.push_back(std::move(p));
        }
        st.item.parts.back().text += delta;
      } else {
        if (st.item.parts.empty() || st.item.parts.back().type != "refusal") {
          IRPart p;
          p.type = "refusal";
          st.item.parts.push_back(std::move(p));
        }
        st.item.parts.back().text += delta;
      }
      accumulatedText_ += delta;
      IREvent e;
      e.type = IREventType::TextDelta;
      e.itemId = itemId;
      e.outputIndex = st.outputIndex;
      e.delta = delta;
      out.push_back(std::move(e));
    }
  } else if (eventName == "response.reasoning_summary_text.delta" ||
             eventName == "response.reasoning_text.delta") {
    std::string itemId = j["item_id"].isString() ? j["item_id"].asString() : std::string();
    int outputIndex = j["output_index"].isIntegral() ? j["output_index"].asInt() : -1;
    itemId = responsesEnsureItem(itemId, outputIndex, nullptr);
    ResponsesItemState& st = responsesItems_[itemId];
    if (!st.started) {
      st.started = true;
      st.item.type = IRItemType::Reasoning;
      st.item.id = itemId;
      st.item.rawProtocol = "openai_responses";
      IREvent s;
      s.type = IREventType::ItemStarted;
      s.itemId = itemId;
      s.outputIndex = st.outputIndex;
      s.item = st.item;
      out.push_back(std::move(s));
    }
    std::string delta = j["delta"].isString() ? j["delta"].asString() : "";
    if (!delta.empty()) {
      st.item.text += delta;
      accumulatedText_ += delta;
      IREvent e;
      e.type = IREventType::ReasoningDelta;
      e.itemId = itemId;
      e.outputIndex = st.outputIndex;
      e.delta = delta;
      out.push_back(std::move(e));
    }
  } else if (eventName == "response.function_call_arguments.delta" ||
             eventName == "response.custom_tool_call_input.delta") {
    std::string itemId = j["item_id"].isString() ? j["item_id"].asString() : std::string();
    int outputIndex = j["output_index"].isIntegral() ? j["output_index"].asInt() : -1;
    itemId = responsesEnsureItem(itemId, outputIndex, nullptr);
    ResponsesItemState& st = responsesItems_[itemId];
    if (!st.started) {
      st.started = true;
      st.item.type = IRItemType::FunctionCall;
      st.item.toolType =
          eventName == "response.custom_tool_call_input.delta" ? "custom" : "function";
      st.item.id = itemId;
      st.item.callId = j["call_id"].isString() ? j["call_id"].asString() : itemId;
      st.item.name = j["name"].isString() ? j["name"].asString() : std::string();
      st.item.rawProtocol = "openai_responses";
      sawToolCall_ = true;
      IREvent s;
      s.type = IREventType::ItemStarted;
      s.itemId = itemId;
      s.outputIndex = st.outputIndex;
      s.item = st.item;
      out.push_back(std::move(s));
    }
    std::string delta;
    if (j["delta"].isString()) delta = j["delta"].asString();
    else if (j["input"].isString()) delta = j["input"].asString();
    if (!delta.empty()) {
      st.item.arguments += delta;
      accumulatedText_ += delta;
      IREvent e;
      e.type = IREventType::FunctionCallArgsDelta;
      e.itemId = itemId;
      e.outputIndex = st.outputIndex;
      e.delta = delta;
      out.push_back(std::move(e));
    }
  } else if (eventName == "response.output_item.done") {
    if (!j["item"].isObject()) return out;
    int outputIndex = j["output_index"].isIntegral() ? j["output_index"].asInt() : -1;
    IRItem parsed = parseResponsesItemJson(j["item"]);
    std::string itemId = parsed.id;
    if (itemId.empty() && j["item"].isMember("call_id") && j["item"]["call_id"].isString()) {
      itemId = j["item"]["call_id"].asString();
    }
    itemId = responsesEnsureItem(itemId, outputIndex, &j["item"]);
    ResponsesItemState& st = responsesItems_[itemId];
    if (!st.started) {
      st.started = true;
      IREvent s;
      s.type = IREventType::ItemStarted;
      s.itemId = itemId;
      s.outputIndex = st.outputIndex;
      s.item = parsed;
      if (s.item.id.empty()) s.item.id = itemId;
      out.push_back(std::move(s));
    }
    if (parsed.type == IRItemType::FunctionCall) sawToolCall_ = true;
    st.item = parsed;
    if (st.item.id.empty()) st.item.id = itemId;
    if (!st.completed) {
      IREvent done;
      done.type = IREventType::ItemCompleted;
      done.itemId = itemId;
      done.outputIndex = st.outputIndex;
      done.item = st.item;
      out.push_back(std::move(done));
      st.completed = true;
    }
  } else if (eventName == "response.completed" || eventName == "response.incomplete") {
    if (j["response"].isObject()) {
      const auto& r = j["response"];
      if (r["id"].isString()) responseId_ = r["id"].asString();
      if (r["model"].isString()) model_ = r["model"].asString();
      if (r["usage"].isObject()) {
        mergeUsage(parseUsageForProtocol(Protocol::OpenAIResponses, r["usage"]));
      }
      if (r["incomplete_details"].isObject() && r["incomplete_details"]["reason"].isString()) {
        const std::string reason = r["incomplete_details"]["reason"].asString();
        if (reason == "max_output_tokens") stopReason_ = "max_tokens";
        else if (reason == "content_filter") stopReason_ = "content_filter";
        else if (reason == "steered") stopReason_ = "end_turn";
        else stopReason_ = "max_tokens";
      }
      if (eventName == "response.incomplete") {
        const Json::Value* outArr = r["output"].isArray() ? &r["output"] : nullptr;
        responsesCloseAllOpen(out, outArr);
      } else {
        const Json::Value* outArr = r["output"].isArray() ? &r["output"] : nullptr;
        // Only close if items were not emitted via output_item.done; closing
        // all uncompleted items keeps the IR nesting invariant intact.
        bool anyOpen = false;
        for (const auto& key : responsesOrder_) {
          auto it = responsesItems_.find(key);
          if (it != responsesItems_.end() && !it->second.completed) {
            anyOpen = true;
            break;
          }
        }
        if (anyOpen) responsesCloseAllOpen(out, outArr);
      }
    }
    IREvent u;
    u.type = IREventType::UsageUpdated;
    u.usage = usage_;
    out.push_back(std::move(u));
    if (stopReason_.empty() || stopReason_ == "end_turn") {
      if (sawToolCall_) stopReason_ = "tool_use";
      else if (stopReason_.empty()) stopReason_ = "end_turn";
    }
    auto fin = emitFinish();
    out.insert(out.end(), fin.begin(), fin.end());
  }
  return out;
}

void StreamDecoder::anthropicCloseBlock(int index, std::vector<IREvent>& out) {
  auto it = anthropicBlocks_.find(index);
  if (it == anthropicBlocks_.end()) return;
  AnthropicBlockState& st = it->second;
  if (!st.started) {
    st.started = true;
    IREvent s;
    s.type = IREventType::ItemStarted;
    s.itemId = st.itemId;
    s.outputIndex = st.outputIndex;
    s.item = st.item;
    out.push_back(std::move(s));
  }
  if (!st.completed) {
    IRItem item = st.item;
    if (item.id.empty()) item.id = st.itemId;
    if (item.type == IRItemType::FunctionCall && item.arguments.empty()) item.arguments = "{}";
    // Rebuild the Anthropic raw block from the accumulated fields. The raw
    // captured at content_block_start is only the initial shell (empty
    // thinking/text, input:{}); same-protocol non-streaming clients read raw
    // directly, so it must hold the final block content.
    if (item.rawProtocol == "anthropic_messages" && item.raw.isObject()) {
      if (st.kind == "text") {
        Json::Value block = item.raw;
        block["text"] = item.parts.empty() ? std::string() : item.parts.front().text;
        item.raw = block;
      } else if (st.kind == "thinking") {
        Json::Value block = item.raw;
        block["thinking"] = item.text;
        block["signature"] = item.signature;
        item.raw = block;
      } else if (st.kind == "tool_use") {
        Json::Value block = item.raw;
        Json::Value input(Json::objectValue);
        Json::Value parsed;
        if (!item.arguments.empty() && tryParseJson(item.arguments, parsed) &&
            parsed.isObject()) {
          input = parsed;
        }
        block["input"] = input;
        block["id"] = item.callId;
        block["name"] = item.name;
        item.raw = block;
      }
    }
    IREvent done;
    done.type = IREventType::ItemCompleted;
    done.itemId = st.itemId;
    done.outputIndex = st.outputIndex;
    done.item = item;
    out.push_back(std::move(done));
    st.completed = true;
  }
  anthropicBlocks_.erase(it);
}

void StreamDecoder::anthropicCloseAll(std::vector<IREvent>& out) {
  std::vector<int> indices;
  for (const auto& kv : anthropicBlocks_) indices.push_back(kv.first);
  for (int idx : indices) anthropicCloseBlock(idx, out);
}

std::vector<IREvent> StreamDecoder::processAnthropicJson(const std::string& eventName,
                                                         const Json::Value& j) {
  std::vector<IREvent> out;
  if (eventName == "message_start") {
    if (j["message"].isObject()) {
      const auto& m = j["message"];
      if (m["id"].isString()) responseId_ = m["id"].asString();
      if (m["model"].isString()) model_ = m["model"].asString();
      if (m["usage"].isObject()) {
        mergeUsage(parseUsageForProtocol(Protocol::AnthropicMessages, m["usage"]));
      }
    }
    ensureStarted(out);
    return out;
  }
  if (eventName == "error") {
    std::string msg = "Upstream stream error";
    std::string type = "api_error";
    std::string code = "upstream_error";
    if (j["error"].isObject()) {
      if (j["error"]["message"].isString()) msg = j["error"]["message"].asString();
      if (j["error"]["type"].isString()) {
        type = j["error"]["type"].asString();
        code = type;
      }
    }
    ensureStarted(out);
    anthropicCloseAll(out);
    failed_ = true;
    terminated_ = true;
    errorMessage_ = sanitizeForLog(msg, 400);
    errorCode_ = code;
    IREvent ev;
    ev.type = IREventType::ResponseFailed;
    ev.responseId = responseId_;
    ev.model = model_;
    ev.error.httpStatus = 502;
    ev.error.type = type;
    ev.error.code = code;
    ev.error.message = errorMessage_;
    ev.error.raw = j;
    out.push_back(std::move(ev));
    return out;
  }
  if (eventName == "ping") {
    IREvent ping;
    ping.type = IREventType::Ping;
    out.push_back(std::move(ping));
    return out;
  }
  ensureStarted(out);

  if (eventName == "content_block_start") {
    int idx = j["index"].isIntegral() ? j["index"].asInt() : 0;
    const auto& cb = j["content_block"];
    AnthropicBlockState st;
    st.itemId = generateItemId("item_");
    st.item.raw = cb;
    st.item.rawProtocol = "anthropic_messages";
    if (cb.isObject() && cb["type"].isString()) {
      const std::string type = cb["type"].asString();
      st.kind = type;
      if (type == "text") {
        st.itemId = generateItemId("msg_");
        st.item.type = IRItemType::Message;
        st.item.role = "assistant";
        st.item.id = st.itemId;
        IRPart p;
        p.type = "text";
        p.text = cb["text"].isString() ? cb["text"].asString() : "";
        st.item.parts.push_back(std::move(p));
        if (!p.text.empty()) accumulatedText_ += p.text;
      } else if (type == "thinking") {
        st.itemId = generateItemId("rs_");
        st.item.type = IRItemType::Reasoning;
        st.item.id = st.itemId;
        st.item.text = cb["thinking"].isString() ? cb["thinking"].asString() : "";
        st.item.signature = cb["signature"].isString() ? cb["signature"].asString() : "";
      } else if (type == "redacted_thinking") {
        st.itemId = generateItemId("rs_");
        st.item.type = IRItemType::Reasoning;
        st.item.id = st.itemId;
        st.item.redactedData = cb["data"].isString() ? cb["data"].asString() : "";
      } else if (type == "tool_use") {
        st.itemId = generateItemId("fc_");
        st.item.type = IRItemType::FunctionCall;
        st.item.id = st.itemId;
        st.item.toolType = "function";
        st.item.callId = cb["id"].isString() ? cb["id"].asString() : st.itemId;
        st.item.name = cb["name"].isString() ? cb["name"].asString() : "";
        st.item.arguments.clear();
        sawToolCall_ = true;
      } else if (type == "server_tool_use") {
        st.itemId = generateItemId("fc_");
        st.item.type = IRItemType::BuiltinToolCall;
        st.item.id = cb["id"].isString() ? cb["id"].asString() : st.itemId;
        st.item.callId = st.item.id;
        st.item.name = cb["name"].isString() ? cb["name"].asString() : "";
        st.item.toolType = st.item.name;
        st.item.arguments = cb["input"].isObject() ? dumpJson(cb["input"]) : "{}";
        sawToolCall_ = true;
      } else if (type.find("_tool_result") != std::string::npos ||
                 type == "mcp_tool_result" || type == "compaction") {
        st.itemId = generateItemId("item_");
        st.item.type = IRItemType::BuiltinToolOutput;
        st.item.toolType = type;
        st.item.callId = cb["tool_use_id"].isString() ? cb["tool_use_id"].asString() : "";
      } else {
        st.itemId = generateItemId("fc_");
        st.item.type = IRItemType::BuiltinToolCall;
        st.item.toolType = type;
        st.item.id = cb["id"].isString() ? cb["id"].asString() : st.itemId;
        st.item.callId = st.item.id;
        st.item.name = cb["name"].isString() ? cb["name"].asString() : type;
      }
    } else {
      st.kind = "unknown";
      st.itemId = generateItemId("item_");
      st.item.type = IRItemType::Unknown;
    }
    st.outputIndex = nextAnthropicOutputIndex_++;
    st.started = false;
    st.completed = false;
    anthropicBlocks_[idx] = std::move(st);
    // Emit ItemStarted immediately for blocks that receive deltas.
    {
      AnthropicBlockState& active = anthropicBlocks_[idx];
      active.started = true;
      IREvent s;
      s.type = IREventType::ItemStarted;
      s.itemId = active.itemId;
      s.outputIndex = active.outputIndex;
      s.item = active.item;
      out.push_back(std::move(s));
    }
  } else if (eventName == "content_block_delta") {
    int idx = j["index"].isIntegral() ? j["index"].asInt() : 0;
    auto it = anthropicBlocks_.find(idx);
    if (it == anthropicBlocks_.end()) {
      AnthropicBlockState st;
      st.itemId = generateItemId("msg_");
      st.kind = "text";
      st.item.type = IRItemType::Message;
      st.item.role = "assistant";
      st.item.id = st.itemId;
      IRPart p;
      p.type = "text";
      st.item.parts.push_back(std::move(p));
      st.outputIndex = nextAnthropicOutputIndex_++;
      st.started = true;
      anthropicBlocks_[idx] = std::move(st);
      IREvent s;
      s.type = IREventType::ItemStarted;
      s.itemId = anthropicBlocks_[idx].itemId;
      s.outputIndex = anthropicBlocks_[idx].outputIndex;
      s.item = anthropicBlocks_[idx].item;
      out.push_back(std::move(s));
      it = anthropicBlocks_.find(idx);
    }
    AnthropicBlockState& st = it->second;
    const auto& d = j["delta"];
    if (d.isObject() && d["type"].isString()) {
      const std::string dt = d["type"].asString();
      if (dt == "text_delta" && d["text"].isString()) {
        const std::string text = d["text"].asString();
        if (!text.empty()) {
          if (st.item.parts.empty()) {
            IRPart p;
            p.type = "text";
            st.item.parts.push_back(std::move(p));
          }
          st.item.parts.back().text += text;
          accumulatedText_ += text;
          IREvent e;
          e.type = IREventType::TextDelta;
          e.itemId = st.itemId;
          e.outputIndex = st.outputIndex;
          e.delta = text;
          out.push_back(std::move(e));
        }
      } else if (dt == "thinking_delta" && d["thinking"].isString()) {
        const std::string text = d["thinking"].asString();
        if (!text.empty()) {
          st.item.text += text;
          accumulatedText_ += text;
          IREvent e;
          e.type = IREventType::ReasoningDelta;
          e.itemId = st.itemId;
          e.outputIndex = st.outputIndex;
          e.delta = text;
          out.push_back(std::move(e));
        }
      } else if (dt == "signature_delta" && d["signature"].isString()) {
        st.item.signature += d["signature"].asString();
      } else if (dt == "input_json_delta" && d["partial_json"].isString()) {
        const std::string partial = d["partial_json"].asString();
        if (!partial.empty()) {
          st.item.arguments += partial;
          accumulatedText_ += partial;
          IREvent e;
          e.type = IREventType::FunctionCallArgsDelta;
          e.itemId = st.itemId;
          e.outputIndex = st.outputIndex;
          e.delta = partial;
          out.push_back(std::move(e));
        }
      }
    }
  } else if (eventName == "content_block_stop") {
    int idx = j["index"].isIntegral() ? j["index"].asInt() : 0;
    anthropicCloseBlock(idx, out);
  } else if (eventName == "message_delta") {
    if (j["delta"].isObject() && j["delta"]["stop_reason"].isString()) {
      stopReason_ = finishReasonFromAnthropic(j["delta"]["stop_reason"].asString());
    }
    if (j["usage"].isObject()) {
      Usage us = parseUsageForProtocol(Protocol::AnthropicMessages, j["usage"]);
      if (!us.hasPrompt) us.promptTokens = 0;
      mergeUsage(us);
      IREvent u;
      u.type = IREventType::UsageUpdated;
      u.usage = usage_;
      out.push_back(std::move(u));
    }
  } else if (eventName == "message_stop") {
    anthropicCloseAll(out);
    if (stopReason_.empty() || stopReason_ == "end_turn") {
      if (sawToolCall_) stopReason_ = "tool_use";
      else if (stopReason_.empty()) stopReason_ = "end_turn";
    }
    auto fin = emitFinish();
    out.insert(out.end(), fin.begin(), fin.end());
  }
  return out;
}

std::vector<IREvent> StreamDecoder::processEvent(const SseEvent& ev) {
  std::vector<IREvent> out;
  if (failed_ || finishEmitted_) return out;
  if (protocol_ == Protocol::OpenAIChat) {
    std::string data = trim(ev.data);
    if (data.empty()) return out;
    if (data == "[DONE]") {
      sawDone_ = true;
      chatCloseText(out);
      chatCloseReasoning(out);
      chatCloseTools(out);
      if (!chatFinishReason_.empty()) stopReason_ = finishReasonFromChat(chatFinishReason_);
      if (stopReason_.empty() || stopReason_ == "end_turn") {
        if (!chatTools_.empty()) stopReason_ = "tool_use";
        else if (stopReason_.empty()) stopReason_ = "end_turn";
      }
      IREvent u;
      u.type = IREventType::UsageUpdated;
      u.usage = usage_;
      out.push_back(std::move(u));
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

std::vector<IREvent> StreamDecoder::feed(const char* data, size_t len) {
  std::vector<IREvent> out;
  if (failed_ || finishEmitted_) return out;
  std::vector<SseEvent> events;
  try {
    events = sse_.feed(data, len);
  } catch (const std::exception& e) {
    return emitError(e.what(), "upstream_invalid_stream");
  }
  for (const auto& ev : events) {
    auto sub = processEvent(ev);
    out.insert(out.end(), std::make_move_iterator(sub.begin()),
               std::make_move_iterator(sub.end()));
  }
  return out;
}

std::vector<IREvent> StreamDecoder::feedFrame(const std::string& frame) {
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

std::vector<IREvent> StreamDecoder::finish() {
  std::vector<IREvent> out;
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

StreamEncoder::StreamEncoder(Protocol clientProtocol, std::string model, std::string responseId,
                             std::string streamId, bool includeUsage)
    : protocol_(clientProtocol),
      model_(std::move(model)),
      responseId_(std::move(responseId)),
      streamId_(std::move(streamId)),
      includeUsage_(includeUsage) {}

StreamEncoder::Output StreamEncoder::make(const std::string& eventName,
                                          const Json::Value& payload) const {
  std::string data = dumpJson(payload);
  Output o;
  if (protocol_ == Protocol::OpenAIChat) {
    o.sse = encodeSseData(data);
  } else {
    o.sse = encodeSse(eventName, data);
  }
  o.wsFrame = data;
  return o;
}

StreamEncoder::Output StreamEncoder::makeData(const std::string& data) const {
  Output o;
  o.sse = encodeSseData(data);
  o.wsFrame = data;
  return o;
}

Json::Value StreamEncoder::responsesEvent(const std::string& type, Json::Value payload) {
  payload["type"] = type;
  payload["sequence_number"] = static_cast<Json::Int64>(nextSequence_++);
  if (!streamId_.empty()) payload["stream_id"] = streamId_;
  return payload;
}

Json::Value StreamEncoder::responsesInProgressObject() const {
  Json::Value r(Json::objectValue);
  r["id"] = "resp_" + responseId_;
  r["object"] = "response";
  r["created_at"] = static_cast<Json::Int64>(nowMs() / 1000);
  r["status"] = "in_progress";
  r["error"] = Json::Value(Json::nullValue);
  r["incomplete_details"] = Json::Value(Json::nullValue);
  r["model"] = model_;
  r["output"] = Json::Value(Json::arrayValue);
  r["usage"] = Json::Value(Json::nullValue);
  return r;
}

std::vector<StreamEncoder::Output> StreamEncoder::encode(const IREvent& ev) {
  switch (protocol_) {
    case Protocol::OpenAIChat:
      return encodeChat(ev);
    case Protocol::OpenAIResponses:
      return encodeResponses(ev);
    case Protocol::AnthropicMessages:
      return encodeAnthropic(ev);
  }
  return {};
}

// ---------- Chat SSE ----------

std::vector<StreamEncoder::Output> StreamEncoder::encodeChat(const IREvent& ev) {
  std::vector<Output> out;
  auto base = [&]() {
    Json::Value j(Json::objectValue);
    j["id"] = "chatcmpl-" + responseId_;
    j["object"] = "chat.completion.chunk";
    j["created"] = static_cast<Json::Int64>(nowMs() / 1000);
    j["model"] = model_;
    return j;
  };
  auto chunk = [&](Json::Value delta, const Json::Value& finishReason) {
    Json::Value j = base();
    Json::Value choices(Json::arrayValue);
    Json::Value c(Json::objectValue);
    c["index"] = 0;
    c["delta"] = std::move(delta);
    c["finish_reason"] = finishReason;
    choices.append(c);
    j["choices"] = choices;
    out.push_back(make("", j));
  };
  if (ev.type != IREventType::ResponseStarted && !started_) {
    IREvent st;
    st.type = IREventType::ResponseStarted;
    auto pre = encodeChat(st);
    out.insert(out.end(), pre.begin(), pre.end());
  }
  switch (ev.type) {
    case IREventType::ResponseStarted: {
      if (started_) return out;
      started_ = true;
      Json::Value delta(Json::objectValue);
      delta["role"] = "assistant";
      chunk(delta, Json::Value(Json::nullValue));
      return out;
    }
    case IREventType::TextDelta: {
      Json::Value delta(Json::objectValue);
      delta["content"] = ev.delta;
      chunk(delta, Json::Value(Json::nullValue));
      return out;
    }
    case IREventType::ReasoningDelta: {
      Json::Value delta(Json::objectValue);
      delta["reasoning_content"] = ev.delta;
      chunk(delta, Json::Value(Json::nullValue));
      return out;
    }
    case IREventType::ItemStarted: {
      if (ev.item.type != IRItemType::FunctionCall) return out;
      std::string itemId = ev.itemId.empty() ? ev.item.id : ev.itemId;
      if (itemId.empty()) itemId = generateItemId("fc_");
      ChatToolState& st = chatTools_[itemId];
      if (st.started) return out;
      st.started = true;
      st.toolIndex = nextChatToolIndex_++;
      st.id = ev.item.callId.empty() ? (ev.item.id.empty() ? "call_" + newId().substr(0, 20)
                                                           : ev.item.id)
                                     : ev.item.callId;
      st.name = ev.item.name;
      sawToolCall_ = true;
      Json::Value delta(Json::objectValue);
      Json::Value tcs(Json::arrayValue);
      Json::Value tc(Json::objectValue);
      tc["index"] = st.toolIndex;
      tc["id"] = st.id;
      tc["type"] = ev.item.toolType == "custom" ? "custom" : "function";
      Json::Value fn(Json::objectValue);
      fn["name"] = st.name;
      fn["arguments"] = "";
      tc["function"] = fn;
      tcs.append(tc);
      delta["tool_calls"] = tcs;
      chunk(delta, Json::Value(Json::nullValue));
      return out;
    }
    case IREventType::FunctionCallArgsDelta: {
      std::string itemId = ev.itemId;
      if (itemId.empty()) {
        itemId = "fc_" + std::to_string(ev.outputIndex);
      }
      ChatToolState& st = chatTools_[itemId];
      if (!st.started) {
        st.started = true;
        st.toolIndex = nextChatToolIndex_++;
        st.id = "call_" + newId().substr(0, 20);
        st.name = "";
        sawToolCall_ = true;
        Json::Value delta(Json::objectValue);
        Json::Value tcs(Json::arrayValue);
        Json::Value tc(Json::objectValue);
        tc["index"] = st.toolIndex;
        tc["id"] = st.id;
        tc["type"] = "function";
        Json::Value fn(Json::objectValue);
        fn["name"] = st.name;
        fn["arguments"] = "";
        tc["function"] = fn;
        tcs.append(tc);
        delta["tool_calls"] = tcs;
        chunk(delta, Json::Value(Json::nullValue));
      }
      Json::Value delta(Json::objectValue);
      Json::Value tcs(Json::arrayValue);
      Json::Value tc(Json::objectValue);
      tc["index"] = st.toolIndex;
      Json::Value fn(Json::objectValue);
      fn["arguments"] = ev.delta;
      tc["function"] = fn;
      tcs.append(tc);
      delta["tool_calls"] = tcs;
      chunk(delta, Json::Value(Json::nullValue));
      return out;
    }
    case IREventType::ItemCompleted:
    case IREventType::UsageUpdated:
    case IREventType::Ping:
      return out;
    case IREventType::ResponseCompleted: {
      if (finished_) return out;
      finished_ = true;
      bool hasTools = sawToolCall_ || ev.stopReason == "tool_use";
      chunk(Json::Value(Json::objectValue), finishReasonToChat(ev.stopReason, hasTools));
      if (includeUsage_) {
        Json::Value j = base();
        j["choices"] = Json::Value(Json::arrayValue);
        j["usage"] = usageForProtocol(Protocol::OpenAIChat, ev.usage);
        out.push_back(make("", j));
      }
      if (!doneSent_) {
        doneSent_ = true;
        out.push_back(makeData("[DONE]"));
      }
      return out;
    }
    case IREventType::ResponseFailed: {
      Json::Value root(Json::objectValue);
      Json::Value err(Json::objectValue);
      err["message"] = ev.error.message;
      err["type"] = ev.error.type.empty()
                        ? (ev.error.httpStatus >= 500 ? "server_error" : "invalid_request_error")
                        : ev.error.type;
      err["param"] = ev.error.param ? Json::Value(*ev.error.param) : Json::Value(Json::nullValue);
      err["code"] = ev.error.code.empty() ? "upstream_error" : ev.error.code;
      root["error"] = err;
      out.push_back(make("", root));
      if (!doneSent_) {
        doneSent_ = true;
        out.push_back(makeData("[DONE]"));
      }
      finished_ = true;
      return out;
    }
  }
  return out;
}

// ---------- Responses SSE / WebSocket ----------

Json::Value StreamEncoder::responsesStreamItemJson(const IRItem& item, bool done,
                                                    bool& include) const {
  include = true;
  if (item.rawProtocol == "openai_responses" && item.raw.isObject() &&
      item.raw["type"].isString()) {
    return item.raw;
  }
  if (done) {
    return encodeIRItemForResponses(item, include);
  }
  Json::Value out(Json::objectValue);
  std::string id = item.id;
  if (item.type == IRItemType::Message) {
    if (id.empty()) id = generateItemId("msg_");
    out["type"] = "message";
    out["id"] = id;
    out["status"] = "in_progress";
    out["role"] = "assistant";
    out["content"] = Json::Value(Json::arrayValue);
    return out;
  }
  if (item.type == IRItemType::Reasoning) {
    if (id.empty()) id = generateItemId("rs_");
    out["type"] = "reasoning";
    out["id"] = id;
    out["summary"] = Json::Value(Json::arrayValue);
    return out;
  }
  if (item.type == IRItemType::FunctionCall) {
    if (id.empty()) id = generateItemId("fc_");
    if (item.toolType == "custom") {
      out["type"] = "custom_tool_call";
      out["id"] = id;
      out["call_id"] = item.callId.empty() ? id : item.callId;
      out["name"] = item.name;
      out["input"] = "";
      out["status"] = "in_progress";
    } else {
      out["type"] = "function_call";
      out["id"] = id;
      out["call_id"] = item.callId.empty() ? id : item.callId;
      out["name"] = item.name;
      out["arguments"] = "";
      out["status"] = "in_progress";
    }
    return out;
  }
  if (item.raw.isObject() && !item.raw.empty()) return item.raw;
  include = false;
  return out;
}

void StreamEncoder::encodeResponsesItemStarted(const ResponsesItemState& st,
                                               std::vector<Output>& out) {
  bool include = false;
  Json::Value itemJson = responsesStreamItemJson(st.item, false, include);
  if (!include) return;
  Json::Value added = responsesEvent("response.output_item.added", Json::objectValue);
  added["output_index"] = st.outputIndex;
  added["item"] = itemJson;
  out.push_back(make("response.output_item.added", added));
  if (st.item.type == IRItemType::Message) {
    Json::Value part(Json::objectValue);
    part["type"] = "output_text";
    part["text"] = "";
    part["annotations"] = Json::Value(Json::arrayValue);
    Json::Value cp = responsesEvent("response.content_part.added", Json::objectValue);
    cp["item_id"] = st.itemId;
    cp["output_index"] = st.outputIndex;
    cp["content_index"] = 0;
    cp["part"] = part;
    out.push_back(make("response.content_part.added", cp));
  } else if (st.item.type == IRItemType::Reasoning) {
    Json::Value part(Json::objectValue);
    part["type"] = "summary_text";
    part["text"] = "";
    Json::Value spa = responsesEvent("response.reasoning_summary_part.added", Json::objectValue);
    spa["item_id"] = st.itemId;
    spa["output_index"] = st.outputIndex;
    spa["summary_index"] = 0;
    spa["part"] = part;
    out.push_back(make("response.reasoning_summary_part.added", spa));
  }
}

void StreamEncoder::encodeResponsesItemDone(ResponsesItemState& st, std::vector<Output>& out) {
  IRItem item = st.item;
  if (item.id.empty()) item.id = st.itemId;
  if (item.type == IRItemType::Message && item.parts.empty() && !st.text.empty()) {
    IRPart p;
    p.type = "text";
    p.text = st.text;
    item.parts.push_back(std::move(p));
  }
  if (item.type == IRItemType::Message) {
    int contentIndex = 0;
    for (const auto& part : item.parts) {
      if (part.type == "text") {
        Json::Value done = responsesEvent("response.output_text.done", Json::objectValue);
        done["item_id"] = st.itemId;
        done["output_index"] = st.outputIndex;
        done["content_index"] = contentIndex;
        done["text"] = part.text;
        done["logprobs"] = Json::Value(Json::arrayValue);
        out.push_back(make("response.output_text.done", done));
        Json::Value pj(Json::objectValue);
        pj["type"] = "output_text";
        pj["text"] = part.text;
        pj["annotations"] = Json::Value(Json::arrayValue);
        Json::Value cpd = responsesEvent("response.content_part.done", Json::objectValue);
        cpd["item_id"] = st.itemId;
        cpd["output_index"] = st.outputIndex;
        cpd["content_index"] = contentIndex;
        cpd["part"] = pj;
        out.push_back(make("response.content_part.done", cpd));
        contentIndex++;
      } else if (part.type == "refusal") {
        Json::Value done = responsesEvent("response.refusal.done", Json::objectValue);
        done["item_id"] = st.itemId;
        done["output_index"] = st.outputIndex;
        done["content_index"] = contentIndex;
        done["refusal"] = part.text;
        out.push_back(make("response.refusal.done", done));
        contentIndex++;
      }
    }
  } else if (item.type == IRItemType::Reasoning) {
    std::string text = item.text;
    if (text.empty()) text = joinSummaries(item.summary);
    if (text.empty()) text = st.reasoningText;
    Json::Value done = responsesEvent("response.reasoning_summary_text.done", Json::objectValue);
    done["item_id"] = st.itemId;
    done["output_index"] = st.outputIndex;
    done["summary_index"] = 0;
    done["text"] = text;
    out.push_back(make("response.reasoning_summary_text.done", done));
    Json::Value part(Json::objectValue);
    part["type"] = "summary_text";
    part["text"] = text;
    Json::Value pd = responsesEvent("response.reasoning_summary_part.done", Json::objectValue);
    pd["item_id"] = st.itemId;
    pd["output_index"] = st.outputIndex;
    pd["summary_index"] = 0;
    pd["part"] = part;
    out.push_back(make("response.reasoning_summary_part.done", pd));
  } else if (item.type == IRItemType::FunctionCall) {
    const bool custom = item.toolType == "custom";
    Json::Value done = responsesEvent(
        custom ? "response.custom_tool_call_input.done"
               : "response.function_call_arguments.done",
        Json::objectValue);
    done["item_id"] = st.itemId;
    done["output_index"] = st.outputIndex;
    if (custom) done["input"] = item.arguments;
    else done["arguments"] = item.arguments;
    out.push_back(make(custom ? "response.custom_tool_call_input.done"
                             : "response.function_call_arguments.done",
                       done));
  }
  bool include = false;
  Json::Value itemJson = responsesStreamItemJson(item, true, include);
  if (include) {
    Json::Value oid = responsesEvent("response.output_item.done", Json::objectValue);
    oid["output_index"] = st.outputIndex;
    oid["item"] = itemJson;
    out.push_back(make("response.output_item.done", oid));
  }
}

std::vector<StreamEncoder::Output> StreamEncoder::encodeResponses(const IREvent& ev) {
  std::vector<Output> out;
  if (ev.type != IREventType::ResponseStarted && !started_) {
    IREvent st;
    st.type = IREventType::ResponseStarted;
    auto pre = encodeResponses(st);
    out.insert(out.end(), pre.begin(), pre.end());
  }
  auto ensureState = [&](const std::string& requestedId, const IRItem& source, int outputIndex,
                         std::string& outId) -> ResponsesItemState& {
    std::string itemId = requestedId;
    if (itemId.empty()) itemId = source.id;
    if (itemId.empty()) {
      if (source.type == IRItemType::Message) itemId = generateItemId("msg_");
      else if (source.type == IRItemType::Reasoning) itemId = generateItemId("rs_");
      else if (source.type == IRItemType::FunctionCall) itemId = generateItemId("fc_");
      else itemId = generateItemId("item_");
    }
    outId = itemId;
    auto it = responsesItems_.find(itemId);
    if (it != responsesItems_.end()) return it->second;
    ResponsesItemState st;
    st.itemId = itemId;
    st.item = source;
    if (st.item.id.empty()) st.item.id = itemId;
    if (outputIndex >= 0) {
      st.outputIndex = outputIndex;
      nextResponsesOutputIndex_ = std::max(nextResponsesOutputIndex_, outputIndex + 1);
    } else {
      st.outputIndex = nextResponsesOutputIndex_++;
    }
    responsesItems_[itemId] = st;
    responsesOrder_.push_back(itemId);
    return responsesItems_[itemId];
  };

  switch (ev.type) {
    case IREventType::ResponseStarted: {
      if (started_) return out;
      started_ = true;
      Json::Value resp = responsesInProgressObject();
      Json::Value p1 = responsesEvent("response.created", Json::objectValue);
      p1["response"] = resp;
      out.push_back(make("response.created", p1));
      Json::Value p2 = responsesEvent("response.in_progress", Json::objectValue);
      p2["response"] = resp;
      out.push_back(make("response.in_progress", p2));
      return out;
    }
    case IREventType::ItemStarted: {
      std::string itemId;
      ResponsesItemState& st = ensureState(ev.itemId, ev.item, ev.outputIndex, itemId);
      if (st.added) return out;
      st.added = true;
      st.started = true;
      if (ev.outputIndex >= 0) st.outputIndex = ev.outputIndex;
      if (st.item.type == IRItemType::FunctionCall) sawToolCall_ = true;
      encodeResponsesItemStarted(st, out);
      return out;
    }
    case IREventType::TextDelta: {
      std::string itemId;
      IRItem seed;
      seed.type = IRItemType::Message;
      seed.role = "assistant";
      seed.rawProtocol = "openai_responses";
      ResponsesItemState& st = ensureState(ev.itemId, seed, -1, itemId);
      if (!st.added) {
        st.added = true;
        st.started = true;
        encodeResponsesItemStarted(st, out);
      }
      st.text += ev.delta;
      if (st.item.parts.empty() || st.item.parts.back().type != "text") {
        IRPart p;
        p.type = "text";
        st.item.parts.push_back(std::move(p));
      }
      st.item.parts.back().text += ev.delta;
      Json::Value delta = responsesEvent("response.output_text.delta", Json::objectValue);
      delta["item_id"] = itemId;
      delta["output_index"] = st.outputIndex;
      delta["content_index"] = 0;
      delta["delta"] = ev.delta;
      delta["logprobs"] = Json::Value(Json::arrayValue);
      out.push_back(make("response.output_text.delta", delta));
      return out;
    }
    case IREventType::ReasoningDelta: {
      std::string itemId;
      IRItem seed;
      seed.type = IRItemType::Reasoning;
      seed.rawProtocol = "openai_responses";
      ResponsesItemState& st = ensureState(ev.itemId, seed, -1, itemId);
      if (!st.added) {
        st.added = true;
        st.started = true;
        encodeResponsesItemStarted(st, out);
      }
      st.reasoningText += ev.delta;
      st.item.text += ev.delta;
      Json::Value delta = responsesEvent("response.reasoning_summary_text.delta", Json::objectValue);
      delta["item_id"] = itemId;
      delta["output_index"] = st.outputIndex;
      delta["summary_index"] = 0;
      delta["delta"] = ev.delta;
      out.push_back(make("response.reasoning_summary_text.delta", delta));
      return out;
    }
    case IREventType::FunctionCallArgsDelta: {
      std::string itemId;
      IRItem seed;
      seed.type = IRItemType::FunctionCall;
      seed.toolType = "function";
      seed.rawProtocol = "openai_responses";
      ResponsesItemState& st = ensureState(ev.itemId, seed, -1, itemId);
      if (!st.added) {
        st.added = true;
        st.started = true;
        sawToolCall_ = true;
        encodeResponsesItemStarted(st, out);
      }
      st.arguments += ev.delta;
      st.item.arguments += ev.delta;
      const bool custom = st.item.toolType == "custom";
      Json::Value delta = responsesEvent(
          custom ? "response.custom_tool_call_input.delta"
                 : "response.function_call_arguments.delta",
          Json::objectValue);
      delta["item_id"] = itemId;
      delta["output_index"] = st.outputIndex;
      delta["delta"] = ev.delta;
      out.push_back(make(custom ? "response.custom_tool_call_input.delta"
                                : "response.function_call_arguments.delta",
                         delta));
      return out;
    }
    case IREventType::ItemCompleted: {
      std::string itemId;
      ResponsesItemState& st = ensureState(ev.itemId, ev.item, ev.outputIndex, itemId);
      if (ev.outputIndex >= 0) st.outputIndex = ev.outputIndex;
      if (!st.added) {
        st.added = true;
        st.started = true;
        if (ev.item.type == IRItemType::FunctionCall) sawToolCall_ = true;
        encodeResponsesItemStarted(st, out);
      }
      st.item = ev.item;
      if (st.item.id.empty()) st.item.id = itemId;
      if (st.item.type == IRItemType::FunctionCall) sawToolCall_ = true;
      if (!st.done) {
        encodeResponsesItemDone(st, out);
        st.done = true;
      }
      return out;
    }
    case IREventType::UsageUpdated:
      return out;
    case IREventType::Ping:
      return out;
    case IREventType::ResponseCompleted: {
      for (const auto& key : responsesOrder_) {
        auto it = responsesItems_.find(key);
        if (it == responsesItems_.end()) continue;
        ResponsesItemState& st = it->second;
        if (st.done) continue;
        if (!st.added) {
          st.added = true;
          st.started = true;
          encodeResponsesItemStarted(st, out);
        }
        encodeResponsesItemDone(st, out);
        st.done = true;
      }
      IRResponse resp;
      resp.id = "resp_" + responseId_;
      resp.model = model_;
      resp.finishReason = ev.stopReason;
      resp.usage = ev.usage;
      for (const auto& key : responsesOrder_) {
        auto it = responsesItems_.find(key);
        if (it != responsesItems_.end()) resp.output.push_back(it->second.item);
      }
      Json::Value responseJson = encodeResponse(Protocol::OpenAIResponses, resp, model_, responseId_);
      bool incomplete = false;
      std::string status = finishReasonToResponsesStatus(ev.stopReason, incomplete);
      std::string eventName = incomplete ? "response.incomplete" : "response.completed";
      Json::Value payload = responsesEvent(eventName, Json::objectValue);
      payload["response"] = responseJson;
      out.push_back(make(eventName, payload));
      finished_ = true;
      return out;
    }
    case IREventType::ResponseFailed: {
      Json::Value err(Json::objectValue);
      err["type"] = ev.error.type.empty()
                        ? (ev.error.httpStatus >= 500 ? "server_error" : "invalid_request_error")
                        : ev.error.type;
      err["code"] = ev.error.code;
      err["message"] = ev.error.message;
      err["param"] = ev.error.param ? Json::Value(*ev.error.param) : Json::Value(Json::nullValue);
      Json::Value payload = responsesEvent("error", Json::objectValue);
      payload.removeMember("stream_id");
      payload["status"] = ev.error.httpStatus;
      payload["error"] = err;
      out.push_back(make("error", payload));
      IRResponse resp;
      resp.id = "resp_" + responseId_;
      resp.model = model_;
      resp.status = "failed";
      resp.error = err;
      resp.usage = ev.usage;
      for (const auto& key : responsesOrder_) {
        auto it = responsesItems_.find(key);
        if (it != responsesItems_.end()) resp.output.push_back(it->second.item);
      }
      Json::Value responseJson = encodeResponse(Protocol::OpenAIResponses, resp, model_, responseId_);
      Json::Value failed = responsesEvent("response.failed", Json::objectValue);
      failed["response"] = responseJson;
      out.push_back(make("response.failed", failed));
      finished_ = true;
      return out;
    }
  }
  return out;
}

// ---------- Anthropic SSE ----------

std::vector<StreamEncoder::Output> StreamEncoder::encodeAnthropic(const IREvent& ev) {
  std::vector<Output> out;
  auto evt = [&](const std::string& type, Json::Value payload) {
    payload["type"] = type;
    out.push_back(make(type, payload));
  };
  auto startBlock = [&](AnthropicItemState& st, Json::Value block) {
    st.blockIndex = nextBlockIndex_++;
    st.blockOpen = true;
    Json::Value p(Json::objectValue);
    p["index"] = st.blockIndex;
    p["content_block"] = std::move(block);
    evt("content_block_start", p);
  };
  if (ev.type != IREventType::ResponseStarted && !started_) {
    IREvent st;
    st.type = IREventType::ResponseStarted;
    auto pre = encodeAnthropic(st);
    out.insert(out.end(), pre.begin(), pre.end());
  }
  switch (ev.type) {
    case IREventType::ResponseStarted: {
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
      Json::Value usage = usageForProtocol(Protocol::AnthropicMessages, ev.usage);
      usage["output_tokens"] = static_cast<Json::Int64>(ev.usage.completionTokens);
      message["usage"] = usage;
      Json::Value p(Json::objectValue);
      p["message"] = message;
      evt("message_start", p);
      return out;
    }
    case IREventType::ItemStarted: {
      std::string itemId = ev.itemId.empty() ? ev.item.id : ev.itemId;
      if (itemId.empty()) itemId = generateItemId("item_");
      AnthropicItemState& st = anthropicItems_[itemId];
      if (ev.item.type == IRItemType::FunctionCall) {
        // Open the tool_use block on the first argument delta (or on
        // ItemCompleted) rather than ItemStarted: parallel tool calls emit
        // all ItemStarted events up front and Anthropic allows only one open
        // content block at a time.
        sawToolCall_ = true;
        st.kind = "tool_use";
        st.callId = ev.item.callId.empty()
                        ? (ev.item.id.empty() ? itemId : ev.item.id)
                        : ev.item.callId;
        st.name = ev.item.name;
      } else if (ev.item.type == IRItemType::Reasoning && !ev.item.redactedData.empty()) {
        Json::Value block(Json::objectValue);
        block["type"] = "redacted_thinking";
        block["data"] = ev.item.redactedData;
        startBlock(st, block);
        st.kind = "redacted_thinking";
      } else if (ev.item.type == IRItemType::BuiltinToolCall ||
                 ev.item.type == IRItemType::BuiltinToolOutput ||
                 ev.item.type == IRItemType::Unknown) {
        if (ev.item.rawProtocol == "anthropic_messages" && ev.item.raw.isObject() &&
            ev.item.raw["type"].isString()) {
          startBlock(st, ev.item.raw);
          st.kind = "builtin";
        }
      } else if (ev.item.type == IRItemType::Message) {
        st.kind = "text";
      } else if (ev.item.type == IRItemType::Reasoning) {
        st.kind = "thinking";
      }
      return out;
    }
    case IREventType::TextDelta: {
      std::string itemId = ev.itemId;
      if (itemId.empty()) itemId = "msg_" + std::to_string(ev.outputIndex);
      AnthropicItemState& st = anthropicItems_[itemId];
      if (st.blockIndex < 0) {
        Json::Value block(Json::objectValue);
        block["type"] = "text";
        block["text"] = "";
        startBlock(st, block);
        st.kind = "text";
      }
      st.text += ev.delta;
      Json::Value d(Json::objectValue);
      d["type"] = "text_delta";
      d["text"] = ev.delta;
      Json::Value p(Json::objectValue);
      p["index"] = st.blockIndex;
      p["delta"] = d;
      evt("content_block_delta", p);
      return out;
    }
    case IREventType::ReasoningDelta: {
      std::string itemId = ev.itemId;
      if (itemId.empty()) itemId = "rs_" + std::to_string(ev.outputIndex);
      AnthropicItemState& st = anthropicItems_[itemId];
      // Buffer reasoning text until ItemCompleted: the signature only arrives
      // with the completed item, and Anthropic thinking blocks without a
      // signature are rejected by clients on replay. If no signature arrives,
      // ItemCompleted emits the buffered text as a plain text block.
      st.text += ev.delta;
      return out;
    }
    case IREventType::FunctionCallArgsDelta: {
      std::string itemId = ev.itemId;
      if (itemId.empty()) itemId = "fc_" + std::to_string(ev.outputIndex);
      AnthropicItemState& st = anthropicItems_[itemId];
      if (st.blockIndex < 0) {
        Json::Value block(Json::objectValue);
        block["type"] = "tool_use";
        block["id"] = st.callId.empty() ? itemId : st.callId;
        block["name"] = st.name;
        block["input"] = Json::Value(Json::objectValue);
        startBlock(st, block);
        st.kind = "tool_use";
        sawToolCall_ = true;
      }
      st.arguments += ev.delta;
      Json::Value d(Json::objectValue);
      d["type"] = "input_json_delta";
      d["partial_json"] = ev.delta;
      Json::Value p(Json::objectValue);
      p["index"] = st.blockIndex;
      p["delta"] = d;
      evt("content_block_delta", p);
      return out;
    }
    case IREventType::ItemCompleted: {
      std::string itemId = ev.itemId.empty() ? ev.item.id : ev.itemId;
      if (itemId.empty()) itemId = generateItemId("item_");
      AnthropicItemState& st = anthropicItems_[itemId];
      const IRItem& item = ev.item;
      if (item.type == IRItemType::Message) {
        std::string text = st.text;
        if (!st.blockOpen && item.parts.size() == 1 && item.parts[0].type == "text") {
          text = item.parts[0].text;
        }
        if (st.blockIndex < 0 && !text.empty()) {
          Json::Value block(Json::objectValue);
          block["type"] = "text";
          block["text"] = "";
          startBlock(st, block);
          st.kind = "text";
          Json::Value d(Json::objectValue);
          d["type"] = "text_delta";
          d["text"] = text;
          Json::Value p(Json::objectValue);
          p["index"] = st.blockIndex;
          p["delta"] = d;
          evt("content_block_delta", p);
        }
        if (st.blockOpen) {
          Json::Value p(Json::objectValue);
          p["index"] = st.blockIndex;
          evt("content_block_stop", p);
          st.blockOpen = false;
        }
      } else if (item.type == IRItemType::Reasoning) {
        if (st.blockIndex < 0) {
          std::string text = item.text;
          if (text.empty()) text = joinSummaries(item.summary);
          if (!item.redactedData.empty()) {
            Json::Value block(Json::objectValue);
            block["type"] = "redacted_thinking";
            block["data"] = item.redactedData;
            startBlock(st, block);
            st.kind = "redacted_thinking";
          } else if (!text.empty() || !item.signature.empty()) {
            if (item.signature.empty()) {
              // No signature: Anthropic clients reject thinking blocks
              // without one on replay, so emit the buffered text as plain
              // text (matching the non-streaming encoder's downgrade).
              Json::Value block(Json::objectValue);
              block["type"] = "text";
              block["text"] = "";
              startBlock(st, block);
              st.kind = "text";
              if (!text.empty()) {
                Json::Value d(Json::objectValue);
                d["type"] = "text_delta";
                d["text"] = text;
                Json::Value p(Json::objectValue);
                p["index"] = st.blockIndex;
                p["delta"] = d;
                evt("content_block_delta", p);
              }
            } else {
              Json::Value block(Json::objectValue);
              block["type"] = "thinking";
              block["thinking"] = "";
              block["signature"] = "";
              startBlock(st, block);
              st.kind = "thinking";
              if (!text.empty()) {
                Json::Value d(Json::objectValue);
                d["type"] = "thinking_delta";
                d["thinking"] = text;
                Json::Value p(Json::objectValue);
                p["index"] = st.blockIndex;
                p["delta"] = d;
                evt("content_block_delta", p);
              }
            }
          }
        }
        if (st.blockOpen) {
          if (!item.signature.empty()) {
            Json::Value d(Json::objectValue);
            d["type"] = "signature_delta";
            d["signature"] = item.signature;
            Json::Value p(Json::objectValue);
            p["index"] = st.blockIndex;
            p["delta"] = d;
            evt("content_block_delta", p);
          }
          Json::Value p(Json::objectValue);
          p["index"] = st.blockIndex;
          evt("content_block_stop", p);
          st.blockOpen = false;
        }
      } else if (item.type == IRItemType::FunctionCall) {
        sawToolCall_ = true;
        if (st.blockIndex < 0) {
          Json::Value block(Json::objectValue);
          block["type"] = "tool_use";
          block["id"] = !st.callId.empty()
                            ? st.callId
                            : (item.callId.empty() ? (item.id.empty() ? itemId : item.id)
                                                   : item.callId);
          block["name"] = !st.name.empty() ? st.name : item.name;
          block["input"] = Json::Value(Json::objectValue);
          startBlock(st, block);
          st.kind = "tool_use";
        }
        if (!st.blockOpen) {
          // cannot happen, defensive
        } else if (st.arguments.empty() && !item.arguments.empty()) {
          Json::Value d(Json::objectValue);
          d["type"] = "input_json_delta";
          d["partial_json"] = item.arguments;
          Json::Value p(Json::objectValue);
          p["index"] = st.blockIndex;
          p["delta"] = d;
          evt("content_block_delta", p);
        }
        if (st.blockOpen) {
          Json::Value p(Json::objectValue);
          p["index"] = st.blockIndex;
          evt("content_block_stop", p);
          st.blockOpen = false;
        }
      } else {
        if (!st.blockOpen && item.rawProtocol == "anthropic_messages" && item.raw.isObject() &&
            item.raw["type"].isString()) {
          startBlock(st, item.raw);
          st.kind = "builtin";
        }
        if (st.blockOpen) {
          Json::Value p(Json::objectValue);
          p["index"] = st.blockIndex;
          evt("content_block_stop", p);
          st.blockOpen = false;
        }
      }
      return out;
    }
    case IREventType::UsageUpdated:
      return out;
    case IREventType::Ping: {
      evt("ping", Json::objectValue);
      return out;
    }
    case IREventType::ResponseCompleted: {
      for (auto& kv : anthropicItems_) {
        AnthropicItemState& st = kv.second;
        if (st.blockOpen) {
          Json::Value p(Json::objectValue);
          p["index"] = st.blockIndex;
          evt("content_block_stop", p);
          st.blockOpen = false;
        }
      }
      Json::Value delta(Json::objectValue);
      bool hasTools = sawToolCall_ || ev.stopReason == "tool_use";
      delta["stop_reason"] = finishReasonToAnthropic(ev.stopReason, hasTools);
      delta["stop_sequence"] = Json::Value(Json::nullValue);
      Json::Value p(Json::objectValue);
      p["delta"] = delta;
      p["usage"] = usageForProtocol(Protocol::AnthropicMessages, ev.usage);
      evt("message_delta", p);
      evt("message_stop", Json::objectValue);
      finished_ = true;
      return out;
    }
    case IREventType::ResponseFailed: {
      Json::Value err(Json::objectValue);
      std::string type = ev.error.type;
      if (type.empty()) {
        if (ev.error.httpStatus == 529 || ev.error.httpStatus == 503) type = "overloaded_error";
        else if (ev.error.httpStatus == 429) type = "rate_limit_error";
        else if (ev.error.httpStatus >= 500) type = "api_error";
        else type = "invalid_request_error";
      }
      err["type"] = type;
      err["message"] = ev.error.message;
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
    err["type"] = status >= 500 ? "server_error" : "invalid_request_error";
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
    Json::Value payload = responsesWsErrorEvent(status, code, message, streamId_);
    if (started_) {
      payload["sequence_number"] = static_cast<Json::Int64>(nextSequence_++);
    }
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

Json::Value responsesWsErrorEvent(int status, const std::string& code, const std::string& message,
                                  const std::string& streamId, const std::string& param) {
  Json::Value payload(Json::objectValue);
  payload["type"] = "error";
  payload["status"] = status;
  if (!streamId.empty()) payload["stream_id"] = streamId;
  Json::Value err(Json::objectValue);
  err["type"] = status >= 500 ? "server_error"
                              : (status == 401
                                     ? "authentication_error"
                                     : (status == 429 ? "rate_limit_error"
                                                      : "invalid_request_error"));
  err["code"] = code.empty() ? Json::Value(Json::nullValue) : Json::Value(code);
  err["message"] = message;
  err["param"] = param.empty() ? Json::Value(Json::nullValue) : Json::Value(param);
  payload["error"] = err;
  return payload;
}

} // namespace mr
