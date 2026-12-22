#include "matrixrouter/audit/store.h"

#include "matrixrouter/core/util.h"

namespace mr {

void AuditStore::record(const std::string& actorType, const std::string& actorId,
                        const std::string& action, const std::string& objectType,
                        const std::string& objectId, const std::string& detailJson,
                        std::optional<int> configVersion) {
  db_.execute(
      "INSERT INTO audit_events(id, actor_type, actor_id, action, object_type, object_id, "
      "config_version, detail_json, created_at) VALUES(?,?,?,?,?,?,?,?,?)",
      {SqlValue::text(newId()), SqlValue::text(actorType),
       actorId.empty() ? SqlValue::null() : SqlValue::text(actorId), SqlValue::text(action),
       SqlValue::text(objectType), SqlValue::text(objectId),
       configVersion ? SqlValue::integer(*configVersion) : SqlValue::null(),
       SqlValue::text(detailJson.empty() ? "{}" : detailJson), SqlValue::text(nowIso())});
}

void AuditStore::recordConfigVersion(const std::string& entityType, const std::string& entityId,
                                     int configVersion, const std::string& snapshotJson,
                                     const std::string& actorId, const std::string& note) {
  db_.execute(
      "INSERT INTO config_versions(id, entity_type, entity_id, config_version, snapshot_json, "
      "actor_id, note, created_at) VALUES(?,?,?,?,?,?,?,?)",
      {SqlValue::text(newId()), SqlValue::text(entityType), SqlValue::text(entityId),
       SqlValue::integer(configVersion), SqlValue::text(snapshotJson),
       actorId.empty() ? SqlValue::null() : SqlValue::text(actorId), SqlValue::text(note),
       SqlValue::text(nowIso())});
}

std::vector<AuditEvent> AuditStore::listAudit(int limit, int offset,
                                              const std::string& actionFilter) {
  std::vector<SqlRow> rows;
  if (actionFilter.empty()) {
    rows = db_.query(
        "SELECT * FROM audit_events ORDER BY created_at DESC, id DESC LIMIT ? OFFSET ?",
        {SqlValue::integer(limit), SqlValue::integer(offset)});
  } else {
    rows = db_.query(
        "SELECT * FROM audit_events WHERE action = ? ORDER BY created_at DESC, id DESC "
        "LIMIT ? OFFSET ?",
        {SqlValue::text(actionFilter), SqlValue::integer(limit), SqlValue::integer(offset)});
  }
  std::vector<AuditEvent> out;
  out.reserve(rows.size());
  for (const auto& r : rows) {
    AuditEvent e;
    e.id = rowText(r, "id");
    e.actorType = rowText(r, "actor_type");
    e.actorId = rowText(r, "actor_id");
    e.action = rowText(r, "action");
    e.objectType = rowText(r, "object_type");
    e.objectId = rowText(r, "object_id");
    if (!rowNull(r, "config_version")) {
      e.configVersion = static_cast<int>(rowInt(r, "config_version"));
    }
    e.detailJson = rowText(r, "detail_json", "{}");
    e.createdAt = rowText(r, "created_at");
    out.push_back(std::move(e));
  }
  return out;
}

std::vector<ConfigVersionRecord> AuditStore::listConfigVersions(const std::string& entityType,
                                                                const std::string& entityId) {
  auto rows = db_.query(
      "SELECT * FROM config_versions WHERE entity_type = ? AND entity_id = ? "
      "ORDER BY config_version DESC",
      {SqlValue::text(entityType), SqlValue::text(entityId)});
  std::vector<ConfigVersionRecord> out;
  out.reserve(rows.size());
  for (const auto& r : rows) {
    ConfigVersionRecord c;
    c.id = rowText(r, "id");
    c.entityType = rowText(r, "entity_type");
    c.entityId = rowText(r, "entity_id");
    c.configVersion = static_cast<int>(rowInt(r, "config_version"));
    c.snapshotJson = rowText(r, "snapshot_json", "{}");
    c.actorId = rowText(r, "actor_id");
    c.note = rowText(r, "note");
    c.createdAt = rowText(r, "created_at");
    out.push_back(std::move(c));
  }
  return out;
}

} // namespace mr
