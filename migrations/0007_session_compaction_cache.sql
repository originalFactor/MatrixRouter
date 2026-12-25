-- Persistent per-session compaction cache (migration 0007).
-- Idempotent: safe to re-run on an existing database.
-- A session keeps at most one cache row (last compaction), keyed by
-- (user_id, session_id) so cache lookups cannot cross users.

CREATE TABLE IF NOT EXISTS session_compaction_cache (
  user_id TEXT NOT NULL,
  session_id TEXT NOT NULL,
  replaced_count INTEGER NOT NULL CHECK(replaced_count > 0),
  prefix_hash TEXT NOT NULL,
  compressed_item_json TEXT NOT NULL,
  level TEXT NOT NULL DEFAULT '',
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  expires_at TEXT NOT NULL,
  PRIMARY KEY (user_id, session_id),
  FOREIGN KEY (session_id) REFERENCES sessions(id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_session_compaction_cache_expires
  ON session_compaction_cache(expires_at);
