#include "matrixrouter/session/compaction.h"

#include <algorithm>
#include <set>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

constexpr const char* kCompactionMarker = "matrixrouter.compaction";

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

std::string renderItemLine(const IRItem& item) {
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
  return line;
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

// A boundary inside any call/result span would split the tool exchange.
std::vector<bool> safeBoundaries(const std::vector<IRItem>& items) {
  std::map<std::string, size_t> last;
  for (size_t i = 0; i < items.size(); ++i) {
    auto id = callIdOf(items[i]);
    if (!id.empty()) last[id] = i;
  }
  std::vector<bool> safe(items.size() + 1, true);
  size_t end = 0;
  for (size_t i = 0; i < items.size(); ++i) {
    auto id = callIdOf(items[i]);
    if (!id.empty()) end = std::max(end, last.at(id));
    safe[i + 1] = i >= end;
  }
  return safe;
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

int chooseCompactionCut(const std::vector<IRItem>& items, const CompactionConfig& cfg) {
  const int count = countContextItems(items);
  if (count < 2) return 0;
  const auto budget = [&](double ratio) {
    return std::max(1, static_cast<int>(cfg.max_items * ratio));
  };
  // Reserve one slot for the compressed prefix. Prefer whole user turns.
  const auto safe = safeBoundaries(items);
  const int target = budget(cfg.target_ratio);
  const int last = count - (items.back().role == "user" ? 1 : 0);
  int whole = 0;
  int partial = 0;
  for (int i = std::max(2, count + 1 - cfg.max_items); i <= last && i < count; ++i) {
    const bool user = items[i].role == "user";
    const bool afterTool = items[i - 1].type == IRItemType::FunctionCallOutput ||
                           items[i - 1].type == IRItemType::BuiltinToolOutput;
    if ((!user && !afterTool) || !safe[i]) continue;
    if (user && count - i + 1 <= target) {
      whole = i;
      break;
    }
    if (afterTool && !partial && count - i + 1 <= target) partial = i;
    if (user) whole = i;
  }
  int cut = whole;
  if (partial && (!whole || count - whole + 1 > target)) cut = partial;
  if (!cut) {
    cut = std::clamp(count + 1 - target, 2, count);
    cut = std::min(cut, last);
    while (cut < last && !safe[cut]) ++cut;
  }
  if (cfg.max_ratio && count - cut + 1 > budget(*cfg.max_ratio)) cut = last;
  if (cut < 2 || !safe[cut]) return 0;
  return cut;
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

std::string renderItemsTranscript(const std::vector<IRItem>& items) {
  std::string out;
  for (const auto& item : items) {
    auto line = renderItemLine(item);
    if (line.empty()) continue;
    if (!out.empty()) out += "\n";
    out += line;
  }
  return out;
}

std::optional<IRItem> packItems(const std::vector<IRItem>& items) {
  if (items.empty()) return std::nullopt;
  return makeCompactedTextItem("[Gateway compacted summary of earlier conversation]\n" +
                               renderItemsTranscript(items));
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
        std::string fallback = renderItemsTranscript(items);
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
    auto packed = packItems(items);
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
    bool responsesLevelsAllowed, const CompactionOperators& ops) {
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

  const int cut = chooseCompactionCut(working, cfg);
  if (cut < 2) {
    result.failOpen = true;
    result.warning = "no safe compaction boundary";
    return result;
  }
  std::vector<IRItem> prefix(working.begin(), working.begin() + cut);
  auto segment = compressSegment(prefix, cfg, responsesLevelsAllowed, ops);
  if (!segment.ok) {
    result.failOpen = true;
    result.warning = segment.warning;
    return result;
  }
  result.items.clear();
  result.items.push_back(segment.item);
  result.items.insert(result.items.end(), working.begin() + cut, working.end());
  result.afterItems = countContextItems(result.items);
  result.lastLevel = segment.level;
  result.rebuilt = true;
  result.replacedCount = hasPrefixCompressed ? covered + cut - 1 : cut;
  result.prefixHash = hashItemPrefix(originalItems, result.replacedCount);
  CompactionCacheEntry update;
  update.replacedCount = result.replacedCount;
  update.prefixHash = result.prefixHash;
  update.compressedItem = std::move(segment.item);
  update.level = compactionLevelName(result.lastLevel);
  result.cacheUpdate = std::move(update);
  return result;
}

} // namespace mr
