-- Original settlement input for requests whose terminal settlement failed
-- after the reservation was created. Recovery replays the stored payload so
-- the amount and usage counters are charged exactly once.
CREATE TABLE IF NOT EXISTS request_settlement_recovery (
  request_id TEXT PRIMARY KEY REFERENCES request_records(id) ON DELETE CASCADE,
  payload_json TEXT NOT NULL,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  attempt_count INTEGER NOT NULL DEFAULT 0,
  last_error TEXT
);
