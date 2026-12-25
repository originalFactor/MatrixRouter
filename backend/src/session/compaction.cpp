#include "matrixrouter/session/compaction.h"

#include <algorithm>
#include <set>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

constexpr const char* kCompactionMarker = "matrixrouter.compaction";

size_t utf8CharCount(const std::string& s) {
  size_t count = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0) != 0x80) ++count;
  }
  return count;
}

std::string truncateChars(const std::string& s, size_t maxChars) {
  if (utf8CharCount(s) <= maxChars) return s;
  if (maxChars <= 3) return utf8Truncate(s, maxChars);
  return utf8Truncate(s, maxChars - 3) + "...";
}

std::string joinStrings(const std::vector<std::string>& parts, const std::string& sep) {
  std::string out;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i) out += sep;
    out += parts[i];
  }
  return out;
}

std::string partText(const IRPart& p) {
  if (p.type == "text" || p.type == "refusal") {
    if (!p.text.empty()) return p.text;
    return p.data;
  }
  if (p.type == "image") {
    return p.url.empty() ? "[image]" : "[image " + p.url + "]";
  }
  if (p.type == "audio") return "[audio]";
  if (p.type == "file") {
    return p.fileName.empty() ? "[file]" : "[file " + p.fileName + "]";
  }
  if (p.raw.isObject() && !p.raw.empty()) {
    Json::Value raw = p.raw;
    if (raw["text"].isString()) return raw["text"].asString();
  }
  return "[" + p.type + "]";
}

std::string itemText(const IRItem& item) {
  switch (item.type) {
    case IRItemType::Message: {
      std::vector<std::string> chunks;
      for (const auto& p : item.parts) {
        std::string t = partText(p);
        if (!t.empty()) chunks.push_back(t);
      }
      return joinStrings(chunks, " ");
    }
    case IRItemType::Reasoning: {
      std::string text = item.text;
      if (text.empty()) {
        for (size_t i = 0; i < item.summary.size(); ++i) {
          if (i) text += "\n";
          text += item.summary[i];
        }
      }
      return text;
    }
    case IRItemType::FunctionCall:
    case IRItemType::BuiltinToolCall:
      return item.arguments;
    case IRItemType::FunctionCallOutput:
    case IRItemType::BuiltinToolOutput: {
      if (!item.output.empty()) return item.output;
      std::vector<std::string> chunks;
      for (const auto& p : item.parts) {
        std::string t = partText(p);
        if (!t.empty()) chunks.push_back(t);
      }
      return joinStrings(chunks, " ");
    }
    case IRItemType::Compaction:
      return item.text;
    case IRItemType::Unknown:
      return item.text;
  }
  return "";
}

std::string renderItemLine(const IRItem& item, size_t perItemMaxChars) {
  std::string line;
  switch (item.type) {
    case IRItemType::Message: {
      std::string role = item.role.empty() ? "user" : item.role;
      line = "[" + role + "] " + itemText(item);
      break;
    }
    case IRItemType::Reasoning:
      line = "[reasoning] " + itemText(item);
      break;
    case IRItemType::FunctionCall:
      line = "[assistant tool_call " + (item.name.empty() ? item.toolType : item.name) +
             (item.callId.empty() ? "" : " id=" + item.callId) + "] " + item.arguments;
      break;
    case IRItemType::FunctionCallOutput:
      line = "[tool result" + (item.callId.empty() ? "" : " id=" + item.callId) + "] " +
             itemText(item);
      break;
    case IRItemType::BuiltinToolCall:
      line = "[assistant builtin_tool " +
             (item.name.empty() ? item.toolType : item.name) +
             (item.callId.empty() ? "" : " id=" + item.callId) + "] " + itemText(item);
      break;
    case IRItemType::BuiltinToolOutput:
      line = "[tool builtin_result " + item.toolType +
             (item.callId.empty() ? "" : " id=" + item.callId) + "] " + itemText(item);
      break;
    case IRItemType::Compaction:
      line = "[compaction] " + itemText(item);
      break;
    case IRItemType::Unknown:
      line = "[unknown" + (item.toolType.empty() ? "" : " " + item.toolType) + "] " +
             itemText(item);
      break;
  }
  // Collapse newlines so each item occupies one logical transcript line.
  for (char& c : line) {
    if (c == '\n' || c == '\r') c = ' ';
  }
  return truncateChars(line, perItemMaxChars);
}

