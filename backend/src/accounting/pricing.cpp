#include "matrixrouter/accounting/pricing.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace mr {

int64_t microsForTokens(int64_t tokens, int64_t ratePerMillionMicros) {
  if (tokens <= 0 || ratePerMillionMicros <= 0) return 0;
#if defined(_MSC_VER)
  unsigned long long hi = 0;
  unsigned long long lo =
      _umul128(static_cast<unsigned long long>(tokens),
               static_cast<unsigned long long>(ratePerMillionMicros), &hi);
  if (hi != 0) {
    long double approx =
        (static_cast<long double>(hi) * 18446744073709551616.0L + static_cast<long double>(lo)) /
        1000000.0L;
    if (approx >= 9.0e18L) return INT64_MAX;
    return static_cast<int64_t>(std::ceil(approx));
  }
  unsigned long long value = lo / 1000000ULL;
  if (lo % 1000000ULL != 0) value++;
  if (value > static_cast<unsigned long long>(INT64_MAX)) return INT64_MAX;
  return static_cast<int64_t>(value);
#else
  __int128 product = static_cast<__int128>(tokens) * static_cast<__int128>(ratePerMillionMicros);
  __int128 value = (product + 999999) / 1000000;
  if (value > std::numeric_limits<int64_t>::max()) return INT64_MAX;
  return static_cast<int64_t>(value);
#endif
}

namespace {

int64_t saturatingAdd(int64_t left, int64_t right) {
  if (right > 0 && left > std::numeric_limits<int64_t>::max() - right) {
    return std::numeric_limits<int64_t>::max();
  }
  if (right < 0 && left < std::numeric_limits<int64_t>::min() - right) {
    return std::numeric_limits<int64_t>::min();
  }
  return left + right;
}

CostBreakdown computeCost(const UsageTokens& usage, int64_t inputRate, int64_t outputRate,
                          int64_t cacheReadRate, int64_t cacheWriteRate) {
  CostBreakdown b;
  int64_t cacheRead = std::max<int64_t>(0, usage.cacheReadTokens);
  int64_t cacheWrite = std::max<int64_t>(0, usage.cacheWriteTokens);
  // promptTokens covers all input tokens for OpenAI-style usage; Anthropic
  // decoders normalize cache tokens into both promptTokens and cache fields.
  int64_t uncached = usage.promptTokens - cacheRead - cacheWrite;
  if (uncached < 0) uncached = 0;
  b.inputMicros = microsForTokens(uncached, inputRate);
  b.outputMicros = microsForTokens(usage.completionTokens, outputRate);
  b.cacheReadMicros = microsForTokens(cacheRead, cacheReadRate);
  b.cacheWriteMicros = microsForTokens(cacheWrite, cacheWriteRate);
  b.totalMicros = saturatingAdd(
      saturatingAdd(saturatingAdd(b.inputMicros, b.outputMicros), b.cacheReadMicros),
      b.cacheWriteMicros);
  return b;
}

} // namespace

CostBreakdown computeUserCost(const UsageTokens& usage, const PriceVersion& price) {
  return computeCost(usage, price.inputPerMillionMicros, price.outputPerMillionMicros,
                     price.cacheReadPerMillionMicros, price.cacheWritePerMillionMicros);
}

int64_t estimateTokensForText(const std::string& text) {
  if (text.empty()) return 0;
  return static_cast<int64_t>((text.size() + 3) / 4);
}

int64_t estimateReserveMicros(const PriceVersion& price, int64_t promptTokensEstimate,
                              int64_t maxOutputTokensEstimate, int64_t floorMicros) {
  UsageTokens est;
  est.promptTokens = std::max<int64_t>(0, promptTokensEstimate);
  est.completionTokens = std::max<int64_t>(0, maxOutputTokensEstimate);
  CostBreakdown b = computeUserCost(est, price);
  int64_t total = saturatingAdd(b.totalMicros, std::max<int64_t>(0, floorMicros));
  return total < 0 ? INT64_MAX : total;
}

bool globMatch(const std::string& pattern, const std::string& value) {
  size_t p = 0, v = 0;
  size_t star = std::string::npos;
  size_t match = 0;
  while (v < value.size()) {
    if (p < pattern.size() && pattern[p] == value[v]) {
      p++;
      v++;
    } else if (p < pattern.size() && pattern[p] == '*') {
      star = p++;
      match = v;
    } else if (star != std::string::npos) {
      p = star + 1;
      v = ++match;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') p++;
  return p == pattern.size();
}

const std::string* longestPatternMatch(const std::vector<std::string>& patterns,
                                       const std::string& value) {
  const std::string* best = nullptr;
  size_t bestLen = 0;
  for (const auto& pattern : patterns) {
    if (!globMatch(pattern, value)) continue;
    size_t literal = 0;
    for (char c : pattern) {
      if (c != '*') ++literal;
    }
    if (!best || literal > bestLen) {
      best = &pattern;
      bestLen = literal;
    }
  }
  return best;
}

} // namespace mr
