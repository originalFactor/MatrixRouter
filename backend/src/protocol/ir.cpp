#include "matrixrouter/protocol/ir.h"

#include <algorithm>

#include "matrixrouter/core/util.h"
#include "matrixrouter/protocol/normalized.h"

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

bool IRRequest::hasToolParts() const {
  for (const auto& item : input) {
    if (item.type == IRItemType::FunctionCall || item.type == IRItemType::FunctionCallOutput ||
        item.type == IRItemType::BuiltinToolCall || item.type == IRItemType::BuiltinToolOutput) {
      return true;
    }
  }
  return false;
}

bool IRRequest::hasImages() const {
  for (const auto& item : input) {
    for (const auto& p : item.parts) {
      if (p.type == "image") return true;
    }
  }
  return false;
}

bool IRRequest::hasAudio() const {
  for (const auto& item : input) {
    for (const auto& p : item.parts) {
      if (p.type == "audio") return true;
    }
  }
  return false;
}

bool IRRequest::hasFiles() const {
  for (const auto& item : input) {
    for (const auto& p : item.parts) {
      if (p.type == "file") return true;
    }
  }
  return false;
}

bool IRRequest::hasBuiltinTools() const {
  for (const auto& t : tools) {
    if (t.kind == IRToolKind::Builtin) return true;
  }
  for (const auto& item : input) {
    if (item.type == IRItemType::BuiltinToolCall || item.type == IRItemType::BuiltinToolOutput ||
        item.type == IRItemType::Compaction) {
      return true;
    }
  }
  return false;
}

bool IRRequest::hasReasoning() const {
  if (reasoning && (!reasoning->effort.empty() || !reasoning->type.empty() ||
                    reasoning->budgetTokens.has_value())) {
    return true;
  }
  for (const auto& item : input) {
    if (item.type == IRItemType::Reasoning) return true;
  }
  return false;
}

std::string irEventDeltaType(const IREvent& ev) {
  switch (ev.type) {
    case IREventType::TextDelta:
      return "text";
    case IREventType::ReasoningDelta:
      return "reasoning";
    case IREventType::FunctionCallArgsDelta:
      return "tool_call";
    case IREventType::ItemStarted:
    case IREventType::ItemCompleted:
      if (ev.item.type == IRItemType::FunctionCall) return "tool_call";
      return "event";
    case IREventType::ResponseCompleted:
      return "finish";
    default:
      return "event";
  }
}

std::string irItemTypeName(IRItemType type) {
  switch (type) {
    case IRItemType::Message:
      return "message";
    case IRItemType::Reasoning:
      return "reasoning";
    case IRItemType::FunctionCall:
      return "function_call";
    case IRItemType::FunctionCallOutput:
      return "function_call_output";
    case IRItemType::BuiltinToolCall:
      return "builtin_tool_call";
    case IRItemType::BuiltinToolOutput:
      return "builtin_tool_output";
    case IRItemType::Compaction:
      return "compaction";
    case IRItemType::Unknown:
      return "unknown";
  }
  return "unknown";
}

bool tryParseIRItemTypeName(const std::string& name, IRItemType& out) {
  if (name == "message") out = IRItemType::Message;
  else if (name == "reasoning") out = IRItemType::Reasoning;
  else if (name == "function_call" || name == "custom_tool_call") {
    out = IRItemType::FunctionCall;
  } else if (name == "function_call_output" || name == "custom_tool_call_output") {
    out = IRItemType::FunctionCallOutput;
  } else if (name == "builtin_tool_call") out = IRItemType::BuiltinToolCall;
  else if (name == "builtin_tool_output") out = IRItemType::BuiltinToolOutput;
  else if (name == "compaction") out = IRItemType::Compaction;
  else if (name == "unknown") out = IRItemType::Unknown;
  else return false;
  return true;
}

