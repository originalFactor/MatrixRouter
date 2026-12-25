-- Existing keys retain their inherited connection settings. Model lists and
-- mappings are normalized by migrateProviderModels in the same transaction.
UPDATE provider_template_configs
SET config_json = json_remove(config_json, '$.capabilities.models', '$.capabilities.max_context_tokens')
WHERE json_valid(config_json);