Json::Value normalizePartJson(const IRPart& p) {
  Json::Value v(Json::objectValue);
  v["type"] = p.type;
  if (!p.text.empty()) v["text"] = p.text;
  if (!p.url.empty()) v["url"] = p.url;
  if (!p.mediaType.empty()) v["media_type"] = p.mediaType;
  if (!p.data.empty()) v["data"] = p.data;
  if (!p.detail.empty()) v["detail"] = p.detail;
  if (!p.fileName.empty()) v["file_name"] = p.fileName;
  if (!p.fileId.empty()) v["file_id"] = p.fileId;
  if (!p.audioFormat.empty()) v["audio_format"] = p.audioFormat;
  return v;
}

bool isVolatileKey(const std::string& key) {
  static const std::set<std::string> kVolatile = {
      "id",          "call_id",     "item_id",     "response_id", "created_at",
      "created_at_ms", "timestamp", "ts",           "sequence_number", "status",
      "signature",   "cache_control"};
  return kVolatile.count(key) != 0;
}

Json::Value normalizeRawJson(const Json::Value& value, int depth = 0) {
  if (depth > 16) return Json::Value(Json::nullValue);
  if (value.isObject()) {
    Json::Value out(Json::objectValue);
    for (const auto& name : value.getMemberNames()) {
      if (isVolatileKey(name)) continue;
      out[name] = normalizeRawJson(value[name], depth + 1);
    }
    return out;
  }
  if (value.isArray()) {
    Json::Value out(Json::arrayValue);
    for (const auto& item : value) out.append(normalizeRawJson(item, depth + 1));
    return out;
  }
  return value;
}

Json::Value normalizeItemJson(const IRItem& item) {
  Json::Value v(Json::objectValue);
  v["type"] = irItemTypeName(item.type);
  switch (item.type) {
    case IRItemType::Message: {
      v["role"] = item.role.empty() ? "user" : item.role;
      Json::Value parts(Json::arrayValue);
      for (const auto& p : item.parts) parts.append(normalizePartJson(p));
      v["parts"] = parts;
      break;
    }
    case IRItemType::Reasoning: {
      if (!item.text.empty()) v["text"] = item.text;
      if (!item.summary.empty()) {
        Json::Value summary(Json::arrayValue);
        for (const auto& s : item.summary) summary.append(s);
        v["summary"] = summary;
      }
      break;
    }
    case IRItemType::FunctionCall:
    case IRItemType::BuiltinToolCall: {
      if (!item.toolType.empty()) v["tool_type"] = item.toolType;
      if (!item.name.empty()) v["name"] = item.name;
      if (!item.arguments.empty()) v["arguments"] = item.arguments;
      if (!item.text.empty()) v["text"] = item.text;
      if (!item.raw.isNull() && !item.raw.empty()) {
        v["raw"] = normalizeRawJson(item.raw);
      }
      break;
    }
    case IRItemType::FunctionCallOutput:
    case IRItemType::BuiltinToolOutput: {
      if (!item.toolType.empty()) v["tool_type"] = item.toolType;
      if (!item.output.empty()) v["output"] = item.output;
      if (!item.text.empty()) v["text"] = item.text;
      if (item.isError) v["is_error"] = true;
      Json::Value parts(Json::arrayValue);
      for (const auto& p : item.parts) parts.append(normalizePartJson(p));
      if (!parts.empty()) v["parts"] = parts;
      if (!item.raw.isNull() && !item.raw.empty()) {
        v["raw"] = normalizeRawJson(item.raw);
      }
      break;
    }
    case IRItemType::Compaction: {
      if (!item.encryptedContent.empty()) v["encrypted_content"] = item.encryptedContent;
      if (!item.text.empty()) v["text"] = item.text;
      if (item.encryptedContent.empty() && !item.raw.isNull() && !item.raw.empty()) {
        v["raw"] = normalizeRawJson(item.raw);
      }
      break;
    }
    case IRItemType::Unknown: {
      if (!item.toolType.empty()) v["tool_type"] = item.toolType;
      if (!item.text.empty()) v["text"] = item.text;
      if (!item.raw.isNull() && !item.raw.empty()) {
        v["raw"] = normalizeRawJson(item.raw);
      }
      break;
    }
  }
  return v;
}