namespace {

Json::Value extToJson(const Extensions& ext) {
  Json::Value out(Json::objectValue);
  for (const auto& kv : ext) out[kv.first] = kv.second;
  return out;
}

Extensions extFromJson(const Json::Value& v) {
  Extensions out;
  if (!v.isObject()) return out;
  for (const auto& name : v.getMemberNames()) out[name] = v[name];
  return out;
}

Json::Value irPartToJsonFull(const IRPart& p) {
  Json::Value v(Json::objectValue);
  v["type"] = p.type;
  if (!p.text.empty()) v["text"] = p.text;
  if (!p.url.empty()) v["url"] = p.url;
  if (!p.mediaType.empty()) v["media_type"] = p.mediaType;
  if (!p.data.empty()) v["data"] = p.data;
  if (!p.detail.empty()) v["detail"] = p.detail;
  if (!p.fileName.empty()) v["file_name"] = p.fileName;
  if (!p.fileId.empty()) v["file_id"] = p.fileId;
  if (!p.audioFormat.empty()) v["audio_format"] = p.audioFormat;
  if (p.cacheControl.isObject() && !p.cacheControl.empty()) {
    v["cache_control"] = p.cacheControl;
  }
  if (p.raw.isObject() && !p.raw.empty()) v["raw"] = p.raw;
  else if (!p.raw.isNull() && !p.raw.empty()) v["raw"] = p.raw;
  if (!p.rawProtocol.empty()) v["raw_protocol"] = p.rawProtocol;
  if (!p.ext.empty()) v["ext"] = extToJson(p.ext);
  return v;
}

IRPart irPartFromJsonFull(const Json::Value& v) {
  IRPart p;
  if (!v.isObject()) return p;
  p.type = jsonString(v, "type", "text");
  p.text = jsonString(v, "text");
  p.url = jsonString(v, "url");
  p.mediaType = jsonString(v, "media_type");
  p.data = jsonString(v, "data");
  p.detail = jsonString(v, "detail");
  p.fileName = jsonString(v, "file_name");
  p.fileId = jsonString(v, "file_id");
  p.audioFormat = jsonString(v, "audio_format");
  p.cacheControl = jsonObjectOrEmpty(v, "cache_control");
  if (v.isMember("raw")) p.raw = v["raw"];
  p.rawProtocol = jsonString(v, "raw_protocol");
  p.ext = extFromJson(v["ext"]);
  return p;
}

} // namespace

Json::Value irItemToJson(const IRItem& item) {
  Json::Value v(Json::objectValue);
  v["type"] = irItemTypeName(item.type);
  if (!item.id.empty()) v["id"] = item.id;
  if (!item.role.empty()) v["role"] = item.role;
  if (!item.parts.empty()) {
    Json::Value parts(Json::arrayValue);
    for (const auto& p : item.parts) parts.append(irPartToJsonFull(p));
    v["parts"] = parts;
  }
  if (!item.text.empty()) v["text"] = item.text;
  if (!item.signature.empty()) v["signature"] = item.signature;
  if (!item.redactedData.empty()) v["redacted_data"] = item.redactedData;
  if (!item.encryptedContent.empty()) v["encrypted_content"] = item.encryptedContent;
  if (!item.summary.empty()) {
    Json::Value summary(Json::arrayValue);
    for (const auto& s : item.summary) summary.append(s);
    v["summary"] = summary;
  }
  if (!item.callId.empty()) v["call_id"] = item.callId;
  if (!item.name.empty()) v["name"] = item.name;
  if (!item.toolType.empty()) v["tool_type"] = item.toolType;
  if (!item.arguments.empty()) v["arguments"] = item.arguments;
  if (!item.output.empty()) v["output"] = item.output;
  if (item.isError) v["is_error"] = true;
  if (!item.status.empty()) v["status"] = item.status;
  if (!item.raw.isNull() && !item.raw.empty()) v["raw"] = item.raw;
  if (!item.rawProtocol.empty()) v["raw_protocol"] = item.rawProtocol;
  if (!item.ext.empty()) v["ext"] = extToJson(item.ext);
  return v;
}

