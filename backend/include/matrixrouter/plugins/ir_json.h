#pragma once

#include <json/json.h>

#include "matrixrouter/protocol/ir.h"

namespace mr {

// Converts an IR event to/from the JSON shape exchanged with QuickJS/native
// custom providers (phase 4). Type strings match IREventType names.
Json::Value irEventToJson(const IREvent& ev);
bool irEventFromJson(const Json::Value& j, IREvent& out, std::string& errorMessage);

// Whole IR request/response summaries for plugin provider hooks.
Json::Value irRequestSummaryToJson(const IRRequest& req);
Json::Value irUsageToJson(const Usage& usage);

} // namespace mr
