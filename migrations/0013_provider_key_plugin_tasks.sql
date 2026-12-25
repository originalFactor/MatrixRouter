-- Per-provider-key plugin task inputs are encrypted with the gateway master key.
ALTER TABLE provider_key_settings ADD COLUMN plugin_task_config_ciphertext TEXT NOT NULL DEFAULT '';
