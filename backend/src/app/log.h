#pragma once

#include <string>

namespace mr {

void setLogLevel(const std::string& level);
void logLine(const char* level, const std::string& message);
void logDebug(const std::string& message);
void logInfo(const std::string& message);
void logWarn(const std::string& message);
void logError(const std::string& message);

} // namespace mr
