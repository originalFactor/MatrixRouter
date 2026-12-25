-- Learned upstream capability markers (migration 0009).
-- One row per provider account + key + upstream model + protocol + feature.
-- Rows are invalidated automatically when the effective fingerprint (base URLs,
-- protocol set, key ciphertext, auth style) changes.

CREATE TABLE IF NOT EXISTS capability_markers (
  id TEXT PRIMARY KEY,
  account_id TEXT NOT NULL REFERENCES provider_accounts(id) ON DELETE CASCADE,
  key_id TEXT NOT NULL REFERENCES provider_keys(id) ON DELETE CASCADE,
  model TEXT NOT NULL,
  protocol TEXT NOT NULL,
  feature TEXT NOT NULL,
  fingerprint TEXT NOT NULL,
  marked_at TEXT NOT NULL,
  expires_at TEXT NOT NULL,
  probe_until TEXT,
  last_error TEXT,
  UNIQUE (account_id, key_id, model, protocol, feature)
);

CREATE INDEX IF NOT EXISTS idx_capability_markers_expires
  ON capability_markers(expires_at);
