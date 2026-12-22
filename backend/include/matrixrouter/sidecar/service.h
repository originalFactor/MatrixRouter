#pragma once

#include <string>

namespace mr {

struct AppState;

// Enqueues a check-in or balance query task for an account. The task snapshot
// contains only non-secret request metadata; the provider key is decrypted only
// when the sidecar claims the task over the loopback API.
std::string enqueueSidecarTask(AppState& state, const std::string& accountId,
                               const std::string& taskType, const std::string& actorId,
                               const std::string& customIdempotencyKey);

// Periodically creates due check-in/balance tasks based on account config.
void runSidecarScheduler(AppState& state);

} // namespace mr
