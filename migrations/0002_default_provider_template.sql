-- MatrixRouter migration 0002: seed the built-in placeholder provider template.
-- Every provider template inherits this template implicitly with the lowest
-- priority; it cannot be deleted and is not explicitly selected by accounts.
INSERT OR IGNORE INTO provider_templates(
  id, name, protocol, base_url, auth_style, model_mapping_json, capabilities_json,
  nonsecret_headers_json, config_version, created_at, updated_at
) VALUES(
  'default', 'Default', 'openai_chat', 'http://localhost', 'bearer', '{}',
  '{"stream":true,"tools":true,"json_mode":true,"json_schema":true,"reasoning":true,"vision":true,"websocket":true,"native_compaction":true,"models":[]}',
  '{}', 1, '2026-01-01T00:00:00.000Z', '2026-01-01T00:00:00.000Z'
);
