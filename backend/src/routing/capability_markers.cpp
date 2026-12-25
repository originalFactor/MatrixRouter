#include "matrixrouter/routing/capability_markers.h"

#include <algorithm>
#include <cstdio>
#include <ctime>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

CapabilityMarker markerFromRow(const SqlRow& r) {
  CapabilityMarker m;
  m.id = rowText(r, "id");
  m.accountId = rowText(r, "account_id");
  m.keyId = rowText(r, "key_id");
  m.model = rowText(r, "model");
  m.protocol = rowText(r, "protocol");
  m.feature = rowText(r, "feature");
  m.fingerprint = rowText(r, "fingerprint");
  m.markedAt = rowText(r, "marked_at");
  m.expiresAt = rowText(r, "expires_at");
  m.probeUntil = rowText(r, "probe_until");
  m.lastError = rowText(r, "last_error");
  return m;
}

int64_t isoToMs(const std::string& iso) {
  int year = 0, mon = 0, day = 0, hour = 0, min = 0, sec = 0, millis = 0;
  if (std::sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d.%dZ", &year, &mon, &day, &hour, &min, &sec,
                  &millis) < 6) {
    return nowMs();
  }
  std::tm tm{};
  tm.tm_year = year - 1900;
  tm.tm_mon = mon - 1;
  tm.tm_mday = day;
  tm.tm_hour = hour;
  tm.tm_min = min;
  tm.tm_sec = sec;
#ifdef _WIN32
  time_t t = _mkgmtime(&tm);
#else
  time_t t = timegm(&tm);
#endif
  if (t == static_cast<time_t>(-1)) return nowMs();
  return static_cast<int64_t>(t) * 1000 + millis;
}

std::string isoAddSeconds(const std::string& iso, int seconds) {
  return isoFromMs(isoToMs(iso) + static_cast<int64_t>(seconds) * 1000);
}

} // namespace

std::string capabilityFingerprint(const std::vector<std::string>& baseUrls,
                                  const std::vector<std::string>& protocolChoices,
                                  const std::string& keyCiphertext,
                                  const std::string& authStyle) {
  std::string material = "matrixrouter-capability-marker-v1\n";
  material += "base_urls:";
  for (const auto& u : baseUrls) {
    material += "\n";
    material += u;
  }
  material += "\nprotocols:";
  for (const auto& p : protocolChoices) {
    material += "\n";
    material += p;
  }
  material += "\nkey:";
  material += keyCiphertext;
  material += "\nauth:";
  material += authStyle;
  return sha256Hex(material);
}

std::string CapabilityMarkerStore::makeId(const std::string& accountId, const std::string& keyId,
                                          const std::string& model, const std::string& protocol,
                                          const std::string& feature) {
  std::string material = "matrixrouter-capability-marker-id-v1\n" + accountId + "\n" + keyId +
                         "\n" + model + "\n" + protocol + "\n" + feature;
  return "cap_" + sha256Hex(material);
}

