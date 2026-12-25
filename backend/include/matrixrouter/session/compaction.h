#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <json/json.h>

#include "matrixrouter/core/config.h"
#include "matrixrouter/persistence/db.h"
#include "matrixrouter/protocol/ir.h"

namespace mr {

// Auto-compaction level in fixed priority order a -> b -> c -> d.
enum class CompactionLevel { None, NativeTrigger, CompactEndpoint, Summary, Pack };

std::string compactionLevelName(CompactionLevel level);
CompactionLevel parseCompactionLevel(const std::string& name);

// ---------------------------------------------------------------------------
// Trigger: item-count based only.
//
// The context is the ordered IR input item list sent upstream (message items,
// reasoning items, tool calls, tool results, builtin tool items, compaction
// items, unknown items). Every IR item counts as one regardless of its type or
// byte size. Instructions and tool definitions are not input items.
// ---------------------------------------------------------------------------
int countContextItems(const std::vector<IRItem>& items);
bool shouldCompactContext(const std::vector<IRItem>& items, const CompactionConfig& cfg);

// Prefer whole turns near the target and never split a tool pair.
int chooseCompactionCut(const std::vector<IRItem>& items, const CompactionConfig& cfg);

// ---------------------------------------------------------------------------
// Canonical prefix hashing (IR normalized serialization + SHA-256).
// Volatile fields (ids, call ids, timestamps, signatures, cache_control) are
// omitted; semantic content is serialized with sorted keys.
// ---------------------------------------------------------------------------
Json::Value canonicalizeIRItem(const IRItem& item);
std::string canonicalItemJson(const IRItem& item);
std::string hashItemPrefix(const std::vector<IRItem>& items, size_t count);

// ---------------------------------------------------------------------------
// Pack fallback / transcript helpers.
// ---------------------------------------------------------------------------
std::string renderItemsTranscript(const std::vector<IRItem>& items);
std::optional<IRItem> packItems(const std::vector<IRItem>& items);

// ---------------------------------------------------------------------------
// Compression chain a -> b -> c -> d.
// ---------------------------------------------------------------------------
struct CompactionOperators {
  // Level a: Responses-native compaction trigger.
  std::function<std::optional<IRItem>(const std::vector<IRItem>&)> nativeTrigger;
  // Level b: upstream /responses/compact endpoint.
  std::function<std::optional<IRItem>(const std::vector<IRItem>&)> compactEndpoint;
  // Level c: summary model call.
  std::function<std::optional<IRItem>(const std::vector<IRItem>&)> summary;
};

struct SegmentCompressionResult {
  bool ok = false;
  CompactionLevel level = CompactionLevel::None;
  IRItem item;
  std::string warning;
};

SegmentCompressionResult compressSegment(const std::vector<IRItem>& items,
                                         const CompactionConfig& cfg,
                                         bool responsesLevelsAllowed,
                                         const CompactionOperators& ops);

void markCompactedItem(IRItem& item);
bool isCompactedItem(const IRItem& item);
IRItem makeCompactedTextItem(const std::string& text);

// ---------------------------------------------------------------------------
// Persistent cache: one last compaction cache entry per (user_id, session_id).
// ---------------------------------------------------------------------------
struct CompactionCacheEntry {
  std::string userId;
  std::string sessionId;
  int replacedCount = 0;       // n leading context items replaced
  std::string prefixHash;      // hashItemPrefix(items, n)
  IRItem compressedItem;       // single replacement item
  std::string level;           // level that produced compressedItem
  std::string createdAt;
  std::string updatedAt;
  std::string expiresAt;
};

class CompactionCacheStore {
 public:
  explicit CompactionCacheStore(SqliteDb& db) : db_(db) {}

  // Returns an unexpired entry owned by userId. Cross-user lookups return
  // nullopt even if a caller guesses another user's session id.
  std::optional<CompactionCacheEntry> get(const std::string& userId,
                                          const std::string& sessionId,
                                          const std::string& nowIsoValue);
  // Overwrites the single row for (userId, sessionId). Returns false when the
  // session does not exist or belongs to another user.
  bool upsert(const std::string& userId, const std::string& sessionId, int replacedCount,
              const std::string& prefixHash, const IRItem& compressedItem,
              const std::string& level, int ttlHours);
  bool remove(const std::string& userId, const std::string& sessionId);
  int cleanupExpired(const std::string& nowIsoValue);

 private:
  SqliteDb& db_;
};

// ---------------------------------------------------------------------------
// Sliding-window planner with cache hit/miss handling.
// ---------------------------------------------------------------------------
struct CompactionPlanResult {
  std::vector<IRItem> items;   // effective context items sent upstream
  bool cacheHit = false;
  bool rebuilt = false;
  bool failOpen = false;
  int beforeItems = 0;
  int afterItems = 0;
  int replacedCount = 0;
  std::string prefixHash;
  std::optional<CompactionCacheEntry> cacheUpdate;
  CompactionLevel lastLevel = CompactionLevel::None;
  std::string warning;
};

// Cache hit condition: originalItems.size() > cache.replacedCount and the
// prefix hash matches. On hit, [compressedItem] + remaining items is used; if
// still above maxItems the prefix is compressed again and a fresh cache entry
// is returned in cacheUpdate. A rebuild compresses one safe prefix. If all
// levels fail, the original items are returned with failOpen=true.
CompactionPlanResult planAndApplyCompaction(
    const std::vector<IRItem>& originalItems,
    const std::optional<CompactionCacheEntry>& cache, const CompactionConfig& cfg,
    bool responsesLevelsAllowed, const CompactionOperators& ops);

// Stateless session derivation. Prefers client headers
// (x-session-id, session-id, x-thread-id, thread-id, x-conversation-id,
// conversation-id); otherwise hashes user id + model + canonical first item.
// The result is "st_" + sha256Hex(...) and includes the user id, preventing
// cross-user collisions.
std::string deriveStatelessSessionId(const std::string& userId, const std::string& model,
                                     const std::vector<IRItem>& input,
                                     const std::map<std::string, std::string>& headers,
                                     std::string* kind = nullptr);

} // namespace mr
