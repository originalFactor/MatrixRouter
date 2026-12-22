#include "matrixrouter/persistence/migrations.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#include "matrixrouter/core/util.h"

namespace mr {

std::vector<Migration> loadMigrationsFromDir(const std::string& dir) {
  std::vector<Migration> out;
  if (dir.empty() || !std::filesystem::exists(dir)) return out;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    if (!entry.is_regular_file()) continue;
    std::string filename = entry.path().filename().string();
    if (!endsWith(filename, ".sql")) continue;
    size_t underscore = filename.find('_');
    if (underscore == std::string::npos || underscore == 0) continue;
    std::string verStr = filename.substr(0, underscore);
    bool digits = true;
    for (char c : verStr) {
      if (!std::isdigit(static_cast<unsigned char>(c))) {
        digits = false;
        break;
      }
    }
    if (!digits) continue;
    Migration m;
    try {
      m.version = std::stoi(verStr);
    } catch (...) {
      continue;
    }
    m.name = filename.substr(underscore + 1, filename.size() - underscore - 1 - 4);
    std::ifstream in(entry.path(), std::ios::binary);
    if (!in) continue;
    std::stringstream ss;
    ss << in.rdbuf();
    m.sql = ss.str();
    out.push_back(std::move(m));
  }
  std::sort(out.begin(), out.end(),
            [](const Migration& a, const Migration& b) { return a.version < b.version; });
  return out;
}

void applyMigrations(SqliteDb& db, const std::string& migrationsDir) {
  db.exec(
      "CREATE TABLE IF NOT EXISTS schema_migrations ("
      "version INTEGER PRIMARY KEY, name TEXT NOT NULL, applied_at TEXT NOT NULL);");
  std::vector<Migration> migrations = loadMigrationsFromDir(migrationsDir);
  if (migrations.empty()) migrations = embeddedMigrations();

  Transaction txn(db);
  std::set<int> applied;
  for (const auto& row : db.query("SELECT version FROM schema_migrations")) {
    applied.insert(static_cast<int>(rowInt(row, "version")));
  }
  for (const auto& m : migrations) {
    if (applied.count(m.version)) continue;
    db.exec(m.sql);
    db.execute("INSERT INTO schema_migrations(version, name, applied_at) VALUES(?, ?, ?)",
               {SqlValue::integer(m.version), SqlValue::text(m.name), SqlValue::text(nowIso())});
  }
  txn.commit();
}

} // namespace mr
