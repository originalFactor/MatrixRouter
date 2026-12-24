-- Pricing rework: drop provider matching, currency, effective windows and
-- provider cost; keep only customer rates. Effective windows become a list of
-- 5-field UTC cron expressions stored in effective_crons_json.
-- SQLite cannot drop columns in place on all supported versions, so rebuild
-- price_versions and usage_records while preserving existing rows (old
-- windows/provider cost dropped).
PRAGMA defer_foreign_keys = ON;

CREATE TABLE price_versions_new (
  id TEXT PRIMARY KEY,
  model_pattern TEXT NOT NULL,
  effective_crons_json TEXT NOT NULL DEFAULT '[]',
  input_per_million_micros INTEGER NOT NULL DEFAULT 0 CHECK(input_per_million_micros >= 0),
  output_per_million_micros INTEGER NOT NULL DEFAULT 0 CHECK(output_per_million_micros >= 0),
  cache_read_per_million_micros INTEGER NOT NULL DEFAULT 0 CHECK(cache_read_per_million_micros >= 0),
  cache_write_per_million_micros INTEGER NOT NULL DEFAULT 0 CHECK(cache_write_per_million_micros >= 0),
  config_version INTEGER NOT NULL DEFAULT 1,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);

INSERT INTO price_versions_new(id, model_pattern, effective_crons_json,
  input_per_million_micros, output_per_million_micros,
  cache_read_per_million_micros, cache_write_per_million_micros,
  config_version, created_at, updated_at)
SELECT id, model_pattern, '[]',
  input_per_million_micros, output_per_million_micros,
  cache_read_per_million_micros, cache_write_per_million_micros,
  config_version, created_at, updated_at
FROM price_versions;

DROP TABLE price_versions;
ALTER TABLE price_versions_new RENAME TO price_versions;
CREATE INDEX IF NOT EXISTS idx_price_versions_model ON price_versions(model_pattern);

CREATE TABLE usage_records_new (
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
  currency TEXT NOT NULL DEFAULT 'USD',
  created_at TEXT NOT NULL,
  UNIQUE(request_id)
);

INSERT INTO usage_records_new(id, request_id, attempt_id, provider_account_id, provider_key_id,
  provider_usage_json, gateway_estimate_json, usage_source, prompt_tokens, completion_tokens,
  cache_read_tokens, cache_write_tokens, reasoning_tokens, total_tokens, price_version_id,
  currency, created_at)
SELECT id, request_id, attempt_id, provider_account_id, provider_key_id,
  provider_usage_json, gateway_estimate_json, usage_source, prompt_tokens, completion_tokens,
  cache_read_tokens, cache_write_tokens, reasoning_tokens, total_tokens, price_version_id,
  currency, created_at
FROM usage_records;

DROP TABLE usage_records;
ALTER TABLE usage_records_new RENAME TO usage_records;