IRItem irItemFromJson(const Json::Value& v) {
  IRItem item;
  if (!v.isObject()) return item;
  std::string type = jsonString(v, "type", "message");
  IRItemType parsedType = IRItemType::Message;
  if (tryParseIRItemTypeName(type, parsedType)) item.type = parsedType;
  item.id = jsonString(v, "id");
  item.role = jsonString(v, "role");
  if (v["parts"].isArray()) {
    for (const auto& p : v["parts"]) item.parts.push_back(irPartFromJsonFull(p));
  }
  item.text = jsonString(v, "text");
  item.signature = jsonString(v, "signature");
  item.redactedData = jsonString(v, "redacted_data");
  item.encryptedContent = jsonString(v, "encrypted_content");
  if (v["summary"].isArray()) {
    for (const auto& s : v["summary"]) {
      if (s.isString()) item.summary.push_back(s.asString());
    }
  }
  item.callId = jsonString(v, "call_id");
  item.name = jsonString(v, "name");
  item.toolType = jsonString(v, "tool_type");
  item.arguments = jsonString(v, "arguments");
  item.output = jsonString(v, "output");
  item.isError = jsonBool(v, "is_error", false);
  item.status = jsonString(v, "status");
  if (v.isMember("raw")) item.raw = v["raw"];
  item.rawProtocol = jsonString(v, "raw_protocol");
  item.ext = extFromJson(v["ext"]);
  return item;
}

// ============================== IRStreamAccumulator ==============================

void IRStreamAccumulator::onEvent(const IREvent& ev) {
  auto findIndex = [&](const std::string& itemId, int outputIndex) -> int {
    if (!itemId.empty()) {
      auto it = itemById_.find(itemId);
      if (it != itemById_.end()) return static_cast<int>(it->second);
    }
    if (outputIndex >= 0) {
      auto it = itemByOutputIndex_.find(outputIndex);
      if (it != itemByOutputIndex_.end()) {
        auto byId = itemById_.find(it->second);
        if (byId != itemById_.end()) return static_cast<int>(byId->second);
      }
    }
    return -1;
  };

  auto ensureDeltaItem = [&](const std::string& itemId, int outputIndex, IRItemType type) -> int {
    int idx = findIndex(itemId, outputIndex);
    if (idx >= 0) return idx;
    IRItem item;
    item.type = type;
    std::string id = itemId;
    if (id.empty()) {
      if (type == IRItemType::Message) id = "msg_" + newId().substr(0, 12);
      else if (type == IRItemType::Reasoning) id = "rs_" + newId().substr(0, 12);
      else id = "fc_" + newId().substr(0, 12);
      item.id = id;
    } else {
      item.id = id;
    }
    if (type == IRItemType::Message) item.role = "assistant";
    if (type == IRItemType::FunctionCall) item.toolType = "function";
    items_.push_back(std::move(item));
    idx = static_cast<int>(items_.size()) - 1;
    if (!id.empty()) itemById_[id] = static_cast<size_t>(idx);
    if (outputIndex >= 0) itemByOutputIndex_[outputIndex] = id;
    ++nextLocalIndex_;
    return idx;
  };

  switch (ev.type) {
    case IREventType::ResponseStarted:
      if (!ev.responseId.empty()) responseId_ = ev.responseId;
      if (!ev.model.empty()) model_ = ev.model;
      if (ev.usage.hasAnyProviderUsage()) usage_ = ev.usage;
      break;
    case IREventType::ItemStarted: {
      IRItem item = ev.item;
      if (item.id.empty() && !ev.itemId.empty()) item.id = ev.itemId;
      if (item.id.empty()) {
        if (item.type == IRItemType::Message) item.id = "msg_" + newId().substr(0, 12);
        else if (item.type == IRItemType::Reasoning) item.id = "rs_" + newId().substr(0, 12);
        else if (item.type == IRItemType::FunctionCall) item.id = "fc_" + newId().substr(0, 12);
        else item.id = "item_" + newId().substr(0, 12);
      }
      if (item.type == IRItemType::Message && item.role.empty()) item.role = "assistant";
      int idx = findIndex(item.id, ev.outputIndex);
      if (idx < 0) {
        items_.push_back(std::move(item));
        idx = static_cast<int>(items_.size()) - 1;
      } else {
        std::string keepId = items_[static_cast<size_t>(idx)].id;
        items_[static_cast<size_t>(idx)] = std::move(item);
        if (items_[static_cast<size_t>(idx)].id.empty()) items_[static_cast<size_t>(idx)].id = keepId;
      }
      itemById_[items_[static_cast<size_t>(idx)].id] = static_cast<size_t>(idx);
      if (ev.outputIndex >= 0) itemByOutputIndex_[ev.outputIndex] = items_[static_cast<size_t>(idx)].id;
      break;
    }
    case IREventType::TextDelta: {
      int idx = ensureDeltaItem(ev.itemId, ev.outputIndex, IRItemType::Message);
      IRItem& item = items_[static_cast<size_t>(idx)];
      if (item.parts.empty() || item.parts.back().type != "text") {
        IRPart p;
        p.type = "text";
        item.parts.push_back(std::move(p));
      }
      item.parts.back().text += ev.delta;
      accumulatedText_ += ev.delta;
      break;
    }
    case IREventType::ReasoningDelta: {
      int idx = ensureDeltaItem(ev.itemId, ev.outputIndex, IRItemType::Reasoning);
      IRItem& item = items_[static_cast<size_t>(idx)];
      item.text += ev.delta;
      if (!ev.signature.empty()) item.signature = ev.signature;
      accumulatedText_ += ev.delta;
      break;
    }
    case IREventType::FunctionCallArgsDelta: {
      int idx = ensureDeltaItem(ev.itemId, ev.outputIndex, IRItemType::FunctionCall);
      IRItem& item = items_[static_cast<size_t>(idx)];
      item.arguments += ev.delta;
      accumulatedText_ += ev.delta;
      break;
    }
    case IREventType::ItemCompleted: {
      IRItem item = ev.item;
      if (item.id.empty() && !ev.itemId.empty()) item.id = ev.itemId;
      if (item.id.empty()) {
        int idx = findIndex("", ev.outputIndex);
        if (idx >= 0) item.id = items_[static_cast<size_t>(idx)].id;
        else item.id = "item_" + newId().substr(0, 12);
      }
      int idx = findIndex(item.id, ev.outputIndex);
      if (idx < 0) {
        items_.push_back(std::move(item));
        idx = static_cast<int>(items_.size()) - 1;
      } else {
        items_[static_cast<size_t>(idx)] = std::move(item);
      }
      itemById_[items_[static_cast<size_t>(idx)].id] = static_cast<size_t>(idx);
      if (ev.outputIndex >= 0) itemByOutputIndex_[ev.outputIndex] = items_[static_cast<size_t>(idx)].id;
      break;
    }
    case IREventType::UsageUpdated:
      if (ev.usage.hasAnyProviderUsage()) usage_ = ev.usage;
      break;
    case IREventType::ResponseCompleted:
      if (!ev.responseId.empty()) responseId_ = ev.responseId;
      if (!ev.model.empty()) model_ = ev.model;
      if (!ev.stopReason.empty()) finishReason_ = ev.stopReason;
      if (ev.usage.hasAnyProviderUsage() || ev.usage.raw.isObject()) usage_ = ev.usage;
      break;
    case IREventType::ResponseFailed:
      failed_ = true;
      error_ = ev.error;
      if (!ev.error.code.empty()) finishReason_ = ev.error.code;
      break;
    case IREventType::Ping:
      break;
  }
}

