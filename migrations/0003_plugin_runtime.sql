CREATE TABLE IF NOT EXISTS plugin_kv (
  plugin_id TEXT NOT NULL,
  key TEXT NOT NULL,
  value TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  PRIMARY KEY (plugin_id, key)
);
CREATE INDEX IF NOT EXISTS idx_plugin_kv_plugin ON plugin_kv(plugin_id);

CREATE TABLE IF NOT EXISTS plugin_task (
  id TEXT PRIMARY KEY,
  plugin_id TEXT NOT NULL,
  account_id TEXT,
  task_type TEXT NOT NULL,
  status TEXT NOT NULL DEFAULT 'pending' CHECK(status IN ('pending','running','completed','failed','cancelled')),
  idempotency_key TEXT NOT NULL UNIQUE,
  payload_json TEXT NOT NULL DEFAULT '{}',
  result_json TEXT,
  attempts INTEGER NOT NULL DEFAULT 0,
  max_attempts INTEGER NOT NULL DEFAULT 5,
  lease_owner TEXT,
  lease_expires_at TEXT,
  last_error TEXT,
  scheduled_at TEXT NOT NULL,
  next_run_at TEXT,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  completed_at TEXT
);
CREATE INDEX IF NOT EXISTS idx_plugin_task_status ON plugin_task(status, next_run_at);
CREATE INDEX IF NOT EXISTS idx_plugin_task_plugin ON plugin_task(plugin_id, created_at);

CREATE TABLE IF NOT EXISTS plugin_secret (
  plugin_id TEXT NOT NULL,
  name TEXT NOT NULL,
  ciphertext TEXT NOT NULL,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  PRIMARY KEY (plugin_id, name)
);

CREATE TABLE IF NOT EXISTS plugin_config (
  plugin_id TEXT PRIMARY KEY,
  config_json TEXT NOT NULL DEFAULT '{}',
  updated_at TEXT NOT NULL
);

ALTER TABLE plugin_state ADD COLUMN kind TEXT NOT NULL DEFAULT 'native';
ALTER TABLE plugin_state ADD COLUMN manifest_json TEXT;
