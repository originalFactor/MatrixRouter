#include "matrixrouter/persistence/migrations.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include "matrixrouter/core/util.h"
#include "matrixrouter/provider/config.h"

namespace mr {

std::vector<Migration> loadMigrationsFromDir(const std::string& dir) {
  std::vector<Migration> out;
  if (dir.empty()) return out;
  if (!std::filesystem::exists(dir) || !std::filesystem::is_directory(dir)) {
    throw ConfigError("migration directory does not exist: " + dir);
  }
  std::set<int> versions;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    if (!entry.is_regular_file()) continue;
    std::string filename = entry.path().filename().string();
    if (!endsWith(filename, ".sql")) {
      throw ConfigError("migration directory contains non-SQL file: " + filename);
    }
    size_t underscore = filename.find('_');
    if (underscore != 4 || filename.size() <= underscore + 5) {
      throw ConfigError("malformed migration filename: " + filename);
    }
    for (size_t i = 0; i < underscore; ++i) {
      if (!std::isdigit(static_cast<unsigned char>(filename[i]))) {
        throw ConfigError("malformed migration filename: " + filename);
      }
    }
    std::string verStr = filename.substr(0, underscore);
    Migration m;
    try {
      m.version = std::stoi(verStr);
    } catch (...) {
      throw ConfigError("invalid migration version: " + filename);
    }
    if (!versions.insert(m.version).second) {
      throw ConfigError("duplicate migration version: " + verStr);
    }
    m.name = filename.substr(underscore + 1, filename.size() - underscore - 1 - 4);
    std::ifstream in(entry.path(), std::ios::binary);
    if (!in) throw ConfigError("cannot read migration: " + filename);
    std::stringstream ss;
    ss << in.rdbuf();
    m.sql = ss.str();
    if (trim(m.sql).empty()) throw ConfigError("empty migration: " + filename);
    out.push_back(std::move(m));
  }
  std::sort(out.begin(), out.end(),
            [](const Migration& a, const Migration& b) { return a.version < b.version; });
  return out;
}

