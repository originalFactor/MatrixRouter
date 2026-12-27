#include "app/log.h"

#include <atomic>
#include <cstdio>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#endif

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

std::atomic<int> g_level{1};
std::mutex g_logMutex;

int rank(const char* level) {
  std::string l = toLower(level);
  if (l == "debug") return 0;
  if (l == "info") return 1;
  if (l == "warn") return 2;
  return 3;
}

} // namespace

void setLogLevel(const std::string& level) {
  g_level.store(rank(level.c_str()));
}

void logLine(const char* level, const std::string& message) {
  if (rank(level) < g_level.load()) return;
#ifdef _WIN32
  static const bool consoleEncodingConfigured = [] {
    SetConsoleOutputCP(CP_UTF8);
    return true;
  }();
  (void)consoleEncodingConfigured;
#endif
  std::lock_guard<std::mutex> lock(g_logMutex);
  std::string ts = nowIso();
  std::fprintf(stderr, "%s [%s] %s\n", ts.c_str(), level, message.c_str());
  std::fflush(stderr);
}

void logDebug(const std::string& message) { logLine("debug", message); }
void logInfo(const std::string& message) { logLine("info", message); }
void logWarn(const std::string& message) { logLine("warn", message); }
void logError(const std::string& message) { logLine("error", message); }

} // namespace mr
