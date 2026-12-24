-- SMTP settings, open registration settings and email verification codes (migration 0006).

CREATE TABLE IF NOT EXISTS system_settings (
  key TEXT PRIMARY KEY,
  value_json TEXT NOT NULL,
  updated_at TEXT NOT NULL
);

-- Existing deployments have no email column; SQLite records this migration
-- once so the ALTER runs exactly once per database. Users created before this
-- migration keep NULL email.
ALTER TABLE users ADD COLUMN email TEXT;

CREATE UNIQUE INDEX IF NOT EXISTS idx_users_email
  ON users(email) WHERE email IS NOT NULL;

CREATE TABLE IF NOT EXISTS email_verification_codes (
  id TEXT PRIMARY KEY,
  email TEXT NOT NULL,
  code_hash TEXT NOT NULL,
  expires_at TEXT NOT NULL,
  attempts INTEGER NOT NULL DEFAULT 0,
  ip TEXT NOT NULL DEFAULT '',
  created_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_email_verification_codes_email
  ON email_verification_codes(email);
CREATE INDEX IF NOT EXISTS idx_email_verification_codes_expires
  ON email_verification_codes(expires_at);
