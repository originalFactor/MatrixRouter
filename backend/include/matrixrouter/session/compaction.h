#pragma once

#include <string>
#include <vector>

#include "matrixrouter/protocol/normalized.h"

namespace mr {

struct CompactionConfig {
  int thresholdTokens = 6000;
  int keepRecentTokens = 2000;
  int snippetChars = 400;
};

struct CompactionPlan {
  int summarizeCount = 0; // leading stored messages to summarize (never current messages)
  std::string summaryText;
  std::vector<Message> effectiveHistory; // summary (if compacted) + kept stored + current messages

  bool compacted() const { return summarizeCount > 0 && !summaryText.empty(); }
};

CompactionPlan planCompaction(const std::vector<Message>& storedHistory,
                              const std::vector<Message>& currentMessages,
                              const CompactionConfig& cfg);

} // namespace mr