IRResponse IRStreamAccumulator::response() const {
  IRResponse resp;
  resp.id = responseId_;
  resp.model = model_;
  resp.output = items_;
  resp.finishReason = finishReason_;
  resp.usage = usage_;
  if (failed_) {
    resp.status = "failed";
    for (const auto& item : resp.output) {
      if (item.type == IRItemType::FunctionCall || item.type == IRItemType::BuiltinToolCall) {
        resp.status = "failed";
        break;
      }
    }
  } else if (finishReason_ == "max_tokens" || finishReason_ == "content_filter" ||
             finishReason_ == "model_context_window_exceeded") {
    resp.status = "incomplete";
  } else {
    resp.status = "completed";
  }
  return resp;
}

// ============================== Session conversions ==============================

namespace {

IRPart legacyPartToIR(const Part& p) {
  IRPart out;
  switch (p.type) {
    case PartType::Text:
      out.type = "text";
      out.text = p.text;
      break;
    case PartType::Thinking:
      out.type = "text";
      out.text = p.text;
      break;
    case PartType::Image:
      out.type = "image";
      if (!p.imageUrl.empty()) out.url = p.imageUrl;
      if (!p.mediaType.empty()) out.mediaType = p.mediaType;
      if (!p.imageData.empty()) out.data = p.imageData;
      break;
    case PartType::ToolUse:
      out.type = "text";
      out.text = p.toolInputRaw.empty() ? dumpJson(p.toolInput) : p.toolInputRaw;
      break;
    case PartType::ToolResult:
      out.type = "text";
      out.text = p.toolResultText;
      break;
  }
  return out;
}

Part irPartToLegacy(const IRPart& p) {
  Part out;
  if (p.type == "image") {
    out.type = PartType::Image;
    out.imageUrl = p.url;
    out.mediaType = p.mediaType;
    out.imageData = p.data;
  } else if (p.type == "refusal") {
    out.type = PartType::Text;
    out.text = p.text.empty() ? p.data : p.text;
  } else {
    out.type = PartType::Text;
    out.text = p.text;
  }
  return out;
}

} // namespace