bool isToolPairItem(const IRItem& item) {
  return item.type == IRItemType::FunctionCall ||
         item.type == IRItemType::FunctionCallOutput ||
         item.type == IRItemType::BuiltinToolCall ||
         item.type == IRItemType::BuiltinToolOutput;
}

std::string callIdOf(const IRItem& item) {
  if (!isToolPairItem(item)) return "";
  if (!item.callId.empty()) return item.callId;
  return item.id;
}

bool isBoundarySafe(const std::vector<IRItem>& items, size_t cut) {
  if (cut == 0 || cut >= items.size()) return true;
  std::set<std::string> prefixCalls;
  std::set<std::string> prefixResults;
  std::set<std::string> suffixCalls;
  std::set<std::string> suffixResults;
  for (size_t i = 0; i < items.size(); ++i) {
    std::string id = callIdOf(items[i]);
    if (id.empty()) continue;
    bool call = items[i].type == IRItemType::FunctionCall ||
                items[i].type == IRItemType::BuiltinToolCall;
    auto& set = i < cut ? (call ? prefixCalls : prefixResults)
                        : (call ? suffixCalls : suffixResults);
    set.insert(id);
  }
  // A pair is unsafe if its call and result straddle the boundary in either
  // direction.
  for (const auto& id : prefixCalls) {
    if (suffixResults.count(id)) {
      // Only unsafe if the matching result is not already in the prefix.
      if (!prefixResults.count(id)) return false;
    }
  }
  for (const auto& id : suffixCalls) {
    if (prefixResults.count(id) && !suffixResults.count(id)) return false;
  }
  return true;
}

} // namespace

std::string compactionLevelName(CompactionLevel level) {
  switch (level) {
    case CompactionLevel::NativeTrigger:
      return "native_trigger";
    case CompactionLevel::CompactEndpoint:
      return "compact_endpoint";
    case CompactionLevel::Summary:
      return "summary";
    case CompactionLevel::Pack:
      return "pack";
    case CompactionLevel::None:
      return "none";
  }
  return "none";
}

CompactionLevel parseCompactionLevel(const std::string& name) {
  if (name == "native_trigger") return CompactionLevel::NativeTrigger;
  if (name == "compact_endpoint") return CompactionLevel::CompactEndpoint;
  if (name == "summary") return CompactionLevel::Summary;
  if (name == "pack") return CompactionLevel::Pack;
  return CompactionLevel::None;
}

int countContextItems(const std::vector<IRItem>& items) {
  return static_cast<int>(items.size());
}

bool shouldCompactContext(const std::vector<IRItem>& items, const CompactionConfig& cfg) {
  return countContextItems(items) > cfg.max_items;
}

int chooseCompactionCut(const std::vector<IRItem>& items, int keepRecentItems) {
  if (items.size() <= 1) return 0;
  int keep = std::max(0, keepRecentItems);
  if (keep >= static_cast<int>(items.size())) keep = static_cast<int>(items.size()) - 1;
  size_t cut = items.size() - static_cast<size_t>(keep);
  if (cut < 2) cut = std::min<size_t>(2, items.size());
  while (cut < items.size() && !isBoundarySafe(items, cut)) ++cut;
  return static_cast<int>(cut);
}

Json::Value canonicalizeIRItem(const IRItem& item) { return normalizeItemJson(item); }

std::string canonicalItemJson(const IRItem& item) {
  return dumpJson(canonicalizeIRItem(item));
}

