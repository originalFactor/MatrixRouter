-- MatrixRouter initial schema (migration 0001).
-- All timestamps are UTC ISO-8601 strings with millisecond precision and a trailing Z.

CREATE TABLE IF NOT EXISTS schema_migrations (
  version INTEGER PRIMARY KEY,
  name TEXT NOT NULL,
  applied_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS users (
  id TEXT PRIMARY KEY,
  username TEXT NOT NULL UNIQUE,
  password_hash TEXT,
  role TEXT NOT NULL CHECK(role IN ('admin','user')),
  status TEXT NOT NULL CHECK(status IN ('active','disabled','invited')),
  invite_token_hash TEXT,
  invite_expires_at TEXT,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_users_username ON users(username);
CREATE UNIQUE INDEX IF NOT EXISTS idx_users_invite_token
  ON users(invite_token_hash) WHERE invite_token_hash IS NOT NULL;

CREATE TABLE IF NOT EXISTS admin_sessions (
  id TEXT PRIMARY KEY,
  user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  token_hash TEXT NOT NULL UNIQUE,
  created_at TEXT NOT NULL,
  expires_at TEXT NOT NULL,
  last_used_at TEXT,
  revoked_at TEXT
);
CREATE INDEX IF NOT EXISTS idx_admin_sessions_user ON admin_sessions(user_id);

CREATE TABLE IF NOT EXISTS user_credentials (
  id TEXT PRIMARY KEY,
  user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  label TEXT NOT NULL DEFAULT '',
  key_hash TEXT NOT NULL UNIQUE,
  prefix TEXT NOT NULL,
  status TEXT NOT NULL CHECK(status IN ('active','revoked')),
  created_at TEXT NOT NULL,
  last_used_at TEXT,
  revoked_at TEXT
);
CREATE INDEX IF NOT EXISTS idx_user_credentials_user ON user_credentials(user_id);

CREATE TABLE IF NOT EXISTS provider_templates (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  protocol TEXT NOT NULL CHECK(protocol IN ('openai_chat','openai_responses','anthropic_messages')),
  base_url TEXT NOT NULL,
  auth_style TEXT NOT NULL DEFAULT 'bearer' CHECK(auth_style IN ('bearer','x-api-key')),
  model_mapping_json TEXT NOT NULL DEFAULT '{}',
  capabilities_json TEXT NOT NULL DEFAULT '{}',
  nonsecret_headers_json TEXT NOT NULL DEFAULT '{}',
  config_version INTEGER NOT NULL DEFAULT 1,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS provider_accounts (
  id TEXT PRIMARY KEY,
  template_id TEXT NOT NULL REFERENCES provider_templates(id) ON DELETE RESTRICT,
  name TEXT NOT NULL,
  endpoint TEXT,
  priority INTEGER NOT NULL DEFAULT 100,
  weight INTEGER NOT NULL DEFAULT 1 CHECK(weight > 0),
  status TEXT NOT NULL CHECK(status IN ('active','disabled')),
  nonsecret_config_json TEXT NOT NULL DEFAULT '{}',
  balance_micros INTEGER,
  balance_currency TEXT,
  last_checkin_at TEXT,
  last_balance_at TEXT,
  config_version INTEGER NOT NULL DEFAULT 1,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_provider_accounts_template ON provider_accounts(template_id);
CREATE INDEX IF NOT EXISTS idx_provider_accounts_status ON provider_accounts(status);

CREATE TABLE IF NOT EXISTS provider_keys (
  id TEXT PRIMARY KEY,
  account_id TEXT NOT NULL REFERENCES provider_accounts(id) ON DELETE CASCADE,
  name TEXT NOT NULL DEFAULT '',
  key_ciphertext TEXT NOT NULL,
  key_prefix TEXT NOT NULL,
  status TEXT NOT NULL CHECK(status IN ('active','disabled','invalid')),
  weight INTEGER NOT NULL DEFAULT 1 CHECK(weight > 0),
  cooldown_until TEXT,
  last_error TEXT,
  last_used_at TEXT,
  consecutive_failures INTEGER NOT NULL DEFAULT 0,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_provider_keys_account ON provider_keys(account_id);
CREATE INDEX IF NOT EXISTS idx_provider_keys_status ON provider_keys(status);

CREATE TABLE IF NOT EXISTS routing_policies (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  scope TEXT NOT NULL CHECK(scope IN ('global','user','model','user_model')),
  user_id TEXT REFERENCES users(id) ON DELETE CASCADE,
  model_pattern TEXT NOT NULL DEFAULT '*',
  strategy TEXT NOT NULL DEFAULT 'priority_weighted' CHECK(strategy IN ('priority_weighted')),
  max_attempts INTEGER NOT NULL DEFAULT 3 CHECK(max_attempts >= 1),
  config_json TEXT NOT NULL DEFAULT '{}',
  enabled INTEGER NOT NULL DEFAULT 1,
  config_version INTEGER NOT NULL DEFAULT 1,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_routing_policies_scope ON routing_policies(scope, enabled);

CREATE TABLE IF NOT EXISTS quota_policies (
  id TEXT PRIMARY KEY,
  user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  max_concurrent INTEGER NOT NULL DEFAULT 8 CHECK(max_concurrent >= 1),
  max_requests_per_minute INTEGER NOT NULL DEFAULT 300 CHECK(max_requests_per_minute >= 1),
  config_version INTEGER NOT NULL DEFAULT 1,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  UNIQUE(user_id)
);

CREATE TABLE IF NOT EXISTS wallet_accounts (
  user_id TEXT PRIMARY KEY REFERENCES users(id) ON DELETE CASCADE,
  balance_micros INTEGER NOT NULL DEFAULT 0,
  currency TEXT NOT NULL DEFAULT 'USD',
  status TEXT NOT NULL DEFAULT 'active' CHECK(status IN ('active','frozen')),
  updated_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS wallet_ledger (
  id TEXT PRIMARY KEY,
  user_id TEXT NOT NULL REFERENCES users(id) ON DELETE RESTRICT,
  type TEXT NOT NULL CHECK(type IN ('reserve','charge','release','adjust')),
  amount_micros INTEGER NOT NULL,
  balance_after_micros INTEGER NOT NULL,
  currency TEXT NOT NULL DEFAULT 'USD',
  idempotency_key TEXT NOT NULL UNIQUE,
  request_id TEXT,
  metadata_json TEXT NOT NULL DEFAULT '{}',
  created_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_wallet_ledger_user ON wallet_ledger(user_id, created_at);
CREATE INDEX IF NOT EXISTS idx_wallet_ledger_request ON wallet_ledger(request_id);

-- Immutable ledger: corrections are new entries only.
CREATE TRIGGER IF NOT EXISTS wallet_ledger_no_update
BEFORE UPDATE ON wallet_ledger
BEGIN
  SELECT RAISE(ABORT, 'wallet_ledger is immutable');
END;
CREATE TRIGGER IF NOT EXISTS wallet_ledger_no_delete
BEFORE DELETE ON wallet_ledger
BEGIN
  SELECT RAISE(ABORT, 'wallet_ledger is immutable');
END;

CREATE TABLE IF NOT EXISTS price_versions (
  id TEXT PRIMARY KEY,
  model_pattern TEXT NOT NULL,
  provider TEXT,
  currency TEXT NOT NULL DEFAULT 'USD',
  effective_from TEXT NOT NULL,
  effective_to TEXT,
  input_per_million_micros INTEGER NOT NULL DEFAULT 0 CHECK(input_per_million_micros >= 0),
  output_per_million_micros INTEGER NOT NULL DEFAULT 0 CHECK(output_per_million_micros >= 0),
  cache_read_per_million_micros INTEGER NOT NULL DEFAULT 0 CHECK(cache_read_per_million_micros >= 0),
  cache_write_per_million_micros INTEGER NOT NULL DEFAULT 0 CHECK(cache_write_per_million_micros >= 0),
  provider_input_per_million_micros INTEGER NOT NULL DEFAULT 0 CHECK(provider_input_per_million_micros >= 0),
  provider_output_per_million_micros INTEGER NOT NULL DEFAULT 0 CHECK(provider_output_per_million_micros >= 0),
  provider_cache_read_per_million_micros INTEGER NOT NULL DEFAULT 0 CHECK(provider_cache_read_per_million_micros >= 0),
  config_version INTEGER NOT NULL DEFAULT 1,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_price_versions_model ON price_versions(model_pattern);

CREATE TABLE IF NOT EXISTS sessions (
  id TEXT PRIMARY KEY,
  user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  protocol TEXT NOT NULL,
  model TEXT NOT NULL,
  title TEXT NOT NULL DEFAULT '',
  status TEXT NOT NULL DEFAULT 'active' CHECK(status IN ('active','closed')),
  metadata_json TEXT NOT NULL DEFAULT '{}',
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  expires_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_sessions_user ON sessions(user_id);
CREATE INDEX IF NOT EXISTS idx_sessions_expires ON sessions(expires_at);

CREATE TABLE IF NOT EXISTS session_messages (
  id TEXT PRIMARY KEY,
  session_id TEXT NOT NULL REFERENCES sessions(id) ON DELETE CASCADE,
  seq INTEGER NOT NULL,
  role TEXT NOT NULL,
  content_json TEXT NOT NULL,
  source TEXT NOT NULL DEFAULT 'client' CHECK(source IN ('client','gateway_summary')),
  active INTEGER NOT NULL DEFAULT 1,
  created_at TEXT NOT NULL,
  UNIQUE(session_id, seq)
);
CREATE INDEX IF NOT EXISTS idx_session_messages_session
  ON session_messages(session_id, active, seq);

CREATE TABLE IF NOT EXISTS request_records (
  id TEXT PRIMARY KEY,
  user_id TEXT NOT NULL REFERENCES users(id) ON DELETE RESTRICT,
  credential_id TEXT NOT NULL REFERENCES user_credentials(id) ON DELETE RESTRICT,
  session_id TEXT,
  model TEXT NOT NULL,
  protocol TEXT NOT NULL,
  upstream_protocol TEXT,
  status TEXT NOT NULL CHECK(status IN ('reserved','in_progress','succeeded','failed','cancelled','partial')),
  finish_reason TEXT,
  is_stream INTEGER NOT NULL DEFAULT 0,
  trace_id TEXT NOT NULL,
  client_status_code INTEGER,
  error_category TEXT,
  error_message TEXT,
  committed INTEGER NOT NULL DEFAULT 0,
  route_policy_id TEXT,
  price_version_id TEXT,
  provider_account_id TEXT,
  provider_key_id TEXT,
  provider_template_id TEXT,
  created_at TEXT NOT NULL,
  started_at TEXT NOT NULL,
  finished_at TEXT
);
CREATE INDEX IF NOT EXISTS idx_request_records_user_time ON request_records(user_id, created_at);
CREATE INDEX IF NOT EXISTS idx_request_records_time ON request_records(created_at);
CREATE INDEX IF NOT EXISTS idx_request_records_status ON request_records(status);

CREATE TABLE IF NOT EXISTS request_attempts (
  id TEXT PRIMARY KEY,
  request_id TEXT NOT NULL REFERENCES request_records(id) ON DELETE CASCADE,
  attempt_no INTEGER NOT NULL,
  provider_template_id TEXT,
  provider_account_id TEXT,
  provider_key_id TEXT,
  upstream_protocol TEXT,
  model TEXT,
  status TEXT NOT NULL,
  http_status INTEGER,
  error_category TEXT,
  error_message TEXT,
  committed INTEGER NOT NULL DEFAULT 0,
  started_at TEXT NOT NULL,
  finished_at TEXT,
  UNIQUE(request_id, attempt_no)
);
CREATE INDEX IF NOT EXISTS idx_request_attempts_request ON request_attempts(request_id);

CREATE TABLE IF NOT EXISTS usage_records (
  id TEXT PRIMARY KEY,
  request_id TEXT NOT NULL REFERENCES request_records(id) ON DELETE RESTRICT,
  attempt_id TEXT,
  provider_account_id TEXT,
  provider_key_id TEXT,
  provider_usage_json TEXT,
  gateway_estimate_json TEXT,
  usage_source TEXT NOT NULL CHECK(usage_source IN ('provider','gateway_estimate','mixed')),
  prompt_tokens INTEGER NOT NULL DEFAULT 0,
  completion_tokens INTEGER NOT NULL DEFAULT 0,
  cache_read_tokens INTEGER NOT NULL DEFAULT 0,
  cache_write_tokens INTEGER NOT NULL DEFAULT 0,
  reasoning_tokens INTEGER NOT NULL DEFAULT 0,
  total_tokens INTEGER NOT NULL DEFAULT 0,
  price_version_id TEXT,
  provider_cost_micros INTEGER NOT NULL DEFAULT 0,
  currency TEXT NOT NULL DEFAULT 'USD',
  created_at TEXT NOT NULL,
  UNIQUE(request_id)
);

CREATE TABLE IF NOT EXISTS billing_records (
  id TEXT PRIMARY KEY,
  request_id TEXT NOT NULL REFERENCES request_records(id) ON DELETE RESTRICT,
  user_id TEXT NOT NULL REFERENCES users(id) ON DELETE RESTRICT,
  price_version_id TEXT,
  amount_micros INTEGER NOT NULL,
  currency TEXT NOT NULL DEFAULT 'USD',
  status TEXT NOT NULL CHECK(status IN ('settled','refunded','adjusted')),
  adjustment_of TEXT,
  metadata_json TEXT NOT NULL DEFAULT '{}',
  created_at TEXT NOT NULL,
  UNIQUE(request_id)
);
CREATE INDEX IF NOT EXISTS idx_billing_records_user_time ON billing_records(user_id, created_at);
CREATE INDEX IF NOT EXISTS idx_billing_records_time ON billing_records(created_at);

CREATE TABLE IF NOT EXISTS audit_events (
  id TEXT PRIMARY KEY,
  actor_type TEXT NOT NULL,
  actor_id TEXT,
  action TEXT NOT NULL,
  object_type TEXT NOT NULL DEFAULT '',
  object_id TEXT NOT NULL DEFAULT '',
  config_version INTEGER,
  detail_json TEXT NOT NULL DEFAULT '{}',
  created_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_audit_events_time ON audit_events(created_at);
CREATE INDEX IF NOT EXISTS idx_audit_events_action ON audit_events(action);

CREATE TABLE IF NOT EXISTS config_versions (
  id TEXT PRIMARY KEY,
  entity_type TEXT NOT NULL,
  entity_id TEXT NOT NULL,
  config_version INTEGER NOT NULL,
  snapshot_json TEXT NOT NULL,
  actor_id TEXT,
  note TEXT NOT NULL DEFAULT '',
  created_at TEXT NOT NULL,
  UNIQUE(entity_type, entity_id, config_version)
);
CREATE INDEX IF NOT EXISTS idx_config_versions_entity ON config_versions(entity_type, entity_id);

CREATE TABLE IF NOT EXISTS sidecar_tasks (
  id TEXT PRIMARY KEY,
  account_id TEXT NOT NULL REFERENCES provider_accounts(id) ON DELETE CASCADE,
  provider_key_id TEXT,
  task_type TEXT NOT NULL CHECK(task_type IN ('checkin','balance')),
  status TEXT NOT NULL DEFAULT 'pending' CHECK(status IN ('pending','running','completed','failed','cancelled')),
  idempotency_key TEXT NOT NULL UNIQUE,
  request_snapshot_json TEXT NOT NULL DEFAULT '{}',
  result_json TEXT,
  attempts INTEGER NOT NULL DEFAULT 0,
  max_attempts INTEGER NOT NULL DEFAULT 5,
  lease_owner TEXT,
  lease_expires_at TEXT,
  last_error TEXT,
  scheduled_at TEXT NOT NULL,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  completed_at TEXT
);
CREATE INDEX IF NOT EXISTS idx_sidecar_tasks_status ON sidecar_tasks(status, scheduled_at);

CREATE TABLE IF NOT EXISTS sidecar_state (
  id INTEGER PRIMARY KEY CHECK(id = 1),
  version TEXT,
  last_heartbeat_at TEXT,
  last_claim_at TEXT,
  queued_tasks INTEGER NOT NULL DEFAULT 0
);
INSERT OR IGNORE INTO sidecar_state(id) VALUES (1);

CREATE TABLE IF NOT EXISTS plugin_state (
  plugin_id TEXT PRIMARY KEY,
  name TEXT,
  version TEXT,
  library_path TEXT,
  library_sha256 TEXT,
  requested_capabilities INTEGER NOT NULL DEFAULT 0,
  granted_capabilities INTEGER NOT NULL DEFAULT 0,
  status TEXT NOT NULL DEFAULT 'loaded',
  last_error TEXT,
  loaded_at TEXT,
  updated_at TEXT NOT NULL
);