std::vector<IRItem> irItemsFromMessages(const std::vector<Message>& msgs) {
  std::vector<IRItem> out;
  for (const auto& msg : msgs) {
    if (msg.role == Role::Tool) {
      for (const auto& p : msg.parts) {
        if (p.type != PartType::ToolResult) continue;
        IRItem item;
        item.type = IRItemType::FunctionCallOutput;
        item.callId = p.toolUseId;
        item.output = p.toolResultText;
        item.isError = p.isError;
        out.push_back(std::move(item));
      }
      continue;
    }
    if (msg.role == Role::Assistant) {
      std::vector<IRPart> pending;
      auto flushAssistant = [&]() {
        if (pending.empty()) return;
        IRItem item;
        item.type = IRItemType::Message;
        item.role = "assistant";
        item.parts = std::move(pending);
        pending.clear();
        out.push_back(std::move(item));
      };
      for (const auto& p : msg.parts) {
        if (p.type == PartType::Text || p.type == PartType::Image) {
          pending.push_back(legacyPartToIR(p));
        } else if (p.type == PartType::Thinking) {
          flushAssistant();
          IRItem item;
          item.type = IRItemType::Reasoning;
          item.text = p.text;
          item.signature = p.signature;
          item.redactedData = p.redactedData;
          out.push_back(std::move(item));
        } else if (p.type == PartType::ToolUse) {
          flushAssistant();
          IRItem item;
          item.type = IRItemType::FunctionCall;
          item.toolType = "function";
          item.id = p.toolUseId;
          item.callId = p.toolUseId;
          item.name = p.toolName;
          item.arguments = p.toolInputRaw.empty() ? dumpJson(p.toolInput) : p.toolInputRaw;
          out.push_back(std::move(item));
        }
      }
      flushAssistant();
      continue;
    }
    std::vector<IRPart> pending;
    auto flushUser = [&]() {
      if (pending.empty()) return;
      IRItem item;
      item.type = IRItemType::Message;
      item.role = "user";
      item.parts = std::move(pending);
      pending.clear();
      out.push_back(std::move(item));
    };
    for (const auto& p : msg.parts) {
      if (p.type == PartType::ToolResult) {
        flushUser();
        IRItem item;
        item.type = IRItemType::FunctionCallOutput;
        item.callId = p.toolUseId;
        item.output = p.toolResultText;
        item.isError = p.isError;
        out.push_back(std::move(item));
      } else if (p.type == PartType::Thinking) {
        flushUser();
        IRItem item;
        item.type = IRItemType::Reasoning;
        item.text = p.text;
        out.push_back(std::move(item));
      } else {
        pending.push_back(legacyPartToIR(p));
      }
    }
    flushUser();
  }
  return out;
}