namespace {

bool tableExists(SqliteDb& db, const std::string& name) {
  auto row = db.queryOne("SELECT name FROM sqlite_master WHERE type='table' AND name = ?",
                         {SqlValue::text(name)});
  return row.has_value();
}

Json::Value parseObjectOrEmpty(const std::string& text) {
  Json::Value v;
  if (!tryParseJson(text, v) || !v.isObject()) return Json::Value(Json::objectValue);
  return v;
}

std::string jsonArrayOf(const std::vector<std::string>& items) {
  Json::Value arr(Json::arrayValue);
  for (const auto& s : items) arr.append(s);
  return dumpJson(arr);
}

void copyLegacyProviderData(SqliteDb& db) {
  if (!tableExists(db, "provider_templates") ||
      !tableExists(db, "provider_template_configs")) {
    return;
  }
  struct LegacyTemplate {
    std::string protocol;
    std::string baseUrl;
    std::string authStyle;
    std::string modelMappingJson;
    std::string capabilitiesJson;
  };
  std::map<std::string, LegacyTemplate> templates;
  for (const auto& r : db.query("SELECT * FROM provider_templates")) {
    LegacyTemplate t;
    t.protocol = rowText(r, "protocol");
    t.baseUrl = rowText(r, "base_url");
    t.authStyle = rowText(r, "auth_style", "bearer");
    t.modelMappingJson = rowText(r, "model_mapping_json", "{}");
    t.capabilitiesJson = rowText(r, "capabilities_json", "{}");
    templates[rowText(r, "id")] = t;
    Json::Value cfg(Json::objectValue);
    cfg["headers"] = parseObjectOrEmpty(rowText(r, "nonsecret_headers_json", "{}"));
    Json::Value caps = parseObjectOrEmpty(t.capabilitiesJson);
    caps.removeMember("models");
    cfg["capabilities"] = caps;
    cfg["model_mapping"] = parseObjectOrEmpty(t.modelMappingJson);
    db.execute(
        "INSERT OR IGNORE INTO provider_template_configs(template_id, config_json, updated_at) "
        "VALUES(?,?,?)",
        {SqlValue::text(rowText(r, "id")), SqlValue::text(dumpJson(cfg)),
         SqlValue::text(rowText(r, "updated_at"))});
  }

  if (tableExists(db, "provider_accounts") && tableExists(db, "provider_account_settings")) {
    for (const auto& r : db.query("SELECT * FROM provider_accounts")) {
      LegacyTemplate tpl;
      auto tit = templates.find(rowText(r, "template_id"));
      if (tit != templates.end()) tpl = tit->second;
      std::string templateId = rowText(r, "template_id");
      std::vector<std::string> templateIds;
      if (!templateId.empty()) templateIds.push_back(templateId);
      std::vector<std::string> baseUrls;
      std::string endpoint = rowText(r, "endpoint");
      if (!trim(endpoint).empty()) baseUrls.push_back(trim(endpoint));
      else if (!trim(tpl.baseUrl).empty()) baseUrls.push_back(trim(tpl.baseUrl));
      std::vector<std::string> protocols;
      if (!trim(tpl.protocol).empty()) {
        std::string c = canonicalProtocolChoice(tpl.protocol);
        if (!c.empty()) protocols.push_back(c);
      }
      Json::Value models(Json::arrayValue);
      Json::Value caps = parseObjectOrEmpty(tpl.capabilitiesJson);
      if (caps["models"].isArray()) {
        for (const auto& m : caps["models"]) {
          if (m.isString() && !trim(m.asString()).empty()) models.append(m.asString());
        }
      }
      Json::Value taskCfg = parseObjectOrEmpty(rowText(r, "nonsecret_config_json", "{}"));
      Json::Value cfg(Json::objectValue);
      cfg["model_mapping"] = parseObjectOrEmpty(tpl.modelMappingJson);
      if (taskCfg.isObject() && taskCfg["compaction"].isObject()) {
        cfg["compaction"] = taskCfg["compaction"];
      }
      std::string updatedAt = rowText(r, "updated_at");
      if (updatedAt.empty()) updatedAt = nowIso();
      db.execute(
          "INSERT OR IGNORE INTO provider_account_settings(account_id, template_ids_json, "
          "base_urls_json, auth_style, protocols_json, models_json, task_config_json, "
          "config_json, updated_at) VALUES(?,?,?,?,?,?,?,?,?)",
          {SqlValue::text(rowText(r, "id")), SqlValue::text(jsonArrayOf(templateIds)),
           SqlValue::text(jsonArrayOf(baseUrls)),
           SqlValue::text(tpl.authStyle.empty() ? "bearer" : tpl.authStyle),
           SqlValue::text(jsonArrayOf(protocols)), SqlValue::text(dumpJson(models)),
           SqlValue::text(dumpJson(taskCfg)), SqlValue::text(dumpJson(cfg)),
           SqlValue::text(updatedAt)});
    }
  }

  if (tableExists(db, "provider_keys") && tableExists(db, "provider_key_settings")) {
    for (const auto& r : db.query("SELECT * FROM provider_keys")) {
      std::string updatedAt = rowText(r, "updated_at");
      if (updatedAt.empty()) updatedAt = nowIso();
      db.execute(
          "INSERT OR IGNORE INTO provider_key_settings(key_id, protocols_json, models_json, "
          "base_url, auth_style, config_json, updated_at) VALUES(?,?,?,?,?,?,?)",
          {SqlValue::text(rowText(r, "id")), SqlValue::text("[]"), SqlValue::text("[]"),
           SqlValue::null(), SqlValue::null(), SqlValue::text("{}"),
           SqlValue::text(updatedAt)});
    }
  }
}

void migrateProviderModels(SqliteDb& db) {
  if (!tableExists(db, "provider_keys")) return;
  db.exec(R"sql(
    UPDATE provider_key_settings AS k
    SET protocols_json = CASE WHEN k.protocols_json = '[]' THEN a.protocols_json ELSE k.protocols_json END,
        auth_style = COALESCE(NULLIF(k.auth_style, ''), a.auth_style)
    FROM provider_keys AS p
    JOIN provider_account_settings AS a ON a.account_id = p.account_id
    WHERE k.key_id = p.id;
  )sql");
  std::map<std::string, Json::Value> templates;
  for (const auto& row : db.query("SELECT * FROM provider_template_configs")) {
    auto cfg = parseObjectOrEmpty(rowText(row, "config_json"));
    templates[rowText(row, "template_id")] = cfg["model_mapping"];
  }
  for (const auto& row : db.query("SELECT * FROM provider_account_settings")) {
    auto id = rowText(row, "account_id");
    auto cfg = parseObjectOrEmpty(rowText(row, "config_json"));
    Json::Value mapping(Json::objectValue);
    for (const auto& tid : parseJson(rowText(row, "template_ids_json"))) {
      const auto& rules = templates[tid.asString()];
      if (rules.isObject()) mapping = deepMergeJson(mapping, rules);
    }
    if (cfg["model_mapping"].isObject()) mapping = deepMergeJson(mapping, cfg["model_mapping"]);
    auto normalize = [&](const std::string& json) {
      Json::Value models(Json::arrayValue);
      for (const auto& entry : parseModelEntriesJson(parseJson(json))) {
        if (!entry.upstream.empty()) mapping[entry.name] = entry.upstream;
        const auto rule = mapping.get(entry.name, entry.name);
        models.append(rule.isString() ? rule.asString() : entry.name);
      }
      return dumpJson(models);
    };
    auto models = normalize(rowText(row, "models_json"));
    for (const auto& key : db.query(
             "SELECT s.* FROM provider_key_settings s JOIN provider_keys k ON k.id=s.key_id "
             "WHERE k.account_id=? ORDER BY k.created_at, k.id", {SqlValue::text(id)})) {
      auto keyCfg = parseObjectOrEmpty(rowText(key, "config_json"));
      if (keyCfg["model_mapping"].isObject())
        mapping = deepMergeJson(mapping, keyCfg["model_mapping"]);
      keyCfg.removeMember("model_mapping");
      db.execute("UPDATE provider_key_settings SET models_json=?, config_json=? WHERE key_id=?",
                 {SqlValue::text(normalize(rowText(key, "models_json"))),
                  SqlValue::text(dumpJson(keyCfg)), SqlValue::text(rowText(key, "key_id"))});
    }
    cfg["model_mapping"] = mapping;
    db.execute("UPDATE provider_account_settings SET models_json=?, config_json=? WHERE account_id=?",
               {SqlValue::text(models), SqlValue::text(dumpJson(cfg)), SqlValue::text(id)});
  }
}

} // namespace

