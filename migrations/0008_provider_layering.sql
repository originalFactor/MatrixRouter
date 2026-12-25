-- Provider/template layering (migration 0008).
-- Idempotent: all statements are CREATE IF NOT EXISTS. Legacy data is copied
-- by applyMigrations() with INSERT OR IGNORE (also idempotent) so databases
-- that intentionally only contain a subset of legacy tables still upgrade.
-- Legacy columns stay intact for one dual-read release; new writes go to the
-- side tables below.

CREATE TABLE IF NOT EXISTS provider_template_configs (
  template_id TEXT PRIMARY KEY REFERENCES provider_templates(id) ON DELETE CASCADE,
  config_json TEXT NOT NULL DEFAULT '{}',
  updated_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS provider_account_settings (
  account_id TEXT PRIMARY KEY REFERENCES provider_accounts(id) ON DELETE CASCADE,
  template_ids_json TEXT NOT NULL DEFAULT '[]',
  base_urls_json TEXT NOT NULL DEFAULT '[]',
  auth_style TEXT NOT NULL DEFAULT 'bearer',
  protocols_json TEXT NOT NULL DEFAULT '[]',
  models_json TEXT NOT NULL DEFAULT '[]',
  task_config_json TEXT NOT NULL DEFAULT '{}',
  config_json TEXT NOT NULL DEFAULT '{}',
  updated_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS provider_key_settings (
  key_id TEXT PRIMARY KEY REFERENCES provider_keys(id) ON DELETE CASCADE,
  protocols_json TEXT NOT NULL DEFAULT '[]',
  models_json TEXT NOT NULL DEFAULT '[]',
  base_url TEXT,
  auth_style TEXT,
  config_json TEXT NOT NULL DEFAULT '{}',
  updated_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS provider_key_protocol_health (
  key_id TEXT NOT NULL REFERENCES provider_keys(id) ON DELETE CASCADE,
  protocol TEXT NOT NULL,
  unavailable_until TEXT NOT NULL,
  last_error TEXT,
  updated_at TEXT NOT NULL,
  PRIMARY KEY (key_id, protocol)
);
