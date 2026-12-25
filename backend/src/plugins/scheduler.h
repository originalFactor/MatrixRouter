#pragma once

#include <string>

namespace mr {

struct AppState;
struct ProviderAccount;
struct ProviderKey;

void prepareTaskConfig(AppState& state, ProviderAccount& account,
                       const std::string& previousConfig);

std::string buildProviderKeyTaskConfig(AppState& state, const ProviderKey& key,
                                       const std::string& previousCiphertext,
                                       const std::string& configJson);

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
