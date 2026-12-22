#pragma once

#include <string>
#include <vector>

#include "matrixrouter/persistence/db.h"

namespace mr {

struct Migration {
  int version = 0;
  std::string name;
  std::string sql;
};

const std::vector<Migration>& embeddedMigrations();
std::vector<Migration> loadMigrationsFromDir(const std::string& dir);

// Applies pending migrations in ascending version order. Each migration is
// idempotent by version; re-running never re-applies applied migrations.
void applyMigrations(SqliteDb& db, const std::string& migrationsDir = std::string());

} // namespace mr
