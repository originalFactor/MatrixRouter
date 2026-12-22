#include "matrixrouter/persistence/db.h"

#include <filesystem>
#include <sqlite3.h>

namespace mr {
namespace {

struct StmtGuard {
  sqlite3_stmt* stmt = nullptr;
  ~StmtGuard() {
    if (stmt) sqlite3_finalize(stmt);
  }
};

void bindParams(sqlite3_stmt* stmt, const SqlParams& params) {
  for (size_t i = 0; i < params.size(); ++i) {
    const SqlValue& v = params[i];
    int idx = static_cast<int>(i + 1);
    int rc = SQLITE_OK;
    switch (v.type) {
      case SqlValue::Type::Null:
        rc = sqlite3_bind_null(stmt, idx);
        break;
      case SqlValue::Type::Integer:
        rc = sqlite3_bind_int64(stmt, idx, v.i);
        break;
      case SqlValue::Type::Real:
        rc = sqlite3_bind_double(stmt, idx, v.r);
        break;
      case SqlValue::Type::Text:
        rc = sqlite3_bind_text(stmt, idx, v.s.data(), static_cast<int>(v.s.size()),
                               SQLITE_TRANSIENT);
        break;
    }
    if (rc != SQLITE_OK) throw SqliteError(rc, sqlite3_errmsg(sqlite3_db_handle(stmt)));
  }
}

SqlValue columnValue(sqlite3_stmt* stmt, int col) {
  switch (sqlite3_column_type(stmt, col)) {
    case SQLITE_INTEGER:
      return SqlValue::integer(sqlite3_column_int64(stmt, col));
    case SQLITE_FLOAT:
      return SqlValue::real(sqlite3_column_double(stmt, col));
    case SQLITE_TEXT: {
      const unsigned char* p = sqlite3_column_text(stmt, col);
      int n = sqlite3_column_bytes(stmt, col);
      return SqlValue::text(p ? std::string(reinterpret_cast<const char*>(p), n) : std::string());
    }
    case SQLITE_BLOB: {
      const void* p = sqlite3_column_blob(stmt, col);
      int n = sqlite3_column_bytes(stmt, col);
      return SqlValue::text(p ? std::string(static_cast<const char*>(p), n) : std::string());
    }
    default:
      return SqlValue::null();
  }
}

} // namespace

SqliteDb::SqliteDb(const std::string& path) : path_(path) {
  if (path != ":memory:") {
    std::filesystem::path p(path);
    if (p.has_parent_path()) {
      std::error_code ec;
      std::filesystem::create_directories(p.parent_path(), ec);
    }
  }
  int rc = sqlite3_open_v2(path.c_str(), &db_,
                           SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                           nullptr);
  if (rc != SQLITE_OK) {
    std::string msg = db_ ? sqlite3_errmsg(db_) : "unable to open database";
    if (db_) sqlite3_close(db_);
    db_ = nullptr;
    throw SqliteError(rc, msg);
  }
  sqlite3_extended_result_codes(db_, 1);
  sqlite3_busy_timeout(db_, 5000);
  exec("PRAGMA foreign_keys = ON;");
  if (path != ":memory:") {
    exec("PRAGMA journal_mode = WAL;");
    exec("PRAGMA synchronous = NORMAL;");
  }
}

SqliteDb::~SqliteDb() {
  if (db_) {
    sqlite3_close(db_);
    db_ = nullptr;
  }
}

void SqliteDb::exec(const std::string& sql) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  char* err = nullptr;
  int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &err);
  if (rc != SQLITE_OK) {
    std::string msg = err ? err : sqlite3_errmsg(db_);
    if (err) sqlite3_free(err);
    throw SqliteError(rc, msg, sql);
  }
}

void SqliteDb::prepareAndBind(const std::string& sql, const SqlParams& params, void** stmtOut) {
  sqlite3_stmt* stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr);
  if (rc != SQLITE_OK) {
    throw SqliteError(rc, sqlite3_errmsg(db_), sql);
  }
  try {
    bindParams(stmt, params);
  } catch (...) {
    sqlite3_finalize(stmt);
    throw;
  }
  *stmtOut = stmt;
}

