CREATE TABLE IF NOT EXISTS plugin_installation (
  plugin_id TEXT PRIMARY KEY,
  kind TEXT NOT NULL CHECK(kind IN ('native','quickjs')),
  package_path TEXT NOT NULL,
  sha256 TEXT NOT NULL,
  installed_at TEXT NOT NULL,
  enabled INTEGER NOT NULL DEFAULT 1
);
CREATE INDEX IF NOT EXISTS idx_plugin_installation_enabled ON plugin_installation(enabled);
