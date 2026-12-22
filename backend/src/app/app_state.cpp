#include "app/app_state.h"

#include <cassert>

namespace mr {
namespace {
std::unique_ptr<AppState> g_appState;
}

AppState& appState() {
  assert(g_appState && "AppState has not been initialized");
  return *g_appState;
}

void setAppState(std::unique_ptr<AppState> state) { g_appState = std::move(state); }

void clearAppState() { g_appState.reset(); }

} // namespace mr