int64_t SqliteDb::execute(const std::string& sql, const SqlParams& params) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  StmtGuard guard;
  prepareAndBind(sql, params, reinterpret_cast<void**>(&guard.stmt));
  int rc = sqlite3_step(guard.stmt);
  if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
    throw SqliteError(rc, sqlite3_errmsg(db_), sql);
  }
  return sqlite3_changes(db_);
}

std::vector<SqlRow> SqliteDb::query(const std::string& sql, const SqlParams& params) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  StmtGuard guard;
  prepareAndBind(sql, params, reinterpret_cast<void**>(&guard.stmt));
  std::vector<SqlRow> rows;
  int ncols = sqlite3_column_count(guard.stmt);
  std::vector<std::string> names;
  names.reserve(static_cast<size_t>(ncols));
  for (int i = 0; i < ncols; ++i) {
    const char* name = sqlite3_column_name(guard.stmt, i);
    names.emplace_back(name ? name : "");
  }
  while (true) {
    int rc = sqlite3_step(guard.stmt);
    if (rc == SQLITE_ROW) {
      SqlRow row;
      row.reserve(names.size());
      for (int i = 0; i < ncols; ++i) {
        row[names[static_cast<size_t>(i)]] = columnValue(guard.stmt, i);
      }
      rows.push_back(std::move(row));
    } else if (rc == SQLITE_DONE) {
      break;
    } else {
      throw SqliteError(rc, sqlite3_errmsg(db_), sql);
    }
  }
  return rows;
}

std::optional<SqlRow> SqliteDb::queryOne(const std::string& sql, const SqlParams& params) {
  auto rows = query(sql, params);
  if (rows.empty()) return std::nullopt;
  return rows.front();
}

void SqliteDb::backupTo(const std::string& destinationPath) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  std::filesystem::path p(destinationPath);
  if (p.has_parent_path()) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
  }
  sqlite3* dest = nullptr;
  int rc = sqlite3_open_v2(destinationPath.c_str(), &dest,
                           SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
  if (rc != SQLITE_OK) {
    std::string msg = dest ? sqlite3_errmsg(dest) : "open failed";
    if (dest) sqlite3_close(dest);
    throw SqliteError(rc, msg);
  }
  sqlite3_backup* backup = sqlite3_backup_init(dest, "main", db_, "main");
  if (!backup) {
    std::string msg = sqlite3_errmsg(dest);
    sqlite3_close(dest);
    throw SqliteError(SQLITE_ERROR, "backup init failed: " + msg);
  }
  rc = sqlite3_backup_step(backup, -1);
  int finishRc = sqlite3_backup_finish(backup);
  sqlite3_close(dest);
  if (rc != SQLITE_DONE || finishRc != SQLITE_OK) {
    throw SqliteError(finishRc != SQLITE_OK ? finishRc : rc, "backup failed");
  }
}

void SqliteDb::beginImmediate() {
  char* err = nullptr;
  int rc = sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &err);
  if (rc != SQLITE_OK) {
    std::string msg = err ? err : sqlite3_errmsg(db_);
    if (err) sqlite3_free(err);
    throw SqliteError(rc, msg);
  }
}

void SqliteDb::commit() {
  char* err = nullptr;
  int rc = sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, &err);
  if (rc != SQLITE_OK) {
    std::string msg = err ? err : sqlite3_errmsg(db_);
    if (err) sqlite3_free(err);
    throw SqliteError(rc, msg);
  }
}

void SqliteDb::rollback() {
  char* err = nullptr;
  int rc = sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, &err);
  if (rc != SQLITE_OK) {
    if (err) sqlite3_free(err);
    // Rolling back after an automatic rollback is not an error we propagate.
  }
}

Transaction::Transaction(SqliteDb& db) : db_(db), lock_(db.mutex()) {
  if (db_.transactionDepth() > 0) {
    throw std::logic_error("nested SQLite transaction is not allowed");
  }
  db_.beginImmediate();
  db_.txDepth_ = 1;
  active_ = true;
}

Transaction::~Transaction() {
  if (active_) {
    try {
      db_.rollback();
    } catch (...) {
    }
    db_.txDepth_ = 0;
  }
}

void Transaction::commit() {
  if (!active_) return;
  db_.commit();
  db_.txDepth_ = 0;
  active_ = false;
}

} // namespace mr
