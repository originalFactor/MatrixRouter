-- One generation per user, provider, model and client session.
CREATE TABLE IF NOT EXISTS upstream_sessions (
  scope TEXT PRIMARY KEY,
  upstream_id TEXT NOT NULL,
  requests INTEGER NOT NULL,
  expires_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS upstream_sessions_expiry ON upstream_sessions(expires_at);