void applyMigrations(SqliteDb& db, const std::string& migrationsDir) {
  db.exec(
      "CREATE TABLE IF NOT EXISTS schema_migrations ("
      "version INTEGER PRIMARY KEY, name TEXT NOT NULL, applied_at TEXT NOT NULL);");
  std::vector<Migration> migrations = loadMigrationsFromDir(migrationsDir);
  if (!migrationsDir.empty()) {
    const auto& embedded = embeddedMigrations();
    std::map<int, std::string> expected;
    for (const auto& migration : embedded) expected[migration.version] = migration.name;
    for (const auto& migration : migrations) {
      auto it = expected.find(migration.version);
      if (it == expected.end() || it->second != migration.name) {
        throw ConfigError("unknown external migration: " + std::to_string(migration.version));
      }
    }
    if (migrations.size() != expected.size()) {
      throw ConfigError("external migration directory is missing a migration");
    }
  }
  if (migrations.empty()) migrations = embeddedMigrations();

  std::set<int> applied;
  for (const auto& row : db.query("SELECT version FROM schema_migrations")) {
    applied.insert(static_cast<int>(rowInt(row, "version")));
  }
  bool hasPending = false;
  for (const auto& m : migrations) {
    if (!applied.count(m.version)) {
      hasPending = true;
      break;
    }
  }
  // Automatic backup before applying any pending migration to an existing
  // on-disk database. In-memory/test databases and brand-new empty files skip.
  if (hasPending && db.path() != ":memory:") {
    std::error_code ec;
    auto sz = std::filesystem::file_size(db.path(), ec);
    if (!ec && sz > 0) {
      std::string backupPath =
          db.path() + ".bak-" + std::to_string(nowMs()) + "-" + randomHex(2);
      db.backupTo(backupPath);
    }
  }

  Transaction txn(db);
  for (const auto& m : migrations) {
    if (applied.count(m.version)) continue;
    db.exec(m.sql);
    db.execute("INSERT INTO schema_migrations(version, name, applied_at) VALUES(?, ?, ?)",
               {SqlValue::integer(m.version), SqlValue::text(m.name), SqlValue::text(nowIso())});
    if (m.version == 8) copyLegacyProviderData(db);
    if (m.version == 10) migrateProviderModels(db);
  }
  // Also run the idempotent copy if migration 8 was already recorded (for
  // callers that upgrade legacy rows outside normal migration ordering).
  if (applied.count(8) && !hasPending) copyLegacyProviderData(db);
  txn.commit();
  bumpProviderCatalogGeneration();
}

} // namespace mr