std::vector<Message> irItemsToMessages(const std::vector<IRItem>& items) {
  std::vector<Message> out;
  auto appendAssistantPart = [&](const Part& part) {
    if (!out.empty() && out.back().role == Role::Assistant) {
      out.back().parts.push_back(part);
      return;
    }
    Message m;
    m.role = Role::Assistant;
    m.parts.push_back(part);
    out.push_back(std::move(m));
  };
  for (const auto& item : items) {
    switch (item.type) {
      case IRItemType::Message: {
        Message m;
        if (item.role == "assistant") {
          m.role = Role::Assistant;
        } else {
          m.role = Role::User;
        }
        for (const auto& p : item.parts) {
          if (p.type == "text" || p.type == "image" || p.type == "refusal") {
            m.parts.push_back(irPartToLegacy(p));
          }
        }
        if (m.parts.empty()) {
          Part p;
          p.type = PartType::Text;
          m.parts.push_back(std::move(p));
        }
        out.push_back(std::move(m));
        break;
      }
      case IRItemType::Reasoning: {
        if (item.text.empty() && item.summary.empty() && item.signature.empty() &&
            item.redactedData.empty()) {
          break;
        }
        Part p;
        p.type = PartType::Thinking;
        p.signature = item.signature;
        p.redactedData = item.redactedData;
        if (!item.text.empty()) {
          p.text = item.text;
        } else {
          for (size_t i = 0; i < item.summary.size(); ++i) {
            if (i) p.text += "\n";
            p.text += item.summary[i];
          }
        }
        appendAssistantPart(p);
        break;
      }
      case IRItemType::FunctionCall: {
        Part p;
        p.type = PartType::ToolUse;
        p.toolUseId = item.callId.empty() ? item.id : item.callId;
        p.toolName = item.name;
        p.toolInputRaw = item.arguments;
        Json::Value parsed;
        if (tryParseJson(item.arguments, parsed) && parsed.isObject()) p.toolInput = parsed;
        appendAssistantPart(p);
        break;
      }
      case IRItemType::FunctionCallOutput: {
        Message m;
        m.role = Role::Tool;
        Part p;
        p.type = PartType::ToolResult;
        p.toolUseId = item.callId;
        p.isError = item.isError;
        if (!item.output.empty()) {
          p.toolResultText = item.output;
        } else {
          for (size_t i = 0; i < item.parts.size(); ++i) {
            if (i && item.parts[i].type == "text" && !p.toolResultText.empty()) {
              p.toolResultText += "\n";
            }
            if (item.parts[i].type == "text") p.toolResultText += item.parts[i].text;
          }
        }
        m.parts.push_back(std::move(p));
        out.push_back(std::move(m));
        break;
      }
      default:
        break;
    }
  }
  return out;
}

Message irResponseToAssistantMessage(const IRResponse& resp) {
  Message m;
  m.role = Role::Assistant;
  for (const auto& item : resp.output) {
    if (item.type == IRItemType::Message && (item.role.empty() || item.role == "assistant")) {
      for (const auto& p : item.parts) {
        if (p.type == "text" || p.type == "refusal") {
          Part lp;
          lp.type = PartType::Text;
          lp.text = p.type == "refusal" ? (p.text.empty() ? p.data : p.text) : p.text;
          m.parts.push_back(std::move(lp));
        } else if (p.type == "image") {
          m.parts.push_back(irPartToLegacy(p));
        }
      }
    } else if (item.type == IRItemType::Reasoning) {
      Part p;
      p.type = PartType::Thinking;
      if (!item.text.empty()) {
        p.text = item.text;
      } else {
        for (size_t i = 0; i < item.summary.size(); ++i) {
          if (i) p.text += "\n";
          p.text += item.summary[i];
        }
      }
      if (!p.text.empty() || !item.signature.empty() || !item.redactedData.empty()) {
        p.signature = item.signature;
        p.redactedData = item.redactedData;
        if (p.text.empty() && !item.redactedData.empty() && p.redactedData.empty()) {
          p.text = item.redactedData;
        }
        m.parts.push_back(std::move(p));
      }
    } else if (item.type == IRItemType::FunctionCall) {
      Part p;
      p.type = PartType::ToolUse;
      p.toolUseId = item.callId.empty() ? item.id : item.callId;
      p.toolName = item.name;
      p.toolInputRaw = item.arguments;
      Json::Value parsed;
      if (tryParseJson(item.arguments, parsed) && parsed.isObject()) p.toolInput = parsed;
      m.parts.push_back(std::move(p));
    }
  }
  return m;
}

} // namespace mr
