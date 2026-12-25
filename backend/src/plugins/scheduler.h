#pragma once

#include <string>

namespace mr {

struct AppState;
struct ProviderAccount;

void prepareTaskConfig(AppState& state, ProviderAccount& account,
                       const std::string& previousConfig);

// Runs due plugin tasks (plugin_task table) through the plugin manager and
// reports outcomes back to provider accounts / audit.
void runPluginTaskScheduler(AppState& state);

// Manually enqueues a plugin task for a provider account. type is the task
// type (e.g. "checkin" | "balance"). actorId recorded in audit.
std::string enqueuePluginTask(AppState& state, const std::string& accountId,
                              const std::string& type, const std::string& actorId,
                              const std::string& customIdempotencyKey,
                              const std::string& pluginId = "");

} // namespace mr