std::string hashItemPrefix(const std::vector<IRItem>& items, size_t count) {
  std::string data = "matrixrouter-prefix-v1\n";
  size_t n = std::min(count, items.size());
  for (size_t i = 0; i < n; ++i) {
    data += canonicalItemJson(items[i]);
    data += "\n";
  }
  return sha256Hex(data);
}

std::string renderItemsTranscript(const std::vector<IRItem>& items, int itemMaxChars,
                                  int totalMaxChars) {
  size_t perItem = itemMaxChars > 0 ? static_cast<size_t>(itemMaxChars) : static_cast<size_t>(400);
  size_t budget = totalMaxChars > 0 ? static_cast<size_t>(totalMaxChars) : static_cast<size_t>(-1);
  std::string out;
  for (const auto& item : items) {
    std::string line = renderItemLine(item, perItem);
    if (line.empty()) continue;
    if (!out.empty()) {
      if (utf8CharCount(out) + 1 > budget) break;
      out += "\n";
    }
    if (utf8CharCount(out) + utf8CharCount(line) > budget) {
      size_t remaining = budget > utf8CharCount(out) ? budget - utf8CharCount(out) : 0;
      if (remaining > 0) out += truncateChars(line, remaining);
      break;
    }
    out += line;
  }
  return out;
}

std::optional<IRItem> packItems(const std::vector<IRItem>& items, const CompactionConfig& cfg) {
  if (items.empty()) return std::nullopt;
  const size_t perItem = static_cast<size_t>(std::max(16, cfg.pack_item_max_chars));
  const size_t totalBudget = static_cast<size_t>(std::max(64, cfg.pack_total_max_chars));
  const std::string header = "[Gateway compacted summary of earlier conversation]";

  std::vector<std::string> lines;
  lines.reserve(items.size());
  for (const auto& item : items) lines.push_back(renderItemLine(item, perItem));

  // Group tool calls with their matching results so packing never includes one
  // without the other.
  std::map<std::string, std::vector<size_t>> toolGroups;
  for (size_t i = 0; i < items.size(); ++i) {
    std::string id = callIdOf(items[i]);
    if (!id.empty()) toolGroups[id].push_back(i);
  }
  struct Unit {
    std::vector<size_t> indices;
    size_t chars = 0;
  };
  std::vector<Unit> units;
  std::vector<bool> used(items.size(), false);
  for (size_t i = 0; i < items.size(); ++i) {
    if (used[i]) continue;
    Unit unit;
    std::string id = callIdOf(items[i]);
    if (!id.empty()) {
      for (size_t idx : toolGroups[id]) {
        if (used[idx]) continue;
        used[idx] = true;
        unit.indices.push_back(idx);
        unit.chars += utf8CharCount(lines[idx]) + 1;
      }
    } else {
      used[i] = true;
      unit.indices.push_back(i);
      unit.chars += utf8CharCount(lines[i]) + 1;
    }
    if (unit.chars > 0) --unit.chars;
    units.push_back(std::move(unit));
  }

  if (utf8CharCount(header) >= totalBudget) {
    return makeCompactedTextItem(truncateChars(header, totalBudget));
  }

  // Fill from the newest units backwards so the most recent context survives
  // when the segment is too large for the total budget.
  size_t remaining = totalBudget - utf8CharCount(header) - 1; // newline after header
  std::vector<bool> selected(units.size(), false);
  for (size_t ui = units.size(); ui > 0; --ui) {
    const Unit& unit = units[ui - 1];
    size_t cost = unit.chars + 1; // separator newline
    if (cost <= remaining) {
      selected[ui - 1] = true;
      remaining -= cost;
    }
  }

  std::vector<size_t> selectedIndices;
  for (size_t ui = 0; ui < units.size(); ++ui) {
    if (!selected[ui]) continue;
    for (size_t idx : units[ui].indices) selectedIndices.push_back(idx);
  }
  std::sort(selectedIndices.begin(), selectedIndices.end());

  std::string out = header;
  if (!selectedIndices.empty()) {
    out += "\n";
    for (size_t k = 0; k < selectedIndices.size(); ++k) {
      if (k) out += "\n";
      out += lines[selectedIndices[k]];
    }
  }
  if (utf8CharCount(out) > totalBudget) out = truncateChars(out, totalBudget);
  return makeCompactedTextItem(out);
}

