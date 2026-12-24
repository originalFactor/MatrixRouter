#include "matrixrouter/accounting/catalog.h"

#include <algorithm>
#include <cmath>
#include <map>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

// True when a region/zone label appears in front of a bedrock vendor prefix
// (e.g. "us", "eu", "apac", "us-gov"). These are dropped before the vendor.
bool isRegionLabel(const std::string& s) {
  if (s == "us" || s == "eu" || s == "apac" || s == "us-gov" || s == "me" || s == "ap" ||
      s == "ca" || s == "sa" || s == "af") {
    return true;
  }
  return false;
}

std::string stripRegionPrefix(const std::string& s) {
  size_t dot = s.find('.');
  if (dot == std::string::npos) return s;
  if (isRegionLabel(s.substr(0, dot))) return s.substr(dot + 1);
  return s;
}

// Bedrock ids look like "anthropic.claude-sonnet-4-6" or
// "us.anthropic.claude-sonnet-4-6-v1:0". The vendor is the segment before the
// first dot after removing an optional region. Openrouter-style ids look like
// "anthropic/claude-3.5" or "~anthropic/claude-latest".
std::string stripVendorPrefix(const std::string& s) {
  size_t slash = s.find('/');
  if (slash != std::string::npos) return s.substr(slash + 1);
  size_t dot = s.find('.');
  if (dot != std::string::npos) return s.substr(dot + 1);
  return s;
}

bool costField(const Json::Value& cost, const char* key, double& out) {
  if (!cost.isObject() || !cost.isMember(key)) return false;
  const Json::Value& v = cost[key];
  if (v.isNull()) return false;
  if (!v.isNumeric()) return false;
  out = v.asDouble();
  return std::isfinite(out) && out >= 0.0;
}

} // namespace

int64_t catalogUsdToMicros(double usdPerMillion) {
  if (!(usdPerMillion > 0.0) || !std::isfinite(usdPerMillion)) return 0;
  // 1 USD = 1_000_000 micros; rates are stored as micros per 1M tokens, so the
  // USD-per-million number maps directly (rounded to nearest micro).
  double micros = usdPerMillion * 1000000.0;
  if (micros >= 9.0e18) return INT64_MAX;
  return static_cast<int64_t>(std::llround(micros));
}

std::string normalizeCatalogModelId(const std::string& rawId) {
  std::string s = rawId;
  // Trim surrounding whitespace.
  size_t b = s.find_first_not_of(" \t\r\n");
  size_t e = s.find_last_not_of(" \t\r\n");
  s = (b == std::string::npos) ? std::string() : s.substr(b, e - b + 1);
  if (s.empty()) return s;
  // Explicit wildcard forms: "*.modelname" (bedrock style) and
  // "*/modelname" (openrouter style).
  if (s.rfind("*.", 0) == 0) {
    s = s.substr(2);
  } else if (s.rfind("*/", 0) == 0) {
    s = s.substr(2);
  }
  // Drop a leading "~" marker used by openrouter for latest aliases.
  if (s.rfind("~", 0) == 0) s = s.substr(1);
  s = stripRegionPrefix(s);
  s = stripVendorPrefix(s);
  return s;
}

std::vector<CatalogModel> parsePiCatalog(const Json::Value& catalog, int* skippedOut) {
  std::vector<CatalogModel> out;
  if (skippedOut) *skippedOut = 0;
  if (!catalog.isObject()) return out;

  // Iterate providers/models in a deterministic (sorted) order so duplicate
  // resolution is stable regardless of JSON member ordering.
  std::vector<std::string> providers = catalog.getMemberNames();
  std::sort(providers.begin(), providers.end());

  for (const auto& provider : providers) {
    const Json::Value& models = catalog[provider];
    if (!models.isObject()) continue;
    std::vector<std::string> modelIds = models.getMemberNames();
    std::sort(modelIds.begin(), modelIds.end());
    for (const auto& rawId : modelIds) {
      const Json::Value& entry = models[rawId];
      std::string name = entry.isObject() ? normalizeCatalogModelId(rawId) : std::string();
      const Json::Value& cost = entry.isObject() ? entry["cost"] : Json::Value::nullSingleton();
      double inUsd = 0, outUsd = 0;
      if (name.empty() || !cost.isObject() || !costField(cost, "input", inUsd) ||
          !costField(cost, "output", outUsd)) {
        if (skippedOut) (*skippedOut)++;
        continue;
      }
      CatalogModel m;
      m.modelName = name;
      m.inputPerMillionMicros = catalogUsdToMicros(inUsd);
      m.outputPerMillionMicros = catalogUsdToMicros(outUsd);
      double cr = 0, cw = 0;
      if (costField(cost, "cacheRead", cr)) m.cacheReadPerMillionMicros = catalogUsdToMicros(cr);
      if (costField(cost, "cacheWrite", cw)) m.cacheWritePerMillionMicros = catalogUsdToMicros(cw);
      auto found = std::find_if(out.begin(), out.end(),
                                [&](const CatalogModel& x) { return x.modelName == name; });
      if (found == out.end()) {
        m.duplicates = 0;
        m.aliases.push_back(rawId);
        out.push_back(std::move(m));
      } else {
        found->duplicates += 1;
        found->aliases.push_back(rawId);
      }
    }
  }
  std::sort(out.begin(), out.end(),
            [](const CatalogModel& a, const CatalogModel& b) { return a.modelName < b.modelName; });
  return out;
}

} // namespace mr
