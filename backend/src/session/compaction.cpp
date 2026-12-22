#include "matrixrouter/session/compaction.h"

#include <set>
#include <sstream>

#include "matrixrouter/core/util.h"
#include "matrixrouter/protocol/protocol.h"

namespace mr {
namespace {

bool isOpaqueMessage(const Message& m) {
  for (const auto& p : m.parts) {
    if (p.type == PartType::Image || p.type == PartType::Thinking) return true;
  }
  return false;
}

std::string roleName(Role r) {
  switch (r) {
    case Role::User:
      return "user";
    case Role::Assistant:
      return "assistant";
    case Role::Tool:
      return "tool";
  }
  return "user";
}

int64_t messageTokens(const Message& m) {
  std::vector<Message> v{m};
  return estimateMessagesTokens(v);
}

} // namespace

CompactionPlan planCompaction(const std::vector<Message>& storedHistory,
                              const std::vector<Message>& currentMessages,
                              const CompactionConfig& cfg) {
  CompactionPlan plan;
  std::vector<Message> combined = storedHistory;
  combined.insert(combined.end(), currentMessages.begin(), currentMessages.end());
  plan.effectiveHistory = combined;
  if (storedHistory.empty()) return plan;

  int64_t total = estimateMessagesTokens(combined);
  if (total <= cfg.thresholdTokens) return plan;

  int cut = static_cast<int>(combined.size());
  int64_t acc = 0;
  while (cut > 0 && acc < cfg.keepRecentTokens) {
    --cut;
    acc += messageTokens(combined[static_cast<size_t>(cut)]);
  }
  if (cut > static_cast<int>(storedHistory.size())) {
    cut = static_cast<int>(storedHistory.size());
  }

  auto boundarySafe = [&](int c) -> bool {
    if (c <= 0) return false;
    for (int i = 0; i < c; ++i) {
      if (isOpaqueMessage(combined[static_cast<size_t>(i)])) return false;
    }
    std::set<std::string> uses;
    std::set<std::string> results;
    for (int i = 0; i < c; ++i) {
      for (const auto& p : combined[static_cast<size_t>(i)].parts) {
        if (p.type == PartType::ToolUse) uses.insert(p.toolUseId);
        if (p.type == PartType::ToolResult) results.insert(p.toolUseId);
      }
    }
    // Every tool_use/tool_result pair must be wholly inside the prefix or
    // wholly inside the kept suffix; never split a pair.
    if (uses != results) return false;
    // The suffix must not start with an orphaned result of a prefix tool call.
    if (c < static_cast<int>(combined.size())) {
      for (const auto& p : combined[static_cast<size_t>(c)].parts) {
        if (p.type == PartType::ToolResult && uses.count(p.toolUseId)) return false;
        if (p.type == PartType::ToolUse && results.count(p.toolUseId)) return false;
      }
    }
    return true;
  };

  while (cut > 0 && !boundarySafe(cut)) cut--;
  if (cut <= 0) return plan;

  std::ostringstream ss;
  ss << "[Gateway compacted summary of earlier conversation]\n";
  for (int i = 0; i < cut; ++i) {
    const Message& m = combined[static_cast<size_t>(i)];
    ss << "- " << roleName(m.role) << ":";
    for (const auto& p : m.parts) {
      if (p.type == PartType::Text) {
        ss << " " << utf8Truncate(p.text, static_cast<size_t>(cfg.snippetChars));
      } else if (p.type == PartType::ToolUse) {
        ss << " called tool " << p.toolName << " (id=" << p.toolUseId << ") args="
           << utf8Truncate(p.toolInputRaw.empty() ? dumpJson(p.toolInput) : p.toolInputRaw,
                           static_cast<size_t>(cfg.snippetChars));
      } else if (p.type == PartType::ToolResult) {
        ss << " tool result (id=" << p.toolUseId << ")="
           << utf8Truncate(p.toolResultText, static_cast<size_t>(cfg.snippetChars));
      }
    }
    ss << "\n";
  }
  plan.summarizeCount = cut;
  plan.summaryText = ss.str();

  Message summaryMsg;
  summaryMsg.role = Role::User;
  Part textPart;
  textPart.type = PartType::Text;
  textPart.text = plan.summaryText;
  summaryMsg.parts.push_back(std::move(textPart));

  plan.effectiveHistory.clear();
  plan.effectiveHistory.push_back(std::move(summaryMsg));
  for (size_t i = static_cast<size_t>(cut); i < combined.size(); ++i) {
    plan.effectiveHistory.push_back(combined[i]);
  }
  return plan;
}

} // namespace mr