void markCompactedItem(IRItem& item) {
  item.ext[kCompactionMarker] = Json::Value(true);
}

bool isCompactedItem(const IRItem& item) {
  if (item.type == IRItemType::Compaction) return true;
  auto it = item.ext.find(kCompactionMarker);
  return it != item.ext.end() && it->second.isBool() && it->second.asBool();
}

IRItem makeCompactedTextItem(const std::string& text) {
  IRItem item;
  item.type = IRItemType::Message;
  item.role = "user";
  IRPart p;
  p.type = "text";
  p.text = text;
  item.parts.push_back(std::move(p));
  markCompactedItem(item);
  return item;
}

SegmentCompressionResult compressSegment(const std::vector<IRItem>& items,
                                         const CompactionConfig& cfg,
                                         bool responsesLevelsAllowed,
                                         const CompactionOperators& ops) {
  SegmentCompressionResult result;
  if (items.size() < 2) {
    result.warning = "compaction segment has fewer than 2 items";
    return result;
  }
  std::vector<std::string> failures;

  auto tryLevel = [&](CompactionLevel level, bool enabled,
                      const std::function<std::optional<IRItem>(
                          const std::vector<IRItem>&)>& op) -> bool {
    if (!enabled || !op) return false;
    try {
      std::optional<IRItem> produced = op(items);
      if (!produced.has_value()) {
        failures.push_back(compactionLevelName(level));
        return false;
      }
      IRItem item = std::move(*produced);
      if (item.type == IRItemType::Compaction && item.text.empty()) {
        // Keep a readable textual fallback so non-Responses upstreams can
        // degrade the compaction item to a summary text item later.
        std::string fallback =
            renderItemsTranscript(items, std::max(16, cfg.pack_item_max_chars),
                                  std::max(64, cfg.pack_total_max_chars));
        if (fallback.empty()) fallback = "[Earlier conversation was compacted]";
        item.text = fallback;
      }
      markCompactedItem(item);
      result.ok = true;
      result.level = level;
      result.item = std::move(item);
      return true;
    } catch (const std::exception&) {
      failures.push_back(compactionLevelName(level));
      return false;
    }
  };

  if (responsesLevelsAllowed &&
      tryLevel(CompactionLevel::NativeTrigger, cfg.native_trigger_enabled,
               ops.nativeTrigger)) {
    return result;
  }
  if (responsesLevelsAllowed &&
      tryLevel(CompactionLevel::CompactEndpoint, cfg.compact_endpoint_enabled,
               ops.compactEndpoint)) {
    return result;
  }
  if (tryLevel(CompactionLevel::Summary, cfg.summary_enabled, ops.summary)) {
    return result;
  }
  if (cfg.pack_enabled) {
    auto packed = packItems(items, cfg);
    if (packed.has_value()) {
      result.ok = true;
      result.level = CompactionLevel::Pack;
      result.item = std::move(*packed);
      return result;
    }
    failures.push_back("pack");
  }

  result.ok = false;
  result.warning = "all compaction levels failed";
  if (!failures.empty()) {
    result.warning += " (failed: ";
    for (size_t i = 0; i < failures.size(); ++i) {
      if (i) result.warning += ", ";
      result.warning += failures[i];
    }
    result.warning += ")";
  }
  return result;
}

