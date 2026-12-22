#pragma once

#include <cstdint>
#include <string>

namespace mr {

struct PriceVersion {
  std::string id;
  std::string modelPattern;
  std::string provider; // empty = any provider
  std::string currency = "USD";
  std::string effectiveFrom;
  std::string effectiveTo;
  int64_t inputPerMillionMicros = 0;
  int64_t outputPerMillionMicros = 0;
  int64_t cacheReadPerMillionMicros = 0;
  int64_t cacheWritePerMillionMicros = 0;
  int64_t providerInputPerMillionMicros = 0;
  int64_t providerOutputPerMillionMicros = 0;
  int64_t providerCacheReadPerMillionMicros = 0;
  int configVersion = 1;
  std::string createdAt;
  std::string updatedAt;
};

struct UsageTokens {
  int64_t promptTokens = 0;
  int64_t completionTokens = 0;
  int64_t cacheReadTokens = 0;
  int64_t cacheWriteTokens = 0;
  int64_t reasoningTokens = 0;
  int64_t totalTokens() const { return promptTokens + completionTokens; }
};

struct CostBreakdown {
  int64_t inputMicros = 0;
  int64_t outputMicros = 0;
  int64_t cacheReadMicros = 0;
  int64_t cacheWriteMicros = 0;
  int64_t totalMicros = 0;
};

// ceil(tokens * ratePerMillionMicros / 1_000_000) with overflow safety.
int64_t microsForTokens(int64_t tokens, int64_t ratePerMillionMicros);

// User charge (sell rates). cacheRead/cacheWrite are subsets of promptTokens.
CostBreakdown computeUserCost(const UsageTokens& usage, const PriceVersion& price);
// Provider cost (buy rates); separate from user billing.
CostBreakdown computeProviderCost(const UsageTokens& usage, const PriceVersion& price);

int64_t estimateTokensForText(const std::string& text); // ceil(utf8_bytes / 4)
int64_t estimateReserveMicros(const PriceVersion& price, int64_t promptTokensEstimate,
                              int64_t maxOutputTokensEstimate, int64_t floorMicros);

// Glob match supporting '*' wildcards only.
bool globMatch(const std::string& pattern, const std::string& value);

} // namespace mr
