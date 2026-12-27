#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/protocol/ir.h"
#include "matrixrouter/protocol/normalized.h"

namespace mr {

struct CapabilityRequirements {
  Protocol clientProtocol = Protocol::OpenAIChat;
  bool streaming = false;
  bool tools = false;
  bool jsonMode = false;
  bool jsonSchema = false;
  bool vision = false;
  bool reasoning = false;
  bool stopSequences = false;
  bool builtinTools = false;
  bool audio = false;
};

int64_t estimateMessagesTokens(const std::vector<Message>& messages);
int64_t estimatePromptTokens(const IRRequest& req);

// Parse, validate, and normalize an incoming client request into the IR.
// Unsupported semantic fields throw ApiError(400, "unsupported_parameter", ...).
IRRequest parseRequest(Protocol protocol, const Json::Value& body);

// Encode an IR request for an upstream protocol. The gateway always streams
// from upstream; `stream` controls the upstream request flag.
Json::Value encodeRequest(Protocol protocol, const IRRequest& req,
                          const std::string& upstreamModel, bool stream,
                          bool allowUnknownFields = true);

// Parse a non-streaming upstream response body into IR (used when a provider
// ignores stream=true and returns a plain JSON body).
IRResponse parseResponse(Protocol protocol, const Json::Value& body,
                         const std::string& fallbackModel);

// Encode an aggregated IR response for a non-streaming client protocol.
Json::Value encodeResponse(Protocol protocol, const IRResponse& resp,
                           const std::string& clientModel, const std::string& responseId);

// Item-level helpers shared with the streaming adapter.
IRItem parseResponsesItemJson(const Json::Value& item);
Json::Value encodeIRItemForResponses(const IRItem& item, bool& include);
Json::Value encodeIRItemForAnthropic(const IRItem& item, bool& include);

CapabilityRequirements capabilityRequirements(const IRRequest& req);

// Protocol-level expressiveness constraints not covered by template
// capability flags.
bool protocolSupportsRequirements(Protocol targetProtocol, const CapabilityRequirements& req);

std::string mapModelForTemplate(const Json::Value& modelMapping, const std::string& model);

void normalizeStopReasonForItems(const std::vector<IRItem>& items, std::string& stopReason);
bool hasToolCallItems(const std::vector<IRItem>& items);

// Shared usage/finish-reason conversions used by both non-stream and stream
// adapters.
Usage parseUsageForProtocol(Protocol protocol, const Json::Value& usage);
Json::Value usageForProtocol(Protocol protocol, const Usage& usage);
std::string finishReasonFromChat(const std::string& reason);
std::string finishReasonFromAnthropic(const std::string& reason);
std::string finishReasonToChat(const std::string& reason, bool hasToolCalls);
std::string finishReasonToAnthropic(const std::string& reason, bool hasToolCalls);
std::string finishReasonToResponsesStatus(const std::string& reason, bool& incomplete);
std::string responsesIncompleteReason(const std::string& reason);

} // namespace mr