std::optional<CompactionCacheEntry> CompactionCacheStore::get(
    const std::string& userId, const std::string& sessionId, const std::string& nowIsoValue) {
  auto row = db_.queryOne(
      "SELECT * FROM session_compaction_cache WHERE user_id = ? AND session_id = ? "
      "AND expires_at > ?",
      {SqlValue::text(userId), SqlValue::text(sessionId), SqlValue::text(nowIsoValue)});
  if (!row) return std::nullopt;
  Json::Value parsed;
  if (!tryParseJson(rowText(*row, "compressed_item_json"), parsed)) return std::nullopt;
  CompactionCacheEntry e;
  e.userId = rowText(*row, "user_id");
  e.sessionId = rowText(*row, "session_id");
  e.replacedCount = static_cast<int>(rowInt(*row, "replaced_count"));
  e.prefixHash = rowText(*row, "prefix_hash");
  e.compressedItem = irItemFromJson(parsed);
  e.level = rowText(*row, "level");
  e.createdAt = rowText(*row, "created_at");
  e.updatedAt = rowText(*row, "updated_at");
  e.expiresAt = rowText(*row, "expires_at");
  if (e.replacedCount <= 0 || e.prefixHash.empty()) return std::nullopt;
  return e;
}

bool CompactionCacheStore::upsert(const std::string& userId, const std::string& sessionId,
                                  int replacedCount, const std::string& prefixHash,
                                  const IRItem& compressedItem, const std::string& level,
                                  int ttlHours) {
  if (replacedCount <= 0 || prefixHash.empty() || ttlHours <= 0) return false;
  auto owner = db_.queryOne("SELECT user_id FROM sessions WHERE id = ?",
                            {SqlValue::text(sessionId)});
  if (!owner || rowText(*owner, "user_id") != userId) return false;
  std::string now = nowIso();
  std::string expires = isoAfterHours(ttlHours);
  db_.execute(
      "INSERT INTO session_compaction_cache(user_id, session_id, replaced_count, prefix_hash, "
      "compressed_item_json, level, created_at, updated_at, expires_at) "
      "VALUES(?,?,?,?,?,?,?,?,?) "
      "ON CONFLICT(user_id, session_id) DO UPDATE SET "
      "replaced_count = excluded.replaced_count, prefix_hash = excluded.prefix_hash, "
      "compressed_item_json = excluded.compressed_item_json, level = excluded.level, "
      "created_at = excluded.created_at, updated_at = excluded.updated_at, "
      "expires_at = excluded.expires_at",
      {SqlValue::text(userId), SqlValue::text(sessionId), SqlValue::integer(replacedCount),
       SqlValue::text(prefixHash), SqlValue::text(dumpJson(irItemToJson(compressedItem))),
       SqlValue::text(level), SqlValue::text(now), SqlValue::text(now),
       SqlValue::text(expires)});
  return true;
}

bool CompactionCacheStore::remove(const std::string& userId, const std::string& sessionId) {
  return db_.execute(
             "DELETE FROM session_compaction_cache WHERE user_id = ? AND session_id = ?",
             {SqlValue::text(userId), SqlValue::text(sessionId)}) > 0;
}

int CompactionCacheStore::cleanupExpired(const std::string& nowIsoValue) {
  return static_cast<int>(db_.execute(
      "DELETE FROM session_compaction_cache WHERE expires_at <= ?",
      {SqlValue::text(nowIsoValue)}));
}

void applyCompactionOverrides(CompactionConfig& cfg, const Json::Value& templateCaps,
                              const Json::Value& accountConfig) {
  auto applyOne = [&](const Json::Value& obj) {
    if (!obj.isObject()) return;
    const Json::Value* source = &obj;
    Json::Value nested;
    if (obj["compaction"].isObject()) {
      nested = obj["compaction"];
      source = &nested;
    }
    std::optional<int> maxItems;
    std::optional<int> keepRecent;
    if (source->isMember("max_items") && (*source)["max_items"].isIntegral()) {
      maxItems = static_cast<int>((*source)["max_items"].asInt64());
    } else if (obj.isMember("compaction_max_items") && obj["compaction_max_items"].isIntegral()) {
      maxItems = static_cast<int>(obj["compaction_max_items"].asInt64());
    }
    if (source->isMember("keep_recent_items") && (*source)["keep_recent_items"].isIntegral()) {
      keepRecent = static_cast<int>((*source)["keep_recent_items"].asInt64());
    } else if (obj.isMember("compaction_keep_recent_items") &&
               obj["compaction_keep_recent_items"].isIntegral()) {
      keepRecent = static_cast<int>(obj["compaction_keep_recent_items"].asInt64());
    }
    if (maxItems.has_value() && *maxItems >= 2) cfg.max_items = *maxItems;
    if (keepRecent.has_value() && *keepRecent >= 0) cfg.keep_recent_items = *keepRecent;
    if (cfg.keep_recent_items >= cfg.max_items) {
      cfg.keep_recent_items = std::max(0, cfg.max_items - 1);
    }
  };
  applyOne(templateCaps);
  applyOne(accountConfig);
}

