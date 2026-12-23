-- Phase 4: allow plugin-registered provider protocol ids in provider_templates.
-- SQLite cannot drop a CHECK constraint in place, so rebuild the table while
-- preserving rows and the provider_accounts foreign key.
PRAGMA defer_foreign_keys = ON;

CREATE TABLE provider_templates_new (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  protocol TEXT NOT NULL,
  base_url TEXT NOT NULL,
  auth_style TEXT NOT NULL DEFAULT 'bearer' CHECK(auth_style IN ('bearer','x-api-key')),
  model_mapping_json TEXT NOT NULL DEFAULT '{}',
  capabilities_json TEXT NOT NULL DEFAULT '{}',
  nonsecret_headers_json TEXT NOT NULL DEFAULT '{}',
  config_version INTEGER NOT NULL DEFAULT 1,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);

INSERT INTO provider_templates_new(id, name, protocol, base_url, auth_style,
  model_mapping_json, capabilities_json, nonsecret_headers_json, config_version,
  created_at, updated_at)
SELECT id, name, protocol, base_url, auth_style, model_mapping_json, capabilities_json,
  nonsecret_headers_json, config_version, created_at, updated_at
FROM provider_templates;

DROP TABLE provider_templates;
ALTER TABLE provider_templates_new RENAME TO provider_templates;
