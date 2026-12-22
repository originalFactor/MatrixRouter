#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

struct sqlite3;

namespace mr {

class SqliteError : public std::runtime_error {
 public:
  SqliteError(int code, const std::string& message, const std::string& sql = std::string())
      : std::runtime_error("sqlite error(" + std::to_string(code) + "): " + message +
                           (sql.empty() ? "" : " [" + sql.substr(0, 200) + "]")),
        code(code) {}
  int code;
};

struct SqlValue {
  enum class Type { Null, Integer, Real, Text };
  Type type = Type::Null;
  int64_t i = 0;
  double r = 0.0;
  std::string s;

  static SqlValue null() { return SqlValue(); }
  static SqlValue integer(int64_t v) {
    SqlValue x;
    x.type = Type::Integer;
    x.i = v;
    return x;
  }
  static SqlValue real(double v) {
    SqlValue x;
    x.type = Type::Real;
    x.r = v;
    return x;
  }
  static SqlValue text(std::string v) {
    SqlValue x;
    x.type = Type::Text;
    x.s = std::move(v);
    return x;
  }
  bool isNull() const { return type == Type::Null; }
  int64_t asInt(int64_t def = 0) const {
    if (type == Type::Integer) return i;
    if (type == Type::Real) return static_cast<int64_t>(r);
    return def;
  }
  double asDouble(double def = 0.0) const {
    if (type == Type::Real) return r;
    if (type == Type::Integer) return static_cast<double>(i);
    return def;
  }
  std::string asText(const std::string& def = std::string()) const {
    return type == Type::Text ? s : def;
  }
};

using SqlParams = std::vector<SqlValue>;
using SqlRow = std::unordered_map<std::string, SqlValue>;

inline std::string rowText(const SqlRow& row, const char* key, const std::string& def = "") {
  auto it = row.find(key);
  return it == row.end() ? def : it->second.asText(def);
}
inline int64_t rowInt(const SqlRow& row, const char* key, int64_t def = 0) {
  auto it = row.find(key);
  return it == row.end() ? def : it->second.asInt(def);
}
inline bool rowNull(const SqlRow& row, const char* key) {
  auto it = row.find(key);
  return it == row.end() || it->second.isNull();
}

class SqliteDb {
 public:
  explicit SqliteDb(const std::string& path);
  ~SqliteDb();
  SqliteDb(const SqliteDb&) = delete;
  SqliteDb& operator=(const SqliteDb&) = delete;

  void exec(const std::string& sql);
  int64_t execute(const std::string& sql, const SqlParams& params = {});
  std::vector<SqlRow> query(const std::string& sql, const SqlParams& params = {});
  std::optional<SqlRow> queryOne(const std::string& sql, const SqlParams& params = {});
  void backupTo(const std::string& destinationPath);

  const std::string& path() const { return path_; }
  sqlite3* raw() { return db_; }
  std::recursive_mutex& mutex() { return mutex_; }

  void beginImmediate();
  void commit();
  void rollback();
  int transactionDepth() const { return txDepth_; }

 private:
  friend class Transaction;
  void prepareAndBind(const std::string& sql, const SqlParams& params, void** stmtOut);
  sqlite3* db_ = nullptr;
  std::string path_;
  std::recursive_mutex mutex_;
  int txDepth_ = 0;
};

class Transaction {
 public:
  explicit Transaction(SqliteDb& db);
  ~Transaction();
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;
  void commit();

 private:
  SqliteDb& db_;
  std::unique_lock<std::recursive_mutex> lock_;
  bool active_ = false;
};

} // namespace mr
