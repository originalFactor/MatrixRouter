#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <json/json.h>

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
};

int64_t estimateMessagesTokens(const std::vector<Message>& messages);
int64_t estimatePromptTokens(const NormalizedRequest& req);

// Parse, validate, and normalize an incoming client request. Unsupported
// semantic fields throw ApiError(400, "unsupported_parameter", ...).
NormalizedRequest parseRequest(Protocol protocol, const Json::Value& body);

// Encode a normalized request for an upstream protocol.
Json::Value encodeRequest(Protocol protocol, const NormalizedRequest& req,
                          const std::string& upstreamModel, bool stream);

// Parse a non-streaming upstream response body into normalized form.
NormalizedResponse parseResponse(Protocol protocol, const Json::Value& body,
                                 const std::string& fallbackModel);

// Encode a normalized response for a client protocol.
Json::Value encodeResponse(Protocol protocol, const NormalizedResponse& resp,
                           const std::string& clientModel, const std::string& responseId);

CapabilityRequirements capabilityRequirements(const NormalizedRequest& req);

// Protocol-level expressiveness constraints that are not covered by template
// capability flags (e.g. Responses has no stop sequences, Anthropic has no
// JSON mode, reasoning passthrough requires identical protocols).
bool protocolSupportsRequirements(Protocol targetProtocol, const CapabilityRequirements& req);

std::string mapModelForTemplate(const Json::Value& modelMapping, const std::string& model);

void normalizeStopReasonForParts(const std::vector<Part>& parts, std::string& stopReason);
bool hasToolUseParts(const std::vector<Part>& parts);

} // namespace mr
