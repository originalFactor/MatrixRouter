#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/accounting/pricing.h"

namespace mr {

// One deduplicated model entry derived from a pi.dev catalog.
struct CatalogModel {
  std::string modelName;   // normalized, unique key
  int64_t inputPerMillionMicros = 0;
  int64_t outputPerMillionMicros = 0;
  int64_t cacheReadPerMillionMicros = 0;
  int64_t cacheWritePerMillionMicros = 0;
  int duplicates = 0;      // number of catalog rows folded into this entry
  std::vector<std::string> aliases; // original ids folded in (raw form)
};

// Normalize a catalog model id to the bare model name:
//   openrouter style "*/modelname" or "vendor/modelname" -> "modelname"
//   bedrock style    "*.modelname" or "region.vendor.modelname" -> "modelname"
// Also accepts the literal wildcard-prefixed forms "*/modelname" and
// "*.modelname" and strips them first.
std::string normalizeCatalogModelId(const std::string& rawId);

// Parse a pi.dev catalog payload (provider -> {modelId: {cost{...}}}) into
// deduplicated CatalogModel entries sorted by modelName. Rows whose cost or id
// is missing/invalid are skipped. When duplicate model names disagree on price,
// the first seen row (in sorted provider/model order) wins; later rows are
// counted in `duplicates` and listed in `aliases`.
std::vector<CatalogModel> parsePiCatalog(const Json::Value& catalog, int* skippedOut = nullptr);

// Convert a catalog "per million USD" number to integer micros per million
// tokens (1 USD = 1e6 micros). Negative/invalid values become 0.
int64_t catalogUsdToMicros(double usdPerMillion);

} // namespace mr