CapabilityMarkerCheck CapabilityMarkerStore::check(
    const std::string& accountId, const std::string& keyId, const std::string& model,
    const std::string& protocol, const std::string& feature, const std::string& fingerprint,
    const std::string& nowIsoValue, int ttlSeconds, int probeWindowSeconds) {
  (void)ttlSeconds;
  CapabilityMarkerCheck out;
  auto row = db_.queryOne(
      "SELECT * FROM capability_markers WHERE account_id = ? AND key_id = ? AND model = ? "
      "AND protocol = ? AND feature = ?",
      {SqlValue::text(accountId), SqlValue::text(keyId), SqlValue::text(model),
       SqlValue::text(protocol), SqlValue::text(feature)});
  if (!row) return out;
  CapabilityMarker m = markerFromRow(*row);
  out.marker = m;
  if (m.fingerprint != fingerprint) {
    db_.execute("DELETE FROM capability_markers WHERE id = ?", {SqlValue::text(m.id)});
    out.marker = CapabilityMarker();
    out.configChanged = true;
    return out;
  }
  if (m.expiresAt > nowIsoValue) {
    out.state = CapabilityMarkerState::Active;
    return out;
  }
  if (!m.probeUntil.empty() && m.probeUntil > nowIsoValue) {
    out.state = CapabilityMarkerState::Active;
    return out;
  }
  std::string probeUntil =
      isoAddSeconds(nowIsoValue, std::max(1, probeWindowSeconds));
  int64_t changed = db_.execute(
      "UPDATE capability_markers SET probe_until = ? WHERE id = ? AND expires_at <= ? "
      "AND (probe_until IS NULL OR probe_until = '' OR probe_until <= ?)",
      {SqlValue::text(probeUntil), SqlValue::text(m.id), SqlValue::text(nowIsoValue),
       SqlValue::text(nowIsoValue)});
  if (changed > 0) {
    out.state = CapabilityMarkerState::Probe;
    out.marker.probeUntil = probeUntil;
    return out;
  }
  out.state = CapabilityMarkerState::Active;
  return out;
}

void CapabilityMarkerStore::mark(const std::string& accountId, const std::string& keyId,
                                 const std::string& model, const std::string& protocol,
                                 const std::string& feature, const std::string& fingerprint,
                                 int ttlSeconds, const std::string& lastError,
                                 const std::string& nowIsoValue) {
  std::string now = nowIsoValue.empty() ? nowIso() : nowIsoValue;
  std::string expires = isoAddSeconds(now, std::max(1, ttlSeconds));
  std::string id = makeId(accountId, keyId, model, protocol, feature);
  std::string err = sanitizeForLog(lastError, 300);
  db_.execute(
      "INSERT INTO capability_markers(id, account_id, key_id, model, protocol, feature, "
      "fingerprint, marked_at, expires_at, probe_until, last_error) "
      "VALUES(?,?,?,?,?,?,?,?,?,NULL,?) "
      "ON CONFLICT(account_id, key_id, model, protocol, feature) DO UPDATE SET "
      "id = excluded.id, fingerprint = excluded.fingerprint, marked_at = excluded.marked_at, "
      "expires_at = excluded.expires_at, probe_until = NULL, last_error = excluded.last_error",
      {SqlValue::text(id), SqlValue::text(accountId), SqlValue::text(keyId),
       SqlValue::text(model), SqlValue::text(protocol), SqlValue::text(feature),
       SqlValue::text(fingerprint), SqlValue::text(now), SqlValue::text(expires),
       SqlValue::text(err)});
}

void CapabilityMarkerStore::clear(const std::string& accountId, const std::string& keyId,
                                  const std::string& model, const std::string& protocol,
                                  const std::string& feature) {
  db_.execute(
      "DELETE FROM capability_markers WHERE account_id = ? AND key_id = ? AND model = ? "
      "AND protocol = ? AND feature = ?",
      {SqlValue::text(accountId), SqlValue::text(keyId), SqlValue::text(model),
       SqlValue::text(protocol), SqlValue::text(feature)});
}

bool CapabilityMarkerStore::clearById(const std::string& id) {
  return db_.execute("DELETE FROM capability_markers WHERE id = ?", {SqlValue::text(id)}) > 0;
}

std::vector<CapabilityMarker> CapabilityMarkerStore::list() {
  std::vector<CapabilityMarker> out;
  for (const auto& row :
       db_.query("SELECT * FROM capability_markers ORDER BY marked_at DESC, id ASC")) {
    out.push_back(markerFromRow(row));
  }
  return out;
}

int CapabilityMarkerStore::cleanupExpired(const std::string& nowIsoValue, int graceSeconds) {
  std::string cutoff = isoAddSeconds(nowIsoValue, -std::max(0, graceSeconds));
  return static_cast<int>(db_.execute(
      "DELETE FROM capability_markers WHERE expires_at < ?", {SqlValue::text(cutoff)}));
}

} // namespace mr