std::string deriveStatelessSessionId(const std::string& userId, const std::string& model,
                                     const std::vector<IRItem>& input,
                                     const std::map<std::string, std::string>& headers,
                                     std::string* kind) {
  static const char* kHeaderPriority[] = {
      "x-session-id", "session-id", "x-thread-id", "thread-id",
      "x-conversation-id", "conversation-id"};
  std::string material;
  for (const char* name : kHeaderPriority) {
    auto it = headers.find(name);
    if (it != headers.end() && !trim(it->second).empty()) {
      material = std::string("header|") + name + "|" + trim(it->second);
      if (kind) *kind = "header";
      break;
    }
  }
  if (material.empty()) {
    material = "first|" + model + "|";
    if (!input.empty()) material += canonicalItemJson(input.front());
    if (kind) *kind = "first_message";
  }
  return "st_" + sha256Hex("matrixrouter-stateless-session-v1|" + userId + "|" + material);
}

CompactionPlanResult planAndApplyCompaction(
    const std::vector<IRItem>& originalItems,
    const std::optional<CompactionCacheEntry>& cache, const CompactionConfig& cfg,
    bool responsesLevelsAllowed, const CompactionOperators& ops, int maxRounds) {
  CompactionPlanResult result;
  result.beforeItems = countContextItems(originalItems);
  result.items = originalItems;
  result.afterItems = result.beforeItems;
  if (originalItems.empty()) return result;

  bool hit = false;
  std::vector<IRItem> working;
  int covered = 0; // number of originalItems represented by working[0]
  bool hasPrefixCompressed = false;
  if (cache.has_value() && cache->replacedCount > 0 &&
      static_cast<size_t>(cache->replacedCount) < originalItems.size()) {
    size_t n = static_cast<size_t>(cache->replacedCount);
    std::string actualHash = hashItemPrefix(originalItems, n);
    if (constantTimeEquals(actualHash, cache->prefixHash)) {
      hit = true;
      result.cacheHit = true;
      result.replacedCount = cache->replacedCount;
      result.prefixHash = cache->prefixHash;
      result.lastLevel = parseCompactionLevel(cache->level);
      working.reserve(originalItems.size() - n + 1);
      working.push_back(cache->compressedItem);
      working.insert(working.end(), originalItems.begin() + static_cast<std::ptrdiff_t>(n),
                     originalItems.end());
      covered = static_cast<int>(n);
      hasPrefixCompressed = true;
    }
  }

  if (!hit) {
    if (originalItems.size() <= static_cast<size_t>(cfg.max_items)) {
      return result;
    }
    working = originalItems;
  } else if (working.size() <= static_cast<size_t>(cfg.max_items)) {
    result.items = std::move(working);
    result.afterItems = countContextItems(result.items);
    return result;
  }

  const int effectiveKeep =
      std::max(0, std::min(cfg.keep_recent_items, std::max(0, cfg.max_items - 1)));
  const int roundLimit = maxRounds > 0 ? maxRounds : std::max(1, cfg.max_rounds);
  IRItem finalCompressedItem;
  CompactionLevel lastLevel = result.lastLevel;
  int rounds = 0;
  bool anyCompressed = false;

  while (working.size() > static_cast<size_t>(cfg.max_items)) {
    if (rounds >= roundLimit) break;
    int need = static_cast<int>(working.size()) - cfg.max_items;
    int remainingRounds = roundLimit - rounds;
    size_t cut = working.size() - static_cast<size_t>(effectiveKeep);
    if (cut < 2) cut = std::min<size_t>(2, working.size());
    size_t chunk = std::min<size_t>(cut, static_cast<size_t>(std::max(2, cfg.max_items)));
    size_t minChunk =
        static_cast<size_t>((need + remainingRounds - 1) / remainingRounds) + 1;
    if (minChunk > chunk) chunk = std::min(cut, minChunk);
    if (chunk < 2) chunk = std::min<size_t>(working.size(), 2);
    while (chunk < working.size() && !isBoundarySafe(working, chunk)) ++chunk;
    if (chunk > working.size()) chunk = working.size();
    if (chunk < 2) break;

    std::vector<IRItem> segment(working.begin(),
                                working.begin() + static_cast<std::ptrdiff_t>(chunk));
    SegmentCompressionResult seg =
        compressSegment(segment, cfg, responsesLevelsAllowed, ops);
    ++rounds;
    result.rounds = rounds;
    if (!seg.ok) {
      result.failOpen = true;
      result.rebuilt = false;
      result.cacheUpdate.reset();
      result.items = originalItems;
      result.afterItems = countContextItems(originalItems);
      result.warning = seg.warning.empty() ? "all compaction levels failed" : seg.warning;
      return result;
    }
    std::vector<IRItem> nextWorking;
    nextWorking.reserve(working.size() - chunk + 1);
    nextWorking.push_back(seg.item);
    nextWorking.insert(nextWorking.end(),
                       working.begin() + static_cast<std::ptrdiff_t>(chunk), working.end());
    working = std::move(nextWorking);
    if (hasPrefixCompressed) {
      covered += static_cast<int>(chunk) - 1;
    } else {
      covered = static_cast<int>(chunk);
    }
    hasPrefixCompressed = true;
    anyCompressed = true;
    lastLevel = seg.level;
    finalCompressedItem = std::move(seg.item);
  }

  if (working.size() > static_cast<size_t>(cfg.max_items)) {
    // Cost guard: round cap reached. Compress the remaining prefix with the
    // local pack fallback (one call, no network) to guarantee the item count
    // bound and termination.
    size_t cut = working.size() - static_cast<size_t>(effectiveKeep);
    if (cut < 2) cut = std::min<size_t>(2, working.size());
    while (cut < working.size() && !isBoundarySafe(working, cut)) ++cut;
    std::vector<IRItem> segment(working.begin(),
                                working.begin() + static_cast<std::ptrdiff_t>(cut));
    auto packed = packItems(segment, cfg);
    if (!packed.has_value()) {
      result.failOpen = true;
      result.rebuilt = false;
      result.cacheUpdate.reset();
      result.items = originalItems;
      result.afterItems = countContextItems(originalItems);
      result.warning = "round limit reached and pack fallback failed";
      return result;
    }
    std::vector<IRItem> nextWorking;
    nextWorking.reserve(working.size() - cut + 1);
    nextWorking.push_back(*packed);
    nextWorking.insert(nextWorking.end(),
                       working.begin() + static_cast<std::ptrdiff_t>(cut), working.end());
    working = std::move(nextWorking);
    if (hasPrefixCompressed) {
      covered += static_cast<int>(cut) - 1;
    } else {
      covered = static_cast<int>(cut);
    }
    hasPrefixCompressed = true;
    anyCompressed = true;
    lastLevel = CompactionLevel::Pack;
    finalCompressedItem = std::move(*packed);
    if (result.warning.empty()) result.warning = "round limit reached; pack fallback used";
  }

  result.items = std::move(working);
  result.afterItems = countContextItems(result.items);
  result.lastLevel = lastLevel;
  result.rebuilt = anyCompressed;
  if (anyCompressed && !result.items.empty()) {
    CompactionCacheEntry update;
    update.replacedCount = covered;
    update.prefixHash = hashItemPrefix(originalItems, static_cast<size_t>(covered));
    update.compressedItem = finalCompressedItem;
    update.level = compactionLevelName(lastLevel);
    result.replacedCount = update.replacedCount;
    result.prefixHash = update.prefixHash;
    result.cacheUpdate = std::move(update);
  }
  return result;
}

} // namespace mr
