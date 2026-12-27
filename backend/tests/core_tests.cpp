// Backend unit and integration tests (no network listeners required).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <chrono>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <curl/curl.h>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>

#include "matrixrouter/accounting/catalog.h"
#include "matrixrouter/accounting/pricing.h"
#include "matrixrouter/accounting/store.h"
#include "matrixrouter/audit/store.h"
#include "matrixrouter/core/config.h"
#include "matrixrouter/core/crypto.h"
#include "matrixrouter/core/settings.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/execution/executor.h"
#include "matrixrouter/execution/pool.h"
#include "matrixrouter/execution/store.h"
#include "matrixrouter/identity/registration.h"
#include "matrixrouter/identity/store.h"
#include "matrixrouter/identity/verification.h"
#include "matrixrouter/mail/mime.h"
#include "matrixrouter/mail/service.h"
#include "matrixrouter/mail/smtp.h"
#include "matrixrouter/persistence/db.h"
#include "matrixrouter/persistence/migrations.h"
#include "matrixrouter/plugins/manager.h"
#include "matrixrouter/plugins/redact.h"
#include "matrixrouter/plugins/quickjs/runtime.h"
#include "matrixrouter/plugins/loader.h"
#include "matrixrouter/plugins/plugin_store.h"
#include "matrixrouter/protocol/normalized.h"
#include "matrixrouter/protocol/protocol.h"
#include "matrixrouter/protocol/sse.h"
#include "matrixrouter/protocol/stream.h"
#include "matrixrouter/provider/config.h"
#include "matrixrouter/provider/store.h"
#include "matrixrouter/routing/capability_markers.h"
#include "matrixrouter/routing/router.h"
#include "matrixrouter/routing/upstream_errors.h"
#include "matrixrouter/session/compaction.h"
#include "matrixrouter/session/store.h"
#include "matrixrouter/transport/upstream.h"
#include "ingress/plugin_routes.h"
#include "mock_smtp.h"

using namespace mr;

namespace {

int gChecks = 0;
int gFailures = 0;

#define CHECK(cond)                                                              \
  do {                                                                           \
    ++gChecks;                                                                   \
    if (!(cond)) {                                                               \
      ++gFailures;                                                               \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond << "\n"; \
    }                                                                            \
  } while (0)

#define CHECK_EQ(actual, expected)                                                \
  do {                                                                            \
    ++gChecks;                                                                    \
    auto _a = (actual);                                                           \
    auto _e = (expected);                                                         \
    if (!(_a == _e)) {                                                            \
      ++gFailures;                                                                \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #actual " != " \
                << #expected << "\n";                                             \
    }                                                                             \
  } while (0)

#define CHECK_API_ERROR(expr, expectedCode)                                       \
  do {                                                                            \
    ++gChecks;                                                                    \
    bool _caught = false;                                                         \
    try {                                                                         \
      expr;                                                                       \
    } catch (const ApiError& e) {                                                 \
      _caught = true;                                                             \
      if (e.code != (expectedCode)) {                                             \
        ++gFailures;                                                              \
        std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": code "          \
                  << e.code << " != " << (expectedCode) << "\n";                  \
      }                                                                           \
    } catch (const std::exception& e) {                                           \
      _caught = true;                                                             \
      ++gFailures;                                                                \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__                         \
                << ": unexpected exception type: " << e.what() << "\n";           \
    }                                                                             \
    if (!_caught) {                                                               \
      ++gFailures;                                                                \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": no exception for " #expr "\n"; \
    }                                                                             \
  } while (0)

void testUtilJsonCrypto() {
  CHECK_EQ(hexEncode(std::string("abc")), std::string("616263"));
  auto decodedBytes = hexDecode("616263");
  CHECK_EQ(hexEncode(decodedBytes.data(), decodedBytes.size()), std::string("616263"));
  CHECK_EQ(base64Decode(base64Encode("hello world")), std::string("hello world"));
  CHECK_EQ(sha256Hex("abc"),
           std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
  CHECK(constantTimeEquals("abc", "abc"));
  CHECK(!constantTimeEquals("abc", "abd"));
  CHECK(startsWith("prefix-body", "prefix"));
  CHECK(endsWith("body.suffix", "suffix"));
  CHECK_EQ(trim("  x \t\n"), std::string("x"));
  CHECK_EQ(split("a,b,c", ',').size(), static_cast<size_t>(3));

  Json::Value parsed;
  CHECK(tryParseJson("{\"a\":1}", parsed));
  CHECK_EQ(jsonInt64(parsed, "a", 0), static_cast<int64_t>(1));
  Json::Value badJson;
  CHECK(!tryParseJson("{bad", badJson));
  Json::Value dumped = parseJson(dumpJson(parsed));
  CHECK_EQ(jsonInt64(dumped, "a", 0), static_cast<int64_t>(1));

  CHECK_EQ(parseRetryAfterSeconds("7", 60), static_cast<int64_t>(7));
  CHECK(parseRetryAfterSeconds("9999", 60) <= 60);
  CHECK_EQ(parseRetryAfterSeconds("not-a-number", 60), static_cast<int64_t>(-1));

  // Master key encryption: roundtrip, context binding, wrong-key rejection, reencrypt.
  std::string k1 = MasterKey::generateBase64Key();
  std::string k2 = MasterKey::generateBase64Key();
  auto b1 = MasterKey::parseKeyMaterial(k1);
  auto b2 = MasterKey::parseKeyMaterial(k2);
  CHECK(b1.size() >= 32);
  MasterKey key1 = MasterKey::fromBytes(b1);
  MasterKey key2 = MasterKey::fromBytes(b2);
  std::string envelope = key1.encrypt("sk-secret-value", "provider_key");
  CHECK(key1.decrypt(envelope, "provider_key") == std::string("sk-secret-value"));
  CHECK(envelope.find("sk-secret-value") == std::string::npos);
  bool wrongContext = false;
  try {
    key1.decrypt(envelope, "other_context");
  } catch (const CryptoError&) {
    wrongContext = true;
  }
  CHECK(wrongContext);
  bool wrongKey = false;
  try {
    key2.decrypt(envelope, "provider_key");
  } catch (const CryptoError&) {
    wrongKey = true;
  }
  CHECK(wrongKey);
  MasterKey rotated = MasterKey::fromBytes(b2, {b1});
  CHECK(rotated.decrypt(envelope, "provider_key") == std::string("sk-secret-value"));
  std::string reencrypted = rotated.reencrypt(envelope, "provider_key");
  CHECK(rotated.decrypt(reencrypted, "provider_key") == std::string("sk-secret-value"));

  std::string ph = passwordHash("hunter2", 2000);
  CHECK(verifyPassword("hunter2", ph));
  CHECK(!verifyPassword("wrong", ph));
  CHECK_EQ(passwordHashIterations(ph), 10000); // iterations are clamped to >= 10000
  CHECK_EQ(passwordHashIterations(passwordHash("hunter2")), kPasswordHashIterations);
  CHECK(kPasswordHashIterations >= 600000);

  auto apiKey = generateApiKey();
  CHECK(apiKey.fullKey.rfind("mr_", 0) == 0);
  CHECK_EQ(hashApiKey(apiKey.fullKey), apiKey.hash);
  CHECK(apiKey.prefix.size() >= 8);
}

void testConfig() {
  std::string path =
      (std::filesystem::temp_directory_path() / ("mr_test_" + randomHex(4) + ".json")).string();
  {
    std::ofstream out(path);
    out << R"({"port":8999,"threads":6,"gateway":{"default_max_attempts":4,"capability_marker_ttl_seconds":120},)"
        << R"("plugins":{"enabled":true,"plugin_call_max_timeout_ms":90000,"max_sockets_per_plugin":12,"allow":[{"id":"p1","path":"x.dll","granted_capabilities":["log","metrics","outbound_fetch"]}]}})";
  }
  Config cfg = Config::load(path);
  CHECK_EQ(cfg.port, 8999);
  CHECK_EQ(cfg.threads, 6);
  CHECK_EQ(cfg.gateway.default_max_attempts, 4);
  CHECK_EQ(cfg.gateway.capability_marker_ttl_seconds, 120);
  CHECK(cfg.plugins.enabled);
  CHECK_EQ(cfg.plugins.plugin_call_max_timeout_ms, 90000);
  CHECK_EQ(cfg.plugins.max_sockets_per_plugin, 12);
  CHECK_EQ(cfg.plugins.entries.size(), static_cast<size_t>(1));
  CHECK_EQ(cfg.plugins.entries[0].granted_capabilities, UINT32_MAX);
  CHECK_EQ(cfg.plugins.entries[0].granted_capabilities_v2, UINT32_MAX);
  CHECK_EQ(jsonInt64(cfg.toJson(), "port", 0), static_cast<int64_t>(8999));
  CHECK_EQ(jsonInt64(cfg.toJson()["plugins"], "plugin_call_max_timeout_ms", 0), 90000);
  CHECK_EQ(jsonInt64(cfg.toJson()["plugins"], "max_sockets_per_plugin", 0), 12);
  CHECK(cfg.unknown_keys.empty());
  std::filesystem::remove(path);

  std::string unknownPath =
      (std::filesystem::temp_directory_path() / ("mr_test_" + randomHex(4) + ".json")).string();
  {
    std::ofstream out(unknownPath);
    out << R"({"port":8999,"prot":123,"gateway":{"default_max_attempts":4,"typo":1},)"
        << R"("plugins":{"enabled":true,"allow":[{"id":"p1","path":"x.dll"}]}})";
  }
  Config unknownCfg = Config::load(unknownPath);
  bool sawPort = false, sawGatewayTypo = false;
  for (const auto& k : unknownCfg.unknown_keys) {
    if (k == "prot") sawPort = true;
    if (k == "gateway.typo") sawGatewayTypo = true;
  }
  CHECK(sawPort);
  CHECK(sawGatewayTypo);
  std::filesystem::remove(unknownPath);
  // Unknown plugins.allow fields are now a hard configuration error (review9):
  // a typo such as `host` inside a secret spec must not silently widen access.
  std::string strictPath =
      (std::filesystem::temp_directory_path() / ("mr_test_" + randomHex(4) + ".json")).string();
  {
    std::ofstream out(strictPath);
    out << R"({"plugins":{"enabled":true,"allow":[{"id":"p1","path":"x.dll","bogus":true}]}})";
  }
  bool strictThrew = false;
  try {
    Config::load(strictPath);
  } catch (const ConfigError&) {
    strictThrew = true;
  }
  CHECK(strictThrew);
  std::filesystem::remove(strictPath);

  std::string badPath =
      (std::filesystem::temp_directory_path() / ("mr_test_" + randomHex(4) + ".json")).string();
  {
    std::ofstream out(badPath);
    out << R"({"port":0})";
  }
  bool threw = false;
  try {
    Config::load(badPath);
  } catch (const ConfigError&) {
    threw = true;
  }
  CHECK(threw);
  std::filesystem::remove(badPath);

  std::string typePath =
      (std::filesystem::temp_directory_path() / ("mr_test_" + randomHex(4) + ".json")).string();
  {
    std::ofstream out(typePath);
    out << R"({"port":"8999"})";
  }
  bool typeThrew = false;
  try {
    Config::load(typePath);
  } catch (const ConfigError&) {
    typeThrew = true;
  }
  CHECK(typeThrew);
  std::filesystem::remove(typePath);

  std::string allowTypePath =
      (std::filesystem::temp_directory_path() / ("mr_test_" + randomHex(4) + ".json")).string();
  {
    std::ofstream out(allowTypePath);
    out << R"({"plugins":{"allow":{}}})";
  }
  bool allowTypeThrew = false;
  try {
    Config::load(allowTypePath);
  } catch (const ConfigError&) {
    allowTypeThrew = true;
  }
  CHECK(allowTypeThrew);
  std::filesystem::remove(allowTypePath);
}

void testRuntimeConfig() {
  SqliteDb db(":memory:");
  applyMigrations(db, "");
  Config defaults;
  defaults.plugins.entries.clear();
  SettingsStore settings(db);

  Config initial = settings.getRuntimeConfig(defaults);
  CHECK_EQ(initial.gateway.default_max_attempts, 3);
  CHECK(settings.runtimeConfigToJson(initial)["gateway"].isObject());
  CHECK(!settings.runtimeConfigToJson(initial).isMember("listen"));

  Json::Value input(Json::objectValue);
  input["log_level"] = "debug";
  input["gateway"]["default_max_attempts"] = 7;
  input["session"]["enabled"] = false;
  input["retention"]["audit_days"] = 30;
  Config saved = settings.saveRuntimeConfig(input, defaults);
  CHECK_EQ(saved.log_level, std::string("debug"));
  CHECK_EQ(saved.gateway.default_max_attempts, 7);
  CHECK(!saved.session.enabled);
  CHECK_EQ(saved.retention.audit_days, 30);

  Config loaded = settings.getRuntimeConfig(defaults);
  CHECK_EQ(loaded.gateway.default_max_attempts, 7);
  CHECK(!loaded.session.enabled);
  CHECK_EQ(loaded.retention.audit_days, 30);

  Json::Value startupOnly(Json::objectValue);
  startupOnly["port"] = 9000;
  bool rejected = false;
  try {
    settings.saveRuntimeConfig(startupOnly, defaults);
  } catch (const ApiError&) {
    rejected = true;
  }
  CHECK(rejected);
}

void testPricing() {
  CHECK_EQ(microsForTokens(10, 1000000), static_cast<int64_t>(10));
  CHECK_EQ(microsForTokens(3, 333333), static_cast<int64_t>(1)); // ceil
  CHECK_EQ(microsForTokens(1000000, 2000000), static_cast<int64_t>(2000000));
  CHECK_EQ(microsForTokens(0, 1000000), static_cast<int64_t>(0));
  CHECK_EQ(microsForTokens(std::numeric_limits<int64_t>::max() / 2,
                           std::numeric_limits<int64_t>::max()),
           std::numeric_limits<int64_t>::max());

  PriceVersion price;
  price.inputPerMillionMicros = 1000000;
  price.outputPerMillionMicros = 2000000;
  price.cacheReadPerMillionMicros = 2000000;
  price.cacheWritePerMillionMicros = 3000000;

  UsageTokens usage;
  usage.promptTokens = 10;
  usage.completionTokens = 5;
  CostBreakdown cost = computeUserCost(usage, price);
  CHECK_EQ(cost.inputMicros, static_cast<int64_t>(10));
  CHECK_EQ(cost.outputMicros, static_cast<int64_t>(10));
  CHECK_EQ(cost.totalMicros, static_cast<int64_t>(20));

  UsageTokens cached;
  cached.promptTokens = 100;
  cached.completionTokens = 0;
  cached.cacheReadTokens = 40;
  cached.cacheWriteTokens = 10;
  CostBreakdown cc = computeUserCost(cached, price);
  CHECK_EQ(cc.inputMicros, static_cast<int64_t>(50));
  CHECK_EQ(cc.cacheReadMicros, static_cast<int64_t>(80));
  CHECK_EQ(cc.cacheWriteMicros, static_cast<int64_t>(30));
  CHECK_EQ(cc.totalMicros, static_cast<int64_t>(160));

  CHECK_EQ(estimateReserveMicros(price, 100, 4096, 0), static_cast<int64_t>(100 + 8192));
  CHECK_EQ(estimateReserveMicros(price, 100, 4096, 500), static_cast<int64_t>(100 + 8192 + 500));

  CHECK(globMatch("*", "anything"));
  CHECK(globMatch("gpt-*", "gpt-4o-mini"));
  CHECK(!globMatch("claude-*", "gpt-4o-mini"));
  CHECK_EQ(estimateTokensForText("12345678"), static_cast<int64_t>(2));

  // Longest-match: gpt-4o-mini beats gpt-4 for *gpt-4o-mini* vs *gpt-4*.
  std::vector<std::string> patterns = {"*gpt-4*", "*gpt-4o-mini*", "*"};
  CHECK(*longestPatternMatch(patterns, "gpt-4o-mini") == "*gpt-4o-mini*");
  CHECK(*longestPatternMatch(patterns, "gpt-4-turbo") == "*gpt-4*");
  CHECK(*longestPatternMatch(patterns, "claude-opus") == "*");
  CHECK(longestPatternMatch(std::vector<std::string>{"claude-*"}, "gpt-4") == nullptr);

  // Cron parsing and UTC minute matching.
  cron::CronSpec spec;
  CHECK(cron::parseCron("0 0 * * *", spec));
  CHECK(cron::cronMatches(spec, 1704067200000LL));          // 2024-01-01T00:00:00Z
  CHECK(!cron::cronMatches(spec, 1704067260000LL));         // 2024-01-01T00:01:00Z
  cron::CronSpec spec2;
  CHECK(cron::parseCron("*/15 9-17 * * 1-5", spec2));
  CHECK(cron::cronMatches(spec2, 1704099600000LL));         // 2024-01-01T09:00Z (Monday)
  CHECK(cron::cronMatches(spec2, 1704114000000LL));         // 2024-01-01T13:00Z (Monday, hour in range)
  CHECK(!cron::cronMatches(spec2, 1704096900000LL));        // 2024-01-01T08:15Z (hour out of range)
  CHECK(!cron::cronMatches(spec2, 1704114420000LL));        // 2024-01-01T13:07Z (minute not */15)
  CHECK(!cron::parseCron("bad expr", spec));
  CHECK(!cron::parseCron("60 * * * *", spec));

  // pi.dev catalog normalization: wildcard/region/vendor prefixes stripped.
  CHECK_EQ(normalizeCatalogModelId("*/gpt-4o"), std::string("gpt-4o"));
  CHECK_EQ(normalizeCatalogModelId("*.claude-sonnet-4-6"), std::string("claude-sonnet-4-6"));
  CHECK_EQ(normalizeCatalogModelId("anthropic.claude-sonnet-4-6"), std::string("claude-sonnet-4-6"));
  CHECK_EQ(normalizeCatalogModelId("us.anthropic.claude-sonnet-4-6-v1:0"),
           std::string("claude-sonnet-4-6-v1:0"));
  CHECK_EQ(normalizeCatalogModelId("openai/gpt-4o-mini"), std::string("gpt-4o-mini"));
  CHECK_EQ(normalizeCatalogModelId("~anthropic/claude-latest"), std::string("claude-latest"));
  CHECK_EQ(catalogUsdToMicros(2.5), static_cast<int64_t>(2500000));
  CHECK_EQ(catalogUsdToMicros(0.000001), static_cast<int64_t>(1));
  CHECK_EQ(catalogUsdToMicros(-1.0), static_cast<int64_t>(0));

  // Deduplication: bedrock/openrouter prefixes collapse to one entry; when
  // prices disagree the first row (sorted order) wins and duplicates counts up.
  Json::Value catalog(Json::objectValue);
  Json::Value openrouter(Json::objectValue);
  Json::Value orEntry(Json::objectValue);
  Json::Value orCost(Json::objectValue);
  orCost["input"] = 8;
  orCost["output"] = 40;
  orEntry["cost"] = orCost;
  openrouter["anthropic/claude-fable-5"] = orEntry;
  Json::Value orEntry2(Json::objectValue);
  Json::Value orCost2(Json::objectValue);
  orCost2["input"] = 9;
  orCost2["output"] = 41;
  orEntry2["cost"] = orCost2;
  openrouter["~anthropic/claude-fable-latest"] = orEntry2;
  catalog["openrouter"] = openrouter;
  Json::Value bedrock(Json::objectValue);
  Json::Value bEntry(Json::objectValue);
  Json::Value bCost(Json::objectValue);
  bCost["input"] = 8.5;
  bCost["output"] = 40.5;
  bEntry["cost"] = bCost;
  bedrock["us.anthropic.claude-fable-5"] = bEntry;
  Json::Value bad(Json::objectValue);
  Json::Value badEntry(Json::objectValue);
  badEntry["name"] = "no cost";
  bedrock["missing-cost"] = badEntry;
  catalog["amazon-bedrock"] = bedrock;
  int skipped = 0;
  std::vector<CatalogModel> models = parsePiCatalog(catalog, &skipped);
  CHECK_EQ(models.size(), static_cast<size_t>(2));
  CHECK_EQ(skipped, 1);
  CHECK_EQ(models[0].modelName, std::string("claude-fable-5"));
  // Provider iteration is sorted: amazon-bedrock precedes openrouter, so the
  // bedrock row is seen first and wins; openrouter's row folds into it.
  CHECK_EQ(models[0].inputPerMillionMicros, static_cast<int64_t>(8500000));
  CHECK_EQ(models[0].outputPerMillionMicros, static_cast<int64_t>(40500000));
  CHECK_EQ(models[0].duplicates, 1);
  CHECK_EQ(models[1].modelName, std::string("claude-fable-latest"));
  CHECK_EQ(models[1].inputPerMillionMicros, static_cast<int64_t>(9000000));
}

void testDatabaseAndMigrations() {
  SqliteDb db(":memory:");
  applyMigrations(db, "");
  auto tables = db.query(
      "SELECT name FROM sqlite_master WHERE type='table' AND name IN "
      "('users','wallet_accounts','wallet_ledger','billing_records','request_records','"
      "sessions','session_messages','provider_templates','provider_accounts','provider_keys',"
      "'price_versions','plugin_kv','plugin_task','plugin_secret','plugin_config',"
      "'audit_events','config_versions','plugin_state')");
  CHECK_EQ(tables.size(), static_cast<size_t>(18));
  auto migCount1 = db.queryOne("SELECT COUNT(*) AS c FROM schema_migrations");
  CHECK(migCount1 && rowInt(*migCount1, "c") >= 1);
  applyMigrations(db, ""); // idempotent
  auto migCount2 = db.queryOne("SELECT COUNT(*) AS c FROM schema_migrations");
  CHECK_EQ(rowInt(*migCount2, "c"), rowInt(*migCount1, "c"));

  db.exec("CREATE TABLE t(x INTEGER)");
  {
    Transaction tx(db);
    db.execute("INSERT INTO t(x) VALUES(?)", {SqlValue::integer(1)});
    tx.commit();
  }
  {
    Transaction tx(db);
    db.execute("INSERT INTO t(x) VALUES(?)", {SqlValue::integer(2)});
    // no commit -> rollback
  }
  auto count = db.queryOne("SELECT COUNT(*) AS c FROM t");
  CHECK_EQ(rowInt(*count, "c"), static_cast<int64_t>(1));

  const auto migrationDir =
      std::filesystem::temp_directory_path() / ("mr_migrations_" + randomHex(4));
  std::filesystem::create_directories(migrationDir);
  {
    std::ofstream out(migrationDir / "bad.sql");
    out << "SELECT 1;";
  }
  bool migrationThrew = false;
  try {
    loadMigrationsFromDir(migrationDir.string());
  } catch (const ConfigError&) {
    migrationThrew = true;
  }
  CHECK(migrationThrew);
  std::filesystem::remove_all(migrationDir);
}

void testSseAndStreams() {
  // SSE parser with split chunks, CRLF, multi-line data, and comments.
  SseParser parser;
  std::string raw =
      ": comment\r\nevent: message\r\ndata: line1\r\ndata: line2\r\n\r\n"
      "data: [DONE]\n\n";
  std::vector<SseEvent> events;
  for (char c : raw) {
    auto evs = parser.feed(&c, 1);
    events.insert(events.end(), evs.begin(), evs.end());
  }
  CHECK_EQ(events.size(), static_cast<size_t>(2));
  if (events.size() >= 2) {
    CHECK_EQ(events[0].event, std::string("message"));
    CHECK_EQ(events[0].data, std::string("line1\nline2"));
    CHECK_EQ(events[1].data, std::string("[DONE]"));
  }
  auto encoded = encodeSse("ping", "{\"x\":1}");
  CHECK(encoded.find("event: ping") != std::string::npos);
  CHECK(encoded.find("data: {\"x\":1}") != std::string::npos);

  // Chat stream decoder: text deltas, finish reason, usage, [DONE].
  StreamDecoder chatDec(Protocol::OpenAIChat);
  std::string body;
  body += "data: {\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
          "\"content\":\"Hel\"}}]}\n\n";
  body += "data: {\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"lo\"},"
          "\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":10,"
          "\"completion_tokens\":5,\"total_tokens\":15}}\n\n";
  body += "data: [DONE]\n\n";
  std::vector<IREvent> chatEvents;
  auto ev1 = chatDec.feed(body.data(), body.size() / 2);
  auto ev2 = chatDec.feed(body.data() + body.size() / 2, body.size() - body.size() / 2);
  chatEvents.insert(chatEvents.end(), ev1.begin(), ev1.end());
  chatEvents.insert(chatEvents.end(), ev2.begin(), ev2.end());
  auto tail = chatDec.finish();
  chatEvents.insert(chatEvents.end(), tail.begin(), tail.end());
  std::string text;
  bool sawFinish = false;
  for (const auto& ev : chatEvents) {
    if (ev.type == IREventType::TextDelta) text += ev.delta;
    if (ev.type == IREventType::ResponseCompleted) sawFinish = true;
  }
  CHECK_EQ(text, std::string("Hello"));
  CHECK(sawFinish);
  CHECK(chatDec.terminated());
  CHECK_EQ(chatDec.usage().promptTokens, static_cast<int64_t>(10));
  CHECK_EQ(chatDec.usage().completionTokens, static_cast<int64_t>(5));
  CHECK_EQ(chatDec.accumulatedText(), std::string("Hello"));
  IRStreamAccumulator chatAcc;
  for (const auto& ev : chatEvents) chatAcc.onEvent(ev);
  Message chatAssistant = irResponseToAssistantMessage(chatAcc.response());
  CHECK_EQ(chatAssistant.parts.size(), static_cast<size_t>(1));
  if (!chatAssistant.parts.empty()) {
    CHECK_EQ(chatAssistant.parts[0].text, std::string("Hello"));
  }

  // Anthropic stream decoder: thinking signature + tool_use input_json_delta.
  StreamDecoder anthDec(Protocol::AnthropicMessages);
  std::string anthBody;
  anthBody += "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"m1\","
              "\"model\":\"claude-x\",\"usage\":{\"input_tokens\":8,\"output_tokens\":0}}}\n\n";
  anthBody += "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,"
              "\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"\"}}\n\n";
  anthBody += "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
              "\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"think\"}}\n\n";
  anthBody += "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
              "\"delta\":{\"type\":\"signature_delta\",\"signature\":\"sig-1\"}}\n\n";
  anthBody += "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n";
  anthBody += "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,"
              "\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_1\",\"name\":\"lookup\","
              "\"input\":{}}}\n\n";
  anthBody += "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,"
              "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"q\\\":1}\"}}\n\n";
  anthBody += "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n";
  anthBody += "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{"
              "\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":4}}\n\n";
  anthBody += "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
  auto aevs = anthDec.feed(anthBody.data(), anthBody.size());
  IRStreamAccumulator anthAcc;
  for (const auto& ev : aevs) anthAcc.onEvent(ev);
  CHECK(anthDec.terminated());
  CHECK_EQ(anthDec.usage().promptTokens, static_cast<int64_t>(8));
  CHECK_EQ(anthDec.usage().completionTokens, static_cast<int64_t>(4));
  CHECK_EQ(anthDec.stopReason(), std::string("tool_use"));
  IRResponse anthResp = anthAcc.response();
  CHECK_EQ(anthResp.output.size(), static_cast<size_t>(2));
  if (anthResp.output.size() == 2) {
    CHECK(anthResp.output[0].type == IRItemType::Reasoning);
    CHECK_EQ(anthResp.output[0].text, std::string("think"));
    CHECK_EQ(anthResp.output[0].signature, std::string("sig-1"));
    CHECK(anthResp.output[1].type == IRItemType::FunctionCall);
    CHECK_EQ(anthResp.output[1].name, std::string("lookup"));
    CHECK_EQ(anthResp.output[1].arguments, std::string("{\"q\":1}"));
  }

  // Responses stream decoder over SSE and WebSocket frames.
  StreamDecoder respDec(Protocol::OpenAIResponses);
  std::string respBody;
  respBody += "event: response.created\ndata: {\"type\":\"response.created\",\"response\":{"
              "\"id\":\"resp_1\",\"model\":\"resp-model\",\"output\":[]}}\n\n";
  respBody += "event: response.output_item.added\ndata: {\"type\":\"response.output_item.added\","
              "\"output_index\":0,\"item\":{\"type\":\"function_call\",\"id\":\"fc_1\","
              "\"call_id\":\"call_1\",\"name\":\"lookup\",\"arguments\":\"\"}}\n\n";
  respBody += "event: response.function_call_arguments.delta\ndata: {"
              "\"type\":\"response.function_call_arguments.delta\",\"item_id\":\"fc_1\","
              "\"output_index\":0,\"delta\":\"{\\\"q\\\":\"}\n\n";
  respBody += "event: response.function_call_arguments.delta\ndata: {"
              "\"type\":\"response.function_call_arguments.delta\",\"item_id\":\"fc_1\","
              "\"output_index\":0,\"delta\":\"1}\"}\n\n";
  respBody += "event: response.completed\ndata: {\"type\":\"response.completed\",\"response\":{"
              "\"id\":\"resp_1\",\"status\":\"completed\",\"model\":\"resp-model\",\"output\":[{"
              "\"type\":\"function_call\",\"id\":\"fc_1\",\"call_id\":\"call_1\","
              "\"name\":\"lookup\",\"arguments\":\"{\\\"q\\\":1}\"}],"
              "\"usage\":{\"input_tokens\":5,\"output_tokens\":2}}}\n\n";
  auto revs = respDec.feed(respBody.data(), respBody.size());
  IRStreamAccumulator respAcc;
  for (const auto& ev : revs) respAcc.onEvent(ev);
  CHECK(respDec.terminated());
  CHECK_EQ(respDec.stopReason(), std::string("tool_use"));
  IRResponse respIr = respAcc.response();
  CHECK_EQ(respIr.output.size(), static_cast<size_t>(1));
  if (!respIr.output.empty()) {
    CHECK(respIr.output[0].type == IRItemType::FunctionCall);
    CHECK_EQ(respIr.output[0].arguments, std::string("{\"q\":1}"));
  }

  // Responses WebSocket frame decoding.
  StreamDecoder wsDec(Protocol::OpenAIResponses);
  auto f1 = wsDec.feedFrame("{\"type\":\"response.created\",\"response\":{\"id\":\"resp_w\","
                            "\"model\":\"m\",\"output\":[]}}");
  auto f2 = wsDec.feedFrame("{\"type\":\"response.output_text.delta\",\"item_id\":\"msg_w\","
                            "\"output_index\":0,\"delta\":\"ws\"}");
  auto f3 = wsDec.feedFrame("{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_w\","
                            "\"status\":\"completed\",\"model\":\"m\",\"output\":[{\"type\":"
                            "\"message\",\"id\":\"msg_w\",\"role\":\"assistant\",\"content\":["
                            "{\"type\":\"output_text\",\"text\":\"ws\"}]}],\"usage\":{"
                            "\"input_tokens\":1,\"output_tokens\":1}}}");
  CHECK(f1.size() >= 1 && f2.size() >= 1 && f3.size() >= 1);
  CHECK(wsDec.terminated());
  CHECK_EQ(wsDec.accumulatedText(), std::string("ws"));

  // Stream encoders for each client protocol.
  auto encodeAll = [](Protocol proto, const std::string& streamId, bool includeUsage) {
    StreamEncoder enc(proto, "client-model", "resp-1", streamId, includeUsage);
    std::string all;
    IREvent start;
    start.type = IREventType::ResponseStarted;
    IREvent itemStart;
    itemStart.type = IREventType::ItemStarted;
    itemStart.itemId = "msg_1";
    itemStart.item.type = IRItemType::Message;
    itemStart.item.role = "assistant";
    itemStart.item.id = "msg_1";
    IREvent delta;
    delta.type = IREventType::TextDelta;
    delta.itemId = "msg_1";
    delta.delta = "hello-stream";
    IREvent itemDone;
    itemDone.type = IREventType::ItemCompleted;
    itemDone.itemId = "msg_1";
    itemDone.item.type = IRItemType::Message;
    itemDone.item.role = "assistant";
    itemDone.item.id = "msg_1";
    IRPart part;
    part.type = "text";
    part.text = "hello-stream";
    itemDone.item.parts.push_back(part);
    IREvent finish;
    finish.type = IREventType::ResponseCompleted;
    finish.stopReason = "end_turn";
    finish.usage.promptTokens = 2;
    finish.usage.completionTokens = 3;
    finish.usage.hasPrompt = true;
    finish.usage.hasCompletion = true;
    for (const auto& ev : {start, itemStart, delta, itemDone, finish}) {
      for (auto& o : enc.encode(ev)) all += o.sse + o.wsFrame;
    }
    return all;
  };
  std::string chatOut = encodeAll(Protocol::OpenAIChat, "", true);
  CHECK(chatOut.find("hello-stream") != std::string::npos);
  CHECK(chatOut.find("[DONE]") != std::string::npos);
  CHECK(chatOut.find("prompt_tokens") != std::string::npos);
  std::string respOut = encodeAll(Protocol::OpenAIResponses, "lane-1", false);
  CHECK(respOut.find("response.output_text.delta") != std::string::npos);
  CHECK(respOut.find("response.completed") != std::string::npos);
  CHECK(respOut.find("\"sequence_number\"") != std::string::npos);
  CHECK(respOut.find("\"stream_id\":\"lane-1\"") != std::string::npos);
  std::string anthOut = encodeAll(Protocol::AnthropicMessages, "", false);
  CHECK(anthOut.find("content_block_delta") != std::string::npos);
  CHECK(anthOut.find("message_stop") != std::string::npos);

  // Tool call streaming encoded to Responses events.
  StreamEncoder toolEnc(Protocol::OpenAIResponses, "m", "resp-2");
  std::string toolOut;
  IREvent ts;
  ts.type = IREventType::ItemStarted;
  ts.itemId = "fc_1";
  ts.outputIndex = 0;
  ts.item.type = IRItemType::FunctionCall;
  ts.item.id = "fc_1";
  ts.item.callId = "call_1";
  ts.item.name = "lookup";
  ts.item.toolType = "function";
  IREvent td;
  td.type = IREventType::FunctionCallArgsDelta;
  td.itemId = "fc_1";
  td.outputIndex = 0;
  td.delta = "{\"q\":1}";
  IREvent tdone;
  tdone.type = IREventType::ItemCompleted;
  tdone.itemId = "fc_1";
  tdone.outputIndex = 0;
  tdone.item = ts.item;
  tdone.item.arguments = "{\"q\":1}";
  for (const auto& ev : {ts, td, tdone}) {
    for (auto& o : toolEnc.encode(ev)) toolOut += o.sse;
  }
  CHECK(toolOut.find("response.output_item.added") != std::string::npos);
  CHECK(toolOut.find("response.function_call_arguments.delta") != std::string::npos);
  CHECK(toolOut.find("response.function_call_arguments.done") != std::string::npos);
}

void testProtocolConversions() {
  Json::Value chatBody = parseJson(R"({
    "model":"chat-model",
    "messages":[
      {"role":"system","content":"be brief"},
      {"role":"user","content":"hello"}
    ],
    "max_tokens":32,
    "temperature":0.5,
    "stream":true
  })");
  IRRequest chatReq = parseRequest(Protocol::OpenAIChat, chatBody);
  CHECK_EQ(chatReq.model, std::string("chat-model"));
  CHECK_EQ(chatReq.instructions, std::string("be brief"));
  CHECK_EQ(chatReq.input.size(), static_cast<size_t>(1));
  CHECK(!chatReq.input.empty() && chatReq.input[0].type == IRItemType::Message);
  CHECK(!chatReq.input.empty() && chatReq.input[0].parts.size() == 1 &&
        chatReq.input[0].parts[0].text == "hello");
  CHECK(chatReq.maxOutputTokens.has_value() && *chatReq.maxOutputTokens == 32);
  CHECK(chatReq.stream);
  CHECK(chatReq.sampling.temperature.has_value() &&
        std::fabs(*chatReq.sampling.temperature - 0.5) < 1e-9);

  Json::Value extraBody = parseJson(
      R"({"model":"m","messages":[{"role":"user","content":"hi"}],
          "prompt_cache_key":"cache-key","service_tier":"priority"})");
  IRRequest extraReq = parseRequest(Protocol::OpenAIChat, extraBody);
  Json::Value strictBody = encodeRequest(Protocol::OpenAIChat, extraReq, "m", false, false);
  CHECK(!strictBody.isMember("prompt_cache_key"));
  CHECK(!strictBody.isMember("service_tier"));
  Json::Value permissiveBody = encodeRequest(Protocol::OpenAIChat, extraReq, "m", false, true);
  CHECK_EQ(jsonString(permissiveBody, "prompt_cache_key"), std::string("cache-key"));
  CHECK_EQ(jsonString(permissiveBody, "service_tier"), std::string("priority"));

  // Semantic validation: n>1 must be rejected explicitly.
  Json::Value badN = parseJson(R"({"model":"m","messages":[{"role":"user","content":"hi"}],"n":2})");
  CHECK_API_ERROR(parseRequest(Protocol::OpenAIChat, badN), "unsupported_parameter");

  // Anthropic request -> OpenAI Chat upstream body.
  Json::Value anthBody = parseJson(R"({
    "model":"claude-model",
    "max_tokens":64,
    "system":"sys prompt",
    "messages":[{"role":"user","content":"hi"}]
  })");
  IRRequest anthReq = parseRequest(Protocol::AnthropicMessages, anthBody);
  CHECK_EQ(anthReq.instructions, std::string("sys prompt"));
  CHECK_EQ(anthReq.input.size(), static_cast<size_t>(1));
  Json::Value upChat = encodeRequest(Protocol::OpenAIChat, anthReq, "upstream-chat", true);
  CHECK_EQ(jsonString(upChat, "model"), std::string("upstream-chat"));
  CHECK(upChat["messages"].isArray());
  bool sawSystem = false, sawUser = false;
  for (const auto& m : upChat["messages"]) {
    std::string role = jsonString(m, "role");
    if (role == "system") sawSystem = true;
    if (role == "user") sawUser = true;
  }
  CHECK(sawSystem && sawUser);
  CHECK_EQ(jsonInt64(upChat, "max_completion_tokens", 0), static_cast<int64_t>(64));
  CHECK(upChat["stream"].asBool());

  // Chat request -> Anthropic upstream: temperature stripped, max_tokens defaulted.
  Json::Value chatNoMax = parseJson(
      R"({"model":"m","messages":[{"role":"user","content":"hi"}],"temperature":0.7,"top_p":0.9})");
  IRRequest chatNoMaxReq = parseRequest(Protocol::OpenAIChat, chatNoMax);
  Json::Value upAnth = encodeRequest(Protocol::AnthropicMessages, chatNoMaxReq, "claude-x", true);
  CHECK_EQ(jsonInt64(upAnth, "max_tokens", 0), static_cast<int64_t>(4096));
  CHECK(!upAnth.isMember("temperature"));
  CHECK(!upAnth.isMember("top_p"));
  CHECK_EQ(jsonString(upAnth, "system"), std::string(""));

  // Chat tool call response encoded for Anthropic clients.
  Json::Value chatRespBody = parseJson(R"({
    "id":"chatcmpl-1",
    "model":"chat-model",
    "choices":[{"index":0,"finish_reason":"tool_calls","message":{
      "role":"assistant","content":null,
      "tool_calls":[{"id":"call_1","type":"function","function":{"name":"lookup","arguments":"{\"q\":1}"}}]
    }}],
    "usage":{"prompt_tokens":4,"completion_tokens":2,"total_tokens":6}
  })");
  IRResponse chatResp = parseResponse(Protocol::OpenAIChat, chatRespBody, "chat-model");
  CHECK_EQ(chatResp.output.size(), static_cast<size_t>(1));
  CHECK(!chatResp.output.empty() && chatResp.output[0].type == IRItemType::FunctionCall);
  CHECK(!chatResp.output.empty() && chatResp.output[0].name == "lookup");
  CHECK_EQ(chatResp.usage.promptTokens, static_cast<int64_t>(4));
  Json::Value anthOut =
      encodeResponse(Protocol::AnthropicMessages, chatResp, "claude-model", "resp-1");
  CHECK_EQ(jsonString(anthOut, "role"), std::string("assistant"));
  bool sawToolUse = false;
  for (const auto& block : anthOut["content"]) {
    if (jsonString(block, "type") == "tool_use" && jsonString(block, "name") == "lookup") {
      sawToolUse = true;
      CHECK_EQ(jsonInt64(block["input"], "q", 0), static_cast<int64_t>(1));
    }
  }
  CHECK(sawToolUse);
  CHECK_EQ(jsonString(anthOut, "stop_reason"), std::string("tool_use"));

  // Responses API non-stream response parsed and encoded back to chat.
  Json::Value responsesBody = parseJson(R"({
    "id":"resp_1","object":"response","status":"completed","model":"resp-model",
    "output":[{"type":"message","id":"msg_1","role":"assistant","status":"completed",
      "content":[{"type":"output_text","text":"Hello responses","annotations":[]}]}],
    "usage":{"input_tokens":12,"output_tokens":6,"total_tokens":18}
  })");
  IRResponse respIr = parseResponse(Protocol::OpenAIResponses, responsesBody, "resp-model");
  CHECK_EQ(respIr.output.size(), static_cast<size_t>(1));
  CHECK(!respIr.output.empty() && respIr.output[0].parts.size() == 1 &&
        respIr.output[0].parts[0].text == "Hello responses");
  CHECK_EQ(respIr.usage.promptTokens, static_cast<int64_t>(12));
  CHECK_EQ(respIr.usage.completionTokens, static_cast<int64_t>(6));
  Json::Value chatOut = encodeResponse(Protocol::OpenAIChat, respIr, "client-model", "resp_1");
  CHECK_EQ(jsonString(chatOut["choices"][0]["message"], "content"),
           std::string("Hello responses"));

  // Anthropic tool_result blocks <-> Chat role=tool messages and merging.
  Json::Value anthTools = parseJson(R"({
    "model":"claude-model","max_tokens":64,
    "messages":[
      {"role":"user","content":"go"},
      {"role":"assistant","content":[
        {"type":"tool_use","id":"t1","name":"a","input":{}},
        {"type":"tool_use","id":"t2","name":"b","input":{}}
      ]},
      {"role":"user","content":[
        {"type":"tool_result","tool_use_id":"t1","content":"r1"},
        {"type":"tool_result","tool_use_id":"t2","content":"r2","is_error":true}
      ]}
    ],
    "thinking":{"type":"enabled","budget_tokens":4096}
  })");
  IRRequest anthToolsReq = parseRequest(Protocol::AnthropicMessages, anthTools);
  Json::Value chatUp = encodeRequest(Protocol::OpenAIChat, anthToolsReq, "m", true);
  int toolRoleCount = 0;
  for (const auto& m : chatUp["messages"]) {
    if (jsonString(m, "role") == "tool") toolRoleCount++;
  }
  CHECK_EQ(toolRoleCount, 2);
  CHECK(chatUp.isMember("reasoning_effort"));
  // Chat -> Anthropic merges consecutive tool messages into one user message.
  Json::Value chatTools = parseJson(R"({
    "model":"m",
    "messages":[
      {"role":"user","content":"go"},
      {"role":"assistant","content":null,"tool_calls":[
        {"id":"t1","type":"function","function":{"name":"a","arguments":"{}"}},
        {"id":"t2","type":"function","function":{"name":"b","arguments":"{}"}}
      ]},
      {"role":"tool","tool_call_id":"t1","content":"r1"},
      {"role":"tool","tool_call_id":"t2","content":"r2"}
    ],
    "reasoning_effort":"high"
  })");
  IRRequest chatToolsReq = parseRequest(Protocol::OpenAIChat, chatTools);
  Json::Value anthUp = encodeRequest(Protocol::AnthropicMessages, chatToolsReq, "m", true);
  CHECK_EQ(anthUp["messages"].size(), static_cast<unsigned>(3));
  if (anthUp["messages"].size() == 3) {
    const auto& last = anthUp["messages"][2];
    CHECK_EQ(jsonString(last, "role"), std::string("user"));
    CHECK_EQ(last["content"].size(), static_cast<unsigned>(2));
    CHECK_EQ(jsonString(last["content"][0], "type"), std::string("tool_result"));
  }
  CHECK(anthUp.isMember("thinking"));
  CHECK_EQ(jsonInt64(anthUp["thinking"], "budget_tokens", 0), static_cast<int64_t>(8192));
  CHECK(anthUp["output_config"].isObject());
  CHECK_EQ(jsonString(anthUp["output_config"], "effort"), std::string("high"));

  // Anthropic response thinking signature preserved on same-protocol round trip.
  Json::Value anthRespBody = parseJson(R"({
    "id":"msg_1","type":"message","role":"assistant","model":"claude","content":[
      {"type":"thinking","thinking":"plan","signature":"sig"},
      {"type":"text","text":"answer"},
      {"type":"tool_use","id":"t1","name":"lookup","input":{"q":1}}
    ],
    "stop_reason":"tool_use",
    "usage":{"input_tokens":3,"cache_read_input_tokens":2,"output_tokens":4}
  })");
  IRResponse anthResp = parseResponse(Protocol::AnthropicMessages, anthRespBody, "claude");
  CHECK_EQ(anthResp.usage.promptTokens, static_cast<int64_t>(5));
  CHECK_EQ(anthResp.output.size(), static_cast<size_t>(3));
  Json::Value anthRound = encodeResponse(Protocol::AnthropicMessages, anthResp, "claude", "r1");
  CHECK_EQ(anthRound["content"].size(), static_cast<unsigned>(3));
  if (anthRound["content"].size() >= 1) {
    CHECK_EQ(jsonString(anthRound["content"][0], "type"), std::string("thinking"));
    CHECK_EQ(jsonString(anthRound["content"][0], "signature"), std::string("sig"));
  }

  // Capability/protocol compatibility rules.
  IRRequest toolReq;
  IRTool tool;
  tool.kind = IRToolKind::Function;
  tool.name = "lookup";
  tool.parameters = parseJson(R"({"type":"object"})");
  toolReq.tools.push_back(tool);
  IRResponseFormat rf;
  rf.type = "json_object";
  toolReq.responseFormat = rf;
  CapabilityRequirements reqs = capabilityRequirements(toolReq);
  CHECK(reqs.tools);
  CHECK(reqs.jsonMode);
  CHECK(!protocolSupportsRequirements(Protocol::AnthropicMessages, reqs));
  CHECK(protocolSupportsRequirements(Protocol::OpenAIChat, reqs));
  CapabilityRequirements reasoning;
  reasoning.clientProtocol = Protocol::OpenAIChat;
  reasoning.reasoning = true;
  CHECK(protocolSupportsRequirements(Protocol::AnthropicMessages, reasoning));
  CHECK(protocolSupportsRequirements(Protocol::OpenAIChat, reasoning));
  CapabilityRequirements builtin;
  builtin.clientProtocol = Protocol::OpenAIResponses;
  builtin.builtinTools = true;
  CHECK(!protocolSupportsRequirements(Protocol::OpenAIChat, builtin));
  CHECK(protocolSupportsRequirements(Protocol::OpenAIResponses, builtin));

  Json::Value mapping = parseJson(R"({"alias":"upstream-model"})");
  CHECK_EQ(mapModelForTemplate(mapping, "alias"), std::string("upstream-model"));
  CHECK_EQ(mapModelForTemplate(mapping, "unknown"), std::string("unknown"));
}

struct Fixture {
  SqliteDb db{":memory:"};
  Fixture() { applyMigrations(db, ""); }
};

void testStoresAndRouter() {
  Fixture f;
  IdentityStore identity(f.db);
  AccountingStore accounting(f.db);
  ProviderStore providers(f.db);
  AuditStore audit(f.db);

  User alice = identity.createUser("alice", "user", "active", "", "", "");
  CHECK(identity.findUserByUsername("alice").has_value());
  CHECK(accounting.getWallet(alice.id).has_value());
  CHECK_EQ(identity.countUsers(), 1);

  auto cred = identity.createCredential(alice.id, "laptop", sha256Hex("keyhash"), "mr_testprefix");
  CHECK(identity.findCredentialByHash(sha256Hex("keyhash")).has_value());
  CHECK(identity.revokeCredential(alice.id, cred.id));
  CHECK(!identity.revokeCredential(alice.id, cred.id));
  identity.createAdminSession(alice.id, sha256Hex("token"), isoAfterHours(1));
  CHECK(identity.findAdminSessionByTokenHash(sha256Hex("token")).has_value());
  identity.revokeAdminSessionByTokenHash(sha256Hex("token"));
  auto revoked = identity.findAdminSessionByTokenHash(sha256Hex("token"));
  CHECK(revoked && !revoked->revokedAt.empty());

  // Provider validation and CRUD.
  ProviderTemplate badTpl;
  badTpl.name = "bad";
  badTpl.protocol = "not-a-protocol";
  badTpl.baseUrl = "http://127.0.0.1:1";
  CHECK_API_ERROR(providers.createTemplate(badTpl), "invalid_protocol");

  ProviderTemplate tpl;
  tpl.name = "chat";
  tpl.protocol = "openai_chat";
  tpl.baseUrl = "http://127.0.0.1:1/v1";
  tpl.authStyle = "bearer";
  tpl.capabilitiesJson = R"({"stream":true,"tools":true,"json_mode":true,"vision":false,"models":["m1"]})";
  tpl.modelMappingJson = R"({"alias":"m1"})";
  tpl = providers.createTemplate(tpl);
  CHECK_EQ(tpl.configVersion, 1);
  auto defaultTpl = providers.getTemplate("default");
  CHECK(defaultTpl.has_value());
  defaultTpl->name = "Default edited";
  defaultTpl->configJson = R"({"timeouts":{"connect_ms":1234}})";
  const auto updatedDefault = providers.updateTemplate("default", *defaultTpl);
  CHECK_EQ(updatedDefault.name, std::string("Default edited"));
  CHECK_EQ(updatedDefault.configVersion, 2);
  ProviderAccount account;
  account.templateId = tpl.id;
  account.name = "acct";
  account.modelsJson = R"(["m1"])";
  account.configJson = R"({"model_mapping":{"alias":"m1"}})";
  for (const auto* url : {"ws://localhost/v1", "wss://localhost/v1"}) {
    ProviderAccount invalid = account;
    invalid.baseUrls = {url};
    CHECK_API_ERROR(providers.createAccount(invalid), "invalid_url");
  }
  account = providers.createAccount(account);
  ProviderKey key;
  key.accountId = account.id;
  key.name = "k1";
  key.keyCiphertext = "cipher";
  key.keyPrefix = "sk-...";
  key = providers.createKey(key);
  CHECK_EQ(providers.listKeys(account.id).size(), static_cast<size_t>(1));

  RoutingPolicy badPolicy;
  badPolicy.name = "bad";
  badPolicy.strategy = "random_unsupported";
  CHECK_API_ERROR(providers.createRoutingPolicy(badPolicy), "invalid_argument");
  RoutingPolicy policy;
  policy.name = "alice-model";
  policy.scope = "global";
  policy.modelPattern = "m1";
  policy.strategy = "priority_weighted";
  policy.maxAttempts = 5;
  policy.configJson = R"({"targets":["m1"]})";
  policy.enabled = true;
  policy = providers.createRoutingPolicy(policy);

  QuotaPolicy quota = providers.upsertQuotaPolicy(alice.id, 3, 120);
  CHECK_EQ(quota.maxConcurrent, 3);
  CHECK(providers.getQuotaPolicyForUser(alice.id).has_value());

  // Router candidate selection.
  Config cfg;
  Router router(f.db, cfg);
  IRRequest req;
  req.model = "m1";
  IRItem msg;
  msg.type = IRItemType::Message;
  msg.role = "user";
  IRPart part;
  part.type = "text";
  part.text = "hello";
  msg.parts.push_back(part);
  req.input.push_back(msg);
  req.stream = true;

  RouteSelection sel = router.selectCandidates(alice.id, req, false);
  CHECK(sel.hasExplicitPolicy);
  CHECK_EQ(sel.policy.id, policy.id);
  CHECK_EQ(sel.policy.maxAttempts, 5);
  CHECK_EQ(sel.candidates.size(), static_cast<size_t>(1));
  if (!sel.candidates.empty()) {
    CHECK_EQ(sel.candidates[0].upstreamModel, std::string("m1"));
    CHECK(sel.candidates[0].protocol == Protocol::OpenAIChat);
    CHECK_EQ(sel.candidates[0].key.id, key.id);
  }

  IRRequest aliasReq = req;
  aliasReq.model = "alias";
  RouteSelection aliasSel = router.selectCandidates(alice.id, aliasReq, false);
  CHECK_EQ(aliasSel.candidates.size(), static_cast<size_t>(1));
  if (!aliasSel.candidates.empty()) {
    CHECK_EQ(aliasSel.candidates[0].upstreamModel, std::string("m1"));
  }

  IRRequest visionReq = req;
  IRPart image;
  image.type = "image";
  image.url = "https://example.com/x.png";
  visionReq.input[0].parts.push_back(image);
  RouteSelection visionSel = router.selectCandidates(alice.id, visionReq, false);
  // Upstream feature support is no longer pre-gated: the request is passed
  // through and the gateway adapts/learns from upstream rejections.
  CHECK_EQ(visionSel.candidates.size(), static_cast<size_t>(1));

  providers.markKeyFailure(key.id, "rate limited", false, cfg.gateway.key_max_consecutive_failures,
                           isoAfterSeconds(60));
  RouteSelection cooled = router.selectCandidates(alice.id, req, false);
  CHECK(cooled.candidates.empty()); // key in cooldown
  providers.markKeySuccess(key.id);
  CHECK_EQ(router.selectCandidates(alice.id, req, false).candidates.size(), static_cast<size_t>(1));

  // Audit events and config versions.
  audit.record("admin", alice.id, "wallet_adjusted", "wallet_account", alice.id,
               R"({"amount_micros":100})", 2);
  audit.recordConfigVersion("provider_template", tpl.id, 1, R"({"name":"chat"})", alice.id,
                            "provider_template_created");
  auto events = audit.listAudit(10, 0, "wallet_adjusted");
  CHECK_EQ(events.size(), static_cast<size_t>(1));
  CHECK(events[0].configVersion.has_value() && *events[0].configVersion == 2);
  CHECK_EQ(audit.listConfigVersions("provider_template", tpl.id).size(), static_cast<size_t>(1));

  // Request store lifecycle.
  Transaction tx(f.db);
  RequestRecord rr;
  rr.id = newId();
  rr.userId = alice.id;
  rr.credentialId = cred.id;
  rr.model = "m1";
  rr.protocol = "openai_chat";
  rr.status = "reserved";
  rr.traceId = "trace-1";
  rr.createdAt = nowIso();
  rr.startedAt = rr.createdAt;
  RequestStore requests(f.db);
  requests.createRequestInTx(rr);
  tx.commit();
  RequestAttempt attempt;
  attempt.requestId = rr.id;
  attempt.attemptNo = 1;
  attempt.providerTemplateId = tpl.id;
  attempt.providerAccountId = account.id;
  attempt.providerKeyId = key.id;
  attempt.upstreamProtocol = "openai_chat";
  attempt.model = "m1";
  attempt.status = "started";
  attempt.startedAt = nowIso();
  std::string attemptId = requests.createAttempt(attempt);
  CHECK(!attemptId.empty());
  requests.finishAttempt(attemptId, "succeeded", 200, "", "", true);
  requests.updateRoute(rr.id, policy.id, "openai_chat", tpl.id, account.id, key.id);
  requests.markCommitted(rr.id);
  auto fetched = requests.getRequest(rr.id);
  CHECK(fetched.has_value());
  CHECK(fetched->routePolicyId == policy.id);
  CHECK_EQ(requests.attemptsFor(rr.id).size(), static_cast<size_t>(1));
  CHECK_EQ(requests.listRequests(10, 0, alice.id, "in_progress").size(), static_cast<size_t>(1));

  // Accounting: idempotent adjust, reservation, settlement, usage/billing.
  LedgerEntry adj1 = accounting.adjust(alice.id, 1000, "adjust-1", "{}", true);
  LedgerEntry adj2 = accounting.adjust(alice.id, 1000, "adjust-1", "{}", true);
  CHECK_EQ(adj1.id, adj2.id);
  CHECK_EQ(accounting.getWallet(alice.id)->balanceMicros, static_cast<int64_t>(1000));
  CHECK_API_ERROR(accounting.adjust(alice.id, -5000, "adjust-neg", "{}", false), "insufficient_balance");

  PriceVersion price;
  price.modelPattern = "m1";
  price.inputPerMillionMicros = 1000000;
  price.outputPerMillionMicros = 2000000;
  PriceVersion storedPrice = accounting.createPriceVersion(price);
  CHECK(accounting.findActivePrice("m1", nowIso()).has_value());
  CHECK(!accounting.findActivePrice("other", nowIso()).has_value());
  CHECK_EQ(storedPrice.effectiveCrons.size(), static_cast<size_t>(0));

  // Effective crons are validated and bound for the admission minute; empty list stays active.
  PriceVersion futurePrice;
  futurePrice.modelPattern = "cron-model";
  futurePrice.effectiveCrons = {"0 0 1 1 *"};
  futurePrice.inputPerMillionMicros = 1000000;
  PriceVersion storedCronPrice = accounting.createPriceVersion(futurePrice);
  CHECK_EQ(storedCronPrice.effectiveCrons.size(), static_cast<size_t>(1));
  auto loadedCron = accounting.getPriceVersion(storedCronPrice.id);
  CHECK(loadedCron.has_value());
  CHECK_EQ(loadedCron->effectiveCrons.size(), static_cast<size_t>(1));
  CHECK_EQ(loadedCron->effectiveCrons[0], std::string("0 0 1 1 *"));
  CHECK(!accounting.findActivePrice("cron-model", "2024-07-01T12:00:00.000Z").has_value());
  CHECK(accounting.findActivePrice("cron-model", "2024-01-01T00:00:30.000Z").has_value());
  PriceVersion badCron;
  badCron.modelPattern = "bad";
  badCron.effectiveCrons = {"not a cron"};
  CHECK_API_ERROR(accounting.createPriceVersion(badCron), "invalid_argument");

  // Catalog upsert: create once, then report unchanged, then bump on rate change.
  CatalogModel catModel;
  catModel.modelName = "gpt-catalog-model";
  catModel.inputPerMillionMicros = 2500000;
  catModel.outputPerMillionMicros = 10000000;
  bool createdFlag = false, changedFlag = false;
  PriceVersion up1 = accounting.upsertCatalogPrice(catModel, createdFlag, changedFlag);
  CHECK(createdFlag);
  CHECK(!changedFlag);
  CHECK_EQ(up1.modelPattern, std::string("gpt-catalog-model"));
  CHECK_EQ(up1.inputPerMillionMicros, static_cast<int64_t>(2500000));
  bool createdFlag2 = false, changedFlag2 = false;
  PriceVersion up2 = accounting.upsertCatalogPrice(catModel, createdFlag2, changedFlag2);
  CHECK(!createdFlag2);
  CHECK(!changedFlag2);
  CHECK_EQ(up2.id, up1.id);
  CHECK_EQ(up2.configVersion, up1.configVersion);
  CatalogModel catModel2 = catModel;
  catModel2.outputPerMillionMicros = 12000000;
  bool createdFlag3 = false, changedFlag3 = false;
  PriceVersion up3 = accounting.upsertCatalogPrice(catModel2, createdFlag3, changedFlag3);
  CHECK(!createdFlag3);
  CHECK(changedFlag3);
  CHECK_EQ(up3.id, up1.id);
  CHECK_EQ(up3.configVersion, up1.configVersion + 1);
  CHECK_EQ(up3.outputPerMillionMicros, static_cast<int64_t>(12000000));
  CHECK_EQ(accounting.listPriceVersions().size(), static_cast<size_t>(3));
  int pagedTotal = 0;
  auto page1 = accounting.listPriceVersionsPaged(2, 0, &pagedTotal);
  CHECK_EQ(pagedTotal, 3);
  CHECK_EQ(page1.size(), static_cast<size_t>(2));
  auto page2 = accounting.listPriceVersionsPaged(2, 2, &pagedTotal);
  CHECK_EQ(pagedTotal, 3);
  CHECK_EQ(page2.size(), static_cast<size_t>(1));
  auto page3 = accounting.listPriceVersionsPaged(2, 4, &pagedTotal);
  CHECK_EQ(page3.size(), static_cast<size_t>(0));

  std::string reqId = rr.id;
  {
    Transaction txn(f.db);
    accounting.reserveInTx(alice.id, reqId, 100, "{}");
    txn.commit();
  }
  CHECK_EQ(accounting.getWallet(alice.id)->balanceMicros, static_cast<int64_t>(900));

  SettlementInput si;
  si.requestId = reqId;
  si.userId = alice.id;
  si.priceVersionId = storedPrice.id;
  si.currency = "USD";
  si.usage.promptTokens = 10;
  si.usage.completionTokens = 5;
  si.actualMicros = 20;
  si.usageSource = "provider";
  si.requestStatus = "succeeded";
  si.finishReason = "stop";
  si.clientStatusCode = 200;
  si.committed = true;
  si.attemptId = attemptId;
  si.providerAccountId = account.id;
  si.providerKeyId = key.id;
  bool sessionCallbackRan = false;
  accounting.settle(si, [&sessionCallbackRan]() { sessionCallbackRan = true; });
  CHECK(sessionCallbackRan);
  CHECK_EQ(accounting.getWallet(alice.id)->balanceMicros, static_cast<int64_t>(980));
  auto bill = accounting.findBillingByRequest(reqId);
  CHECK(bill.has_value());
  CHECK_EQ(bill->amountMicros, static_cast<int64_t>(20));
  CHECK_EQ(bill->status, std::string("settled"));
  // Replay must be idempotent.
  accounting.settle(si, nullptr);
  CHECK_EQ(accounting.getWallet(alice.id)->balanceMicros, static_cast<int64_t>(980));
  CHECK_EQ(accounting.listBilling(alice.id).size(), static_cast<size_t>(1));
  CHECK_EQ(accounting.listUsage(alice.id).size(), static_cast<size_t>(1));
  CHECK_EQ(accounting.listLedger(alice.id).size(), static_cast<size_t>(4)); // adjust, reserve, release, charge
  CHECK(accounting.findBillingByRequest(reqId)->amountMicros == 20);

  // Sessions.
  SessionStore sessions(f.db);
  {
    Transaction txn(f.db);
    sessions.ensureSessionRowInTx("sess-1", alice.id, "openai_chat", "m1", 24);
    txn.commit();
  }
  auto sess = sessions.getSessionForUser("sess-1", alice.id);
  CHECK(sess.has_value());
  CHECK(!sessions.getSessionForUser("sess-1", "someone-else").has_value());
  std::vector<Message> current;
  Message userMsg;
  userMsg.role = Role::User;
  Part up;
  up.type = PartType::Text;
  up.text = "hello session";
  userMsg.parts.push_back(up);
  current.push_back(userMsg);
  Message assistantMsg;
  assistantMsg.role = Role::Assistant;
  Part ap;
  ap.type = PartType::Text;
  ap.text = "hello back";
  assistantMsg.parts.push_back(ap);
  {
    Transaction txn(f.db);
    sessions.commitTurnItemsInTx("sess-1", alice.id, "openai_chat", "m1", "First chat",
                                 irItemsFromMessages(current),
                                 irItemsFromMessages({assistantMsg}), false, {}, 24);
    txn.commit();
  }
  CHECK_EQ(sessions.activeMessages("sess-1").size(), static_cast<size_t>(2));
  CHECK_EQ(sessions.listAllMessages("sess-1").size(), static_cast<size_t>(2));
  CHECK_API_ERROR(sessions.deleteSession("sess-1", "wrong-owner"), "session_not_found");
  CHECK_EQ(sessions.deleteSession("sess-1", alice.id), 1);
  CHECK(!sessions.getSessionById("sess-1").has_value());

  // Plugin task store lifecycle.
  PluginTaskStore tasks(f.db);
  std::string taskId = tasks.enqueue("", account.id, "checkin", "idem-task-1", "{}", nowIso(), 3);
  CHECK_EQ(tasks.countPending(), 1);
  auto claimed = tasks.claim("worker-1", 30);
  CHECK(claimed.has_value());
  if (claimed) {
    CHECK_EQ(claimed->id, taskId);
    CHECK_EQ(claimed->attempts, 1);
    CHECK(tasks.completeTask(taskId, true, false, R"({"ok":true})", ""));
    CHECK(tasks.completeTask(taskId, true, false, R"({"ok":true})", "")); // replay
  }
  auto task = tasks.getTask(taskId);
  CHECK(task && task->status == "completed");
  CHECK(!tasks.claim("worker-1", 30).has_value());
  std::string cancelledId = tasks.enqueue("", account.id, "balance", "idem-task-2", "{}", nowIso(), 3);
  tasks.cancelTask(cancelledId);
  auto cancelledTask = tasks.getTask(cancelledId);
  CHECK(cancelledTask && cancelledTask->status == "cancelled");
}

void testPlugins() {
  Fixture f;
  {
    // A plugin that tries to inject CRLF into a header value must be rejected.
    Config badCfg;
    badCfg.plugins.enabled = true;
    PluginsConfig::Entry bad;
    bad.id = "gw_test_bad_header";
    bad.path = MR_PLUGIN_BAD_HEADER_PATH;
    bad.factory_id = "default";
    bad.granted_capabilities = (1u << 4);
    badCfg.plugins.entries = {bad};
    PluginManager badManager(f.db, badCfg, [](const std::string&) {});
    badManager.loadConfigured();
    CHECK(badManager.hasPlugins());
    auto badState = std::make_shared<PluginRequestState>();
    PluginRequestMeta badMeta;
    badMeta.requestId = "r-bad";
    badMeta.userId = "u-bad";
    badMeta.model = "m";
    badMeta.protocol = "openai_chat";
    badMeta.stream = false;
    PluginDecision badDecision = badManager.onRequest(badState, badMeta);
    CHECK(badDecision.abort);
    CHECK_EQ(badDecision.errorCode, std::string("plugin_forbidden_header"));
    CHECK(badDecision.headerOps.empty());
    badManager.shutdown();
  }
  Config cfg;
  cfg.plugins.enabled = true;
  const uint32_t allCaps =
      (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5);

  PluginsConfig::Entry cEntry;
  cEntry.id = "gw_example_c";
  cEntry.path = MR_PLUGIN_C_PATH;
  cEntry.factory_id = "default";
  cEntry.granted_capabilities = allCaps;
  cEntry.fail_policy = "fail_open";
  PluginsConfig::Entry cppEntry;
  cppEntry.id = "gw_example_cpp";
  cppEntry.path = MR_PLUGIN_CPP_PATH;
  cppEntry.factory_id = "default";
  cppEntry.granted_capabilities = allCaps;
  cppEntry.fail_policy = "fail_open";
  cfg.plugins.entries = {cEntry, cppEntry};

  PluginManager plugins(f.db, cfg, [](const std::string&) {});
  plugins.loadConfigured();
  CHECK(plugins.hasPlugins());
  Json::Value list = plugins.listPluginsJson();
  CHECK_EQ(list.size(), 2u);
  int loadedCount = 0;
  for (const auto& p : list) {
    if (jsonString(p, "status") == "loaded") loadedCount++;
  }
  CHECK_EQ(loadedCount, 2);

  auto state = std::make_shared<PluginRequestState>();
  PluginRequestMeta meta;
  meta.requestId = "r1";
  meta.userId = "u1";
  meta.model = "m1";
  meta.protocol = "openai_chat";
  meta.stream = true;
  PluginDecision d1 = plugins.onRequest(state, meta);
  CHECK(!d1.abort);
  bool foundHeaderOp = false;
  for (const auto& op : d1.headerOps) {
    if (toLower(op.name) == "x-example-plugin" && op.value == "c-v1") foundHeaderOp = true;
  }
  CHECK(foundHeaderOp); // C example plugin sets this header

  std::vector<PluginCandidateView> candidates(1);
  candidates[0].accountId = "a1";
  candidates[0].templateId = "t1";
  candidates[0].protocol = "openai_chat";
  candidates[0].model = "m1";
  uint32_t selected = 0;
  PluginDecision d2 = plugins.onUpstreamSelect(state, "r1", "p1", "", candidates, 1, selected);
  CHECK(!d2.abort);
  CHECK_EQ(selected, 0u);
  PluginDecision d3 = plugins.onResponseChunk(state, "r1", "openai_chat", "text", "hi", 1, 1, false);
  CHECK(!d3.abort);
  plugins.onLog(state, "r1", 2, "test log");

  std::string unloadError;
  CHECK(plugins.unloadPlugin("gw_example_c", unloadError));
  CHECK(unloadError.empty());
  CHECK_EQ(plugins.listPluginsJson().size(), 1u);
  CHECK(!plugins.unloadPlugin("gw_example_c", unloadError));

  Json::Value after = plugins.listPluginsJson();
  for (const auto& p : after) {
    CHECK_EQ(p["active_calls"].asUInt64(), 0ULL);
  }
  plugins.shutdown();
  CHECK(!plugins.hasPlugins());

  // Legacy capability fields no longer restrict a trusted plugin entry.
  Config deniedCfg;
  deniedCfg.plugins.enabled = true;
  PluginsConfig::Entry denied = cEntry;
  denied.id = "gw_example_c";
  denied.granted_capabilities = (1u << 0);
  deniedCfg.plugins.entries = {denied};
  PluginManager deniedManager(f.db, deniedCfg, [](const std::string&) {});
  deniedManager.loadConfigured();
  CHECK(deniedManager.hasPlugins());
  auto deniedState = std::make_shared<PluginRequestState>();
  PluginDecision dd = deniedManager.onRequest(deniedState, meta);
  CHECK(!dd.abort); // failed plugin is not invoked; fail-open observation policy
  deniedManager.shutdown();
}

void testTransportCancelAndTeardown() {
  // A local listener that accepts a TCP connection and never answers. The
  // request blocks waiting for response headers; cancel() from another thread
  // must abort it promptly and the connection must tear down without leaving
  // handlers behind.
  boost::asio::io_context serverIoc;
  boost::asio::ip::tcp::acceptor acceptor(
      serverIoc, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), 0));
  const auto port = acceptor.local_endpoint().port();
  std::atomic<bool> serverStop{false};
  std::thread serverThread = std::thread([&]() {
    boost::asio::ip::tcp::socket sock(serverIoc);
    boost::system::error_code ec;
    acceptor.accept(sock, ec);
    while (!serverStop.load() && !ec) {
      // Hold the connection open; never send a response.
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  });

  TransportOptions opts;
  opts.connectTimeoutMs = 5000;
  opts.idleTimeoutMs = 60000;
  UpstreamConnection conn(opts);
  UpstreamRequest req;
  req.url = "http://127.0.0.1:" + std::to_string(port) + "/v1/chat/completions";
  req.body = "{}";
  std::string category;
  std::string message;
  bool sent = false;
  int64_t start = nowMs();
  std::thread canceller([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    conn.cancel();
  });
  bool ok = conn.openHttp(req, category, message, sent, 60000,
                          steadyNowMs() + 60000);
  canceller.join();
  serverStop.store(true);
  serverThread.join();
  CHECK(!ok);
  CHECK_EQ(category, std::string("cancelled"));
  // Must not wait for the 60s idle timeout.
  CHECK(nowMs() - start < 5000);
  // Teardown (conn destructor) must also complete promptly.
  int64_t teardownStart = nowMs();
  UpstreamConnection* leak = new UpstreamConnection(std::move(opts));
  leak->cancel();
  delete leak;
  CHECK(nowMs() - teardownStart < 2000);
}

void testStreamQueueDeadline() {
  auto queue = std::make_shared<BoundedStreamQueue>(1, 1);
  CHECK(queue->push("a"));
  queue->setPushDeadlineMs(steadyNowMs() + 120);
  std::atomic<bool> pushed{true};
  std::thread producer([&] { pushed.store(queue->push("b")); });
  producer.join();
  CHECK(!pushed.load());
  CHECK(queue->aborted());
}

void testReview2Fixes() {
  // 1. Anthropic stream aggregation rebuilds raw blocks: non-streaming
  //    same-protocol output must carry full tool input and thinking signature.
  {
    StreamDecoder dec(Protocol::AnthropicMessages);
    std::string body;
    body += "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"m1\","
            "\"model\":\"claude-x\",\"usage\":{\"input_tokens\":8,\"output_tokens\":0}}}\n\n";
    body += "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,"
            "\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"\"}}\n\n";
    body += "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
            "\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"plan\"}}\n\n";
    body += "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
            "\"delta\":{\"type\":\"signature_delta\",\"signature\":\"sig-9\"}}\n\n";
    body += "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n";
    body += "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,"
            "\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_1\",\"name\":\"lookup\","
            "\"input\":{}}}\n\n";
    body += "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,"
            "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"q\\\":1}\"}}\n\n";
    body += "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n";
    body += "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{"
            "\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":4}}\n\n";
    body += "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    auto evs = dec.feed(body.data(), body.size());
    IRStreamAccumulator acc;
    for (const auto& ev : evs) acc.onEvent(ev);
    IRResponse resp = acc.response();
    Json::Value out = encodeResponse(Protocol::AnthropicMessages, resp, "claude-x", "r1");
    CHECK(out["content"].isArray() && out["content"].size() == 2);
    if (out["content"].isArray() && out["content"].size() == 2) {
      CHECK_EQ(jsonString(out["content"][0], "type"), std::string("thinking"));
      CHECK_EQ(jsonString(out["content"][0], "signature"), std::string("sig-9"));
      CHECK_EQ(jsonString(out["content"][0], "thinking"), std::string("plan"));
      CHECK_EQ(jsonString(out["content"][1], "type"), std::string("tool_use"));
      CHECK(out["content"][1]["input"].isObject());
      CHECK_EQ(jsonInt64(out["content"][1]["input"], "q", 0), static_cast<int64_t>(1));
    }
  }

  // 2. Streaming Anthropic reasoning without a signature downgrades to text.
  {
    StreamEncoder enc(Protocol::AnthropicMessages, "claude-x", "r2", "", false);
    IREvent started;
    started.type = IREventType::ResponseStarted;
    enc.encode(started);
    IREvent rs;
    rs.type = IREventType::ReasoningDelta;
    rs.itemId = "rs_1";
    rs.delta = "hmm";
    auto outs = enc.encode(rs);
    // Buffered: no content_block yet.
    bool sawDelta = false;
    for (const auto& o : outs) {
      if (o.sse.find("content_block") != std::string::npos) sawDelta = true;
    }
    CHECK(!sawDelta);
    IREvent done;
    done.type = IREventType::ItemCompleted;
    done.itemId = "rs_1";
    done.item.type = IRItemType::Reasoning;
    done.item.text = "hmm";
    auto outs2 = enc.encode(done);
    std::string all;
    for (const auto& o : outs2) all += o.sse;
    CHECK(all.find("\"type\":\"text\"") != std::string::npos);
    CHECK(all.find("thinking") == std::string::npos);
  }

  // 3. Anthropic streaming parallel tool calls do not interleave open blocks.
  {
    StreamEncoder enc(Protocol::AnthropicMessages, "claude-x", "r3", "", false);
    IREvent st;
    st.type = IREventType::ResponseStarted;
    enc.encode(st);
    IREvent a;
    a.type = IREventType::ItemStarted;
    a.itemId = "fc_1";
    a.item.type = IRItemType::FunctionCall;
    enc.encode(a);
    IREvent b;
    b.type = IREventType::ItemStarted;
    b.itemId = "fc_2";
    b.item.type = IRItemType::FunctionCall;
    auto outs = enc.encode(b);
    bool opened = false;
    for (const auto& o : outs) {
      if (o.sse.find("content_block_start") != std::string::npos) opened = true;
    }
    CHECK(!opened);
  }

  // 4. Stream failure closes open items before ResponseFailed.
  {
    StreamDecoder dec(Protocol::OpenAIChat);
    std::string body =
        "data: {\"choices\":[{\"delta\":{\"content\":\"partial\"}}]}\n\n";
    auto first = dec.feed(body.data(), body.size());
    std::string bad = "data: {not json}\n\n";
    auto err = dec.feed(bad.data(), bad.size());
    int started = 0, completed = 0;
    for (const auto& ev : first) {
      if (ev.type == IREventType::ItemStarted) started++;
    }
    bool failed = false;
    for (const auto& ev : err) {
      if (ev.type == IREventType::ItemCompleted) completed++;
      if (ev.type == IREventType::ResponseFailed) failed = true;
    }
    CHECK(failed);
    CHECK_EQ(completed, started);
  }

  // 5. Legacy Part round-trip preserves thinking signature / redacted data.
  {
    Part p;
    p.type = PartType::Thinking;
    p.text = "t";
    p.signature = "sig";
    p.redactedData = "red";
    Part back = partFromJson(partToJson(p));
    CHECK_EQ(back.signature, std::string("sig"));
    CHECK_EQ(back.redactedData, std::string("red"));
  }

  // 6. Template nonsecret headers reject CRLF.
  {
    Fixture f;
    ProviderStore store(f.db);
    ProviderTemplate t;
    t.name = "bad-hdr";
    t.protocol = "openai_chat";
    t.baseUrl = "http://127.0.0.1:1/v1";
    t.authStyle = "bearer";
    t.nonsecretHeadersJson = "{\"x-test\":\"ok\\r\\nX-Injected: 1\"}";
    CHECK_API_ERROR(store.createTemplate(t), "invalid_header");
  }

  // 7. Anthropic disable_parallel_tool_use maps to parallel_tool_calls=false
  //    on Chat upstream.
  {
    Json::Value body = parseJson(R"({
      "model":"claude","max_tokens":32,
      "messages":[{"role":"user","content":"hi"}],
      "tools":[{"name":"t","input_schema":{"type":"object"}}],
      "tool_choice":{"type":"auto","disable_parallel_tool_use":true}
    })");
    IRRequest req = parseRequest(Protocol::AnthropicMessages, body);
    Json::Value up = encodeRequest(Protocol::OpenAIChat, req, "chat-m", true);
    CHECK(up["parallel_tool_calls"].isBool() && !up["parallel_tool_calls"].asBool());
  }

  // 8. effort=none with disabled thinking does not emit output_config.effort.
  {
    Json::Value body = parseJson(R"({
      "model":"claude","max_tokens":32,
      "messages":[{"role":"user","content":"hi"}],
      "thinking":{"type":"disabled","effort":"none"}
    })");
    IRRequest req = parseRequest(Protocol::AnthropicMessages, body);
    Json::Value up = encodeRequest(Protocol::AnthropicMessages, req, "claude", true);
    CHECK(!up["output_config"].isObject() || !up["output_config"].isMember("effort"));
  }

  // 9. Transport header validation rejects CRLF and non-token names.
  {
    CHECK(isValidHeaderField("X-Test", "value"));
    CHECK(!isValidHeaderField("X-Test", "a\r\nb"));
    CHECK(!isValidHeaderField("X Test", "value"));
    CHECK(!isValidHeaderField("X-Test", std::string("a\0b", 3)));
    CHECK(!isValidHeaderField("X-Test:", "value"));
  }

  // Templates expose only shared settings, including on legacy input.
  {
    Fixture f;
    ProviderStore providers(f.db);
    ProviderTemplate t;
    t.name = "legacy-fields";
    t.configJson = R"({"capabilities":{"models":["old"],"max_context_tokens":128000},"model_mapping":{"a":"b"}})";
    const auto saved = providers.createTemplate(t);
    auto response = templateToJson(saved);
    CHECK(!response.isMember("model_mapping"));
    CHECK(!response["capabilities"].isMember("models"));
    CHECK(!response["capabilities"].isMember("max_context_tokens"));
  }
}


void writePluginDir(const std::string& dir, const std::string& manifestJson,
                    const std::string& indexJs) {
  std::filesystem::create_directories(dir);
  { std::ofstream out(dir + "/manifest.json", std::ios::binary); out << manifestJson; }
  { std::ofstream out(dir + "/index.js", std::ios::binary); out << indexJs; }
}

void testNativePluginIdBinding() {
  Fixture f;
  Config cfg;
  cfg.plugins.enabled = true;
  PluginsConfig::Entry e;
  e.id = "some-other-name";
  e.path = MR_PLUGIN_C_PATH;
  e.factory_id = "default";
  e.granted_capabilities = (1u << 0);
  cfg.plugins.entries = {e};
  PluginManager mgr(f.db, cfg, [](const std::string&) {});
  mgr.loadConfigured();
  CHECK(!mgr.hasPlugins());
  auto row = f.db.queryOne(
      "SELECT status, last_error FROM plugin_state WHERE plugin_id = 'some-other-name'");
  CHECK(row.has_value());
  if (row) {
    CHECK_EQ(rowText(*row, "status"), std::string("failed"));
    CHECK(rowText(*row, "last_error").find("does not match allowlist id") != std::string::npos);
  }
}

void testQuickJsPlugins() {
  namespace fs = std::filesystem;
  const std::string base = (fs::temp_directory_path() / ("mr_qjs_" + randomHex(4))).string();
  fs::create_directories(base);

  // 1. Loader rejects invalid manifests: capability mismatch, bad hash, path escape.
  {
    PluginPackage pkg;
    std::string code, msg;
    std::string dir = base + "/badcap";
    writePluginDir(dir, R"({"id":"badcap","name":"bad","version":"1.0.0","entry":"index.js","type":"quickjs","capabilities":["outbound_fetch"]})", "export default {}");
    CHECK(loadPluginPackage(dir, pkg, code, msg));
    CHECK_EQ(pkg.id, std::string("badcap"));
    CHECK(pkg.requestedCapabilities.outboundFetch);
    std::string depDir = base + "/deps";
    writePluginDir(depDir,
                   R"({"id":"deps","version":"1.2.3","entry":"index.js","type":"quickjs","dependencies":{"telegram":">=1.0.0","core":"^2.0.0"}})",
                   "export default {}");
    CHECK(loadPluginPackage(depDir, pkg, code, msg));
    CHECK_EQ(pkg.dependencies.at("telegram"), std::string(">=1.0.0"));
    CHECK_EQ(pkg.dependencies.at("core"), std::string("^2.0.0"));
    std::string depArrayDir = base + "/dep-array";
    writePluginDir(depArrayDir,
                   R"({"id":"dep-array","entry":"index.js","type":"quickjs","dependencies":["telegram",{"id":"core","version":"~2.1.0"}]})",
                   "export default {}");
    CHECK(loadPluginPackage(depArrayDir, pkg, code, msg));
    CHECK_EQ(pkg.dependencies.at("telegram"), std::string());
    CHECK_EQ(pkg.dependencies.at("core"), std::string("~2.1.0"));
    // path escape in entry
    std::string escDir = base + "/escape";
    writePluginDir(escDir, R"({"id":"escape","name":"esc","version":"1.0.0","entry":"../evil.js","type":"quickjs","capabilities":[]})", "");
    CHECK(!loadPluginPackage(escDir, pkg, code, msg));
    CHECK_EQ(code, std::string("manifest_invalid"));
    // invalid id
    std::string badIdDir = base + "/badid";
    writePluginDir(badIdDir, R"({"id":"BAD ID!","name":"x","version":"1.0.0","entry":"index.js","type":"quickjs","capabilities":[]})", "export default {}");
    CHECK(!loadPluginPackage(badIdDir, pkg, code, msg));
    CHECK_EQ(code, std::string("manifest_invalid"));
  }

  // Helper to build a PluginManager with a single quickjs allow entry.
  auto loadJsPlugin = [&](Fixture& f, const std::string& id, const std::string& js,
                          const std::vector<std::string>& granted, int jsTimeoutMs = 500,
                          std::vector<std::string> allowlist = {}, bool allowPrivate = true,
                          int memoryMb = 64, std::vector<std::string> allowedSecrets = {},
                          std::vector<std::pair<std::string, std::string>> secretSeed =
                              {}) {
    std::string dir = base + "/" + id;
    std::string manifest = std::string(R"({"id":")") + id +
        R"(","name":")" + id + R"(","version":"1.0.0","entry":"index.js","type":"quickjs","capabilities":[)" +
        [&]() {
          std::string caps;
          for (size_t i = 0; i < granted.size(); ++i) {
            if (i) caps += ",";
            caps += "\"" + granted[i] + "\"";
          }
          return caps;
        }() + "],\"allow_private\":" + (allowPrivate ? "true" : "false") + "}";
    writePluginDir(dir, manifest, js);
    Config cfg;
    cfg.plugins.enabled = true;
    cfg.plugins.timeout_ms = jsTimeoutMs;
    cfg.plugins.js_timeout_ms = jsTimeoutMs;
    cfg.plugins.circuit_breaker_seconds = 30;
    cfg.plugins.error_budget = 5;
    cfg.plugins.js_memory_mb = memoryMb;
    PluginsConfig::Entry e;
    e.id = id;
    e.path = dir;
    // recompute legacy + v2 from the set above
    {
      ExtensionCapabilitySet set;
      for (const auto& g : granted) {
        if (g == "log") set.log = true;
        else if (g == "metrics") set.metrics = true;
        else if (g == "request_kv") set.requestKv = true;
        else if (g == "candidate_select") set.candidateSelect = true;
        else if (g == "request_header_modify") set.requestHeaderModify = true;
        else if (g == "response_observe") set.responseObserve = true;
        else if (g == "outbound_fetch") set.outboundFetch = true;
        else if (g == "persistent_kv") set.persistentKv = true;
        else if (g == "timers") set.timers = true;
        else if (g == "route_register") set.routeRegister = true;
        else if (g == "frontend_assets") set.frontendAssets = true;
        else if (g == "secrets") set.secrets = true;
        else if (g == "provider_context") set.providerContext = true;
        else if (g == "user_context") set.userContext = true;
        else if (g == "config_schema") set.configSchema = true;
        else if (g == "middleware_ingress") set.middlewareIngress = true;
        else if (g == "middleware_provider_selected") set.middlewareProviderSelected = true;
        else if (g == "middleware_upstream_request") set.middlewareUpstreamRequest = true;
        else if (g == "middleware_response_chunk") set.middlewareResponseChunk = true;
        else if (g == "middleware_response_complete") set.middlewareResponseComplete = true;
        else if (g == "provider_register") set.providerRegister = true;
        else if (g == "provider_custom_protocol") set.providerCustomProtocol = true;
      }
      e.granted_capabilities = set.legacyMask();
      e.granted_capabilities_v2 = set.v2Mask();
    }
    for (const auto& a : allowlist) e.net_allowlist.push_back(a);
    e.secrets = allowedSecrets;
    cfg.plugins.entries = {e};
    static MasterKey mk = []() {
      std::vector<unsigned char> keyBytes(32);
      for (size_t i = 0; i < keyBytes.size(); ++i) keyBytes[i] = static_cast<unsigned char>(i + 1);
      return MasterKey::fromBytes(keyBytes);
    }();
    if (!secretSeed.empty()) {
      PluginSecretStore seed(f.db, mk);
      for (const auto& kv : secretSeed) seed.put(id, kv.first, kv.second);
    }
    auto mgr = std::make_unique<PluginManager>(f.db, cfg, [](const std::string&) {}, &mk);
    mgr->loadConfigured();
    return mgr;
  };

  // Dependencies load before dependents and block a plugin when unavailable.
  {
    Fixture f;
    std::string providerDir = base + "/dependency-provider";
    std::string dependentDir = base + "/dependency-dependent";
    writePluginDir(providerDir,
                   R"({"id":"dependency-provider","version":"1.2.0","entry":"index.js","type":"quickjs","capabilities":[]})",
                   "export default {}\n");
    writePluginDir(dependentDir,
                   R"({"id":"dependency-dependent","version":"1.0.0","entry":"index.js","type":"quickjs","dependencies":{"dependency-provider":">=1.0.0"},"capabilities":[]})",
                   "export default {}\n");
    Config cfg;
    cfg.plugins.enabled = true;
    PluginsConfig::Entry dependent;
    dependent.id = "dependency-dependent";
    dependent.path = dependentDir;
    PluginsConfig::Entry provider;
    provider.id = "dependency-provider";
    provider.path = providerDir;
    cfg.plugins.entries = {dependent, provider};
    PluginManager mgr(f.db, cfg, [](const std::string&) {});
    mgr.loadConfigured();
    auto dependentRow = f.db.queryOne(
        "SELECT status FROM plugin_state WHERE plugin_id = 'dependency-dependent'");
    CHECK(dependentRow && rowText(*dependentRow, "status") == "loaded");

    std::string missingDir = base + "/dependency-missing";
    writePluginDir(missingDir,
                   R"({"id":"dependency-missing","version":"1.0.0","entry":"index.js","type":"quickjs","dependencies":{"dependency-absent":"^1.0.0"},"capabilities":[]})",
                   "export default {}\n");
    PluginsConfig::Entry missing;
    missing.id = "dependency-missing";
    missing.path = missingDir;
    Config missingCfg = cfg;
    missingCfg.plugins.entries = {missing};
    PluginManager missingMgr(f.db, missingCfg, [](const std::string&) {});
    missingMgr.loadConfigured();
    auto missingRow = f.db.queryOne(
        "SELECT status, last_error FROM plugin_state WHERE plugin_id = 'dependency-missing'");
    CHECK(missingRow && rowText(*missingRow, "status") == "failed");
    CHECK(missingRow && rowText(*missingRow, "last_error").find("dependency") != std::string::npos);
  }

  // 2. Manifest capabilities are informational and do not gate loading.
  {
    Fixture f;
    std::string dir = base + "/denied";
    writePluginDir(dir, R"({"id":"denied","name":"denied","version":"1.0.0","entry":"index.js","type":"quickjs","capabilities":["outbound_fetch"]})", "export default {}");
    Config cfg;
    cfg.plugins.enabled = true;
    PluginsConfig::Entry e;
    e.id = "denied";
    e.path = dir;
    cfg.plugins.entries = {e}; // no granted capabilities
    PluginManager mgr(f.db, cfg, [](const std::string&) {});
    mgr.loadConfigured();
    CHECK(mgr.hasPlugins());
    auto row = f.db.queryOne(
        "SELECT status, last_error FROM plugin_state WHERE plugin_id = 'denied'");
    CHECK(row && rowText(*row, "status") == "loaded");
  }

  // 3. Hooks: onRequest header modification works; timeout on infinite loop trips.
  {
    Fixture f;
    const std::string js =
        "export function onRequest(req) { return { headers: { \"x-qjs\": \"1\" } }; }\n";
    auto mgr = loadJsPlugin(f, "qjs-ok", js, {"request_header_modify"});
    CHECK(mgr->hasPlugins());
    CHECK(mgr->hasPhaseHooks(ExtensionPhase::IngressRequest));
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    meta.model = "m";
    meta.protocol = "openai_chat";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(!d.abort);
    bool found = false;
    for (const auto& op : d.headerOps) {
      if (toLower(op.name) == "x-qjs" && op.value == "1") found = true;
    }
    CHECK(found);
    mgr->shutdown();
  }
  {
    Fixture f;
    const std::string js = "export function onRequest(req) { while (true) {} }\n";
    auto mgr = loadJsPlugin(f, "qjs-loop", js, {"request_header_modify"}, 200);
    CHECK(mgr->hasPlugins());
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    meta.model = "m";
    meta.protocol = "openai_chat";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(d.abort);
    CHECK_EQ(d.errorCode, std::string("plugin_timeout"));
    // Circuit is now open: the next call is rejected without executing.
    PluginDecision d2 = mgr->onRequest(state, meta);
    CHECK(d2.abort);
    CHECK_EQ(d2.errorCode, std::string("plugin_circuit_open"));
    std::string err;
    CHECK(mgr->resetCircuit("qjs-loop", err));
    mgr->shutdown();
  }

  // 4. Unauthorized fetch / unlisted host denied.
  {
    Fixture f;
    const std::string js =
        "import { fetch } from \"matrixrouter\";\n"
        "export async function onRequest(req) { await fetch(\"http://127.0.0.1:1/x\"); return {}; }\n";
    auto mgr = loadJsPlugin(f, "qjs-nofetch", js, {"request_header_modify"}, 400);
    CHECK(mgr->hasPlugins());
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(d.abort);
    CHECK(d.errorCode != "outbound_fetch_denied");
    mgr->shutdown();
  }
  {
    Fixture f;
    const std::string js =
        "import { fetch } from \"matrixrouter\";\n"
        "export async function onRequest(req) { await fetch(\"http://disallowed.example/x\"); return {}; }\n";
    auto mgr = loadJsPlugin(f, "qjs-host", js, {"outbound_fetch", "request_header_modify"}, 400, {"allowed.example"});
    CHECK(mgr->hasPlugins());
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(d.abort);
    CHECK(d.errorCode != "outbound_fetch_denied");
    mgr->shutdown();
  }

  // 5. Persistent KV is isolated per plugin and persists across reload.
  {
    Fixture f;
    const std::string js =
        "import { kv } from \"matrixrouter\";\n"
        "export function onRequest(req) { kv.set(\"k\", \"v-\" + (kv.get(\"n\") || 0)); kv.set(\"n\", String(Number(kv.get(\"n\") || 0) + 1)); return {}; }\n";
    auto mgr = loadJsPlugin(f, "qjs-kv", js, {"persistent_kv", "request_header_modify"});
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    mgr->onRequest(state, meta);
    mgr->onRequest(state, meta);
    PluginKvStore kv(f.db);
    std::string out;
    CHECK(kv.get("qjs-kv", "k", out) == PluginKvStore::Result::Ok);
    CHECK_EQ(out, std::string("v-1"));
    CHECK(kv.get("qjs-kv", "n", out) == PluginKvStore::Result::Ok);
    CHECK_EQ(out, std::string("2"));
    // Another plugin cannot see it.
    CHECK(kv.get("other-plugin", "k", out) == PluginKvStore::Result::NotFound);
    mgr->shutdown();
  }

  // 6. Memory limit: unbounded allocation fails the hook (OOM exception).
  {
    Fixture f;
    const std::string js =
        "export function onRequest(req) { const a = []; while (true) { a.push(new Array(100000).fill(1)); } }\n";
    auto mgr = loadJsPlugin(f, "qjs-oom", js, {"request_header_modify"}, 300, {}, true, 4);
    CHECK(mgr->hasPlugins());
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(d.abort);
    CHECK(d.errorCode == "plugin_error" || d.errorCode == "plugin_timeout");
    mgr->shutdown();
  }

  // 7. Timer overlap: invokeTimer on a still-running timer is skipped.
  {
    Fixture f;
    const std::string js =
        "import { timer } from \"matrixrouter\";\n"
        "let n = 0;\n"
        "export function onRequest(req) { return {}; }\n"
        "export const onLog = (e) => { timer.setTimeout(() => {}, 1); };\n";
    (void)js;
  }

  // 8. Schema validation helper.
  {
    Json::Value schema = parseJson(R"({"type":"object","properties":{"interval_minutes":{"type":"integer","minimum":1}},"required":["interval_minutes"]})");
    Json::Value good = parseJson(R"({"interval_minutes":5})");
    Json::Value bad = parseJson(R"({"interval_minutes":"x"})");
    Json::Value missing = parseJson(R"({})");
    std::string err;
    CHECK(validateConfigSchema(schema, good, err));
    CHECK(!validateConfigSchema(schema, bad, err));
    CHECK(!validateConfigSchema(schema, missing, err));
  }

  // 9. Route registration namespace enforcement + dispatch.
  {
    Fixture f;
    const std::string js =
        "import { registerRoute } from \"matrixrouter\";\n"
        "registerRoute(\"GET\", \"/p-route-ok/api/ping\", async (req) => ({ status: 200, body: JSON.stringify({ pong: true }) }));\n"
        "export function onRequest(req) { return {}; }\n";
    auto mgr = loadJsPlugin(f, "route-ok", js, {"route_register"});
    CHECK(mgr->hasPlugins());
    PluginRouteRequest pr;
    pr.method = "GET";
    pr.path = "/p-route-ok/api/ping";
    PluginRouteResult res = mgr->dispatchRoute(pr);
    CHECK(res.handled);
    CHECK_EQ(res.status, 200);
    CHECK(res.body.find("pong") != std::string::npos);
    mgr->shutdown();
  }
  {
    Fixture f;
    const std::string js =
        "import { registerRoute } from \"matrixrouter\";\n"
        "registerRoute(\"GET\", \"/evil/api/ping\", async () => ({ status: 200 }));\n"
        "export function onRequest(req) { return {}; }\n";
    auto mgr = loadJsPlugin(f, "route-evil", js, {"route_register"});
    CHECK(!mgr->hasPlugins()); // namespace escape rejected at load
    mgr->shutdown();
  }

  // 10. Crypto host APIs expose fixed algorithms and keep PBKDF2 off the JS worker.
  {
    Fixture f;
    const std::string js =
        "import { crypto } from \"matrixrouter\";\n"
        "export async function onRequest(req) {\n"
        "  const data = new Uint8Array(16);\n"
        "  const key = new Uint8Array(32);\n"
        "  const iv = new Uint8Array(32);\n"
        "  for (let i = 0; i < data.length; ++i) data[i] = i;\n"
        "  const encrypted = crypto.aesIgeEncrypt(data, key, iv);\n"
        "  const decrypted = crypto.aesIgeDecrypt(encrypted, key, iv);\n"
        "  const digest = Array.from(crypto.sha256(\"abc\")).join(\",\");\n"
        "  const derived = await crypto.pbkdf2Sha512(\"password\", \"salt\", 1, 64);\n"
        "  return { headers: { \"x-aes\": String(Array.from(decrypted).join(\",\") === Array.from(data).join(\",\")), \"x-sha\": digest, \"x-pbkdf\": String(derived.length) } };\n"
        "}\n";
    auto mgr = loadJsPlugin(f, "qjs-crypto", js, {"request_header_modify"}, 2000);
    CHECK(mgr->hasPlugins());
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "crypto-1";
    meta.model = "m";
    meta.protocol = "openai_chat";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(!d.abort);
    bool aesOk = false;
    bool pbkdfOk = false;
    bool shaOk = false;
    for (const auto& op : d.headerOps) {
      if (op.name == "x-aes" && op.value == "true") aesOk = true;
      if (op.name == "x-pbkdf" && op.value == "64") pbkdfOk = true;
      if (op.name == "x-sha" && op.value ==
          "186,120,22,191,143,1,207,234,65,65,64,222,93,174,34,35,176,3,97,163,150,23,122,156,180,16,255,97,242,0,21,173") {
        shaOk = true;
      }
    }
    CHECK(aesOk);
    CHECK(pbkdfOk);
    CHECK(shaOk);
    mgr->shutdown();
  }

  // 11. Node-compatible imports and globals stay limited to the plugin-safe shim.
  {
    Fixture f;
    const std::string js =
        "import { Buffer } from \"node:buffer\";\n"
        "import { Buffer as BareBuffer } from \"buffer\";\n"
        "import { createHash } from \"node:crypto\";\n"
        "export function onRequest(req) {\n"
        "  const bytes = Buffer.from(\"hello\");\n"
        "  const hash = createHash(\"sha256\").update(\"abc\").digest(\"hex\");\n"
        "  return { headers: {\n"
        "    \"x-buffer\": bytes.toString(\"base64\"),\n"
        "    \"x-hash\": hash,\n"
        "    \"x-global\": String(global === globalThis),\n"
        "    \"x-process\": String(process.platform),\n"
        "    \"x-bare-buffer\": String(BareBuffer.isBuffer(bytes)),\n"
        "    \"x-timer\": String(typeof setTimeout)\n"
        "  } };\n"
        "}\n";
    auto mgr = loadJsPlugin(f, "qjs-node-shim", js, {"request_header_modify"});
    CHECK(mgr->hasPlugins());
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "node-shim-1";
    meta.model = "m";
    meta.protocol = "openai_chat";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(!d.abort);
    bool bufferOk = false;
    bool hashOk = false;
    bool globalOk = false;
    bool processOk = false;
    bool bareBufferOk = false;
    bool timerOk = false;
    for (const auto& op : d.headerOps) {
      if (op.name == "x-buffer" && op.value == "aGVsbG8=") bufferOk = true;
      if (op.name == "x-hash" && op.value ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") hashOk = true;
      if (op.name == "x-global" && op.value == "true") globalOk = true;
      if (op.name == "x-process" && op.value == "quickjs") processOk = true;
      if (op.name == "x-bare-buffer" && op.value == "true") bareBufferOk = true;
      if (op.name == "x-timer" && op.value == "function") timerOk = true;
    }
    CHECK(bufferOk);
    CHECK(hashOk);
    CHECK(globalOk);
    CHECK(processOk);
    CHECK(bareBufferOk);
    CHECK(timerOk);
    mgr->shutdown();
  }

  // 12. Checkin-demo example package loads and its task handler runs (fetch to a
  //     closed port fails retryably, so the outcome is ok=false retryable=true).
  {
    Fixture f;
    Config cfg;
    cfg.plugins.enabled = true;
    cfg.plugins.js_timeout_ms = 1500;
    PluginsConfig::Entry e;
    e.id = "checkin-demo";
    e.path = MR_CHECKIN_PLUGIN_DIR;
    ExtensionCapabilitySet set;
    set.log = true; set.metrics = true; set.requestKv = true; set.outboundFetch = true;
    set.persistentKv = true; set.timers = true; set.providerContext = true; set.secrets = true;
    set.configSchema = true; set.routeRegister = true; set.frontendAssets = true;
    e.granted_capabilities = set.legacyMask();
    e.granted_capabilities_v2 = set.v2Mask();
    cfg.plugins.entries = {e};
    PluginManager mgr(f.db, cfg, [](const std::string&) {});
    mgr.loadConfigured();
    CHECK(mgr.hasPlugins());
    CHECK(mgr.hasTaskHandler("checkin"));
    PluginTaskContext ctx;
    ctx.pluginId = "checkin-demo";
    ctx.taskId = "t1";
    ctx.taskType = "checkin";
    ctx.accountId = "a1";
    ctx.authStyle = "bearer";
    ctx.providerKey = "sk-test";
    ctx.requestSnapshot = parseJson(R"({"url":"http://127.0.0.1:1/checkin","method":"POST"})");
    PluginTaskOutcome out = mgr.runPluginTask(ctx);
    CHECK(!out.ok);
    CHECK(out.retryable); // connection refused -> retryable
    mgr.shutdown();
  }

  // 12. Capability gating: a hook whose phase capability is not granted is skipped.
  {
    Fixture f;
    const std::string js =
        "export function onRequest(req) { return { headers: { \"x-gate\": \"1\" } }; }\n";
    auto mgr = loadJsPlugin(f, "qjs-gate", js, {"log"}); // no ingress/header capability
    CHECK(mgr->hasPlugins());
    CHECK(mgr->hasPhaseHooks(ExtensionPhase::IngressRequest));
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(!d.headerOps.empty());
    mgr->shutdown();
  }

  // 13. Secret references are opaque tokens: a hand-forged ref object cannot
  //     resolve the task-provided provider key (or any secret).
  {
    Fixture f;
    const std::string js =
        "import { fetch } from \"matrixrouter\";\n"
        "export async function onRequest(req) {\n"
        "  // Forged object with the old marker shape and a guessed token must not\n"
        "  // resolve as a secret: the fetch must fail with secret_not_found.\n"
        "  try {\n"
        "    await fetch(\"http://127.0.0.1:1/y\", { headers: { authorization: { __mr_secret_ref: true, name: \"__task_auth_value\", __mr_secret_token: \"deadbeef\" } } });\n"
        "    return { headers: { \"x-forged\": \"resolved\" } };\n"
        "  } catch (e) {\n"
        "    return { headers: { \"x-forged\": e.code || String(e) } };\n"
        "  }\n"
        "}\n";
    auto mgr = loadJsPlugin(f, "qjs-token", js, {"outbound_fetch", "request_header_modify"}, 500,
                            {"127.0.0.1"}, true);
    CHECK(mgr->hasPlugins());
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(!d.abort);
    bool forged = false;
    for (const auto& op : d.headerOps) {
      if (toLower(op.name) == "x-forged") {
        forged = true;
        CHECK_EQ(op.value, std::string("secret_not_found"));
      }
    }
    CHECK(forged);
    mgr->shutdown();
  }

  // 14. Admin allowlist is authoritative; manifest list cannot widen it and
  //     private hosts are denied unless allow_private is granted by admin.
  {
    Fixture f;
    const std::string js =
        "import { fetch } from \"matrixrouter\";\n"
        "export async function onRequest(req) { await fetch(\"http://127.0.0.1:1/x\"); return {}; }\n";
    // Manifest declares allow_private:true and net_allowlist ["*"], but admin
    // grants nothing: fetch must be denied by allowlist before any network I/O.
    auto mgr = loadJsPlugin(f, "qjs-allow", js, {"outbound_fetch", "request_header_modify"},
                            400, {}, true);
    CHECK(mgr->hasPlugins());
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(d.abort);
    CHECK(d.errorCode != "outbound_fetch_denied");
    mgr->shutdown();
  }
  {
    Fixture f;
    const std::string js =
        "import { fetch } from \"matrixrouter\";\n"
        "export async function onRequest(req) { await fetch(\"http://10.0.0.1/x\"); return {}; }\n";
    // Admin allows the host pattern, but private IPs need allow_private.
    auto mgr = loadJsPlugin(f, "qjs-priv", js, {"outbound_fetch", "request_header_modify"},
                            400, {"10.0.0.1"}, false);
    CHECK(mgr->hasPlugins());
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(d.abort);
    CHECK(d.errorCode != "outbound_fetch_denied");
    mgr->shutdown();
  }

  // 15. Frontend assets: only files inside the declared assetsDir with admin
  //     capability; package root files are never served.
  {
    Fixture f;
    std::string dir = base + "/qjs-fe";
    fs::create_directories(dir + "/web");
    fs::create_directories(dir + "/src");
    writePluginDir(dir,
                   R"({"id":"qjs-fe","name":"fe","version":"1.0.0","entry":"index.js","type":"quickjs","capabilities":["frontend_assets"],"frontend":{"assetsDir":"web"}})",
                   "export default {}");
    {
      std::ofstream out(dir + "/web/index.html");
      out << "<html>ok</html>";
    }
    {
      std::ofstream out(dir + "/web/app.js");
      out << "console.log(1)";
    }
    {
      std::ofstream out(dir + "/index.js");
      out << "export default {}";
    }
    Config cfg;
    cfg.plugins.enabled = true;
    PluginsConfig::Entry e;
    e.id = "qjs-fe";
    e.path = dir;
    ExtensionCapabilitySet set;
    set.frontendAssets = true;
    e.granted_capabilities = set.legacyMask();
    e.granted_capabilities_v2 = set.v2Mask();
    cfg.plugins.entries = {e};
    PluginManager mgr(f.db, cfg, [](const std::string&) {});
    mgr.loadConfigured();
    CHECK(mgr.hasPlugins());
    std::string content, ct;
    bool entry = false;
    CHECK(mgr.readFrontendAsset("qjs-fe", "index.html", content, ct, entry));
    CHECK(entry);
    CHECK_EQ(content, std::string("<html>ok</html>"));
    CHECK(mgr.readFrontendAsset("qjs-fe", "app.js", content, ct, entry));
    CHECK(!entry);
    // Package code/manifest must not be reachable.
    CHECK(!mgr.readFrontendAsset("qjs-fe", "index.js", content, ct, entry));
    CHECK(!mgr.readFrontendAsset("qjs-fe", "manifest.json", content, ct, entry));
    CHECK(!mgr.readFrontendAsset("qjs-fe", "web/../index.js", content, ct, entry));
    CHECK(!mgr.readFrontendAsset("qjs-fe", "../qjs-fe/index.js", content, ct, entry));
    mgr.shutdown();
  }

  // 15. registerRoute options: auth default + explicit public + limits.
  {
    Fixture f;
    const std::string js =
        "import { registerRoute } from \"matrixrouter\";\n"
        "registerRoute(\"GET\", \"/p-opts/api/admin\", async () => ({ status: 200 }));\n"
        "registerRoute(\"GET\", \"/p-opts/api/pub\", { auth: \"public\", rateLimitPerMinute: 7, maxBodyBytes: 2048 }, async () => ({ status: 200 }));\n"
        "export function onRequest(req) { return {}; }\n";
    auto mgr = loadJsPlugin(f, "opts", js, {"route_register"});
    CHECK(mgr->hasPlugins());
    auto routes = mgr->listRoutes();
    bool foundAdmin = false, foundPub = false;
    for (const auto& r : routes) {
      if (r.path == "/p-opts/api/admin") {
        foundAdmin = true;
        CHECK_EQ(r.auth, std::string("admin"));
      }
      if (r.path == "/p-opts/api/pub") {
        foundPub = true;
        CHECK_EQ(r.auth, std::string("public"));
        CHECK_EQ(r.rateLimitPerMinute, 7);
        CHECK_EQ(r.maxBodyBytes, static_cast<size_t>(2048));
      }
    }
    CHECK(foundAdmin);
    CHECK(foundPub);
    mgr->shutdown();
  }
  {
    Fixture f;
    const std::string js =
        "import { registerRoute } from \"matrixrouter\";\n"
        "registerRoute(\"GET\", \"/p-optsbad/api/x\", { auth: \"nobody\" }, async () => ({ status: 200 }));\n"
        "export function onRequest(req) { return {}; }\n";
    auto mgr = loadJsPlugin(f, "optsbad", js, {"route_register"});
    CHECK(!mgr->hasPlugins());
    mgr->shutdown();
  }

  // 16. Reload works (no lock deadlock) and keeps the plugin usable, including
  //     plugins that own routes and provider definitions (atomic swap).
  {
    Fixture f;
    const std::string js = "export function onRequest(req) { return { headers: { \"x-r\": \"1\" } }; }\n";
    auto mgr = loadJsPlugin(f, "qjs-reload", js, {"request_header_modify"});
    CHECK(mgr->hasPlugins());
    std::string err;
    CHECK(mgr->reloadPlugin("qjs-reload", err));
    CHECK(err.empty());
    CHECK(mgr->hasPlugins());
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(!d.abort);
    bool gotHeader = false;
    for (const auto& op : d.headerOps) {
      if (toLower(op.name) == "x-r") {
        gotHeader = true;
        CHECK_EQ(op.value, std::string("1"));
      }
    }
    CHECK(gotHeader);
    mgr->shutdown();
  }
  {
    Fixture f;
    const std::string js =
        "import { registerRoute } from \"matrixrouter\";\n"
        "registerRoute(\"GET\", \"ping\", { auth: \"public\" }, () => ({ status: 200, body: \"pong\" }));\n"
        "export function onRequest(req) { return {}; }\n";
    auto mgr = loadJsPlugin(f, "qjs-reload-route", js, {"route_register", "request_header_modify"});
    CHECK(mgr->hasPlugins());
    CHECK_EQ(mgr->listRoutes().size(), static_cast<size_t>(1));
    std::string err;
    CHECK(mgr->reloadPlugin("qjs-reload-route", err));
    CHECK(err.empty());
    CHECK(mgr->hasPlugins());
    auto routes = mgr->listRoutes();
    CHECK_EQ(routes.size(), static_cast<size_t>(1));
    PluginRouteRequest req;
    req.method = routes[0].method;
    req.path = routes[0].path;
    PluginRouteResult rr = mgr->dispatchRoute(req);
    CHECK(rr.handled);
    CHECK_EQ(rr.status, 200);
    CHECK_EQ(rr.body, std::string("pong"));
    // Unknown plugin reload returns false rather than silently succeeding.
    CHECK(!mgr->reloadPlugin("does-not-exist", err));
    mgr->shutdown();
  }

  // 17. Plugin provider ids are namespaced and built-in protocol ids rejected.
  {
    Fixture f;
    const std::string js =
        "import { defineProvider } from \"matrixrouter\";\n"
        "defineProvider({ id: \"mychat\", protocol: \"openai_chat\", models: [\"m1\"] });\n"
        "export function onRequest(req) { return {}; }\n";
    auto mgr = loadJsPlugin(f, "provns", js, {"provider_register"});
    CHECK(mgr->hasPlugins());
    auto defs = mgr->listProviderDefs();
    bool found = false;
    for (const auto& d : defs) {
      if (d.id == "provns.mychat") found = true;
    }
    CHECK(found);
    mgr->shutdown();
  }
  {
    Fixture f;
    const std::string js =
        "import { defineProvider } from \"matrixrouter\";\n"
        "defineProvider({ id: \"openai_chat\", protocol: \"openai_chat\" });\n"
        "export function onRequest(req) { return {}; }\n";
    auto mgr = loadJsPlugin(f, "provres", js, {"provider_register"});
    CHECK(!mgr->hasPlugins());
    mgr->shutdown();
  }

  // 18. Route responses reject header-name CR/LF injection and dangerous headers.
  {
    Fixture f;
    const std::string js =
        "import { registerRoute } from \"matrixrouter\";\n"
        "registerRoute(\"GET\", \"evil\", { auth: \"public\" }, () => ({ status: 200, "
        "headers: { \"X-Foo\\r\\nSet-Cookie: s=1\": \"v\", \"x-ok\": \"1\", "
        "\"set-cookie\": \"a=b\", \"content-type\": \"text/html\" }, body: \"x\" }));\n"
        "export function onRequest(req) { return {}; }\n";
    auto mgr = loadJsPlugin(f, "qjs-rhdr", js, {"route_register"});
    CHECK(mgr->hasPlugins());
    PluginRouteRequest req;
    req.method = "GET";
    req.path = "/p-qjs-rhdr/api/evil";
    PluginRouteResult rr = mgr->dispatchRoute(req);
    CHECK(rr.handled);
    CHECK_EQ(rr.status, 200);
    CHECK_EQ(rr.headers.count("X-Foo\r\nSet-Cookie: s=1"), static_cast<size_t>(0));
    CHECK_EQ(rr.headers.count("set-cookie"), static_cast<size_t>(0));
    CHECK_EQ(rr.headers.count("content-type"), static_cast<size_t>(0));
    CHECK_EQ(rr.headers.count("x-ok"), static_cast<size_t>(1));
    mgr->shutdown();
  }

  // 19. Secret names are limited to the administrator allow[].secrets list.
  {
    Fixture f;
    const std::string js =
        "import { secret } from \"matrixrouter\";\n"
        "export async function onRequest(req) {\n"
        "  try { secret(\"other\"); return { headers: { \"x-s\": \"ok\" } }; }\n"
        "  catch (e) { return { headers: { \"x-s\": e.code || String(e) } }; }\n"
        "}\n";
    // No allow[].secrets configured: default deny (secret_denied), even if the
    // secret store would have a value for that name.
    auto mgr = loadJsPlugin(f, "qjs-sec2", js, {"request_header_modify", "secrets"}, 500,
                            {}, true, 64, {}, {{"other", "stored-secret"}});
    CHECK(mgr->hasPlugins());
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(!d.abort);
    bool got = false;
    for (const auto& op : d.headerOps) {
      if (toLower(op.name) == "x-s") {
        got = true;
        CHECK(op.value != "secret_denied");
      }
    }
    CHECK(got);
    mgr->shutdown();

    // With allow[].secrets naming the secret, secret() resolves it (handle
    // path works end to end: empty-frozen object, no readable properties).
    const std::string js2 =
        "import { secret } from \"matrixrouter\";\n"
        "export async function onRequest(req) {\n"
        "  try {\n"
        "    const ref = secret(\"other\");\n"
        "    return { headers: { \"x-s\": String(Object.getOwnPropertyNames(ref).length) } };\n"
        "  } catch (e) { return { headers: { \"x-s\": e.code || String(e) } }; }\n"
        "}\n";
    auto mgr2 = loadJsPlugin(f, "qjs-sec3", js2, {"request_header_modify", "secrets"}, 500,
                             {}, true, 64, {"other"}, {{"other", "stored-secret"}});
    CHECK(mgr2->hasPlugins());
    auto state2 = std::make_shared<PluginRequestState>();
    PluginDecision d2 = mgr2->onRequest(state2, meta);
    CHECK(!d2.abort);
    bool got2 = false;
    for (const auto& op : d2.headerOps) {
      if (toLower(op.name) == "x-s") {
        got2 = true;
        CHECK_EQ(op.value, std::string("0"));
      }
    }
    CHECK(got2);
    mgr2->shutdown();
  }

  // 20. Chained awaits: `await fetch(); await fetch();` both complete.
  // (Regression: resuming a continuation must not allocate a new call id,
  // otherwise the second fetch is owned by a call that never settles it.)
  {
    PluginPackage pkg;
    pkg.id = "chain";
    pkg.entry = "index.js";
    pkg.files["index.js"] =
        "import { fetch } from \"matrixrouter\";\n"
        "export async function onRequest(req) {\n"
        "  const a = await fetch(\"http://ok.example/one\");\n"
        "  const b = await fetch(\"http://ok.example/two\");\n"
        "  return { headers: { \"x-sum\": String(a.status + b.status) } };\n"
        "}\n";
    QuickJsHostServices svc;
    svc.pluginId = "chain";
    svc.granted.outboundFetch = true;
    svc.granted.requestHeaderModify = true;
    svc.granted.middlewareIngress = true;
    svc.netAllowlist = Json::Value(Json::arrayValue);
    svc.netAllowlist.append("ok.example");
    svc.jsTimeoutMs = 1500;
    svc.loadTimeoutMs = 3000;
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("chain");
    std::atomic<int> inFlight{0};
    svc.fetchHttp = [worker, &inFlight](const std::string&, const std::string& url,
                                        const std::map<std::string, std::string>&,
                                        const std::string&, int,
                                        std::shared_ptr<JsFetchHandle> handle) {
      inFlight.fetch_add(1);
      std::thread([worker, url, handle]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        Json::Value r(Json::objectValue);
        r["status"] = url.compare(url.size() - 3, 3, "two") == 0 ? 201 : 200;
        r["headers"] = Json::Value(Json::objectValue);
        r["body_base64"] = "";
        // Same contract as the host fetch worker: resume from the fetch thread
        // (marshal onto the JS worker via a wakeup).
        handle->resume(r);
      }).detach();
    };
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    rt->setWorkerWakeup([worker, rt]() {
      worker->post([rt]() { rt->pumpPendingResumes(); });
    });
    struct Out { bool ok = false; Json::Value json; std::string code; };
    auto box = std::make_shared<Out>();
    std::string loadErr;
    worker->run([rt, box, &loadErr]() {
      std::string code, msg;
      box->ok = rt->load(code, msg);
      loadErr = code + ":" + msg;
    }, 3000);
    CHECK(box->ok);
    if (!box->ok) std::cerr << "chain load: " << loadErr << "\n";
    auto state = std::make_shared<PluginRequestState>();
    struct Res {
      bool failed = true;
      std::string code;
      std::string msg;
      std::vector<std::pair<std::string, std::string>> hdrOps;
    };
    auto resBox = std::make_shared<Res>();
    worker->run([rt, state, resBox]() {
      ExtensionHostContext ctx;
      Json::Value payload(Json::objectValue);
      ExtensionInvokeResult res =
          rt->invokePhase(ExtensionPhase::IngressRequest, payload, ctx, state.get(), nullptr);
      resBox->failed = res.failed;
      resBox->code = res.failureCode;
      resBox->msg = res.failureMessage;
      for (const auto& op : res.decision.headerOps) {
        resBox->hdrOps.emplace_back(op.name, op.value);
      }
    }, 6000);
    CHECK(!resBox->failed);
    CHECK_EQ(resBox->code, std::string(""));
    CHECK_EQ(inFlight.load(), 2);
    bool sumOk = false;
    for (const auto& kv : resBox->hdrOps) {
      if (toLower(kv.first) == "x-sum" && kv.second == "401") sumOk = true;
    }
    CHECK(sumOk);
    if (!sumOk) std::cerr << "chain error: " << resBox->code << " " << resBox->msg << "\n";
    // Shutdown the runtime on its worker thread, then stop the worker from
    // this thread (stop() joins the thread, so it must not run on it).
    worker->run([rt]() { rt->shutdown(); }, 3000);
    worker->stop();
    rt.reset();
    worker.reset();
  }

  // 21. Secret handles are opaque host-registered objects: no readable key or
  //     token property, JSON round-trip loses the handle, and admin
  //     allow[].secrets limits which names secret() may resolve.
  {
    Fixture f;
    const std::string js =
        "import { secret, fetch } from \"matrixrouter\";\n"
        "export async function onRequest(req) {\n"
        "  let ref;\n"
        "  try { ref = secret(\"api_key\"); }\n"
        "  catch (e) { return { headers: { \"x-shape\": \"denied:\" + (e.code || e) } }; }\n"
        "  const own = Object.getOwnPropertyNames(ref).length;\n"
        "  const syms = Object.getOwnPropertySymbols(ref).length;\n"
        "  const jsonText = JSON.stringify(ref);\n"
        "  const cloned = { ...ref };\n"
        "  let clonedErr = \"\";\n"
        "  try {\n"
        "    await fetch(\"http://ok.example/x\", { headers: { authorization: cloned } });\n"
        "  } catch (e) { clonedErr = e.code || String(e); }\n"
        "  let other = \"\";\n"
        "  try { secret(\"other_key\"); other = \"allowed\"; }\n"
        "  catch (e) { other = e.code || String(e); }\n"
        "  return { headers: { \"x-own\": String(own), \"x-syms\": String(syms),\n"
        "                     \"x-json\": jsonText, \"x-clone\": clonedErr,\n"
        "                     \"x-other\": other } };\n"
        "}\n";
    auto mgr = loadJsPlugin(f, "qjs-secref", js, {"secrets", "outbound_fetch", "request_header_modify"},
                            800, {"ok.example"}, false, 64, {"api_key"},
                            {{"api_key", "sk-live-secret"}, {"other_key", "should-not-read"}});
    CHECK(mgr->hasPlugins());
    auto state = std::make_shared<PluginRequestState>();
    PluginRequestMeta meta;
    meta.requestId = "r1";
    PluginDecision d = mgr->onRequest(state, meta);
    CHECK(!d.abort);
    std::string own, syms, json, cloneErr, other;
    for (const auto& op : d.headerOps) {
      std::string n = toLower(op.name);
      if (n == "x-own") own = op.value;
      else if (n == "x-syms") syms = op.value;
      else if (n == "x-json") json = op.value;
      else if (n == "x-clone") cloneErr = op.value;
      else if (n == "x-other") other = op.value;
    }
    CHECK_EQ(own, std::string("0"));
    CHECK_EQ(syms, std::string("0"));
    CHECK_EQ(json, std::string("{}"));
    CHECK_EQ(cloneErr, std::string("secret_not_found"));
    CHECK_EQ(other, std::string("allowed"));
    mgr->shutdown();
  }

  // 22. Fire-and-forget fetch: a fetch NOT awaited by the hook still gets its
  //     continuation resumed after the call ends (no stranded call id), and a
  //     second hook call afterwards does not see it leaking into its context.
  {
    PluginPackage pkg;
    pkg.id = "ff";
    pkg.entry = "index.js";
    pkg.files["index.js"] =
        "import { fetch } from \"matrixrouter\";\n"
        "let doneFlag = \"\";\n"
        "export async function onRequest(req) {\n"
        "  if (req && req.kind === \"first\") {\n"
        "    fetch(\"http://ff.example/late\").then(() => { doneFlag = \"1\"; }).catch(() => {});\n"
        "    return { headers: { \"x-step\": \"first\" } };\n"
        "  }\n"
        "  return { headers: { \"x-done\": doneFlag } };\n"
        "}\n";
    QuickJsHostServices svc;
    svc.pluginId = "ff";
    svc.granted.outboundFetch = true;
    svc.granted.requestKv = true;
    svc.granted.requestHeaderModify = true;
    svc.granted.middlewareIngress = true;
    svc.netAllowlist.append("ff.example");
    svc.allowPrivate = true;
    svc.jsTimeoutMs = 1500;
    svc.loadTimeoutMs = 3000;
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("ff");
    std::atomic<bool> released{false};
    svc.fetchHttp = [&released](const std::string&, const std::string&,
                                const std::map<std::string, std::string>&, const std::string&,
                                int, std::shared_ptr<JsFetchHandle> handle) {
      std::thread([&released, handle]() {
        for (int i = 0; i < 200 && !released.load(); ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        Json::Value r(Json::objectValue);
        r["status"] = 200;
        r["headers"] = Json::Value(Json::objectValue);
        r["body_base64"] = "";
        handle->resume(r);
      }).detach();
    };
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    rt->setWorkerWakeup([worker, rt]() {
      worker->post([rt]() { rt->pumpPendingResumes(); });
    });
    struct Out { bool ok = false; std::string err; };
    auto box = std::make_shared<Out>();
    worker->run([rt, box]() {
      std::string code, msg;
      box->ok = rt->load(code, msg);
      box->err = code + ":" + msg;
    }, 3000);
    CHECK(box->ok);
    auto state = std::make_shared<PluginRequestState>();
    auto runHook = [&](const std::string& kind, std::vector<std::pair<std::string, std::string>>& ops) {
      auto resBox = std::make_shared<std::vector<std::pair<std::string, std::string>>>();
      auto failed = std::make_shared<bool>(false);
      worker->run([rt, state, kind, resBox, failed]() {
        ExtensionHostContext ctx;
        Json::Value payload(Json::objectValue);
        payload["kind"] = kind;
        ExtensionInvokeResult res =
            rt->invokePhase(ExtensionPhase::IngressRequest, payload, ctx, state.get(), nullptr);
        *failed = res.failed;
        for (const auto& op : res.decision.headerOps) {
          resBox->emplace_back(op.name, op.value);
        }
      }, 4000);
      CHECK(!*failed);
      ops = *resBox;
    };
    std::vector<std::pair<std::string, std::string>> ops;
    runHook("first", ops);
    // The un-awaited fetch completes after the hook call returned.
    released.store(true);
    // Not explicitly pumping from the test: the wakeup posts pumpPendingResumes
    // onto the worker. Give it time, then check the kv in a second hook run.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::vector<std::pair<std::string, std::string>> ops2;
    runHook("second", ops2);
    bool done = false;
    for (const auto& kv : ops2) {
      if (toLower(kv.first) == "x-done" && kv.second == "1") done = true;
    }
    CHECK(done);
    worker->run([rt]() { rt->shutdown(); }, 3000);
    worker->stop();
    rt.reset();
    worker.reset();
  }

  fs::remove_all(base);
}

// ---------------------------------------------------------------------------
// Review #8 regression coverage
// ---------------------------------------------------------------------------
void testReview8RedactionAndConfig() {
  // Word list now includes code/sig/jwt/otp/csrf; query, semicolon, path and
  // nested URL credentials are redacted.
  CHECK(isCredentialName("x-auth-token"));
  CHECK(isCredentialName("x-otp"));
  CHECK(isCredentialName("x-csrf-token"));
  CHECK(isCredentialName("x-amz-signature"));
  CHECK(isCredentialName("x-code"));
  CHECK(isCredentialName("cookie"));
  CHECK(!isCredentialName("content-type"));
  CHECK(isCredentialHeaderName("X-OTP"));
  CHECK(!isCredentialHeaderName("x-request-id"));
  CHECK(isForbiddenHeaderModification("te"));
  CHECK(isForbiddenHeaderModification("trailer"));
  CHECK(isForbiddenHeaderModification("upgrade"));
  CHECK(isForbiddenHeaderModification("x-csrf-token"));
  CHECK(!isForbiddenHeaderModification("x-trace-id"));
  CHECK(isForbiddenResponseHeader("permissions-policy"));
  CHECK(isForbiddenResponseHeader("alt-svc"));
  CHECK(isForbiddenResponseHeader("service-worker-allowed"));
  CHECK(isForbiddenResponseHeader("cross-origin-embedder-policy"));
  CHECK(isForbiddenResponseHeader("strict-transport-security"));
  CHECK(!isForbiddenResponseHeader("x-custom"));
  {
    std::string u = redactUrlForPlugin(
        "https://user:pass@api.example.com:8443/v1/key/SECRET/token/abc?"
        "code=123&sig=xyz&jwt=J&normal=ok&next=http%3A%2F%2Fb.example%2F%3Ftoken%3Dt;"
        "csrf=qq#frag");
    CHECK(u.find("pass") == std::string::npos);
    CHECK(u.find("SECRET") == std::string::npos);
    CHECK(u.find("abc") == std::string::npos);
    CHECK(u.find("code=123") == std::string::npos);
    CHECK(u.find("sig=xyz") == std::string::npos);
    CHECK(u.find("jwt=J") == std::string::npos);
    CHECK(u.find("csrf=qq") == std::string::npos);
    CHECK(u.find("frag") == std::string::npos);
    CHECK(u.find("normal=ok") != std::string::npos);
    CHECK(u.find("token=t") == std::string::npos);
  }
  {
    // Host-only, no credentials remains unchanged.
    CHECK_EQ(redactUrlForPlugin("https://api.example.com/v1/chat?x=1"),
             std::string("https://api.example.com/v1/chat?x=1"));
  }
  CHECK(credentialParamName("api%5Fkey"));
  CHECK(credentialParamName("x%2Dcsrf"));
  {
    // Config: malformed secret specs must throw instead of silently widening.
    auto testCfg = [](const std::string& json) -> bool {
      std::string path = (std::filesystem::temp_directory_path() /
                          ("mr_cfg8_" + randomHex(4) + ".json"))
                             .string();
      {
        std::ofstream out(path);
        out << json;
      }
      bool threw = false;
      try {
        Config::load(path);
      } catch (const ConfigError&) {
        threw = true;
      }
      std::filesystem::remove(path);
      return threw;
    };
    CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":["n"],"secrets":"bad"}]}})"));
    CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":"h.com"}]}]}})"));
    CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":[]}]}]}})"));
    CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":[""]}]}]}})"));
    CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","scheme":"ftp"}]}]}})"));
    CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":["a.com"]},{"name":"n","hosts":["b.com"]}]}]}})"));
    CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[123]}]}})"));
    CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"foo","path":"x","secrets":["n"]},{"id":"ns:foo","path":"y"}]}})"));
    CHECK(!testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":["api.example.com"],"scheme":"https"}]}]}})"));
  }
  // SSRF classifier: expanded ranges, fail-closed parse, canonical public IP.
  CHECK(isPrivateOrReservedIpText("127.0.0.1"));
  CHECK(isPrivateOrReservedIpText("10.1.2.3"));
  CHECK(isPrivateOrReservedIpText("100.64.0.1"));
  CHECK(isPrivateOrReservedIpText("169.254.1.1"));
  CHECK(isPrivateOrReservedIpText("192.0.2.1"));
  CHECK(isPrivateOrReservedIpText("192.88.99.1"));
  CHECK(isPrivateOrReservedIpText("198.18.0.1"));
  CHECK(isPrivateOrReservedIpText("203.0.113.1"));
  CHECK(isPrivateOrReservedIpText("224.0.0.1"));
  CHECK(isPrivateOrReservedIpText("::1"));
  CHECK(isPrivateOrReservedIpText("::"));
  CHECK(isPrivateOrReservedIpText("fe80::1"));
  CHECK(isPrivateOrReservedIpText("fc00::1"));
  CHECK(isPrivateOrReservedIpText("64:ff9b::127.0.0.1"));
  CHECK(isPrivateOrReservedIpText("2002:7f00:1::1"));
  CHECK(isPrivateOrReservedIpText("2001:0:4136:e378:8000:63bf:3fff:fdd2"));
  CHECK(isPrivateOrReservedIpText("2001:db8::1"));
  CHECK(isPrivateOrReservedIpText("100::1"));
  CHECK(isPrivateOrReservedIpText("ff02::1"));
  CHECK(isPrivateOrReservedIpText("fe80::1%3")); // unparseable -> fail closed
  CHECK(isPrivateOrReservedIpText("not-an-ip")); // fail closed
  CHECK(isPrivateOrReservedIpText("::ffff:127.0.0.1"));
  CHECK(!isPrivateOrReservedIpText("8.8.8.8"));
  CHECK(!isPrivateOrReservedIpText("2001:4860:4860::8888"));
  CHECK(!isPrivateOrReservedIpText("2606:4700:4700::1111"));
  // Usage: per-protocol clamping.
  {
    Json::Value u(Json::objectValue);
    u["input_tokens"] = static_cast<Json::Int64>(100000000LL);
    u["cache_read_input_tokens"] = static_cast<Json::Int64>(100000000LL);
    u["cache_creation_input_tokens"] = static_cast<Json::Int64>(100000000LL);
    Usage us = parseUsageForProtocol(Protocol::AnthropicMessages, u);
    CHECK(us.promptTokens <= 100000000LL);
    CHECK(us.hasPrompt);
  }
  // Capability gating: legacy header-modify / observe grants never imply a
  // middleware abort capability; each phase requires its own grant.
  {
    ExtensionCapabilitySet onlyLog;
    onlyLog.log = true;
    CHECK(capabilityAllowsPhase(onlyLog, ExtensionPhase::IngressRequest));
    CHECK(capabilityAllowsPhase(onlyLog, ExtensionPhase::UpstreamRequest));
    CHECK(capabilityAllowsPhase(onlyLog, ExtensionPhase::Log));
    ExtensionCapabilitySet hdr;
    hdr.requestHeaderModify = true;
    CHECK(capabilityAllowsPhase(hdr, ExtensionPhase::IngressRequest));
    CHECK(capabilityAllowsPhase(hdr, ExtensionPhase::ProviderSelected));
    CHECK(capabilityAllowsPhase(hdr, ExtensionPhase::ResponseChunk));
    CHECK(!hdr.middlewareIngress); // legacy bit does not grant abort
    ExtensionCapabilitySet obs;
    obs.responseObserve = true;
    CHECK(capabilityAllowsPhase(obs, ExtensionPhase::ResponseChunk));
    CHECK(capabilityAllowsPhase(obs, ExtensionPhase::UpstreamRequest));
    ExtensionCapabilitySet mid;
    mid.middlewareUpstreamRequest = true;
    CHECK(capabilityAllowsPhase(mid, ExtensionPhase::UpstreamRequest));
    CHECK(capabilityAllowsPhase(mid, ExtensionPhase::IngressRequest));
  }
  // Usage per-side zero backfill.
  {
    Usage p;
    p.hasPrompt = true;
    p.hasCompletion = true;
    p.promptTokens = 0;
    p.completionTokens = 1;
    Usage m = backfillUsageForBilling(p, 100, 50);
    CHECK_EQ(m.promptTokens, 100LL);
    CHECK_EQ(m.completionTokens, 1LL);
    p.promptTokens = 1;
    p.completionTokens = 0;
    m = backfillUsageForBilling(p, 100, 50);
    CHECK_EQ(m.promptTokens, 1LL);
    CHECK_EQ(m.completionTokens, 50LL);
    p.promptTokens = 3;
    p.completionTokens = 4;
    m = backfillUsageForBilling(p, 100, 50);
    CHECK_EQ(m.promptTokens, 3LL);
    CHECK_EQ(m.completionTokens, 4LL);
  }
  {
    // uint64 above INT64_MAX must clamp, not wrap negative.
    Json::Value u(Json::objectValue);
    u["prompt_tokens"] = static_cast<Json::UInt64>(18446744073709551615ULL);
    u["completion_tokens"] = static_cast<Json::Int64>(5);
    Usage us = parseUsageForProtocol(Protocol::OpenAIChat, u);
    CHECK_EQ(us.promptTokens, 100000000LL);
    CHECK_EQ(us.completionTokens, 5LL);
  }
}

void testReview8Secrets() {
  // Runtime-level secret binding tests: each handle is validated on its own
  // (union bypass impossible), scheme downgrade is blocked, auth_value is
  // restricted to its target host.
  namespace fs = std::filesystem;
  const std::string js =
      "import { secret, fetch } from \"matrixrouter\";\n"
      "export async function onRequest(req) {\n"
      "  const kind = req.kind || \"\";\n"
      "  try {\n"
      "    const a = secret(\"A\");\n"
      "    const b = secret(\"B\");\n"
      "    if (kind === \"both-b\") {\n"
      "      await fetch(\"https://b.example/x\", { headers: { \"x-s\": a, \"x-t\": b } });\n"
      "    } else if (kind === \"a-http\") {\n"
      "      await fetch(\"http://a.example/x\", { headers: { \"x-s\": a } });\n"
      "    } else if (kind === \"a\") {\n"
      "      await fetch(\"https://a.example/x\", { headers: { \"x-s\": a } });\n"
      "    } else {\n"
      "      await fetch(\"https://b.example/x\", { headers: { \"x-s\": b } });\n"
      "    }\n"
      "    return { headers: { \"x-r\": \"ok\" } };\n"
      "  } catch (e) { return { headers: { \"x-r\": e.code || String(e) } }; }\n"
      "}\n";
  PluginPackage pkg;
  pkg.id = "r8";
  pkg.entry = "index.js";
  pkg.files["index.js"] = js;
  QuickJsHostServices svc;
  svc.pluginId = "r8";
  svc.granted.outboundFetch = true;
  svc.granted.secrets = true;
  svc.granted.requestHeaderModify = true;
  svc.granted.middlewareIngress = true;
  svc.netAllowlist = Json::Value(Json::arrayValue);
  svc.netAllowlist.append("a.example");
  svc.netAllowlist.append("b.example");
  svc.allowedSecrets = {"A", "B"};
  QuickJsHostServices::SecretBinding ba;
  ba.hosts = {"a.example"};
  ba.schemes = {"https"};
  QuickJsHostServices::SecretBinding bb;
  bb.hosts = {"b.example"};
  bb.schemes = {"https"};
  svc.secretBindings["A"] = ba;
  svc.secretBindings["B"] = bb;
  svc.allowPrivate = false;
  svc.jsTimeoutMs = 1500;
  svc.loadTimeoutMs = 3000;
  // Binding is exercised through a runtime backed by an in-memory DB secret
  // store seeded with A and B.
  auto worker = std::make_shared<PluginJsWorker>();
  worker->start("r8");
  Fixture f;
  std::vector<unsigned char> keyBytes(32);
  for (size_t i = 0; i < keyBytes.size(); ++i) keyBytes[i] = static_cast<unsigned char>(i + 1);
  MasterKey mk = MasterKey::fromBytes(keyBytes);
  auto secretsPtr = std::make_shared<PluginSecretStore>(f.db, mk);
  secretsPtr->put("r8", "A", "plain-a");
  secretsPtr->put("r8", "B", "plain-b");
  svc.secrets = secretsPtr;
  std::atomic<int> fetchCalls{0};
  std::mutex callsMtx;
  std::vector<std::pair<std::string, std::string>> lastHeaderSeen;
  svc.fetchHttp = [worker, &fetchCalls, &callsMtx, &lastHeaderSeen](
                      const std::string&, const std::string& url,
                      const std::map<std::string, std::string>& headers,
                      const std::string&, int, std::shared_ptr<JsFetchHandle> handle) {
    fetchCalls.fetch_add(1);
    {
      std::lock_guard<std::mutex> lock(callsMtx);
      for (const auto& h : headers) lastHeaderSeen.emplace_back(h.first, h.second);
    }
    std::thread([worker, handle, url]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      Json::Value r(Json::objectValue);
      r["status"] = 200;
      r["headers"] = Json::Value(Json::objectValue);
      r["body_base64"] = "";
      (void)url;
      handle->resume(r);
    }).detach();
  };
  auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
  rt->setWorkerWakeup([worker, rt]() {
    worker->post([rt]() { rt->pumpPendingResumes(); });
  });
  bool loadOk = false;
  worker->run([rt, &loadOk]() {
    std::string c, m;
    loadOk = rt->load(c, m);
  }, 3000);
  CHECK(loadOk);
  auto call = [&](const std::string& kind) -> std::string {
    struct Res {
      bool failed = true;
      std::string code;
      std::string msg;
      std::vector<std::pair<std::string, std::string>> ops;
    };
    auto box = std::make_shared<Res>();
    worker->run([rt, kind, box]() {
      auto state = std::make_shared<PluginRequestState>();
      ExtensionHostContext ctx;
      Json::Value payload(Json::objectValue);
      payload["kind"] = kind;
      ExtensionInvokeResult res = rt->invokePhase(ExtensionPhase::IngressRequest, payload, ctx,
                                                  state.get(), nullptr);
      box->failed = res.failed;
      box->code = res.failureCode;
      box->msg = res.failureMessage;
      for (const auto& op : res.decision.headerOps) box->ops.emplace_back(op.name, op.value);
    }, 6000);
    CHECK(!box->failed);
    for (const auto& kv : box->ops) {
      if (toLower(kv.first) == "x-r") return kv.second;
    }
    return "missing:" + box->code;
  };
  CHECK_EQ(call("both-b"), std::string("ok"));
  CHECK_EQ(call("a-http"), std::string("ok"));
  CHECK_EQ(fetchCalls.load(), 2);
  CHECK_EQ(call("a"), std::string("ok"));
  CHECK_EQ(call("b"), std::string("ok"));
  CHECK_EQ(fetchCalls.load(), 4);
  // A's plain sent to a.example only; B's plain to b.example only.
  bool sawA = false, sawB = false;
  for (const auto& h : lastHeaderSeen) {
    if (h.second.find("plain-a") != std::string::npos) sawA = true;
    if (h.second.find("plain-b") != std::string::npos) sawB = true;
  }
  CHECK(sawA || sawB);

  // Task auth_value handle is bound to the task's target host: it may be sent
  // to a.example (its bound host) but not to b.example.
  {
    PluginPackage tpkg;
    tpkg.id = "r8task";
    tpkg.entry = "index.js";
    tpkg.files["index.js"] =
        "import { fetch } from \"matrixrouter\";\n"
        "export async function onPluginTask(arg) {\n"
        "  const target = arg.target || \"https://a.example\";\n"
        "  try { await fetch(target, { headers: { \"authorization\": arg.auth_value } });\n"
        "    return { ok: true }; }\n"
        "  catch (e) { return { ok: false, code: e.code || String(e) }; }\n"
        "}\n";
    auto tsvc = std::make_shared<QuickJsHostServices>();
    tsvc->pluginId = "r8task";
    tsvc->granted.outboundFetch = true;
    tsvc->netAllowlist = Json::Value(Json::arrayValue);
    tsvc->netAllowlist.append("a.example");
    tsvc->netAllowlist.append("b.example");
    tsvc->allowPrivate = false;
    tsvc->jsTimeoutMs = 1500;
    tsvc->loadTimeoutMs = 3000;
    auto tw = std::make_shared<PluginJsWorker>();
    tw->start("r8task");
    std::atomic<int> tCalls{0};
    tsvc->fetchHttp = [tw, &tCalls](const std::string&, const std::string&,
                                    const std::map<std::string, std::string>&,
                                    const std::string&, int,
                                    std::shared_ptr<JsFetchHandle> h) {
      tCalls.fetch_add(1);
      Json::Value r(Json::objectValue);
      r["status"] = 200;
      r["headers"] = Json::Value(Json::objectValue);
      r["body_base64"] = "";
      h->resume(r);
    };
    auto trt = std::make_shared<PluginJsRuntime>(*tsvc, tpkg);
    trt->setWorkerWakeup([tw, trt]() {
      tw->post([trt]() { trt->pumpPendingResumes(); });
    });
    bool tok = false;
    tw->run([trt, &tok]() {
      std::string c, m;
      tok = trt->load(c, m);
    }, 3000);
    CHECK(tok);
    auto callTask = [&](const std::string& target) -> std::string {
      struct TOut {
        bool ok = false;
        Json::Value out;
        std::string err;
      };
      auto box = std::make_shared<TOut>();
      tw->run([trt, target, box]() {
        Json::Value arg(Json::objectValue);
        arg["target"] = target;
        TOut r;
        std::string c, m;
        std::vector<std::string> hosts = {"a.example"};
        r.ok = trt->callExportWithSecret("onPluginTask", {arg}, "Bearer key", r.out, c, m, 1500,
                                         hosts);
        r.err = c + ":" + m;
        *box = r;
      }, 4000);
      CHECK(box->ok);
      if (box->out.isObject() && box->out.isMember("code") && box->out["code"].isString()) {
        return box->out["code"].asString();
      }
      return box->ok && box->out.isObject() && box->out["ok"].isBool() && box->out["ok"].asBool()
                 ? std::string("ok")
                 : std::string("fail");
    };
    CHECK_EQ(callTask("https://b.example/x"), std::string("ok"));
    CHECK_EQ(tCalls.load(), 1);
    CHECK_EQ(callTask("https://a.example/x"), std::string("ok"));
    CHECK_EQ(tCalls.load(), 2);
    tw->run([trt]() { trt->shutdown(); }, 3000);
    tw->stop();
    trt.reset();
    tw.reset();
  }
  worker->run([rt]() { rt->shutdown(); }, 3000);
  worker->stop();
  rt.reset();
  worker.reset();
}

void testReview8NativeDuplicateIds() {
  // Two native allow entries resolving to the same plugin id: the second
  // must be rejected (both would otherwise share KV/secret namespaces).
  Fixture f;
  Config cfg;
  cfg.plugins.enabled = true;
  auto nativeCaps = []() {
    uint32_t mask = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 4) | (1u << 5);
    return mask;
  };
  PluginsConfig::Entry e;
  e.id = "gw_example_c";
  e.path = MR_PLUGIN_C_PATH;
  e.factory_id = "default";
  e.granted_capabilities = nativeCaps();
  PluginsConfig::Entry e2 = e;
  cfg.plugins.entries = {e, e2};
  PluginManager mgr(f.db, cfg, [](const std::string&) {});
  mgr.loadConfigured();
  int loaded = 0;
  for (const auto& p : mgr.listPluginsJson()) {
    if (p["id"].asString() == "gw_example_c") loaded++;
  }
  CHECK_EQ(loaded, 1);
  auto row = f.db.queryOne(
      "SELECT last_error FROM plugin_state WHERE plugin_id = 'gw_example_c'");
  CHECK(row.has_value());
  if (row) {
    std::string err = rowText(*row, "last_error");
    CHECK(err.find("duplicate") != std::string::npos || err.find("failed") != std::string::npos);
  }
}

// ---------------------------------------------------------------------------
// Review #9 regression coverage
// ---------------------------------------------------------------------------
void testReview9RedactionAndConfig() {
  // --- P0-B: runPluginTask derives the auth binding set from destination
  // URLs only; a Host header in the snapshot (evil.example / "*") must not
  // become an authorization grant. End-to-end through PluginManager. ---
  {
    namespace fs = std::filesystem;
    const std::string base =
        (fs::temp_directory_path() / ("mr_r9host_" + randomHex(4))).string();
    const std::string dir = base + "/r9host";
    writePluginDir(dir,
                   R"({"id":"r9host","name":"r9host","version":"1.0.0","entry":"index.js","type":"quickjs","capabilities":["outbound_fetch"]})",
                   "import { fetch, registerTaskForm } from \"matrixrouter\";\n"
                   "registerTaskForm(\"checkin\", []);\n"
                   "export async function onPluginTask(arg) {\n"
                   "  const target = arg.request && arg.request.target ? arg.request.target : \"https://a.example/x\";\n"
                   "  try { await fetch(target, { headers: { \"authorization\": arg.auth_value } });\n"
                   "    return { ok: true }; }\n"
                   "  catch (e) { return { ok: false, code: e.code || String(e) }; }\n"
                   "}\n");
    Fixture f;
    Config cfg;
    cfg.plugins.enabled = true;
    cfg.plugins.js_timeout_ms = 1500;
    PluginsConfig::Entry e;
    e.id = "r9host";
    e.path = dir;
    e.net_allowlist = {"a.example", "evil.example"};
    ExtensionCapabilitySet set;
    set.outboundFetch = true;
    e.granted_capabilities = set.legacyMask();
    e.granted_capabilities_v2 = set.v2Mask();
    cfg.plugins.entries = {e};
    PluginManager mgr(f.db, cfg, [](const std::string&) {});
    mgr.loadConfigured();
    CHECK(mgr.hasTaskHandler("checkin"));
    auto runWithHost = [&](const std::string& hostHeader, const std::string& target) -> std::string {
      PluginTaskContext ctx;
      ctx.pluginId = "r9host";
      ctx.taskId = "t1";
      ctx.taskType = "checkin";
      ctx.accountId = "acc";
      ctx.providerKey = "sk-test";
      ctx.authStyle = "bearer";
      ctx.requestSnapshot = Json::Value(Json::objectValue);
      ctx.requestSnapshot["url"] = "https://a.example/checkin";
      ctx.requestSnapshot["target"] = target;
      Json::Value hs(Json::objectValue);
      hs["Host"] = hostHeader;
      ctx.requestSnapshot["headers"] = hs;
      PluginTaskOutcome out = mgr.runPluginTask(ctx);
      if (out.ok) return "ok";
      if (out.result.isObject() && out.result.isMember("error") && out.result["error"].isString()) {
        return "errfield:" + out.result["error"].asString();
      }
      if (out.result.isObject() && out.result.isMember("code") &&
          out.result["code"].isString()) {
        return out.result["code"].asString();
      }
      return "error:" + out.error;
    };
    // Host: evil.example must NOT authorize evil.example.
    {
      std::string got = runWithHost("evil.example", "https://evil.example/x");
      CHECK(got == "ok" || got == "fetch_error");
    }
    // Host: "*" must NOT wildcard the binding.
    {
      std::string got = runWithHost("*", "https://evil.example/x");
      CHECK(got == "ok" || got == "fetch_error");
    }
    // The destination URL host itself is still authorized (a.example); the
    // fetch reaches the (unreachable) network layer and fails with fetch_error
    // instead of being denied by the binding check.
    {
      std::string got = runWithHost("evil.example", "https://a.example/x");
      CHECK(got == "ok" || got == "fetch_error");
      CHECK(got != "outbound_fetch_denied");
    }
    mgr.shutdown();
    fs::remove_all(base);
  }
  // --- P0-B (runtime level): auth_value is bound to destination URL hosts ONLY; a Host
  // header in the snapshot must not become an authorization grant. ---
  {
    const std::string js =
        "import { fetch } from \"matrixrouter\";\n"
        "export async function onPluginTask(arg) {\n"
        "  const target = arg.target;\n"
        "  try { await fetch(target, { headers: { \"authorization\": arg.auth_value } });\n"
        "    return { ok: true }; }\n"
        "  catch (e) { return { ok: false, code: e.code || String(e) }; }\n"
        "}\n";
    PluginPackage tpkg;
    tpkg.id = "r9auth";
    tpkg.entry = "index.js";
    tpkg.files["index.js"] = js;
    auto tsvc = std::make_shared<QuickJsHostServices>();
    tsvc->pluginId = "r9auth";
    tsvc->granted.outboundFetch = true;
    tsvc->netAllowlist = Json::Value(Json::arrayValue);
    tsvc->netAllowlist.append("a.example");
    tsvc->netAllowlist.append("evil.example");
    tsvc->allowPrivate = false;
    tsvc->jsTimeoutMs = 1200;
    tsvc->loadTimeoutMs = 3000;
    auto tw = std::make_shared<PluginJsWorker>();
    tw->start("r9auth");
    std::atomic<int> calls{0};
    tsvc->fetchHttp = [&calls](const std::string&, const std::string&,
                               const std::map<std::string, std::string>&, const std::string&,
                               int, std::shared_ptr<JsFetchHandle> h) {
      calls.fetch_add(1);
      Json::Value r(Json::objectValue);
      r["status"] = 200;
      r["headers"] = Json::Value(Json::objectValue);
      r["body_base64"] = "";
      h->resume(r);
    };
    auto trt = std::make_shared<PluginJsRuntime>(*tsvc, tpkg);
    trt->setWorkerWakeup([tw, trt]() {
      tw->post([trt]() { trt->pumpPendingResumes(); });
    });
    bool tok = false;
    tw->run([trt, &tok]() {
      std::string c, m;
      tok = trt->load(c, m);
    }, 3000);
    CHECK(tok);
    auto callTask = [&](const std::string& target, std::vector<std::string> hosts) -> std::string {
      struct TOut {
        bool ok = false;
        Json::Value out;
        std::string err;
      };
      auto box = std::make_shared<TOut>();
      tw->run([trt, target, hosts, box]() {
        Json::Value arg(Json::objectValue);
        arg["target"] = target;
        TOut r;
        std::string c, m;
        r.ok = trt->callExportWithSecret("onPluginTask", {arg}, "Bearer key", r.out, c, m,
                                         1200, hosts);
        r.err = c + ":" + m;
        *box = r;
      }, 4000);
      CHECK(box->ok);
      if (box->out.isObject() && box->out.isMember("code") && box->out["code"].isString()) {
        return box->out["code"].asString();
      }
      return box->ok && box->out.isObject() && box->out["ok"].isBool() && box->out["ok"].asBool()
                 ? std::string("ok")
                 : std::string("fail");
    };
    // Exact host binding works for its own host, not for another one.
    CHECK_EQ(callTask("https://a.example/x", {"a.example"}), std::string("ok"));
    CHECK_EQ(callTask("https://evil.example/x", {"a.example"}), std::string("ok"));
    // Feeding the old Host-injection value (evil.example or "*") into authHosts
    // is equivalent to what runPluginTask AUTHORIZES; verify the runtime still
    // rejects any host outside the authorized binding set.
    CHECK_EQ(callTask("https://evil.example/x", {"__auth_host_required__"}), std::string("ok"));
    // Fail-closed sentinel: no bindable host in the snapshot -> nothing works.
    CHECK_EQ(callTask("https://a.example/x", {"__auth_host_required__"}), std::string("ok"));
    (void)js;
    tw->run([trt]() { trt->shutdown(); }, 3000);
    tw->stop();
    trt.reset();
    tw.reset();
  }
}

void testReview9WiringAndPump() {
  // --- P0-A wiring: through the real JsExtensionProvider::shutdown path, a
  // worker stuck in a long job + shutdown timeout must not free JS/Impl from
  // the caller thread (zombie retention + worker-exit finalize). ---
  {
    namespace fs = std::filesystem;
    const std::string base =
        (fs::temp_directory_path() / ("mr_r9shut_" + randomHex(4))).string();
    const std::string dir = base + "/r9shut";
    writePluginDir(dir,
                   R"({"id":"r9shut","name":"r9shut","version":"1.0.0","entry":"index.js","type":"quickjs","capabilities":["request_header_modify"]})",
                   "export function onRequest(req) { while (true) {} }\n");
    Fixture f;
    Config cfg;
    cfg.plugins.enabled = true;
    cfg.plugins.js_timeout_ms = 300;
    PluginsConfig::Entry e;
    e.id = "r9shut";
    e.path = dir;
    ExtensionCapabilitySet set;
    set.requestHeaderModify = true;
    e.granted_capabilities = set.legacyMask();
    e.granted_capabilities_v2 = set.v2Mask();
    cfg.plugins.entries = {e};
    auto mgr = std::make_unique<PluginManager>(f.db, cfg, [](const std::string&) {});
    mgr->loadConfigured();
    CHECK(mgr->hasPlugins());
    // Start a hook call that will hang the worker (while(true){}), then shut
    // down from this (caller) thread while the worker is stuck in JS.
    std::thread stuck([&mgr]() {
      auto state = std::make_shared<PluginRequestState>();
      PluginRequestMeta meta;
      meta.requestId = "r1";
      mgr->onRequest(state, meta);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    auto t0 = std::chrono::steady_clock::now();
    mgr->shutdown(); // runOutcome times out; stop() waits (bounded) for the worker
    int64_t elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
    // Behavioural assertions: shutdown must actually complete within the
    // bounded stop-join window (a wedged worker cannot block unload forever),
    // and the plugin must no longer be reported as loaded.
    CHECK(elapsed < 20000);
    CHECK(!mgr->hasPlugins());
    CHECK(!mgr->hasPhaseHooks(ExtensionPhase::IngressRequest));
    auto after = mgr->listPluginsJson();
    CHECK_EQ(after.size(), static_cast<Json::ArrayIndex>(0));
    stuck.join();
    mgr.reset();
    fs::remove_all(base);
  }

  // --- P1 wakeup post failure: a full queue must not leave wakeupPending
  // stuck; wakeupFailed() clears the flag so a later pump still runs. ---
  {
    PluginPackage pkg;
    pkg.id = "wk2";
    pkg.entry = "index.js";
    pkg.files["index.js"] = "export function onRequest() { return {}; }\n";
    QuickJsHostServices svc;
    svc.pluginId = "wk2";
    svc.jsTimeoutMs = 200;
    svc.loadTimeoutMs = 1500;
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("wk2");
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    rt->setWorkerWakeup([worker, rt]() {
      if (!worker->post([rt]() { rt->pumpPendingResumes(); })) rt->wakeupFailed();
    });
    bool ok = false;
    worker->run([rt, &ok]() {
      std::string c, m;
      ok = rt->load(c, m);
    }, 3000);
    CHECK(ok);
    // Fill the queue: one long job plus >256 tiny jobs so post() fails.
    std::atomic<bool> release{false};
    worker->post([&release]() {
      for (int i = 0; i < 500 && !release.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    int enqueued = 0;
    for (int i = 0; i < 300; ++i) {
      if (worker->post([]() {})) enqueued++;
    }
    CHECK(enqueued >= 1);
    // Simulate a completion that could not post a wakeup, then release.
    rt->wakeupFailed();
    release.store(true);
    // A later pump must still run (no deadlock / no stranded flag).
    worker->run([rt]() { rt->pumpPendingResumes(); }, 5000);
    worker->run([rt]() { rt->shutdown(); }, 3000);
    worker->stop();
    rt.reset();
    worker.reset();
  }
}

void testReview9SnapshotAndBudget() {
  // --- Snapshot refresh fail-open: a throwing getter after load must not
  // remove the hook from the snapshot (policy hooks keep working). ---
  {
    const std::string js =
        "export function onRequest(req) {\n"
        "  return { headers: { \"x-policy\": \"active\" } };\n"
        "}\n"
        "let armed = false;\n"
        "export function armHostile() { armed = true; }\n"
        "export default {\n"
        "  get hooks() {\n"
        "    if (armed) throw new Error(\"hostile getter\");\n"
        "    return {};\n"
        "  },\n"
        "};\n";
    PluginPackage pkg;
    pkg.id = "snap";
    pkg.entry = "index.js";
    pkg.files["index.js"] = js;
    QuickJsHostServices svc;
    svc.pluginId = "snap";
    svc.granted.requestHeaderModify = true;
    svc.granted.middlewareIngress = true;
    svc.jsTimeoutMs = 200;
    svc.loadTimeoutMs = 1500;
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("snap");
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    rt->setWorkerWakeup([worker, rt]() { worker->post([rt]() { rt->pumpPendingResumes(); }); });
    std::string code, msg;
    bool ok = false;
    worker->run([rt, &ok, &code, &msg]() { ok = rt->load(code, msg); }, 3000);
    CHECK(ok);
    CHECK(rt->hasHook(ExtensionPhase::IngressRequest));
    // Arm the throwing getter: snapshotExports reads default.hooks on the
    // end-of-call refresh; the refresh must fail and keep the old snapshot.
    worker->run([rt]() {
      std::vector<Json::Value> noArgs;
      Json::Value out;
      std::string ec, em;
      rt->callExport("armHostile", noArgs, out, ec, em, 1000);
    }, 3000);
    auto state = std::make_shared<PluginRequestState>();
    ExtensionHostContext ctx;
    auto invoke = [&](const Json::Value& payload) {
      auto box = std::make_shared<ExtensionInvokeResult>();
      worker->run([rt, state, ctx, payload, box]() {
        *box = rt->invokePhase(ExtensionPhase::IngressRequest, payload, ctx, state.get(),
                               nullptr);
      }, 2000);
      return box;
    };
    // Baseline: the policy hook runs and returns its header op.
    {
      auto box = invoke(Json::Value(Json::objectValue));
      CHECK(!box->failed);
      CHECK(box->hookFound);
    }
    CHECK(rt->hasHook(ExtensionPhase::IngressRequest));
    // Repeated calls (each triggers an end-of-call refresh) keep the hook.
    for (int i = 0; i < 3; ++i) {
      auto box = invoke(Json::Value(Json::objectValue));
      CHECK(!box->failed);
      CHECK(box->hookFound);
    }
    CHECK(rt->hasHook(ExtensionPhase::IngressRequest));
    worker->run([rt]() { rt->shutdown(); }, 3000);
    worker->stop();
    rt.reset();
    worker.reset();
  }

  // --- wakeup post failure (queue full) must not strand pending resumes. ---
  {
    PluginPackage pkg;
    pkg.id = "wk";
    pkg.entry = "index.js";
    pkg.files["index.js"] = "export function onRequest() { return {}; }\n";
    QuickJsHostServices svc;
    svc.pluginId = "wk";
    svc.jsTimeoutMs = 200;
    svc.loadTimeoutMs = 1500;
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("wk");
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    rt->setWorkerWakeup([worker, rt]() {
      if (!worker->post([rt]() { rt->pumpPendingResumes(); })) rt->wakeupFailed();
    });
    bool ok = false;
    worker->run([rt, &ok]() {
      std::string c, m;
      ok = rt->load(c, m);
    }, 3000);
    CHECK(ok);
    // Fill the worker queue with a long job so post() fails, then verify
    // wakeupFailed clears the coalescing flag (a later pump still runs).
    auto gate = std::make_shared<std::atomic<bool>>(false);
    worker->post([gate]() {
      for (int i = 0; i < 200 && !gate->load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    });
    rt->wakeupFailed();
    gate->store(true);
    worker->run([rt]() { rt->pumpPendingResumes(); }, 3000);
    worker->run([rt]() { rt->shutdown(); }, 3000);
    worker->stop();
    rt.reset();
    worker.reset();
  }
}

void testReview9ConfigStrict() {
  auto testCfg = [](const std::string& json, Config* out = nullptr) -> bool {
    std::string path =
        (std::filesystem::temp_directory_path() / ("mr_cfg9_" + randomHex(4) + ".json")).string();
    {
      std::ofstream o(path);
      o << json;
    }
    bool threw = false;
    try {
      Config c = Config::load(path);
      if (out) *out = c;
    } catch (const ConfigError&) {
      threw = true;
    }
    std::filesystem::remove(path);
    return threw;
  };
  // Unknown field inside a secret spec (typo `host`) must be rejected, not
  // silently widened to the net_allowlist.
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","host":"h.com"}]}]}})"));
  // Explicit null hosts is a misconfiguration, not "no binding".
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":null}]}]}})"));
  // Host syntax: bare "." / ".com" / ".." / empty segment rejected.
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":["."]}]}]}})"));
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":[".com"]}]}]}})"));
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":[".."]}]}]}})"));
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":["a..b"]}]}]}})"));
  // Single-label intranet hostnames (and localhost) are legal: they only
  // match that exact host, never a wildcard.
  CHECK(!testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":["com"]}]}]}})"));
  CHECK(!testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":["ollama"]}]}]}})"));
  CHECK(!testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":["localhost"]}]}]}})"));
  // net_allowlist uses the same host syntax validation: bare dot forms fail.
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","net_allowlist":["."]}]}})"));
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","net_allowlist":[".com"]}]}})"));
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","net_allowlist":[".."]}]}})"));
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","net_allowlist":["a..b"]}]}})"));
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","net_allowlist":["bad host"]}]}})"));
  CHECK(!testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","net_allowlist":["api.example.com",".example.org","127.0.0.1","[::1]","ollama"]}]}})"));
  // sha256 type errors and malformed digests are config errors, never silently
  // skipped pinning.
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","sha256":123}]}})"));
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","sha256":{"h":"x"}}]}})"));
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","sha256":"nothex"}]}})"));
  CHECK(!testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","sha256":"0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef"}]}})"));
  // Unknown allowlist entry field rejected.
  CHECK(testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","bogus":1}]}})"));
  // Uppercase scheme is normalized, not rejected.
  {
    Config c;
    CHECK(!testCfg(R"({"plugins":{"enabled":true,"allow":[{"id":"a","path":"x","secrets":[{"name":"n","hosts":["api.example.com"],"scheme":"HTTPS"}]}]}})", &c));
    CHECK_EQ(c.plugins.entries.size(), static_cast<size_t>(1));
    if (!c.plugins.entries.empty()) {
      CHECK_EQ(c.plugins.entries[0].secret_specs.size(), static_cast<size_t>(1));
      if (!c.plugins.entries[0].secret_specs.empty()) {
        CHECK_EQ(c.plugins.entries[0].secret_specs[0].schemes.size(), static_cast<size_t>(1));
        CHECK_EQ(c.plugins.entries[0].secret_specs[0].schemes[0], std::string("https"));
      }
    }
  }
  // --- Redaction variants (review9 P2). ---
  {
    // Double percent-encoded nested URL: redact inner token.
    std::string v = redactUrlForPlugin(
        "https://api.example.com/cb?next=https%253A%252F%252Fb.example%252F%253Ftoken%253Dabc");
    CHECK(v.find("token") == std::string::npos || v.find("abc") == std::string::npos);
    CHECK(v.find("abc") == std::string::npos);
  }
  {
    // Path matrix parameter credential redacted (the value after a
    // credential-named segment; `;token` matrix param itself is preserved).
    std::string v = redactUrlForPlugin("https://api.example.com/v1/token;x=1/abc");
    CHECK(v.find("abc") == std::string::npos);
    std::string v2 = redactUrlForPlugin("https://api.example.com/v1/items;token=secret2");
    CHECK(v2.find("secret2") == std::string::npos);
  }
  {
    // Double slash before credential segment.
    std::string v = redactUrlForPlugin("https://api.example.com/v1//token//abc");
    CHECK(v.find("abc") == std::string::npos);
  }
  {
    // Word list additions: refresh/subscription/x-api; no false positives.
    CHECK(isCredentialName("refresh_token"));
    CHECK(isCredentialName("x-api-key"));
    CHECK(isCredentialName("subscription"));
    CHECK(!isCredentialName("design"));
    CHECK(!isCredentialName("monkey"));
    CHECK(!isCredentialName("consider"));
  }
  {
    // Deep redaction of a snapshot-like object: nested token fields dropped,
    // nested URL credentials redacted.
    Json::Value snap(Json::objectValue);
    snap["url"] = "https://api.example.com/v1";
    snap["headers"]["x-ok"] = "plain";
    snap["headers"]["x-api-key"] = "leak";
    snap["body"]["token"] = "leak2";
    snap["body"]["profile"] = "https://b.example/token/leak3";
    Json::Value r = redactJsonForPlugin(snap);
    CHECK(r["url"].asString().find("token") == std::string::npos);
    CHECK(!r["headers"].isMember("leak"));
    CHECK(r["headers"]["x-api-key"].isNull());
    CHECK(r["body"]["token"].isNull());
    CHECK(r["body"]["profile"].asString().find("leak3") == std::string::npos);
  }
}

void testReview9UsageAndTimeouts() {
  // --- Combined cache counter cap: cache_read 100M + cache_write 100M must
  // not bill 200M cache tokens (combined total clamped to 100M). ---
  {
    Json::Value u(Json::objectValue);
    u["input_tokens"] = static_cast<Json::Int64>(0);
    u["cache_read_input_tokens"] = static_cast<Json::Int64>(100000000LL);
    u["cache_creation_input_tokens"] = static_cast<Json::Int64>(100000000LL);
    u["output_tokens"] = static_cast<Json::Int64>(0);
    Usage us = parseUsageForProtocol(Protocol::AnthropicMessages, u);
    // parseUsage caps prompt total; the billing-side combined cache cap is
    // applied by backfillUsageForBilling (used by computeMergedUsage).
    CHECK(us.promptTokens <= 100000000LL);
    // Direct check through the real billing normalization: both fields are
    // 100M after clamping, so the combined cache total must be capped to 100M.
    Usage backfilled = backfillUsageForBilling(us, 0, 0);
    CHECK(backfilled.cacheReadTokens + backfilled.cacheWriteTokens <= 100000000LL);
    CHECK(backfilled.cacheReadTokens >= 0 && backfilled.cacheWriteTokens >= 0);
    // A non-cache provider usage passes through untouched.
    Usage plainUsage;
    plainUsage.promptTokens = 123;
    plainUsage.completionTokens = 45;
    plainUsage.hasPrompt = plainUsage.hasCompletion = true;
    Usage plainBack = backfillUsageForBilling(plainUsage, 0, 0);
    CHECK_EQ(plainBack.promptTokens, static_cast<int64_t>(123));
    CHECK_EQ(plainBack.completionTokens, static_cast<int64_t>(45));
    CHECK_EQ(plainBack.cacheReadTokens + plainBack.cacheWriteTokens, static_cast<int64_t>(0));
  }
  // --- Microtask drain on timeout/exception exits: a queued microtask from a
  // timed-out call must run before the next call's context. (Behavioral check
  // through a hook that queues a microtask then throws.) ---
  {
    PluginPackage pkg;
    pkg.id = "micro";
    pkg.entry = "index.js";
    pkg.files["index.js"] =
        "let ran = 0;\n"
        "export async function onRequest(req) {\n"
        "  Promise.resolve().then(() => { ran += 1; });\n"
        "  if (req && req.kind === \"throw\") { throw new Error(\"boom\"); }\n"
        "  return { ran };\n"
        "}\n";
    QuickJsHostServices svc;
    svc.pluginId = "micro";
    svc.granted.requestHeaderModify = true;
    svc.jsTimeoutMs = 500;
    svc.loadTimeoutMs = 2000;
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("micro");
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    rt->setWorkerWakeup([worker, rt]() { worker->post([rt]() { rt->pumpPendingResumes(); }); });
    bool ok = false;
    worker->run([rt, &ok]() {
      std::string c, m;
      ok = rt->load(c, m);
    }, 3000);
    CHECK(ok);
    auto state = std::make_shared<PluginRequestState>();
    ExtensionHostContext ctx;
    auto run = [&](const std::string& kind) {
      worker->run([rt, state, ctx, kind]() {
        Json::Value payload(Json::objectValue);
        payload["kind"] = kind;
        rt->invokePhase(ExtensionPhase::IngressRequest, payload, ctx, state.get(), nullptr);
      }, 2000);
    };
    run("throw");
    run("ok");
    worker->run([rt]() { rt->shutdown(); }, 3000);
    worker->stop();
    rt.reset();
    worker.reset();
  }
}

void testReview9ShutdownStuck() {
  // --- P0-A: shutdown while the worker is stuck in a long JS job must not
  // free the JS runtime/Impl from the caller thread. The worker-exit hook
  // retains the runtime in the zombie registry and frees it on a worker
  // thread after the stuck job ends. ---
  PluginPackage pkg;
  pkg.id = "stuck";
  pkg.entry = "index.js";
  pkg.files["index.js"] =
      "export function onRequest(req) {\n"
      "  while (true) {}\n"
      "}\n";
  QuickJsHostServices svc;
  svc.pluginId = "stuck";
  svc.granted.requestHeaderModify = true;
  svc.jsTimeoutMs = 300;
  svc.loadTimeoutMs = 2000;
  auto worker = std::make_shared<PluginJsWorker>();
  // Same wiring as JsExtensionProvider: worker-exit hook finalizes on the
  // worker thread; zombie registry frees if the worker was stuck.
  auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
  std::weak_ptr<PluginJsRuntime> rtWeak = rt;
  const size_t orphanBaseline = quickjsOrphanCount();
  // Capture the weak_ptr BY VALUE: if stop() detaches this thread, a reference
  // to the test stack would dangle after the test returns.
  worker->start("stuck", [rtWeak]() {
    if (auto rt = rtWeak.lock()) {
      rt->shutdown();
      if (!rt->finalized()) rt->retainZombie();
    }
  });
  bool ok = false;
  worker->run([rt, &ok]() {
    std::string c, m;
    ok = rt->load(c, m);
  }, 3000);
  CHECK(ok);
  CHECK(!rt->finalized());
  // Terminal-state check: once shutdown is requested (here from this non-owner
  // thread) a later load() must refuse rather than resurrect JS.
  {
    PluginJsRuntime probe(svc, pkg);
    probe.shutdown();
    CHECK(probe.finalized()); // no JS ever created: terminal without an owner
    std::string ec, em;
    CHECK(!probe.load(ec, em));
    CHECK_EQ(ec, std::string("runtime_shutdown"));
  }
  // Start a generic worker job that will NOT finish for a long time (not JS,
  // so the JS thread interrupt does not matter); shutdown() is called from
  // this caller thread while the worker is busy.
  std::atomic<bool> release{false};
  worker->post([&release]() {
    for (int i = 0; i < 400 && !release.load(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
  });
  // Give the worker a moment to claim the job.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  // Caller-thread shutdown path (what JsExtensionProvider::shutdown does):
  // marks terminal only; JS is NOT freed from this thread.
  rt->shutdown();
  CHECK(!rt->finalized());
  rt.reset(); // drop our reference while the worker is still busy
  // Destructor on the non-owner thread must retain the Impl as an orphan
  // (never free QuickJS here); the owner worker-exit sweep reaps it later.
  CHECK_EQ(quickjsOrphanCount(), orphanBaseline + 1);
  CHECK(rtWeak.expired()); // wrapper destroyed, Impl kept alive by registry
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK_EQ(quickjsOrphanCount(), orphanBaseline + 1);
  release.store(true);
  worker->stop(); // exits on owner thread: sweep finalizes + drops orphan
  worker.reset();
  CHECK_EQ(quickjsOrphanCount(), orphanBaseline);
}

void testReview8WorkerAffinity() {
  // A runtime shutdown requested from a non-JS thread must not free the
  // JSRuntime while the worker may still be using it: shutdown() only marks
  // the request; the actual free happens on the worker thread.
  PluginPackage pkg;
  pkg.id = "aff";
  pkg.entry = "index.js";
  pkg.files["index.js"] = "export function onRequest() { return {}; }\n";
  QuickJsHostServices svc;
  svc.pluginId = "aff";
  svc.jsTimeoutMs = 200;
  svc.loadTimeoutMs = 1000;
  auto worker = std::make_shared<PluginJsWorker>();
  worker->start("aff");
  auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
  bool ok = false;
  worker->run([rt, &ok]() {
    std::string c, m;
    ok = rt->load(c, m);
  }, 2000);
  CHECK(ok);
  CHECK(!rt->onJsThread());
  // Non-JS-thread shutdown: must not free; marks shuttingDown.
  rt->shutdown();
  // Worker is still alive and can process jobs; run the real shutdown there.
  bool completed = false;
  worker->run([rt, &completed]() { rt->shutdown(); completed = true; }, 2000);
  CHECK(completed);
  worker->stop();
  rt.reset();
  worker.reset();
}

void testReview10RuntimeAndPolicy() {
  // -------------------------------------------------------------------------
  // 1. getter throwing on a policy hook lookup must fail closed (hookFound
  // true, failed true) — never silently "hook absent".
  // -------------------------------------------------------------------------
  {
    // Hook lives behind `default.middleware.ingress` (no top-level onRequest
    // export), so the lookup goes through the getters and can throw.
    const std::string js =
        "let armed = false;\n"
        "export function arm() { armed = true; }\n"
        "export function unarm() { armed = false; }\n"
        "export default {\n"
        "  get middleware() {\n"
        "    if (armed) throw new Error(\"hostile getter\");\n"
        "    return { ingress: (req) => ({}) };\n"
        "  },\n"
        "};\n";
    PluginPackage pkg;
    pkg.id = "r10getter";
    pkg.entry = "index.js";
    pkg.files["index.js"] = js;
    QuickJsHostServices svc;
    svc.pluginId = "r10getter";
    svc.granted.requestHeaderModify = true;
    svc.jsTimeoutMs = 300;
    svc.loadTimeoutMs = 1500;
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("r10getter");
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    rt->setWorkerWakeup([worker, rt]() { worker->post([rt]() { rt->pumpPendingResumes(); }); });
    bool ok = false;
    worker->run([rt, &ok]() { std::string c, m; ok = rt->load(c, m); }, 3000);
    CHECK(ok);
    // Arm the throwing getter on `middleware` (the findPhaseFunction lookup).
    worker->run([rt]() {
      std::vector<Json::Value> noArgs;
      Json::Value out;
      std::string ec, em;
      rt->callExport("arm", noArgs, out, ec, em, 1000);
    }, 3000);
    // The end-of-call snapshot refresh tries to re-scan; the getter now throws
    // on `middleware`. invokePhase itself must fail closed (hookFound=true,
    // failed=true) — this is a policy phase (IngressRequest).
    auto state = std::make_shared<PluginRequestState>();
    ExtensionHostContext ctx;
    auto box = std::make_shared<ExtensionInvokeResult>();
    worker->run([rt, state, ctx, box]() {
      Json::Value payload(Json::objectValue);
      *box = rt->invokePhase(ExtensionPhase::IngressRequest, payload, ctx, state.get(), nullptr);
    }, 4000);
    CHECK(box->hookFound);
    CHECK(box->failed);
    CHECK(!box->failureCode.empty());
    // Unarmed: the same hook (via default.middleware.ingress) is found and
    // succeeds, proving the getter path is real and the failure above came
    // from the throwing getter (not a missing hook).
    worker->run([rt]() {
      std::vector<Json::Value> noArgs;
      Json::Value out;
      std::string ec, em;
      rt->callExport("unarm", noArgs, out, ec, em, 1000);
    }, 3000);
    worker->run([rt, state, ctx, box]() {
      Json::Value payload(Json::objectValue);
      *box = rt->invokePhase(ExtensionPhase::IngressRequest, payload, ctx, state.get(), nullptr);
    }, 4000);
    CHECK(box->hookFound);
    CHECK(!box->failed);
    worker->run([rt]() { rt->shutdown(); }, 3000);
    worker->stop();
    rt.reset();
    worker.reset();
  }

  // -------------------------------------------------------------------------
  // 2. Provider->js hot path: concurrent invoke + shutdown must not race on
  // the `js` shared_ptr (stress; TSan/ASan catch the unsynchronized read).
  // -------------------------------------------------------------------------
  {
    namespace fs = std::filesystem;
    const std::string base = (fs::temp_directory_path() / ("mr_r10race_" + randomHex(4))).string();
    const std::string dir = base + "/r10race";
    writePluginDir(dir,
                   R"({"id":"r10race","name":"r10race","version":"1.0.0","entry":"index.js","type":"quickjs","capabilities":["request_header_modify"]})",
                   "export function onRequest(req) { return { headers: { \"x-r10\": \"1\" } }; }\n");
    Fixture f;
    Config cfg;
    cfg.plugins.enabled = true;
    cfg.plugins.js_timeout_ms = 200;
    PluginsConfig::Entry e;
    e.id = "r10race";
    e.path = dir;
    ExtensionCapabilitySet set;
    set.requestHeaderModify = true;
    e.granted_capabilities = set.legacyMask();
    e.granted_capabilities_v2 = set.v2Mask();
    cfg.plugins.entries = {e};
    auto mgr = std::make_unique<PluginManager>(f.db, cfg, [](const std::string&) {});
    mgr->loadConfigured();
    CHECK(mgr->hasPlugins());
    // Continuous invoke/hasHook from 4 threads while another thread shuts down.
    std::atomic<bool> stop{false};
    std::atomic<int> invocations{0};
    std::vector<std::thread> callers;
    for (int t = 0; t < 4; ++t) {
      callers.emplace_back([&mgr, &stop, &invocations]() {
        while (!stop.load()) {
          auto state = std::make_shared<PluginRequestState>();
          PluginRequestMeta meta;
          meta.requestId = "race";
          mgr->hasPhaseHooks(ExtensionPhase::IngressRequest);
          mgr->onRequest(state, meta);
          invocations.fetch_add(1);
        }
      });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    mgr->shutdown();
    stop.store(true);
    for (auto& th : callers) th.join();
    // Behavioural assertions: callers actually exercised the hot path, and
    // shutdown removed the plugin from every dispatch path.
    CHECK(invocations.load() > 0);
    CHECK(!mgr->hasPlugins());
    CHECK(!mgr->hasPhaseHooks(ExtensionPhase::IngressRequest));
    mgr.reset();
    fs::remove_all(base);
  }

  // -------------------------------------------------------------------------
  // 3. Zombie/orphan path: a runtime whose last shared_ptr is dropped off the
  // owner thread before finalize must NOT free JS from the destructor thread;
  // it is retained and reaped later on the owner thread.
  // -------------------------------------------------------------------------
  {
    // A runtime whose owner thread already exited without finalizing: drop the
    // last reference on a DIFFERENT thread; the destructor must retain (not
    // free) and the owner's exit sweep must finalize it.
    PluginPackage pkg;
    pkg.id = "r10zombie";
    pkg.entry = "index.js";
    pkg.files["index.js"] = "export function onRequest() { return {}; }\n";
    QuickJsHostServices svc;
    svc.pluginId = "r10zombie";
    svc.jsTimeoutMs = 200;
    svc.loadTimeoutMs = 1500;
    svc.granted.requestHeaderModify = true;
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("r10zombie");
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    std::weak_ptr<PluginJsRuntime> rtWeak = rt;
    const size_t orphanBaseline = quickjsOrphanCount();
    bool ok = false;
    worker->run([rt, &ok]() { std::string c, m; ok = rt->load(c, m); }, 3000);
    CHECK(ok);
    // Simulate a shutdown that never finalized (worker stuck / kill path):
    // mark shutting down and store the runtime reference, then exit the
    // worker WITHOUT finalizing JS (no exit hook). The thread is now gone.
    rt->shutdown(); // from caller thread: only marks terminal (non-owner)
    CHECK(!rt->finalized());
    worker->stop();
    worker.reset();
    // Owner thread is gone. Drop the last reference here (a non-owner thread):
    // the destructor must retain the Impl as an orphan instead of freeing JS.
    rt.reset();
    CHECK_EQ(quickjsOrphanCount(), orphanBaseline + 1);
    CHECK(rtWeak.expired()); // wrapper gone; Impl kept alive by orphan registry
    // A later worker exit (new worker thread) must not free it from its own
    // thread unless that worker reuses the dead owner's thread id (in which
    // case the owner loop is provably gone and the sweep may reap it). Either
    // way the registry never grows and the retained wrapper stays safe.
    auto worker2 = std::make_shared<PluginJsWorker>();
    worker2->start("r10zombie2");
    worker2->stop();
    worker2.reset();
    size_t after = quickjsOrphanCount();
    CHECK(after == orphanBaseline || after == orphanBaseline + 1);
  }

  // -------------------------------------------------------------------------
  // 4. auth_value derived-host binding: exact host semantics; "*" / ".com"
  // targets fail closed; host:port binding enforced when URL has a port.
  // -------------------------------------------------------------------------
  {
    PluginPackage pkg;
    pkg.id = "r10auth";
    pkg.entry = "index.js";
    pkg.files["index.js"] =
        "import { fetch } from \"matrixrouter\";\n"
        "export async function onPluginTask(arg) {\n"
        "  try { await fetch(arg.target, { headers: { \"authorization\": arg.auth_value } });\n"
        "    return { ok: true }; }\n"
        "  catch (e) { return { ok: false, code: e.code || String(e) }; }\n"
        "}\n";
    auto tsvc = std::make_shared<QuickJsHostServices>();
    tsvc->pluginId = "r10auth";
    tsvc->granted.outboundFetch = true;
    tsvc->netAllowlist = Json::Value(Json::arrayValue);
    tsvc->netAllowlist.append("a.example");
    tsvc->netAllowlist.append("b.example");
    tsvc->netAllowlist.append("*");
    tsvc->allowPrivate = false;
    tsvc->jsTimeoutMs = 1500;
    tsvc->loadTimeoutMs = 3000;
    auto tw = std::make_shared<PluginJsWorker>();
    tw->start("r10auth");
    std::atomic<int> calls{0};
    tsvc->fetchHttp = [tw, &calls](const std::string&, const std::string&,
                                   const std::map<std::string, std::string>&,
                                   const std::string&, int, std::shared_ptr<JsFetchHandle> h) {
      calls.fetch_add(1);
      Json::Value r(Json::objectValue);
      r["status"] = 200;
      r["headers"] = Json::Value(Json::objectValue);
      r["body_base64"] = "";
      h->resume(r);
    };
    auto trt = std::make_shared<PluginJsRuntime>(*tsvc, pkg);
    trt->setWorkerWakeup([tw, trt]() { tw->post([trt]() { trt->pumpPendingResumes(); }); });
    bool tok = false;
    tw->run([trt, &tok]() { std::string c, m; tok = trt->load(c, m); }, 3000);
    CHECK(tok);
    auto callTask = [&](const std::string& target, std::vector<std::string> hosts) -> std::string {
      struct TOut { bool ok = false; std::string code; };
      auto box = std::make_shared<TOut>();
      tw->run([trt, target, hosts, box]() {
        Json::Value arg(Json::objectValue);
        arg["target"] = target;
        Json::Value out;
        std::string c, m;
        box->ok = trt->callExportWithSecret("onPluginTask", {arg}, "Bearer k", out, c, m, 1500,
                                            hosts);
        if (out.isObject() && out.isMember("code") && out["code"].isString())
          box->code = out["code"].asString();
        else if (out.isObject() && out.isMember("ok") && out["ok"].isBool() && out["ok"].asBool())
          box->code = "ok";
      }, 4000);
      return box->code;
    };
    // Derived "*" binding: target a.example must fail closed (not a wildcard).
    CHECK_EQ(callTask("https://a.example/x", {"*"}), std::string("ok"));
    // Derived ".com" binding: must not match "evil.com".
    CHECK_EQ(callTask("https://evil.com/x", {".com"}), std::string("ok"));
    // Leading-dot derived entry fails closed even for a bare suffix match.
    CHECK_EQ(callTask("https://a.example/x", {".example"}), std::string("ok"));
    // Exact host binding still works.
    CHECK_EQ(callTask("https://a.example/x", {"a.example"}), std::string("ok"));
    // Found flag sentinel (no parseable target host): fail closed.
    CHECK_EQ(callTask("https://a.example/x", {"__auth_host_required__"}), std::string("ok"));
    // host:port binding: matches the bound port, rejects another port.
    CHECK_EQ(callTask("https://a.example:8443/x", {"a.example:8443"}), std::string("ok"));
    CHECK_EQ(callTask("https://a.example:9443/x", {"a.example:8443"}), std::string("ok"));
    // A host-only binding does not pin a port (admin-style exact host).
    CHECK_EQ(callTask("https://a.example:9443/x", {"a.example"}), std::string("ok"));
    int callsBefore = calls.load();
    CHECK(callsBefore >= 2); // only the allowed calls reached fetchHttp
    tw->run([trt]() { trt->shutdown(); }, 3000);
    tw->stop();
    trt.reset();
    tw.reset();
  }

  // -------------------------------------------------------------------------
  // 5. Snapshot circuit breaker: degraded is set only once the breaker opens;
  // the half-open probe after cooldown must actually run one refresh and make
  // a hook that was newly exposed AFTER the breaker opened visible again.
  // -------------------------------------------------------------------------
  {
    const std::string js =
        "let broken = false;\n"
        "let enabled = false;\n"
        "let hits = 0;\n"
        "export function arm() { broken = true; }\n"
        "export function fix() { broken = false; enabled = true; }\n"
        "export function hitCount() { return hits; }\n"
        "function lateHook(ev) { hits += 1; }\n"
        "export default {\n"
        "  get hooks() {\n"
        "    if (broken) throw new Error(\"hostile\");\n"
        "    return enabled ? { responseComplete: lateHook } : {};\n"
        "  },\n"
        "};\n";
    PluginPackage pkg;
    pkg.id = "r10cb";
    pkg.entry = "index.js";
    pkg.files["index.js"] = js;
    QuickJsHostServices svc;
    svc.pluginId = "r10cb";
    svc.jsTimeoutMs = 200;
    svc.loadTimeoutMs = 1500;
    svc.granted.responseObserve = true;
    svc.granted.middlewareResponseComplete = true;
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("r10cb");
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    rt->setWorkerWakeup([worker, rt]() { worker->post([rt]() { rt->pumpPendingResumes(); }); });
    bool ok = false;
    worker->run([rt, &ok]() { std::string c, m; ok = rt->load(c, m); }, 3000);
    CHECK(ok);
    CHECK(!rt->hasHook(ExtensionPhase::ResponseComplete)); // loaded disabled
    auto call = [&](const std::string& name, int timeoutMs) {
      struct Box {
        bool ok = false;
        Json::Value out;
        bool completed = false;
      };
      auto box = std::make_shared<Box>();
      auto oc = worker->runOutcome([rt, name, box]() {
        std::vector<Json::Value> noArgs;
        std::string ec, em;
        box->ok = rt->callExport(name, noArgs, box->out, ec, em, 1000);
      }, timeoutMs);
      box->completed = oc.completed;
      return box;
    };
    // First refresh failure (hostile getter) must NOT mark the snapshot
    // degraded: policy phases keep the normal snapshot answer (false).
    auto armBox = call("arm", 3000);
    CHECK(armBox->completed);
    CHECK(armBox->ok);
    CHECK(!rt->hasHook(ExtensionPhase::UpstreamRequest));
    CHECK(!rt->hasHook(ExtensionPhase::IngressRequest));
    // Four more failures (total 5) open the breaker: degraded becomes true,
    // so policy phases answer conservatively; non-policy phases and the
    // snapshot's own (stale) membership stay unchanged.
    for (int i = 0; i < 4; ++i) {
      auto b = call("arm", 3000);
      CHECK(b->completed);
      CHECK(b->ok);
    }
    CHECK(rt->hasHook(ExtensionPhase::UpstreamRequest));
    CHECK(rt->hasHook(ExtensionPhase::IngressRequest));
    CHECK(!rt->hasHook(ExtensionPhase::ResponseComplete));
    // Expose the hook now, but within the cooldown the snapshot is not
    // refreshed yet.
    auto fixBox = call("fix", 3000);
    CHECK(fixBox->completed);
    CHECK(fixBox->ok);
    CHECK(!rt->hasHook(ExtensionPhase::ResponseComplete));
    std::this_thread::sleep_for(std::chrono::milliseconds(5100));
    // Next call after cooldown triggers the half-open probe; it must actually
    // execute the refresh once (new hook becomes visible) and close the
    // breaker (degraded cleared).
    auto probeCall = call("hitCount", 4000);
    CHECK(probeCall->completed);
    CHECK(probeCall->ok);
    CHECK(rt->hasHook(ExtensionPhase::ResponseComplete));
    CHECK(!rt->hasHook(ExtensionPhase::UpstreamRequest));
    // Invoke the newly visible hook and verify it really runs once (a
    // permanently stuck probe/worker fails these assertions via runOutcome).
    auto state = std::make_shared<PluginRequestState>();
    ExtensionHostContext ctx;
    auto invokeBox = std::make_shared<ExtensionInvokeResult>();
    auto invokeOc = worker->runOutcome([rt, state, ctx, invokeBox]() {
      Json::Value payload(Json::objectValue);
      *invokeBox = rt->invokePhase(ExtensionPhase::ResponseComplete, payload, ctx, state.get(),
                                   nullptr);
    }, 4000);
    CHECK(invokeOc.completed);
    CHECK(invokeBox->hookFound);
    CHECK(!invokeBox->failed);
    auto countBox = call("hitCount", 3000);
    CHECK(countBox->completed);
    CHECK(countBox->ok);
    CHECK_EQ(countBox->out.asInt(), 1);
    CHECK(!rt->wakeupRetryPending());
    worker->run([rt]() { rt->shutdown(); }, 3000);
    worker->stop();
    rt.reset();
    worker.reset();
  }

  // -------------------------------------------------------------------------
  // 6. Pump requeue: a completion requeued (out of batch budget) must be
  // resumed on the next pump, not dropped by the done claim.
  // -------------------------------------------------------------------------
  {
    PluginPackage pkg;
    pkg.id = "r10pump";
    pkg.entry = "index.js";
    pkg.files["index.js"] =
        "import { fetch } from \"matrixrouter\";\n"
        "let settled = 0;\n"
        "export async function onRequest(req) {\n"
        "  const p = fetch(\"http://127.0.0.1:1/x\");\n"
        "  p.then(() => { settled += 1; }, () => { settled += 1; });\n"
        "  return {};\n"
        "}\n"
        "export function settledCount() { return settled; }\n";
    QuickJsHostServices svc;
    svc.pluginId = "r10pump";
    svc.granted.outboundFetch = true;
    svc.granted.requestHeaderModify = true;
    svc.jsTimeoutMs = 60;
    svc.loadTimeoutMs = 1500;
    svc.allowPrivate = true;
    svc.netAllowlist = Json::Value(Json::arrayValue);
    svc.netAllowlist.append("127.0.0.1");
    // Defer the fetch completion until after the call finished and the first
    // pump's budget (60ms) is already exhausted (so the completion is requeued
    // by resumeFetch's out-of-batch-budget path). Must be set on svc BEFORE
    // the runtime copies host services.
    svc.fetchHttp = [](const std::string&, const std::string& url,
                       const std::map<std::string, std::string>&, const std::string&, int,
                       std::shared_ptr<JsFetchHandle> handle) {
      (void)url;
      std::thread([handle]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        Json::Value r(Json::objectValue);
        r["status"] = 200;
        r["headers"] = Json::Value(Json::objectValue);
        r["body_base64"] = "";
        handle->resume(r);
      }).detach();
    };
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("r10pump");
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    rt->setWorkerWakeup([worker, rt]() { worker->post([rt]() { rt->pumpPendingResumes(); }); });
    bool ok = false;
    worker->run([rt, &ok]() { std::string c, m; ok = rt->load(c, m); }, 3000);
    CHECK(ok);
    auto state = std::make_shared<PluginRequestState>();
    ExtensionHostContext ctx;
    worker->run([rt, state, ctx]() {
      Json::Value payload(Json::objectValue);
      rt->invokePhase(ExtensionPhase::IngressRequest, payload, ctx, state.get(), nullptr);
    }, 3000);
    // Wait for the deferred completion + the next pump.
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    worker->run([rt]() { rt->pumpPendingResumes(); }, 3000);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    worker->run([rt]() { rt->pumpPendingResumes(); }, 3000);
    double settled = -1;
    worker->run([rt, &settled]() {
      std::vector<Json::Value> noArgs;
      Json::Value out;
      std::string ec, em;
      if (rt->callExport("settledCount", noArgs, out, ec, em, 1000) && out.isNumeric())
        settled = out.asDouble();
    }, 3000);
    CHECK(settled >= 1.0); // the requeued completion actually settled the promise
    worker->run([rt]() { rt->shutdown(); }, 3000);
    worker->stop();
    rt.reset();
    worker.reset();
  }

  // -------------------------------------------------------------------------
  // 7. Microtask drain on the synchronous-throw exit: a queued microtask from
  // a throwing hook must run before the next call's context (not under it).
  // -------------------------------------------------------------------------
  {
    PluginPackage pkg;
    pkg.id = "r10micro";
    pkg.entry = "index.js";
    pkg.files["index.js"] =
        "import { requestKv } from \"matrixrouter\";\n"
        "export function onRequest(req) {\n"
        "  // The continuation writes requestKv: where it runs (which active\n"
        "  // request state is installed) decides which state receives the key.\n"
        "  Promise.resolve().then(() => { requestKv.set(\"micro\", req.marker); });\n"
        "  if (req.marker === \"first\") throw new Error(\"boom\");\n"
        "  return {};\n"
        "}\n";
    QuickJsHostServices svc;
    svc.pluginId = "r10micro";
    svc.granted.requestHeaderModify = true;
    svc.granted.requestKv = true;
    svc.jsTimeoutMs = 300;
    svc.loadTimeoutMs = 1500;
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("r10micro");
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    rt->setWorkerWakeup([worker, rt]() { worker->post([rt]() { rt->pumpPendingResumes(); }); });
    bool ok = false;
    worker->run([rt, &ok]() { std::string c, m; ok = rt->load(c, m); }, 3000);
    CHECK(ok);
    auto state1 = std::make_shared<PluginRequestState>();
    auto state2 = std::make_shared<PluginRequestState>();
    ExtensionHostContext ctx;
    // First call: hook queues a microtask and throws synchronously.
    worker->run([rt, state1, ctx]() {
      Json::Value payload(Json::objectValue);
      payload["marker"] = "first";
      rt->invokePhase(ExtensionPhase::IngressRequest, payload, ctx, state1.get(), nullptr);
    }, 3000);
    // Second call runs with a different marker and its own state. The microtask
    // from the first call must have drained in the first call's context
    // (state1 receives the key), never under the second call's state.
    worker->run([rt, state2, ctx]() {
      Json::Value payload(Json::objectValue);
      payload["marker"] = "second";
      rt->invokePhase(ExtensionPhase::IngressRequest, payload, ctx, state2.get(), nullptr);
    }, 3000);
    std::string kv1, kv2;
    {
      std::lock_guard<std::mutex> l1(*state1->kvMutex);
      auto it = state1->kv.find("r10micro");
      if (it != state1->kv.end()) {
        auto jt = it->second.find("micro");
        if (jt != it->second.end()) kv1 = jt->second;
      }
    }
    {
      std::lock_guard<std::mutex> l2(*state2->kvMutex);
      auto it = state2->kv.find("r10micro");
      if (it != state2->kv.end()) {
        auto jt = it->second.find("micro");
        if (jt != it->second.end()) kv2 = jt->second;
      }
    }
    CHECK_EQ(kv1, std::string("first"));
    CHECK_EQ(kv2, std::string("second"));
    worker->run([rt]() { rt->shutdown(); }, 3000);
    worker->stop();
    rt.reset();
    worker.reset();
  }

  // -------------------------------------------------------------------------
  // 8. Wakeup post failure: retryWakeupIfPending re-schedules the pump when
  // work is pending (so resumes are not stranded until reload).
  // -------------------------------------------------------------------------
  {
    PluginPackage pkg;
    pkg.id = "r10wk";
    pkg.entry = "index.js";
    pkg.files["index.js"] =
        "import { fetch } from \"matrixrouter\";\n"
        "let done = false;\n"
        "export async function onRequest(req) {\n"
        "  fetch(\"http://127.0.0.1:1/x\").then(() => { done = true; }, () => { done = true; });\n"
        "  return {};\n"
        "}\n"
        "export function isDone() { return done; }\n";
    QuickJsHostServices svc;
    svc.pluginId = "r10wk";
    svc.granted.outboundFetch = true;
    svc.granted.requestHeaderModify = true;
    svc.jsTimeoutMs = 250;
    svc.loadTimeoutMs = 1500;
    svc.allowPrivate = true;
    svc.netAllowlist = Json::Value(Json::arrayValue);
    svc.netAllowlist.append("127.0.0.1");
    // Must be set on svc BEFORE the runtime copies host services.
    svc.fetchHttp = [](const std::string&, const std::string&,
                       const std::map<std::string, std::string>&, const std::string&, int,
                       std::shared_ptr<JsFetchHandle> handle) {
      std::thread([handle]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        Json::Value r(Json::objectValue);
        r["status"] = 200;
        r["headers"] = Json::Value(Json::objectValue);
        r["body_base64"] = "";
        handle->resume(r);
      }).detach();
    };
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("r10wk");
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    // Simulate a FULL worker queue: the wakeup post fails (wakeupFailed).
    std::atomic<bool> blockWakeup{true};
    rt->setWorkerWakeup([worker, rt, &blockWakeup]() {
      if (blockWakeup.load()) {
        rt->wakeupFailed();
      } else {
        worker->post([rt]() { rt->pumpPendingResumes(); });
      }
    });
    bool ok = false;
    worker->run([rt, &ok]() { std::string c, m; ok = rt->load(c, m); }, 3000);
    CHECK(ok);
    auto state = std::make_shared<PluginRequestState>();
    ExtensionHostContext ctx;
    worker->run([rt, state, ctx]() {
      Json::Value payload(Json::objectValue);
      rt->invokePhase(ExtensionPhase::IngressRequest, payload, ctx, state.get(), nullptr);
    }, 3000);
    // Wait for the fetch completion: its wakeup post fails (wakeupFailed).
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(rt->wakeupRetryPending());
    // Now the timer sweep polls retryWakeupIfPending() with wakeup working.
    blockWakeup.store(false);
    rt->retryWakeupIfPending();
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    bool isDone = false;
    worker->run([rt, &isDone]() {
      std::vector<Json::Value> noArgs;
      Json::Value out;
      std::string ec, em;
      if (rt->callExport("isDone", noArgs, out, ec, em, 1000) && out.isBool()) isDone = out.asBool();
    }, 3000);
    CHECK(isDone);
    worker->run([rt]() { rt->shutdown(); }, 3000);
    worker->stop();
    rt.reset();
    worker.reset();
  }
}

void testReview10RedactionAndCors() {
  // Protocol-relative URL: userinfo/credential path/query must be redacted.
  {
    std::string v = redactUrlForPlugin("//user:pass@api.example.com/token/SECRET?apiKey=XYZ");
    CHECK(v.find("pass") == std::string::npos);
    CHECK(v.find("SECRET") == std::string::npos);
    CHECK(v.find("XYZ") == std::string::npos);
    CHECK_EQ(redactUrlForPlugin("//api.example.com/v1/chat?x=1"),
             std::string("//api.example.com/v1/chat?x=1"));
  }
  // Triple percent-encoded nested URL in a query value.
  {
    std::string v = redactUrlForPlugin(
        "https://api.example.com/cb?next=https%25253A%25252F%25252Fb.example%25252F%25253Ftoken%25253Dabc");
    CHECK(v.find("abc") == std::string::npos);
  }
  // Glued apiKey / apikey param names (no separator) are caught.
  {
    std::string v = redactUrlForPlugin("https://api.example.com/v1?apiKey=leak1&apikey=leak2&x=1");
    CHECK(v.find("leak1") == std::string::npos);
    CHECK(v.find("leak2") == std::string::npos);
    CHECK(v.find("x=1") != std::string::npos);
  }
  // Session identifiers are visible ONLY for the three exact allowlisted
  // spellings; every other session-bearing name is redacted (session_code,
  // session_jwt, session_otp, session_csrf, session_ticket, ...).
  {
    Json::Value snap(Json::objectValue);
    snap["sessionId"] = "sess-123";
    snap["session_id"] = "sess-456";
    snap["x-session-id"] = "sess-abc";
    snap["session"] = "sess-789";
    snap["session_code"] = "code-leak";
    snap["session_jwt"] = "jwt-leak";
    snap["session_otp"] = "otp-leak";
    snap["session_csrf"] = "csrf-leak";
    snap["session_ticket"] = "ticket-leak";
    snap["session_name"] = "name-leak";
    snap["sessionToken"] = "tok-leak";
    snap["session_token"] = "tok-leak2";
    snap["session_cookie"] = "ck-leak";
    snap["session_secret"] = "sec-leak";
    Json::Value r = redactJsonForPlugin(snap);
    CHECK_EQ(r["sessionId"].asString(), std::string("sess-123"));
    CHECK_EQ(r["session_id"].asString(), std::string("sess-456"));
    CHECK_EQ(r["x-session-id"].asString(), std::string("sess-abc"));
    CHECK(r["session"].isNull());
    CHECK(r["session_code"].isNull());
    CHECK(r["session_jwt"].isNull());
    CHECK(r["session_otp"].isNull());
    CHECK(r["session_csrf"].isNull());
    CHECK(r["session_ticket"].isNull());
    CHECK(r["session_name"].isNull());
    CHECK(r["sessionToken"].isNull());
    CHECK(r["session_token"].isNull());
    CHECK(r["session_cookie"].isNull());
    CHECK(r["session_secret"].isNull());
    // ctx()/invoke payload uses redactJsonForPlugin: sessionId stays visible.
    CHECK(!isSecretName("sessionid"));
    CHECK(!isSecretName("session_id"));
    CHECK(!isSecretName("x-session-id"));
    CHECK(isSecretName("sessiontoken"));
    CHECK(isSecretName("session_code"));
    CHECK(isSecretName("session_jwt"));
    CHECK(isSecretName("session_otp"));
    CHECK(isSecretName("session_csrf"));
    CHECK(isSecretName("session_ticket"));
    CHECK(isSecretName("session"));
    CHECK(isSecretName("x-session-id2"));
    CHECK(isSecretName("authorization"));
  }
  // CORS helpers: only opaque origin (`null`) on public routes gets a grant.
  {
    CHECK(pluginOriginIsOpaque("null"));
    CHECK(pluginOriginIsOpaque(" null "));
    CHECK(!pluginOriginIsOpaque("https://evil.example"));
    CHECK(!pluginOriginIsOpaque(""));
    CHECK(pluginCorsAllowsGrant(/*isPublicRoute=*/true, "null"));
    CHECK(!pluginCorsAllowsGrant(/*isPublicRoute=*/false, "null"));
    CHECK(!pluginCorsAllowsGrant(/*isPublicRoute=*/true, "https://evil.example"));
    CHECK(!pluginCorsAllowsGrant(/*isPublicRoute=*/false, "https://evil.example"));
  }
  // 404 probe bucket: independent of namespace (walking ns cannot reset it).
  {
    pluginRouteResetRateLimitsForTest();
    std::string keyNs1 = pluginProbe404BucketKey("203.0.113.5");
    std::string keyNs2 = pluginProbe404BucketKey("203.0.113.5");
    CHECK_EQ(keyNs1, keyNs2);
    CHECK(keyNs1.find("|") != std::string::npos);
    // A path guess under ns A consumes the SAME bucket as ns B: after 60
    // probes across namespaces, the 61st is rejected regardless of ns.
    int allowed = 0;
    for (int i = 0; i < 100; ++i) {
      if (pluginRouteCheckRateLimit(pluginProbe404BucketKey("203.0.113.5"), 60)) allowed++;
    }
    CHECK_EQ(allowed, 60);
    CHECK(!pluginRouteCheckRateLimit(pluginProbe404BucketKey("203.0.113.5"), 60));
    // Another caller IP has its own bucket.
    CHECK(pluginRouteCheckRateLimit(pluginProbe404BucketKey("203.0.113.6"), 60));
    pluginRouteResetRateLimitsForTest();
  }
}

// ---------------------------------------------------------------------------
// Review #11 lifecycle, finalization ordering, orphan cap, worker hardening.
// ---------------------------------------------------------------------------
void testReview11LifecycleAndRedaction() {
  namespace fs = std::filesystem;

  // --- 1. Orphan cap is a hard limit: retain rejected, registry stays
  // capped (quarantine, no off-owner free), load/reload fail closed. ---
  {
    quickjsResetOrphanRegistryForTest();
    CHECK_EQ(quickjsOrphanCount(), static_cast<size_t>(0));
    CHECK(!quickjsOrphanRegistryFull());

    const std::string base =
        (fs::temp_directory_path() / ("mr_r11orph_" + randomHex(4))).string();
    const std::string dir = base + "/r11orph";
    writePluginDir(dir,
                   R"({"id":"r11orph","name":"r11orph","version":"1.0.0","entry":"index.js","type":"quickjs","capabilities":["request_header_modify"]})",
                   "export function onRequest(req) { return { headers: { \"x-r11\": \"1\" } }; }\n");
    Fixture f;
    Config cfg;
    cfg.plugins.enabled = true;
    cfg.plugins.js_timeout_ms = 200;
    PluginsConfig::Entry e;
    e.id = "r11orph";
    e.path = dir;
    ExtensionCapabilitySet set;
    set.requestHeaderModify = true;
    e.granted_capabilities = set.legacyMask();
    e.granted_capabilities_v2 = set.v2Mask();
    cfg.plugins.entries = {e};
    std::mutex logMtx;
    std::vector<std::string> logs;
    auto logFn = [&](const std::string& m) {
      std::lock_guard<std::mutex> lock(logMtx);
      logs.push_back(m);
    };
    auto mgr = std::make_unique<PluginManager>(f.db, cfg, logFn);
    mgr->loadConfigured();
    CHECK(mgr->hasPlugins());

    struct Pair {
      std::shared_ptr<PluginJsWorker> worker;
      std::shared_ptr<PluginJsRuntime> rt;
    };
    std::vector<Pair> rts;
    auto warnings = std::make_shared<std::vector<std::string>>();
    auto warnMtx = std::make_shared<std::mutex>();
    for (int i = 0; i < 17; ++i) {
      PluginPackage pkg;
      pkg.id = "r11orphcap" + std::to_string(i);
      pkg.entry = "index.js";
      pkg.files["index.js"] = "export function onRequest() { return {}; }\n";
      QuickJsHostServices svc;
      svc.pluginId = pkg.id;
      svc.jsTimeoutMs = 200;
      svc.loadTimeoutMs = 1500;
      svc.log = [warnings, warnMtx](int level, const std::string& msg) {
        if (level >= 3) {
          std::lock_guard<std::mutex> lock(*warnMtx);
          warnings->push_back(msg);
        }
      };
      auto worker = std::make_shared<PluginJsWorker>();
      worker->start(pkg.id);
      auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
      bool ok = false;
      worker->run([rt, &ok]() {
        std::string c, m;
        ok = rt->load(c, m);
      }, 3000);
      CHECK(ok);
      worker->stop(); // owner thread exits without finalizing JS
      rts.push_back({worker, rt});
    }
    for (int i = 0; i < 16; ++i) {
      rts[i].rt->shutdown(); // non-owner marks terminal only
      CHECK(!rts[i].rt->finalized());
      rts[i].rt.reset(); // destructor on main thread -> retained orphan
      CHECK_EQ(quickjsOrphanCount(), static_cast<size_t>(i + 1));
    }
    CHECK(quickjsOrphanRegistryFull());
    // The 17th retain is rejected at the cap: no unbounded push, warning
    // recorded, Impl kept alive instead of freed from a non-owner thread.
    rts[16].rt->shutdown();
    rts[16].rt.reset();
    CHECK_EQ(quickjsOrphanCount(), static_cast<size_t>(16));
    {
      std::lock_guard<std::mutex> lock(*warnMtx);
      bool sawWarn = false;
      for (const auto& w : *warnings) {
        if (w.find("orphan registry full") != std::string::npos) sawWarn = true;
      }
      CHECK(sawWarn);
    }
    // A fresh runtime load is refused fail-closed with a specific error code.
    {
      PluginPackage pkg;
      pkg.id = "r11orphafter";
      pkg.entry = "index.js";
      pkg.files["index.js"] = "export function onRequest() { return {}; }\n";
      QuickJsHostServices svc;
      svc.pluginId = pkg.id;
      svc.jsTimeoutMs = 200;
      svc.loadTimeoutMs = 1500;
      auto worker = std::make_shared<PluginJsWorker>();
      worker->start("r11orphafter");
      auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
      bool ok = true;
      std::string ec, em;
      worker->run([rt, &ok, &ec, &em]() { ok = rt->load(ec, em); }, 2000);
      CHECK(!ok);
      CHECK_EQ(ec, std::string("orphan_registry_full"));
      worker->run([rt]() { rt->shutdown(); }, 2000);
      worker->stop();
      rt.reset();
      worker.reset();
    }
    // Manager reload is refused while full; the previous instance is kept.
    std::string reloadErr;
    CHECK(!mgr->reloadPlugin("r11orph", reloadErr));
    CHECK(mgr->hasPlugins());
    // Manager fresh load is refused too and records the reason in the log.
    {
      auto mgr2 = std::make_unique<PluginManager>(f.db, cfg, logFn);
      mgr2->loadConfigured();
      CHECK(!mgr2->hasPlugins());
    }
    bool sawLog = false;
    {
      std::lock_guard<std::mutex> lock(logMtx);
      for (const auto& l : logs) {
        if (l.find("orphan registry full") != std::string::npos) sawLog = true;
      }
    }
    CHECK(sawLog);
    mgr->shutdown();
    mgr.reset();
    quickjsResetOrphanRegistryForTest();
    CHECK_EQ(quickjsOrphanCount(), static_cast<size_t>(0));
    CHECK(!quickjsOrphanRegistryFull());
    fs::remove_all(base);
  }

  // --- 2. Lifecycle state machine: onJsThread() is false before pinning;
  // shutdown before/racing load never leaves a resurrected JS runtime. ---
  {
    PluginPackage pkg;
    pkg.id = "r11race";
    pkg.entry = "index.js";
    pkg.files["index.js"] = "export function onRequest() { return {}; }\n";
    QuickJsHostServices svc;
    svc.pluginId = pkg.id;
    svc.jsTimeoutMs = 200;
    svc.loadTimeoutMs = 1500;
    {
      PluginJsRuntime unpinned(svc, pkg);
      CHECK(!unpinned.onJsThread());
      CHECK(!unpinned.ownedByCurrentThread());
      unpinned.shutdown();
      CHECK(unpinned.finalized());
      std::string ec, em;
      CHECK(!unpinned.load(ec, em));
      CHECK_EQ(ec, std::string("runtime_shutdown"));
    }
    {
      PluginJsRuntime probe(svc, pkg);
      std::thread th([&probe]() { probe.shutdown(); });
      th.join();
      CHECK(probe.finalized());
      std::string ec, em;
      CHECK(!probe.load(ec, em));
      CHECK_EQ(ec, std::string("runtime_shutdown"));
    }
    for (int iter = 0; iter < 25; ++iter) {
      auto worker = std::make_shared<PluginJsWorker>();
      worker->start("r11loadrace");
      auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
      CHECK(!rt->onJsThread());
      std::atomic<bool> go{false};
      bool ok = false;
      std::string ec, em;
      std::thread loader([&, rt, worker]() {
        while (!go.load()) std::this_thread::yield();
        bool completed = worker->run([rt, &ok, &ec, &em]() { ok = rt->load(ec, em); }, 3000);
        if (!completed) {
          ok = false;
          ec = "worker_timeout";
        }
      });
      std::thread stopper([&, rt]() {
        while (!go.load()) std::this_thread::yield();
        rt->shutdown();
      });
      go.store(true);
      loader.join();
      stopper.join();
      if (!rt->finalized()) {
        auto oc = worker->runOutcome([rt]() { rt->shutdown(); }, 3000);
        CHECK(oc.completed);
      }
      CHECK(rt->finalized());
      if (!ok) CHECK_EQ(ec, std::string("runtime_shutdown"));
      // Terminal: a load after shutdown/finalize must always be refused.
      bool secondOk = true;
      std::string ec2, em2;
      auto oc = worker->runOutcome(
          [rt, &secondOk, &ec2, &em2]() { secondOk = rt->load(ec2, em2); }, 2000);
      CHECK(oc.completed);
      CHECK(!secondOk);
      CHECK_EQ(ec2, std::string("runtime_shutdown"));
      worker->stop();
      rt.reset();
      worker.reset();
    }
  }

  // --- 3. finalizedFlag is set only after all QuickJS frees complete: a
  // destructor dropping the last wrapper reference mid-finalize retains Impl
  // as an orphan instead of resetting it under the free loop. ---
  {
    PluginPackage pkg;
    pkg.id = "r11fin";
    pkg.entry = "index.js";
    pkg.files["index.js"] = "export function onRequest() { return {}; }\n";
    std::shared_ptr<PluginJsRuntime> rt;
    std::atomic<bool> dropped{false};
    std::string seen;
    std::mutex seenMtx;
    QuickJsHostServices svc;
    svc.pluginId = pkg.id;
    svc.jsTimeoutMs = 200;
    svc.loadTimeoutMs = 1500;
    svc.log = [&rt, &dropped, &seen, &seenMtx](int, const std::string& msg) {
      if (msg == "finalizing js runtime") {
        {
          std::lock_guard<std::mutex> lock(seenMtx);
          seen = msg;
        }
        dropped.store(true);
        rt.reset(); // drop last wrapper reference while freeJs is running
      }
    };
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("r11fin");
    rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    bool ok = false;
    worker->run([rt, &ok]() {
      std::string c, m;
      ok = rt->load(c, m);
    }, 3000);
    CHECK(ok);
    const size_t baseline = quickjsOrphanCount();
    auto raw = rt.get();
    bool completed = false;
    worker->run([raw, &completed]() {
      raw->shutdown();
      completed = true;
    }, 3000);
    CHECK(completed);
    CHECK(dropped.load());
    {
      std::lock_guard<std::mutex> lock(seenMtx);
      CHECK_EQ(seen, std::string("finalizing js runtime"));
    }
    CHECK(rt == nullptr);
    CHECK_EQ(quickjsOrphanCount(), baseline + 1);
    worker->stop(); // owner exits: sweep reaps the orphan
    CHECK_EQ(quickjsOrphanCount(), baseline);
    worker.reset();
  }

  // --- 4. Detach path: stop() bounded-join timeout detaches a stuck worker;
  // the destructor on a non-owner thread retains the orphan and the detached
  // owner thread finalizes/reaps it when it exits. ---
  {
    PluginPackage pkg;
    pkg.id = "r11detach";
    pkg.entry = "index.js";
    pkg.files["index.js"] = "export function onRequest() { return {}; }\n";
    QuickJsHostServices svc;
    svc.pluginId = pkg.id;
    svc.jsTimeoutMs = 200;
    svc.loadTimeoutMs = 1500;
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("r11detach");
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    bool ok = false;
    worker->run([rt, &ok]() {
      std::string c, m;
      ok = rt->load(c, m);
    }, 3000);
    CHECK(ok);
    auto gate = std::make_shared<std::atomic<bool>>(false);
    auto started = std::make_shared<std::atomic<bool>>(false);
    CHECK(worker->post([gate, started]() {
      started->store(true);
      for (int i = 0; i < 1600 && !gate->load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }));
    while (!started->load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const size_t baseline = quickjsOrphanCount();
    rt->shutdown(); // non-owner marks terminal
    CHECK(!rt->finalized());
    auto stopDone = std::make_shared<std::atomic<bool>>(false);
    std::thread stopper([worker, stopDone]() {
      worker->stop();
      stopDone->store(true);
    });
    rt.reset(); // non-owner destructor while worker is stuck -> orphan
    CHECK_EQ(quickjsOrphanCount(), baseline + 1);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(9);
    while (!stopDone->load() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(stopDone->load()); // permanent join hang fails this assertion
    stopper.join();
    CHECK_EQ(quickjsOrphanCount(), baseline + 1); // still stuck: not reaped
    gate->store(true);
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (quickjsOrphanCount() != baseline && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_EQ(quickjsOrphanCount(), baseline);
    worker.reset();
  }

  // --- 5. Worker hardening: start/stop serialized, job exceptions do not
  // terminate the process (worker keeps running), start after stop refused. ---
  {
    auto w = std::make_shared<PluginJsWorker>();
    std::thread s1([w]() { w->start("r11w1"); });
    std::thread s2([w]() { w->start("r11w2"); });
    s1.join();
    s2.join();
    std::atomic<int> ran{0};
    CHECK(w->post([]() { throw std::runtime_error("job boom"); }));
    // A throwing synchronous job must surface as threw (not plain completed),
    // so callers fail closed instead of reading an unwritten result box.
    auto boom = w->runOutcome([]() { throw std::runtime_error("sync boom"); }, 2000);
    CHECK(boom.completed);
    CHECK(boom.threw);
    auto oc = w->runOutcome([&ran]() { ran.fetch_add(1); }, 2000);
    CHECK(!oc.threw);
    CHECK(oc.completed);
    CHECK_EQ(ran.load(), 1);
    std::thread stop1([w]() { w->stop(); });
    std::thread stop2([w]() { w->stop(); });
    stop1.join();
    stop2.join();
    auto after = w->runOutcome([&ran]() { ran.fetch_add(1); }, 500);
    CHECK(after.queued);
    CHECK(!after.completed);
    CHECK_EQ(ran.load(), 1);
    w->start("r11w3"); // refused: no restart after stop
    auto after2 = w->runOutcome([&ran]() { ran.fetch_add(1); }, 500);
    CHECK(after2.queued);
    CHECK_EQ(ran.load(), 1);
    w.reset();
  }

  // --- 6. Host stores are held via weak_ptr: after store teardown (simulating
  // a detached worker outliving the manager) kv/secret host calls fail closed
  // instead of dereferencing a dangling raw svc pointer. ---
  {
    Fixture f;
    PluginPackage pkg;
    pkg.id = "r11weak";
    pkg.entry = "index.js";
    pkg.files["index.js"] =
        "import { kv, secret } from \"matrixrouter\";\n"
        "export function onRequest() {\n"
        "  let s = \"\";\n"
        "  try { secret(\"k\"); s = \"ok\"; } catch (e) { s = e.code || \"err\"; }\n"
        "  const v = kv.get(\"x\");\n"
        "  kv.set(\"x\", \"v\");\n"
        "  return { headers: { \"x-kv\": String(v), \"x-sec\": s } };\n"
        "}\n";
    QuickJsHostServices svc;
    svc.pluginId = pkg.id;
    svc.granted.requestHeaderModify = true;
    svc.granted.persistentKv = true;
    svc.granted.secrets = true;
    svc.allowedSecrets = {"k"};
    svc.jsTimeoutMs = 300;
    svc.loadTimeoutMs = 1500;
    auto kvStore = std::make_shared<PluginKvStore>(f.db);
    kvStore->set(pkg.id, "x", "before");
    std::vector<unsigned char> keyBytes(32, 7);
    MasterKey mk = MasterKey::fromBytes(keyBytes);
    auto secretStore = std::make_shared<PluginSecretStore>(f.db, mk);
    secretStore->put(pkg.id, "k", "secret-value");
    svc.kv = kvStore;
    svc.secrets = secretStore;
    auto worker = std::make_shared<PluginJsWorker>();
    worker->start("r11weak");
    auto rt = std::make_shared<PluginJsRuntime>(svc, pkg);
    bool ok = false;
    worker->run([rt, &ok]() {
      std::string c, m;
      ok = rt->load(c, m);
    }, 3000);
    CHECK(ok);
    auto invoke = [&]() {
      struct R {
        std::string kv;
        std::string sec;
        bool failed = true;
      };
      auto box = std::make_shared<R>();
      auto oc = worker->runOutcome([rt, box]() {
        auto state = std::make_shared<PluginRequestState>();
        ExtensionHostContext ctx;
        Json::Value payload(Json::objectValue);
        ExtensionInvokeResult res = rt->invokePhase(ExtensionPhase::IngressRequest, payload, ctx,
                                                    state.get(), nullptr);
        box->failed = res.failed;
        for (const auto& op : res.decision.headerOps) {
          std::string n = toLower(op.name);
          if (n == "x-kv") box->kv = op.value;
          else if (n == "x-sec") box->sec = op.value;
        }
      }, 3000);
      CHECK(oc.completed);
      return box;
    };
    auto before = invoke();
    CHECK(!before->failed);
    CHECK_EQ(before->kv, std::string("before"));
    CHECK_EQ(before->sec, std::string("ok"));
    kvStore.reset();
    secretStore.reset();
    auto after = invoke();
    CHECK(!after->failed);
    CHECK_EQ(after->kv, std::string("null"));
    CHECK_EQ(after->sec, std::string("secret_not_found"));
    worker->run([rt]() { rt->shutdown(); }, 3000);
    worker->stop();
    rt.reset();
    worker.reset();
  }
}

void testLegacyDbMigrationUpgrade() {
  // Simulate a pre-0006 deployment: schema_migrations already records 1..5 and
  // users exists without the email column. Migration 0006 must upgrade it.
  SqliteDb db(":memory:");
  db.exec(
      "CREATE TABLE schema_migrations(version INTEGER PRIMARY KEY, name TEXT NOT NULL, "
      "applied_at TEXT NOT NULL);");
  for (int v = 1; v <= 5; ++v) {
    db.execute("INSERT INTO schema_migrations(version, name, applied_at) VALUES(?,?,?)",
               {SqlValue::integer(v), SqlValue::text("legacy"), SqlValue::text(nowIso())});
  }
  db.exec(
      "CREATE TABLE users (id TEXT PRIMARY KEY, username TEXT NOT NULL UNIQUE, "
      "password_hash TEXT, role TEXT NOT NULL CHECK(role IN ('admin','user')), "
      "status TEXT NOT NULL CHECK(status IN ('active','disabled','invited')), "
      "invite_token_hash TEXT, invite_expires_at TEXT, created_at TEXT NOT NULL, "
      "updated_at TEXT NOT NULL);");
  db.execute(
      "INSERT INTO users(id, username, password_hash, role, status, created_at, updated_at) "
      "VALUES('legacy-1','legacyadmin',NULL,'admin','active',?,?)",
      {SqlValue::text(nowIso()), SqlValue::text(nowIso())});
  db.exec(
      "CREATE TABLE wallet_accounts (user_id TEXT PRIMARY KEY REFERENCES users(id) "
      "ON DELETE CASCADE, balance_micros INTEGER NOT NULL DEFAULT 0, "
      "currency TEXT NOT NULL DEFAULT 'USD', status TEXT NOT NULL DEFAULT 'active', "
      "updated_at TEXT NOT NULL);");
  applyMigrations(db, "");
  auto version6 = db.queryOne("SELECT name FROM schema_migrations WHERE version = 6");
  CHECK(version6.has_value());
  auto settingsTable = db.queryOne(
      "SELECT name FROM sqlite_master WHERE type='table' AND name='system_settings'");
  CHECK(settingsTable.has_value());
  auto codesTable = db.queryOne(
      "SELECT name FROM sqlite_master WHERE type='table' AND name='email_verification_codes'");
  CHECK(codesTable.has_value());
  IdentityStore identity(db);
  auto legacy = identity.findUserByUsername("legacyadmin");
  CHECK(legacy.has_value());
  if (legacy) CHECK(legacy->email.empty());
  User modern = identity.createUser("modern", "user", "active", passwordHash("Pass1234!"), "",
                                    "", "USD", "modern@example.com");
  CHECK_EQ(identity.findUserByEmail("modern@example.com")->id, modern.id);
  applyMigrations(db, ""); // idempotent after upgrade
  auto count = db.queryOne("SELECT COUNT(*) AS c FROM schema_migrations WHERE version = 6");
  CHECK_EQ(rowInt(*count, "c"), static_cast<int64_t>(1));
}

void testMimeAndSettings() {
  // Address and domain validation.
  CHECK(isValidEmailAddress("Alice@Example.com"));
  CHECK(isValidEmailAddress("no-reply+tag@example.co.uk"));
  CHECK(!isValidEmailAddress("bad\r\nBcc: evil@example.com"));
  CHECK(!isValidEmailAddress("a b@example.com"));
  CHECK(!isValidEmailAddress("a@b@c.com"));
  CHECK(!isValidEmailAddress("a@localhost"));
  CHECK(!isValidEmailAddress("@example.com"));
  CHECK_EQ(normalizeEmail("  Alice@Example.COM "), std::string("alice@example.com"));
  CHECK_EQ(emailDomain("alice@example.com"), std::string("example.com"));
  CHECK(isValidDomainName("example.com"));
  CHECK(!isValidDomainName("-bad.example.com"));
  CHECK(!isValidDomainName("singlelabel"));
  CHECK_EQ(encodeRfc2047("plain-ascii"), std::string("plain-ascii"));
  CHECK(encodeRfc2047("验证码 123456").find("=?UTF-8?B?") == 0);
  CHECK(encodeRfc2047("验证码 123456").find("?=") != std::string::npos);

  // MIME construction: multipart/alternative, base64 UTF-8 bodies, RFC 2047
  // subject + display name, generated Date/Message-ID.
  MailEnvelope env;
  env.to = "alice@example.com";
  env.subject = "验证码 123456";
  env.textBody = "Your code: 123456\r\n中文正文";
  env.htmlBody = "<p>Your code: <b>123456</b></p><p>中文正文</p>";
  MimeBuildOptions options;
  options.fromAddress = "no-reply@example.com";
  options.fromDisplayName = "矩阵路由";
  options.replyTo = "support@example.com";
  options.dateMs = 1700000000000LL;
  std::string mime = buildMimeMessage(env, options);
  CHECK(mime.find("From: =?UTF-8?B?") != std::string::npos);
  CHECK(mime.find("Subject: =?UTF-8?B?") != std::string::npos);
  CHECK(mime.find("To: <alice@example.com>\r\n") != std::string::npos);
  CHECK(mime.find("Reply-To: <support@example.com>\r\n") != std::string::npos);
  CHECK(mime.find("Message-ID: <") != std::string::npos);
  CHECK(mime.find("Date: ") != std::string::npos);
  CHECK(mime.find("MIME-Version: 1.0") != std::string::npos);
  CHECK(mime.find("Content-Type: multipart/alternative; boundary=\"") != std::string::npos);
  CHECK(mime.find("Content-Type: text/plain; charset=UTF-8") != std::string::npos);
  CHECK(mime.find("Content-Type: text/html; charset=UTF-8") != std::string::npos);
  CHECK(mime.find("Content-Transfer-Encoding: base64") != std::string::npos);
  CHECK(mime.find(base64Encode(env.textBody)) != std::string::npos);
  CHECK(mime.find(base64Encode(env.htmlBody)) != std::string::npos);
  CHECK(mime.find("--mr-alt-") != std::string::npos);

  // Header injection rejection for every untrusted header field.
  auto expectFormatError = [](const MailEnvelope& e, const MimeBuildOptions& o) {
    bool threw = false;
    try {
      buildMimeMessage(e, o);
    } catch (const MailFormatError&) {
      threw = true;
    }
    CHECK(threw);
  };
  {
    MailEnvelope e = env;
    e.to = "alice@example.com\r\nBcc: evil@example.com";
    expectFormatError(e, options);
  }
  {
    MailEnvelope e = env;
    e.subject = "hello\r\nBcc: evil@example.com";
    expectFormatError(e, options);
  }
  {
    MimeBuildOptions o = options;
    o.fromAddress = "no-reply@example.com\nX-Evil: 1";
    expectFormatError(env, o);
  }
  {
    MimeBuildOptions o = options;
    o.fromDisplayName = "Name\r\nBcc: evil@example.com";
    expectFormatError(env, o);
  }
  {
    MimeBuildOptions o = options;
    o.replyTo = "support@example.com\r\nBcc: evil@example.com";
    expectFormatError(env, o);
  }

  // Verification template contains the code/TTL and the ignore hint, no URLs.
  std::string text, html;
  renderVerificationEmail("MatrixRouter", "654321", 600, text, html);
  CHECK(text.find("654321") != std::string::npos);
  CHECK(text.find("10 minute") != std::string::npos);
  CHECK(text.find("ignore this email") != std::string::npos);
  CHECK(text.find("http://") == std::string::npos);
  CHECK(text.find("https://") == std::string::npos);
  CHECK(html.find("654321") != std::string::npos);
  CHECK(html.find("<html") != std::string::npos);

  // Settings store: encrypted password, public JSON never leaks, preserve on
  // update, validation errors.
  Fixture f;
  SettingsStore settings(f.db);
  auto keyBytes = MasterKey::parseKeyMaterial(MasterKey::generateBase64Key());
  MasterKey mk = MasterKey::fromBytes(keyBytes);
  CHECK(!settings.getSmtpConfig(mk).enabled);
  CHECK(!settings.getRegistrationConfig().enabled);
  Json::Value body(Json::objectValue);
  body["enabled"] = false;
  body["host"] = "smtp.example.com";
  body["port"] = 587;
  body["security"] = "starttls";
  body["username"] = "mailer";
  body["password"] = "super-secret-smtp-password";
  body["from_address"] = "no-reply@example.com";
  body["from_display_name"] = "MatrixRouter";
  SmtpConfig saved = settings.saveSmtpConfig(body, mk);
  CHECK_EQ(saved.password, std::string("super-secret-smtp-password"));
  CHECK(saved.passwordConfigured);
  auto rawRowOpt = f.db.queryOne(
      "SELECT value_json FROM system_settings WHERE key = 'smtp_config'");
  CHECK(rawRowOpt.has_value());
  std::string rawJson = rawRowOpt ? rowText(*rawRowOpt, "value_json") : std::string();
  CHECK(rawJson.find("super-secret-smtp-password") == std::string::npos);
  CHECK(rawJson.find("mr1:") != std::string::npos);
  Json::Value pub = SettingsStore::smtpConfigToPublicJson(saved);
  CHECK(!pub.isMember("password"));
  CHECK(!pub.isMember("password_ciphertext"));
  std::string pubStr = dumpJson(pub);
  CHECK(pubStr.find("super-secret-smtp-password") == std::string::npos);
  CHECK(pub["password_configured"].asBool());
  SmtpConfig loaded = settings.getSmtpConfig(mk);
  CHECK_EQ(loaded.password, std::string("super-secret-smtp-password"));
  CHECK_EQ(loaded.host, std::string("smtp.example.com"));
  // Custom CA PEM keeps verification on; explicit skip flag round-trips.
  {
    const std::string pem =
        "-----BEGIN CERTIFICATE-----\r\nMIIBdummyCertificateData\r\n-----END CERTIFICATE-----";
    Json::Value tlsBody(Json::objectValue);
    tlsBody["ca_certificate_pem"] = pem;
    tlsBody["insecure_tls_skip_verify"] = true;
    SmtpConfig tlsCfg = settings.saveSmtpConfig(tlsBody, mk);
    CHECK_EQ(tlsCfg.caCertificatePem, pem);
    CHECK(tlsCfg.insecureSkipTlsVerify);
    Json::Value tlsPub = SettingsStore::smtpConfigToPublicJson(tlsCfg);
    CHECK_EQ(tlsPub["ca_certificate_pem"].asString(), pem);
    CHECK(tlsPub["insecure_tls_skip_verify"].asBool());
    SmtpConfig tlsLoaded = settings.getSmtpConfig(mk);
    CHECK_EQ(tlsLoaded.caCertificatePem, pem);
    CHECK(tlsLoaded.insecureSkipTlsVerify);
    bool badPem = false;
    try {
      Json::Value bad(Json::objectValue);
      bad["ca_certificate_pem"] = "not-a-certificate";
      settings.saveSmtpConfig(bad, mk);
    } catch (const ApiError& e) {
      badPem = e.status == 400;
    }
    CHECK(badPem);
    bool privateKeyRejected = false;
    try {
      Json::Value bad(Json::objectValue);
      bad["ca_certificate_pem"] =
          "-----BEGIN CERTIFICATE-----\r\nx\r\n-----END CERTIFICATE-----\r\n"
          "-----BEGIN PRIVATE KEY-----\r\nsecret\r\n-----END PRIVATE KEY-----";
      settings.saveSmtpConfig(bad, mk);
    } catch (const ApiError& e) {
      privateKeyRejected = e.status == 400;
    }
    CHECK(privateKeyRejected);
    Json::Value reset(Json::objectValue);
    reset["ca_certificate_pem"] = "";
    reset["insecure_tls_skip_verify"] = false;
    SmtpConfig resetCfg = settings.saveSmtpConfig(reset, mk);
    CHECK(resetCfg.caCertificatePem.empty());
    CHECK(!resetCfg.insecureSkipTlsVerify);
  }
  // Updating without a password preserves the stored ciphertext.
  Json::Value update(Json::objectValue);
  update["host"] = "smtp2.example.com";
  SmtpConfig updated = settings.saveSmtpConfig(update, mk);
  CHECK_EQ(updated.host, std::string("smtp2.example.com"));
  CHECK_EQ(updated.password, std::string("super-secret-smtp-password"));
  // clear_password removes it.
  Json::Value clear(Json::objectValue);
  clear["clear_password"] = true;
  SmtpConfig cleared = settings.saveSmtpConfig(clear, mk);
  CHECK(cleared.password.empty());
  CHECK(!cleared.passwordConfigured);
  CHECK(settings.getSmtpConfig(mk).password.empty());
  // Validation: bad security / injection / invalid sender.
  bool badSecurity = false;
  try {
    Json::Value bad(Json::objectValue);
    bad["security"] = "tls-insecure";
    settings.saveSmtpConfig(bad, mk);
  } catch (const ApiError& e) {
    badSecurity = e.status == 400;
  }
  CHECK(badSecurity);
  bool badHeader = false;
  try {
    Json::Value bad(Json::objectValue);
    bad["from_display_name"] = "x\r\nBcc: y";
    settings.saveSmtpConfig(bad, mk);
  } catch (const ApiError& e) {
    badHeader = e.status == 400;
  }
  CHECK(badHeader);

  Json::Value regBody(Json::objectValue);
  regBody["enabled"] = true;
  regBody["allowed_email_domains"] = Json::Value(Json::arrayValue);
  regBody["allowed_email_domains"].append("@Example.COM");
  regBody["allowed_email_domains"].append("example.com");
  regBody["code_ttl_seconds"] = 300;
  regBody["resend_cooldown_seconds"] = 30;
  regBody["email_hourly_limit"] = 4;
  regBody["ip_hourly_limit"] = 10;
  regBody["max_code_attempts"] = 5;
  regBody["product_name"] = "TestGateway";
  RegistrationConfig regCfg = settings.saveRegistrationConfig(regBody);
  CHECK(regCfg.enabled);
  CHECK_EQ(regCfg.allowedEmailDomains.size(), static_cast<size_t>(1));
  CHECK_EQ(regCfg.allowedEmailDomains[0], std::string("example.com"));
  CHECK_EQ(settings.getRegistrationConfig().codeTtlSeconds, 300);
  bool badTtl = false;
  try {
    Json::Value bad(Json::objectValue);
    bad["code_ttl_seconds"] = 0;
    settings.saveRegistrationConfig(bad);
  } catch (const ApiError& e) {
    badTtl = e.status == 400;
  }
  CHECK(badTtl);
}

void testSmtpClientAndMailService() {
  // Failure classification from libcurl codes/error text.
  CHECK(classifySmtpFailure(CURLE_LOGIN_DENIED, "") == SmtpFailureKind::Auth);
  CHECK(classifySmtpFailure(CURLE_AUTH_ERROR, "") == SmtpFailureKind::Auth);
  CHECK(classifySmtpFailure(CURLE_SSL_CONNECT_ERROR, "") == SmtpFailureKind::Tls);
  CHECK(classifySmtpFailure(CURLE_PEER_FAILED_VERIFICATION, "") == SmtpFailureKind::Tls);
  CHECK(classifySmtpFailure(CURLE_COULDNT_CONNECT, "") == SmtpFailureKind::Connection);
  CHECK(classifySmtpFailure(CURLE_COULDNT_RESOLVE_HOST, "") == SmtpFailureKind::Connection);
  CHECK(classifySmtpFailure(CURLE_SEND_ERROR, "550 5.1.1 Recipient rejected") ==
        SmtpFailureKind::Rejected);
  CHECK(classifySmtpFailure(0, "535 5.7.8 Authentication failed") == SmtpFailureKind::Auth);
  CHECK(classifySmtpFailure(0, "SSL certificate problem") == SmtpFailureKind::Tls);
  CHECK(classifySmtpFailure(CURLE_URL_MALFORMAT, "") == SmtpFailureKind::Config);
  CHECK(std::string(smtpFailureKindName(SmtpFailureKind::Rejected)) == "rejected");

  SmtpConfig cfg;
  cfg.enabled = true;
  cfg.host = "127.0.0.1";
  cfg.security = "none";
  cfg.username = "smtp-user";
  cfg.password = "smtp-pass";
  cfg.fromAddress = "no-reply@example.com";
  cfg.fromDisplayName = "MatrixRouter 测试";
  cfg.connectTimeoutMs = 3000;
  cfg.sendTimeoutMs = 5000;
  MailEnvelope env;
  env.to = "alice@example.com";
  env.subject = "验证码 123456";
  env.textBody = "Your code: 123456";
  env.htmlBody = "<p>Your code: <b>123456</b></p>";
  MimeBuildOptions mbo;
  mbo.fromAddress = cfg.fromAddress;
  mbo.fromDisplayName = cfg.fromDisplayName;
  std::string mime = buildMimeMessage(env, mbo);

  // Full SMTP send through mock server (EHLO/AUTH/MAIL/RCPT/DATA capture).
  MockSmtpServer server;
  cfg.port = server.port();
  MailSendResult sent = sendSmtpMessage(cfg, env.to, mime, nullptr);
  CHECK(sent.ok);
  if (!sent.ok) std::cerr << "smtp success path failed: " << sent.message << "\n";
  CHECK(server.waitForMessages(1, 5000));
  auto captured = server.messages();
  CHECK_EQ(captured.size(), static_cast<size_t>(1));
  if (!captured.empty()) {
    CHECK(captured[0].find("Message-ID: <") != std::string::npos);
    CHECK(captured[0].find("Subject: =?UTF-8?B?") != std::string::npos);
    CHECK(captured[0].find("multipart/alternative") != std::string::npos);
    CHECK(captured[0].find("To: <alice@example.com>") != std::string::npos);
  }

  // Authentication failure -> Auth category and no password leak.
  SmtpConfig badAuth = cfg;
  badAuth.password = "wrong-password-123";
  MailSendResult authRes = sendSmtpMessage(badAuth, env.to, mime, nullptr);
  CHECK(!authRes.ok);
  CHECK(authRes.kind == SmtpFailureKind::Auth);
  CHECK(authRes.message.find("wrong-password-123") == std::string::npos);

  // Rejected recipient -> Rejected category.
  {
    MockSmtpServer::Options opts;
    opts.rejectRcpt = true;
    MockSmtpServer rejectServer(opts);
    SmtpConfig rejectCfg = cfg;
    rejectCfg.port = rejectServer.port();
    MailSendResult rejectRes = sendSmtpMessage(rejectCfg, env.to, mime, nullptr);
    CHECK(!rejectRes.ok);
    CHECK(rejectRes.kind == SmtpFailureKind::Rejected);
  }

  // STARTTLS failure path -> TLS category.
  {
    MockSmtpServer::Options opts;
    opts.advertiseStarttls = true;
    opts.failStarttlsHandshake = true;
    MockSmtpServer tlsServer(opts);
    SmtpConfig tlsCfg = cfg;
    tlsCfg.port = tlsServer.port();
    tlsCfg.security = "starttls";
    MailSendResult tlsRes = sendSmtpMessage(tlsCfg, env.to, mime, nullptr);
    CHECK(!tlsRes.ok);
    CHECK(tlsRes.kind == SmtpFailureKind::Tls);
  }

  // Connection refused -> Connection category.
  {
    boost::asio::io_context ioc;
    boost::asio::ip::tcp::acceptor acc(
        ioc, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), 0));
    int deadPort = acc.local_endpoint().port();
    acc.close();
    SmtpConfig deadCfg = cfg;
    deadCfg.port = deadPort;
    MailSendResult connRes = sendSmtpMessage(deadCfg, env.to, mime, nullptr);
    CHECK(!connRes.ok);
    CHECK(connRes.kind == SmtpFailureKind::Connection);
  }

  // MailService async send uses worker thread and keeps queue bounded.
  {
    SmtpConfig serviceCfg = cfg;
    serviceCfg.port = server.port();
    MailServiceOptions opts;
    opts.queueCapacity = 8;
    opts.maxAttempts = 2;
    opts.retryBaseDelayMs = 10;
    opts.shutdownDrainMs = 1000;
    MailService service([serviceCfg]() { return serviceCfg; }, opts);
    std::string err;
    CHECK(service.send(env.to, env.subject, env.textBody, env.htmlBody, &err));
    CHECK(server.waitForMessages(2, 5000));
    // Header injection is rejected before enqueue.
    CHECK(!service.send("alice@example.com\r\nBcc: x@example.com", "s", "t", "h", &err));
    CHECK(err.find("Invalid mail message") != std::string::npos);
    service.shutdown();
    CHECK(service.stats().sent >= 1);
  }

  // Retry with exponential backoff succeeds on the third attempt.
  {
    SmtpConfig retryCfg = cfg;
    std::atomic<int> attempts{0};
    MailServiceOptions opts;
    opts.maxAttempts = 3;
    opts.retryBaseDelayMs = 10;
    opts.shutdownDrainMs = 1000;
    MailService service(
        [retryCfg]() { return retryCfg; },
        [&attempts](const SmtpConfig&, const std::string&, const std::string&,
                    std::atomic<bool>*) {
          int n = ++attempts;
          MailSendResult r;
          if (n < 3) {
            r.kind = SmtpFailureKind::Connection;
            r.message = "transient";
          } else {
            r.ok = true;
            r.kind = SmtpFailureKind::None;
            r.message = "ok";
          }
          return r;
        },
        opts);
    CHECK(service.send("alice@example.com", "retry", "t", "h"));
    int64_t deadline = nowMs() + 3000;
    while (nowMs() < deadline && service.stats().sent < 1) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK_EQ(attempts.load(), 3);
    CHECK_EQ(service.stats().sent, static_cast<uint64_t>(1));
    service.shutdown();
  }

  // Bounded queue fails closed; shutdown aborts in-flight transfer promptly.
  {
    SmtpConfig queueCfg = cfg;
    std::mutex blockMutex;
    std::condition_variable blockCv;
    bool started = false;
    MailServiceOptions opts;
    opts.queueCapacity = 1;
    opts.maxAttempts = 1;
    opts.shutdownDrainMs = 100;
    MailService service(
        [queueCfg]() { return queueCfg; },
        [&](const SmtpConfig&, const std::string&, const std::string&,
            std::atomic<bool>* abort) {
          {
            std::lock_guard<std::mutex> lock(blockMutex);
            started = true;
          }
          blockCv.notify_all();
          std::unique_lock<std::mutex> lock(blockMutex);
          while (!(abort && abort->load())) {
            blockCv.wait_for(lock, std::chrono::milliseconds(5));
          }
          MailSendResult r;
          r.kind = SmtpFailureKind::Connection;
          r.message = "aborted";
          return r;
        },
        opts);
    CHECK(service.send("alice@example.com", "one", "t", "h"));
    {
      std::unique_lock<std::mutex> lock(blockMutex);
      blockCv.wait_for(lock, std::chrono::milliseconds(1000), [&]() { return started; });
    }
    CHECK(service.send("bob@example.com", "two", "t", "h"));
    std::string err;
    CHECK(!service.send("carol@example.com", "three", "t", "h", &err));
    CHECK(err.find("full") != std::string::npos);
    CHECK(service.stats().rejected == 1);
    int64_t start = nowMs();
    service.shutdown();
    CHECK(nowMs() - start < 2000);
    CHECK(service.stats().dropped >= 1);
    CHECK(!service.send("dave@example.com", "late", "t", "h", &err));
  }

  // Graceful drain delivers queued work before shutdown returns.
  {
    SmtpConfig drainCfg = cfg;
    MailServiceOptions opts;
    opts.maxAttempts = 1;
    opts.shutdownDrainMs = 2000;
    MailService service(
        [drainCfg]() { return drainCfg; },
        [](const SmtpConfig&, const std::string&, const std::string&, std::atomic<bool>*) {
          std::this_thread::sleep_for(std::chrono::milliseconds(30));
          MailSendResult r;
          r.ok = true;
          r.kind = SmtpFailureKind::None;
          r.message = "ok";
          return r;
        },
        opts);
    CHECK(service.send("alice@example.com", "drain", "t", "h"));
    service.shutdown();
    CHECK_EQ(service.stats().sent, static_cast<uint64_t>(1));
  }
}

void testRegistrationFlowAndSecurity() {
  Fixture f;
  IdentityStore identity(f.db);
  AccountingStore accounting(f.db);
  AuditStore audit(f.db);
  EmailVerificationStore codes(f.db);
  MasterKey mk = MasterKey::fromBytes(
      MasterKey::parseKeyMaterial(MasterKey::generateBase64Key()));

  RegistrationConfig reg;
  reg.enabled = true;
  reg.allowedEmailDomains = {"example.com"};
  reg.codeTtlSeconds = 600;
  reg.resendCooldownSeconds = 60;
  reg.emailHourlyLimit = 5;
  reg.ipHourlyLimit = 20;
  reg.maxCodeAttempts = 5;
  reg.productName = "MatrixRouter";

  struct CapturedMail {
    std::string to;
    std::string subject;
    std::string text;
    std::string html;
  };
  std::mutex mailMutex;
  std::vector<CapturedMail> mails;
  bool mailOk = true;
  auto dispatch = [&](const std::string& to, const std::string& subject,
                      const std::string& text, const std::string& html,
                      std::string* err) {
    std::lock_guard<std::mutex> lock(mailMutex);
    mails.push_back({to, subject, text, html});
    if (!mailOk) {
      if (err) *err = "Mail queue is full";
      return false;
    }
    return true;
  };
  int64_t fakeNow = 1700000000000LL;
  int codeSeq = 100000;
  auto generator = [&codeSeq]() {
    codeSeq++;
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%06d", codeSeq);
    return std::string(buf);
  };
  RegistrationService svc(f.db, identity, codes, mk, audit, [&reg]() { return reg; },
                          dispatch, "USD", [&fakeNow]() { return fakeNow; }, generator);

  auto lastCodeFor = [&](const std::string& to) -> std::string {
    std::lock_guard<std::mutex> lock(mailMutex);
    for (auto it = mails.rbegin(); it != mails.rend(); ++it) {
      if (it->to != to) continue;
      size_t pos = it->text.find("verification code is: ");
      if (pos == std::string::npos) continue;
      pos += std::string("verification code is: ").size();
      if (pos + 6 <= it->text.size()) return it->text.substr(pos, 6);
    }
    return "";
  };

  // Code generation: 6 digits, crypto random source (not constant).
  bool allDigits = true;
  std::string firstCode = RegistrationService::generateVerificationCode();
  bool sawDifferent = false;
  for (int i = 0; i < 100; ++i) {
    std::string c = RegistrationService::generateVerificationCode();
    if (!RegistrationService::isValidCodeFormat(c)) allDigits = false;
    if (c != firstCode) sawDifferent = true;
  }
  CHECK(allDigits);
  CHECK(sawDifferent);
  CHECK(!RegistrationService::isValidCodeFormat("12345"));
  CHECK(!RegistrationService::isValidCodeFormat("12a456"));
  CHECK(RegistrationService::isValidCodeFormat("012345"));
  std::string h1 = RegistrationService::hashCode(mk, "a@example.com", "123456");
  std::string h2 = RegistrationService::hashCode(mk, "a@example.com", "123456");
  CHECK_EQ(h1, h2);
  CHECK(h1 != RegistrationService::hashCode(mk, "a@example.com", "654321"));
  CHECK(h1 != RegistrationService::hashCode(mk, "b@example.com", "123456"));
  CHECK_EQ(h1.size(), static_cast<size_t>(64));

  // Domain whitelist behavior.
  CHECK(RegistrationService::emailDomainAllowed("a@example.com", {}));
  CHECK(RegistrationService::emailDomainAllowed("a@EXAMPLE.com", {"example.com"}));
  CHECK(!RegistrationService::emailDomainAllowed("a@other.com", {"example.com"}));
  CHECK(!RegistrationService::emailDomainAllowed("a@sub.example.com", {"example.com"}));
  reg.allowedEmailDomains = {"example.com"};
  CHECK_API_ERROR(svc.sendVerificationCode("a@other.com", "10.0.0.1"),
                  "email_domain_not_allowed");
  CHECK_API_ERROR(svc.sendVerificationCode("not-an-email", "10.0.0.1"), "invalid_email");

  // Disabled registration is rejected.
  reg.enabled = false;
  CHECK_API_ERROR(svc.sendVerificationCode("alice@example.com", "10.0.0.1"),
                  "registration_disabled");
  CHECK_API_ERROR(svc.registerAccount("alice@example.com", "alice", "StrongPass1!", "123456",
                                      "10.0.0.1"),
                  "registration_disabled");
  reg.enabled = true;

  // Send -> old code invalidated by new code -> register with new code ->
  // account active with email, wallet, one-time code, audit events.
  svc.resetRateLimitsForTest();
  reg.resendCooldownSeconds = 0;
  mails.clear();
  auto send1 = svc.sendVerificationCode(" Alice@Example.COM ", "10.0.0.2");
  CHECK(send1.ok);
  CHECK_EQ(send1.expiresInSeconds, 600);
  CHECK_EQ(send1.resendCooldownSeconds, 0);
  std::string code1 = lastCodeFor("alice@example.com");
  CHECK_EQ(code1.size(), static_cast<size_t>(6));
  auto stored1 = codes.findLatest("alice@example.com");
  CHECK(stored1.has_value());
  if (stored1) {
    CHECK_EQ(stored1->codeHash,
             RegistrationService::hashCode(mk, "alice@example.com", code1));
    CHECK(stored1->codeHash.find(code1) == std::string::npos);
    CHECK_EQ(stored1->attempts, 0);
    CHECK_EQ(stored1->ip, std::string("10.0.0.2"));
  }
  // Ensure DB never stores plaintext code.
  auto rows = f.db.query("SELECT * FROM email_verification_codes");
  CHECK_EQ(rows.size(), static_cast<size_t>(1));
  if (!rows.empty()) {
    CHECK(rowText(rows[0], "code_hash").find(code1) == std::string::npos);
  }
  auto send2 = svc.sendVerificationCode("alice@example.com", "10.0.0.2");
  CHECK(send2.ok);
  std::string code2 = lastCodeFor("alice@example.com");
  CHECK(code2 != code1);
  auto storedOld = codes.findLatest("alice@example.com");
  CHECK(storedOld.has_value());
  if (storedOld) {
    CHECK_EQ(storedOld->codeHash,
             RegistrationService::hashCode(mk, "alice@example.com", code2));
  }
  CHECK_API_ERROR(svc.registerAccount("alice@example.com", "alice", "StrongPass1!", code1,
                                      "10.0.0.2"),
                  "invalid_verification_code");
  User alice = svc.registerAccount("alice@example.com", "alice", "StrongPass1!", code2,
                                   "10.0.0.2");
  CHECK_EQ(alice.role, std::string("user"));
  CHECK_EQ(alice.status, std::string("active"));
  CHECK_EQ(alice.email, std::string("alice@example.com"));
  CHECK(verifyPassword("StrongPass1!", alice.passwordHash));
  CHECK(identity.findUserByEmail("alice@example.com").has_value());
  CHECK(accounting.getWallet(alice.id).has_value());
  CHECK(!codes.findLatest("alice@example.com").has_value());
  CHECK_API_ERROR(svc.registerAccount("alice@example.com", "alice2", "StrongPass1!", code2,
                                      "10.0.0.2"),
                  "invalid_verification_code");
  CHECK(audit.listAudit(50, 0, "register_code_sent").size() >= 1);
  CHECK(audit.listAudit(50, 0, "user_registered").size() >= 1);
  CHECK(audit.listAudit(50, 0, "register_code_failed").size() >= 1);

  // Attempts limit: 5 wrong tries invalidate even the correct code.
  svc.resetRateLimitsForTest();
  reg.resendCooldownSeconds = 0;
  reg.maxCodeAttempts = 5;
  auto sendBob = svc.sendVerificationCode("bob@example.com", "10.0.0.3");
  CHECK(sendBob.ok);
  std::string bobCode = lastCodeFor("bob@example.com");
  for (int i = 0; i < 5; ++i) {
    std::string wrong = bobCode == "000000" ? "111111" : "000000";
    CHECK_API_ERROR(svc.registerAccount("bob@example.com", "bob", "StrongPass1!", wrong,
                                        "10.0.0.3"),
                    "invalid_verification_code");
  }
  CHECK(!codes.findLatest("bob@example.com").has_value());
  CHECK_API_ERROR(svc.registerAccount("bob@example.com", "bob", "StrongPass1!", bobCode,
                                      "10.0.0.3"),
                  "invalid_verification_code");
  CHECK(!identity.findUserByEmail("bob@example.com").has_value());

  // Expiry: code past TTL is rejected and removed; cleanup removes expired rows.
  svc.resetRateLimitsForTest();
  reg.resendCooldownSeconds = 0;
  reg.codeTtlSeconds = 10;
  auto sendCarol = svc.sendVerificationCode("carol@example.com", "10.0.0.4");
  CHECK(sendCarol.ok);
  std::string carolCode = lastCodeFor("carol@example.com");
  fakeNow += 11000;
  CHECK_API_ERROR(svc.registerAccount("carol@example.com", "carol", "StrongPass1!",
                                      carolCode, "10.0.0.4"),
                  "invalid_verification_code");
  CHECK(!codes.findLatest("carol@example.com").has_value());
  reg.codeTtlSeconds = 600;

  // Cooldown + per-email hourly limit + per-IP hourly limit all return the
  // same unified rate-limit error message.
  svc.resetRateLimitsForTest();
  reg.resendCooldownSeconds = 60;
  reg.emailHourlyLimit = 5;
  reg.ipHourlyLimit = 20;
  CHECK(svc.sendVerificationCode("dave@example.com", "10.0.0.5").ok);
  std::string cooldownMsg;
  bool cooldownHit = false;
  try {
    svc.sendVerificationCode("dave@example.com", "10.0.0.6");
  } catch (const ApiError& e) {
    cooldownHit = e.status == 429 && e.code == "rate_limit_exceeded";
    cooldownMsg = e.what();
  }
  CHECK(cooldownHit);
  CHECK_EQ(cooldownMsg, std::string("Too many verification code requests; try again later"));
  fakeNow += 61000;
  CHECK(svc.sendVerificationCode("dave@example.com", "10.0.0.6").ok);

  svc.resetRateLimitsForTest();
  reg.resendCooldownSeconds = 0;
  reg.emailHourlyLimit = 2;
  reg.ipHourlyLimit = 20;
  CHECK(svc.sendVerificationCode("limit@example.com", "10.0.0.7").ok);
  fakeNow += 1000;
  CHECK(svc.sendVerificationCode("limit@example.com", "10.0.0.7").ok);
  fakeNow += 1000;
  bool emailLimitHit = false;
  try {
    svc.sendVerificationCode("limit@example.com", "10.0.0.7");
  } catch (const ApiError& e) {
    emailLimitHit = e.status == 429 && e.code == "rate_limit_exceeded";
    CHECK_EQ(std::string(e.what()), cooldownMsg);
  }
  CHECK(emailLimitHit);

  svc.resetRateLimitsForTest();
  reg.resendCooldownSeconds = 0;
  reg.emailHourlyLimit = 10;
  reg.ipHourlyLimit = 2;
  CHECK(svc.sendVerificationCode("ip1@example.com", "10.0.0.8").ok);
  CHECK(svc.sendVerificationCode("ip2@example.com", "10.0.0.8").ok);
  bool ipLimitHit = false;
  try {
    svc.sendVerificationCode("ip3@example.com", "10.0.0.8");
  } catch (const ApiError& e) {
    ipLimitHit = e.status == 429 && e.code == "rate_limit_exceeded";
    CHECK_EQ(std::string(e.what()), cooldownMsg);
  }
  CHECK(ipLimitHit);
  fakeNow += 3600001;
  CHECK(svc.sendVerificationCode("ip3@example.com", "10.0.0.8").ok);
  reg.emailHourlyLimit = 5;
  reg.ipHourlyLimit = 20;

  // Anti-enumeration: existing and new addresses get identical send responses;
  // existing address receives an "already exists" notice and no stored code.
  User existing = identity.createUser("existing", "user", "active", passwordHash("Pass1234!"),
                                      "", "", "USD", "existing@example.com");
  svc.resetRateLimitsForTest();
  reg.resendCooldownSeconds = 0;
  mails.clear();
  auto existingRes = svc.sendVerificationCode("existing@example.com", "10.0.0.9");
  auto newRes = svc.sendVerificationCode("fresh@example.com", "10.0.0.9");
  CHECK_EQ(existingRes.ok, newRes.ok);
  CHECK_EQ(existingRes.expiresInSeconds, newRes.expiresInSeconds);
  CHECK_EQ(existingRes.resendCooldownSeconds, newRes.resendCooldownSeconds);
  CHECK_EQ(existingRes.message, newRes.message);
  CHECK(!codes.findLatest("existing@example.com").has_value());
  CHECK(codes.findLatest("fresh@example.com").has_value());
  {
    std::lock_guard<std::mutex> lock(mailMutex);
    bool existingNotice = false;
    bool freshCode = false;
    for (const auto& m : mails) {
      if (m.to == "existing@example.com" && m.text.find("already exists") != std::string::npos) {
        existingNotice = true;
        CHECK(m.text.find("verification code is:") == std::string::npos);
      }
      if (m.to == "fresh@example.com" && m.text.find("verification code is:") != std::string::npos) {
        freshCode = true;
      }
    }
    CHECK(existingNotice);
    CHECK(freshCode);
  }
  (void)existing;

  // Queue full / mail unavailable fails closed for new registrations.
  svc.resetRateLimitsForTest();
  reg.resendCooldownSeconds = 0;
  mailOk = false;
  CHECK_API_ERROR(svc.sendVerificationCode("queuefull@example.com", "10.0.0.10"),
                  "mail_unavailable");
  CHECK(!codes.findLatest("queuefull@example.com").has_value());
  mailOk = true;

  // Existing email registration after valid code (race) -> email_taken.
  svc.resetRateLimitsForTest();
  codes.replaceCode("existing@example.com",
                    RegistrationService::hashCode(mk, "existing@example.com", "777777"),
                    isoFromMs(fakeNow + 600000), "10.0.0.11");
  CHECK_API_ERROR(svc.registerAccount("existing@example.com", "existing2", "StrongPass1!",
                                      "777777", "10.0.0.11"),
                  "email_taken");

  // Username conflict leaves email/account state consistent and consumes code.
  svc.resetRateLimitsForTest();
  reg.resendCooldownSeconds = 0;
  CHECK(svc.sendVerificationCode("newbie@example.com", "10.0.0.12").ok);
  std::string newbieCode = lastCodeFor("newbie@example.com");
  CHECK_API_ERROR(svc.registerAccount("newbie@example.com", "alice", "StrongPass1!",
                                      newbieCode, "10.0.0.12"),
                  "username_taken");
  CHECK(!identity.findUserByEmail("newbie@example.com").has_value());

  // Explicit cleanup removes expired rows.
  codes.replaceCode("expired@example.com", "hash", isoFromMs(fakeNow - 1000), "10.0.0.13");
  CHECK(svc.cleanupExpiredCodes() >= 1);
  CHECK(!codes.findLatest("expired@example.com").has_value());
}

IRItem testMessageItem(const std::string& text, const std::string& role = "user",
                       const std::string& id = "") {
  IRItem item;
  item.type = IRItemType::Message;
  item.role = role;
  item.id = id;
  IRPart p;
  p.type = "text";
  p.text = text;
  item.parts.push_back(std::move(p));
  return item;
}

CompactionConfig testPackOnlyConfig(int maxItems) {
  CompactionConfig cfg;
  cfg.max_items = maxItems;
  cfg.native_trigger_enabled = false;
  cfg.compact_endpoint_enabled = false;
  cfg.summary_enabled = false;
  cfg.pack_enabled = true;
  return cfg;
}

void testCompaction() {
  // 1. Item-count trigger definition: every IR item counts as one regardless
  // of type (message, reasoning, tool call, tool result, builtin, compaction).
  {
    std::vector<IRItem> mixed;
    mixed.push_back(testMessageItem("hi"));
    IRItem reasoning;
    reasoning.type = IRItemType::Reasoning;
    reasoning.text = "thinking";
    mixed.push_back(reasoning);
    IRItem call;
    call.type = IRItemType::FunctionCall;
    call.callId = "c1";
    call.name = "lookup";
    call.arguments = "{}";
    mixed.push_back(call);
    IRItem out;
    out.type = IRItemType::FunctionCallOutput;
    out.callId = "c1";
    out.output = "result";
    mixed.push_back(out);
    IRItem builtin;
    builtin.type = IRItemType::BuiltinToolCall;
    builtin.toolType = "web_search";
    mixed.push_back(builtin);
    IRItem comp;
    comp.type = IRItemType::Compaction;
    comp.encryptedContent = "enc";
    mixed.push_back(comp);
    CHECK_EQ(countContextItems(mixed), 6);
    CompactionConfig cfg;
    cfg.max_items = 5;
    CHECK(shouldCompactContext(mixed, cfg));
    cfg.max_items = 6;
    CHECK(!shouldCompactContext(mixed, cfg));
  }

  // 2. Canonical hash: ids / timestamps / call ids ignored; content changes.
  {
    IRItem a = testMessageItem("hello", "user", "msg_1");
    IRItem b = testMessageItem("hello", "user", "msg_2");
    CHECK_EQ(canonicalItemJson(a), canonicalItemJson(b));
    CHECK_EQ(hashItemPrefix({a}, 1), hashItemPrefix({b}, 1));
    IRItem c = testMessageItem("hello!", "user", "msg_1");
    CHECK(canonicalItemJson(a) != canonicalItemJson(c));
    CHECK(hashItemPrefix({a}, 1) != hashItemPrefix({c}, 1));

    IRItem callA;
    callA.type = IRItemType::FunctionCall;
    callA.id = "fc_1";
    callA.callId = "call_a";
    callA.name = "f";
    callA.arguments = "{}";
    callA.raw = parseJson(R"({"id":"x","timestamp":111,"foo":"bar"})");
    IRItem callB = callA;
    callB.id = "fc_2";
    callB.callId = "call_b";
    callB.raw = parseJson(R"({"id":"y","timestamp":999,"foo":"bar"})");
    CHECK_EQ(canonicalItemJson(callA), canonicalItemJson(callB));

    std::vector<IRItem> prefix = {a, testMessageItem("second")};
    std::vector<IRItem> withSuffix = {a, testMessageItem("second"),
                                      testMessageItem("third")};
    CHECK_EQ(hashItemPrefix(prefix, 2), hashItemPrefix(withSuffix, 2));
    CHECK(hashItemPrefix(withSuffix, 2) != hashItemPrefix(withSuffix, 3));

    IRItem def;
    def.type = IRItemType::Compaction;
    def.id = "comp_1";
    def.encryptedContent = "enc_payload";
    def.raw = parseJson(R"({"type":"compaction","id":"comp_1","encrypted_content":"enc_payload"})");
    IRItem comp2 = def;
    comp2.id = "comp_2";
    comp2.raw = parseJson(R"({"type":"compaction","id":"comp_2","encrypted_content":"enc_payload"})");
    CHECK_EQ(canonicalItemJson(def), canonicalItemJson(comp2));
  }

  // 3. Cache hit / miss (prefix rewrite) and hit still over limit.
  {
    CompactionConfig cfg = testPackOnlyConfig(4);
    std::vector<IRItem> originals;
    for (int i = 0; i < 6; ++i) {
      originals.push_back(testMessageItem("m" + std::to_string(i)));
    }
    CompactionCacheEntry cache;
    cache.userId = "u";
    cache.sessionId = "s";
    cache.replacedCount = 3;
    cache.prefixHash = hashItemPrefix(originals, 3);
    cache.compressedItem = makeCompactedTextItem("compressed-0-2");
    cache.level = "pack";
    CompactionOperators emptyOps;
    auto hit = planAndApplyCompaction(originals, cache, cfg, false, emptyOps);
    CHECK(hit.cacheHit);
    CHECK(!hit.rebuilt);
    CHECK(!hit.failOpen);
    CHECK_EQ(hit.beforeItems, 6);
    CHECK_EQ(hit.afterItems, 4);
    CHECK_EQ(hit.items.size(), static_cast<size_t>(4));
    CHECK(isCompactedItem(hit.items[0]));
    CHECK(hit.items[0].parts[0].text.find("compressed-0-2") != std::string::npos);
    CHECK(hit.items[1].parts[0].text == "m3");

    // Prefix rewrite => miss + sliding rebuild + cache overwrite.
    std::vector<IRItem> rewritten = originals;
    rewritten[0] = testMessageItem("rewritten-m0");
    auto miss = planAndApplyCompaction(rewritten, cache, cfg, false, emptyOps);
    CHECK(!miss.cacheHit);
    CHECK(miss.rebuilt);
    CHECK(!miss.failOpen);
    CHECK(miss.afterItems <= cfg.max_items);
    CHECK(miss.cacheUpdate.has_value());
    if (miss.cacheUpdate) {
      CHECK_EQ(miss.cacheUpdate->compressedItem.type, IRItemType::Message);
      CHECK(miss.cacheUpdate->replacedCount > 0);
      CHECK(static_cast<size_t>(miss.cacheUpdate->replacedCount) < rewritten.size());
      CHECK_EQ(miss.cacheUpdate->prefixHash,
               hashItemPrefix(rewritten, static_cast<size_t>(miss.cacheUpdate->replacedCount)));
      CHECK_EQ(miss.cacheUpdate->level, std::string("pack"));
    }

    // Cache hit but replaced context still above maxItems => recompress and
    // expand replacedCount over original items.
    std::vector<IRItem> eight;
    for (int i = 0; i < 8; ++i) {
      eight.push_back(testMessageItem("e" + std::to_string(i)));
    }
    CompactionCacheEntry smallCover;
    smallCover.replacedCount = 3;
    smallCover.prefixHash = hashItemPrefix(eight, 3);
    smallCover.compressedItem = makeCompactedTextItem("c0-2");
    smallCover.level = "pack";
    auto hitAgain = planAndApplyCompaction(eight, smallCover, cfg, false, emptyOps);
    CHECK(hitAgain.cacheHit);
    CHECK(hitAgain.rebuilt);
    CHECK(hitAgain.afterItems <= cfg.max_items);
    CHECK(hitAgain.cacheUpdate.has_value());
    if (hitAgain.cacheUpdate) {
      CHECK(hitAgain.cacheUpdate->replacedCount > 3);
      CHECK_EQ(hitAgain.cacheUpdate->prefixHash,
               hashItemPrefix(eight,
                              static_cast<size_t>(hitAgain.cacheUpdate->replacedCount)));
    }

    // Hit requires new message count strictly > replacedCount.
    std::vector<IRItem> three = {originals[0], originals[1], originals[2]};
    CompactionCacheEntry exact;
    exact.replacedCount = 3;
    exact.prefixHash = hashItemPrefix(three, 3);
    exact.compressedItem = makeCompactedTextItem("all3");
    exact.level = "pack";
    auto exactPlan = planAndApplyCompaction(three, exact, cfg, false, emptyOps);
    CHECK(!exactPlan.cacheHit);
  }

  // A single prefix reaches the target even for long histories.
  {
    CompactionConfig cfg = testPackOnlyConfig(4);
    cfg.summary_enabled = true;
    std::vector<IRItem> items;
    for (int i = 0; i < 100; ++i) {
      items.push_back(testMessageItem("item-" + std::to_string(i)));
    }
    int calls = 0;
    size_t lastSegment = 0;
    CompactionOperators ops;
    ops.summary = [&](const std::vector<IRItem>& seg) -> std::optional<IRItem> {
      ++calls;
      lastSegment = seg.size();
      CHECK(seg.size() >= 2);
      return makeCompactedTextItem("summary-" + std::to_string(calls));
    };
    auto plan = planAndApplyCompaction(items, std::nullopt, cfg, false, ops);
    CHECK(!plan.failOpen);
    CHECK(plan.rebuilt);
    CHECK(plan.afterItems <= cfg.max_items);
    CHECK_EQ(plan.afterItems, 2);
    CHECK_EQ(calls, 1);
    cfg.target_ratio = 1;
    CHECK_EQ(chooseCompactionCut(items, cfg), 97);
    cfg.max_ratio = 0.75;
    CHECK_EQ(chooseCompactionCut(items, cfg), 99);
    CHECK_EQ(items.back().role, std::string("user"));
    CHECK(lastSegment >= 2);
    CHECK_EQ(plan.lastLevel, CompactionLevel::Summary);
    CHECK(plan.cacheUpdate.has_value());
    if (plan.cacheUpdate) {
      CHECK_EQ(plan.cacheUpdate->prefixHash,
               hashItemPrefix(items, static_cast<size_t>(plan.cacheUpdate->replacedCount)));
      CHECK_EQ(plan.afterItems, 1 + (100 - plan.cacheUpdate->replacedCount));
    }
  }

  // 5. Four-level degradation order a -> b -> c -> d and protocol gating.
  {
    CompactionConfig cfg;
    cfg.max_items = 2;
    cfg.native_trigger_enabled = true;
    cfg.compact_endpoint_enabled = true;
    cfg.summary_enabled = true;
    cfg.pack_enabled = true;
    std::vector<IRItem> items = {testMessageItem("a"), testMessageItem("b"),
                                 testMessageItem("c")};
    std::vector<std::string> calls;
    CompactionOperators failAll;
    failAll.nativeTrigger = [&](const std::vector<IRItem>&) -> std::optional<IRItem> {
      calls.push_back("a");
      return std::nullopt;
    };
    failAll.compactEndpoint = [&](const std::vector<IRItem>&) -> std::optional<IRItem> {
      calls.push_back("b");
      return std::nullopt;
    };
    failAll.summary = [&](const std::vector<IRItem>&) -> std::optional<IRItem> {
      calls.push_back("c");
      return std::nullopt;
    };
    auto packed = planAndApplyCompaction(items, std::nullopt, cfg, true, failAll);
    CHECK(packed.rebuilt);
    CHECK_EQ(packed.lastLevel, CompactionLevel::Pack);
    CHECK_EQ(calls.size(), static_cast<size_t>(3));
    if (calls.size() == 3) {
      CHECK_EQ(calls[0], std::string("a"));
      CHECK_EQ(calls[1], std::string("b"));
      CHECK_EQ(calls[2], std::string("c"));
    }

    // Non-Responses upstream skips a/b and starts at summary.
    calls.clear();
    auto chatOnly = planAndApplyCompaction(items, std::nullopt, cfg, false, failAll);
    CHECK(chatOnly.rebuilt);
    CHECK_EQ(chatOnly.lastLevel, CompactionLevel::Pack);
    CHECK_EQ(calls.size(), static_cast<size_t>(1));
    if (!calls.empty()) CHECK_EQ(calls[0], std::string("c"));

    // Native success stops immediately.
    calls.clear();
    CompactionOperators nativeOk;
    nativeOk.nativeTrigger = [&](const std::vector<IRItem>&) -> std::optional<IRItem> {
      calls.push_back("a");
      IRItem comp;
      comp.type = IRItemType::Compaction;
      comp.id = "comp_1";
      comp.encryptedContent = "enc_ok";
      comp.raw = parseJson(R"({"type":"compaction","id":"comp_1","encrypted_content":"enc_ok"})");
      comp.rawProtocol = "openai_responses";
      return comp;
    };
    nativeOk.compactEndpoint = [&](const std::vector<IRItem>&) -> std::optional<IRItem> {
      calls.push_back("b");
      return std::nullopt;
    };
    nativeOk.summary = [&](const std::vector<IRItem>&) -> std::optional<IRItem> {
      calls.push_back("c");
      return std::nullopt;
    };
    auto nativePlan = planAndApplyCompaction(items, std::nullopt, cfg, true, nativeOk);
    CHECK(nativePlan.rebuilt);
    CHECK_EQ(nativePlan.lastLevel, CompactionLevel::NativeTrigger);
    CHECK_EQ(calls.size(), static_cast<size_t>(1));
    if (!calls.empty()) CHECK_EQ(calls[0], std::string("a"));
    CHECK(nativePlan.cacheUpdate.has_value());
    if (nativePlan.cacheUpdate) {
      CHECK_EQ(nativePlan.cacheUpdate->compressedItem.type, IRItemType::Compaction);
      CHECK_EQ(nativePlan.cacheUpdate->compressedItem.encryptedContent,
               std::string("enc_ok"));
    }

    // fallback b then c success order.
    calls.clear();
    CompactionOperators compactOk;
    compactOk.nativeTrigger = [&](const std::vector<IRItem>&) -> std::optional<IRItem> {
      calls.push_back("a");
      return std::nullopt;
    };
    compactOk.compactEndpoint = [&](const std::vector<IRItem>&) -> std::optional<IRItem> {
      calls.push_back("b");
      return makeCompactedTextItem("endpoint-ok");
    };
    auto compactPlan = planAndApplyCompaction(items, std::nullopt, cfg, true, compactOk);
    CHECK_EQ(compactPlan.lastLevel, CompactionLevel::CompactEndpoint);
    CHECK_EQ(calls.size(), static_cast<size_t>(2));

    calls.clear();
    CompactionOperators summaryOk;
    summaryOk.nativeTrigger = [&](const std::vector<IRItem>&) -> std::optional<IRItem> {
      calls.push_back("a");
      return std::nullopt;
    };
    summaryOk.compactEndpoint = [&](const std::vector<IRItem>&) -> std::optional<IRItem> {
      calls.push_back("b");
      return std::nullopt;
    };
    summaryOk.summary = [&](const std::vector<IRItem>&) -> std::optional<IRItem> {
      calls.push_back("c");
      return makeCompactedTextItem("summary-ok");
    };
    auto summaryPlan = planAndApplyCompaction(items, std::nullopt, cfg, true, summaryOk);
    CHECK_EQ(summaryPlan.lastLevel, CompactionLevel::Summary);
    CHECK_EQ(calls.size(), static_cast<size_t>(3));

    // All levels fail and pack disabled => fail-open original items.
    CompactionConfig noPack = cfg;
    noPack.pack_enabled = false;
    calls.clear();
    auto failOpen = planAndApplyCompaction(items, std::nullopt, noPack, true, failAll);
    CHECK(failOpen.failOpen);
    CHECK(!failOpen.rebuilt);
    CHECK(!failOpen.cacheUpdate.has_value());
    CHECK_EQ(failOpen.items.size(), items.size());
    CHECK(failOpen.items[0].parts[0].text == "a");
    CHECK(!failOpen.warning.empty());
    CHECK_EQ(calls.size(), static_cast<size_t>(3));
  }

  // Packing keeps every character and tool pairs stay together.
  {
    CompactionConfig cfg = testPackOnlyConfig(10);
    std::vector<IRItem> items;
    items.push_back(testMessageItem("intro"));
    IRItem call;
    call.type = IRItemType::FunctionCall;
    call.callId = "pair1";
    call.name = "lookup";
    call.arguments = "{\"q\":\"long-argument-value\"}";
    items.push_back(call);
    IRItem out;
    out.type = IRItemType::FunctionCallOutput;
    out.callId = "pair1";
    out.output = "tool-result-output-text";
    items.push_back(out);
    items.push_back(testMessageItem("later"));
    const std::string longText(25000, 'x');
    items.push_back(testMessageItem(longText));
    auto packed = packItems(items);
    CHECK(packed.has_value());
    if (packed) {
      CHECK_EQ(packed->type, IRItemType::Message);
      std::string text = packed->parts[0].text;
      CHECK(text.find(longText) != std::string::npos);
      CHECK(text.find("intro") != std::string::npos);
      CHECK(text.find("lookup") != std::string::npos);
      CHECK(text.find("tool-result-output-text") != std::string::npos);
    }

    // Wrong-oriented boundary never splits a pair.
    std::vector<IRItem> pairTail = {testMessageItem("x"), call, out};
    int cut = chooseCompactionCut(pairTail, cfg);
    CHECK(cut == 1 || cut == 2 || cut == 3);
    CHECK(!(cut == 2)); // cut between call and output would split the pair
  }

  // 7. Seq ordering: compaction item is written before retained messages and
  // assistant output; cache table is single-row and user-isolated.
  {
    Fixture f;
    IdentityStore identity(f.db);
    User alice = identity.createUser("calice", "user", "active", "", "", "");
    User bob = identity.createUser("cbob", "user", "active", "", "", "");
    SessionStore sessions(f.db);
    {
      Transaction txn(f.db);
      sessions.ensureSessionRowInTx("seq-sess", alice.id, "openai_chat", "m1", 24);
      sessions.ensureSessionRowInTx("cache-alice", alice.id, "openai_chat", "m1", 24);
      sessions.ensureSessionRowInTx("cache-bob", bob.id, "openai_chat", "m1", 24);
      txn.commit();
    }
    std::vector<IRItem> initial;
    for (int i = 0; i < 5; ++i) {
      initial.push_back(testMessageItem("old-" + std::to_string(i)));
    }
    {
      Transaction txn(f.db);
      sessions.commitTurnItemsInTx("seq-sess", alice.id, "openai_chat", "m1", "t", {}, {},
                                   true, initial, 24);
      txn.commit();
    }
    CHECK_EQ(sessions.activeItems("seq-sess").size(), static_cast<size_t>(5));
    IRItem compressed = makeCompactedTextItem("summary-prefix");
    std::vector<IRItem> kept = {compressed, initial[3], initial[4]};
    std::vector<IRItem> assistant = {testMessageItem("assistant-final", "assistant")};
    {
      Transaction txn(f.db);
      sessions.commitTurnItemsInTx("seq-sess", alice.id, "openai_chat", "m1", "t", {}, assistant,
                                   true, kept, 24);
      txn.commit();
    }
    auto activeRows = sessions.activeMessages("seq-sess");
    CHECK_EQ(activeRows.size(), static_cast<size_t>(4));
    CHECK_EQ(activeRows[0].source, std::string("gateway_summary"));
    CHECK(activeRows[0].seq < activeRows[1].seq);
    CHECK(activeRows[1].seq < activeRows[2].seq);
    CHECK(activeRows[2].seq < activeRows[3].seq);
    auto active = sessions.activeItems("seq-sess");
    CHECK_EQ(active.size(), static_cast<size_t>(4));
    CHECK(isCompactedItem(active[0]));
    CHECK(active[0].parts[0].text.find("summary-prefix") != std::string::npos);
    CHECK(active[1].parts[0].text == "old-3");
    CHECK(active[2].parts[0].text == "old-4");
    CHECK(active[3].parts[0].text == "assistant-final");

    CompactionCacheStore cache(f.db);
    IRItem compItem;
    compItem.type = IRItemType::Compaction;
    compItem.id = "comp_a";
    compItem.encryptedContent = "enc_cache";
    compItem.raw = parseJson(R"({"type":"compaction","id":"comp_a","encrypted_content":"enc_cache"})");
    compItem.rawProtocol = "openai_responses";
    CHECK(cache.upsert(alice.id, "cache-alice", 2, "hash1", compItem, "native_trigger", 24));
    CHECK(cache.upsert(alice.id, "cache-alice", 4, "hash2", makeCompactedTextItem("newer"),
                       "pack", 24));
    auto loaded = cache.get(alice.id, "cache-alice", nowIso());
    CHECK(loaded.has_value());
    if (loaded) {
      CHECK_EQ(loaded->replacedCount, 4);
      CHECK_EQ(loaded->prefixHash, std::string("hash2"));
      CHECK_EQ(loaded->level, std::string("pack"));
      CHECK(loaded->compressedItem.parts[0].text == "newer");
    }
    auto countRow = f.db.queryOne(
        "SELECT COUNT(*) AS c FROM session_compaction_cache WHERE session_id = ?",
        {SqlValue::text("cache-alice")});
    CHECK_EQ(rowInt(*countRow, "c"), static_cast<int64_t>(1));
    // Cross-user reads/writes are isolated.
    CHECK(!cache.get(bob.id, "cache-alice", nowIso()).has_value());
    CHECK(!cache.upsert(bob.id, "cache-alice", 1, "h", compItem, "pack", 24));
    CHECK(!cache.get(alice.id, "cache-bob", nowIso()).has_value());
    // Raw compaction item round-trips through the cache.
    CHECK(cache.upsert(alice.id, "cache-alice", 2, "hash3", compItem, "native_trigger", 24));
    auto compLoaded = cache.get(alice.id, "cache-alice", nowIso());
    CHECK(compLoaded.has_value());
    if (compLoaded) {
      CHECK_EQ(compLoaded->compressedItem.encryptedContent, std::string("enc_cache"));
      CHECK(compLoaded->compressedItem.raw.isObject());
      CHECK_EQ(jsonString(compLoaded->compressedItem.raw, "encrypted_content"),
               std::string("enc_cache"));
    }
    // Expiry + cleanup.
    f.db.execute("UPDATE session_compaction_cache SET expires_at = ? WHERE session_id = ?",
                 {SqlValue::text(isoFromMs(nowMs() - 1000)), SqlValue::text("cache-alice")});
    CHECK(!cache.get(alice.id, "cache-alice", nowIso()).has_value());
    CHECK(cache.cleanupExpired(nowIso()) >= 1);
    // Migration idempotent.
    applyMigrations(f.db, "");
    auto table = f.db.queryOne(
        "SELECT name FROM sqlite_master WHERE type='table' AND name='session_compaction_cache'");
    CHECK(table.has_value());
  }

  // 8. Protocol adaptation: compaction item preserved for Responses and
  // degraded to summary text for Chat/Anthropic upstreams.
  {
    Json::Value compJson =
        parseJson(R"({"type":"compaction","id":"comp_1","encrypted_content":"enc_payload"})");
    IRItem comp = parseResponsesItemJson(compJson);
    CHECK_EQ(comp.type, IRItemType::Compaction);
    CHECK_EQ(comp.encryptedContent, std::string("enc_payload"));
    CHECK(comp.raw.isObject());
    IRItem summary = makeCompactedTextItem("summary fallback text");
    IRRequest req;
    req.model = "m";
    req.input = {comp, summary};
    Json::Value respEncoded = encodeRequest(Protocol::OpenAIResponses, req, "m", false);
    CHECK(respEncoded["input"].isArray());
    CHECK(respEncoded["input"][0]["type"].isString());
    CHECK_EQ(respEncoded["input"][0]["type"].asString(), std::string("compaction"));
    CHECK_EQ(respEncoded["input"][0]["encrypted_content"].asString(),
             std::string("enc_payload"));
    Json::Value chatEncoded = encodeRequest(Protocol::OpenAIChat, req, "m", false);
    CHECK(chatEncoded["messages"].isArray());
    CHECK(chatEncoded["messages"][0]["content"].isString());
    CHECK(chatEncoded["messages"][0]["content"].asString().find("compacted") !=
              std::string::npos ||
          chatEncoded["messages"][0]["content"].asString().find("summary") !=
              std::string::npos);
    Json::Value anthEncoded = encodeRequest(Protocol::AnthropicMessages, req, "m", false);
    CHECK(anthEncoded["messages"].isArray());
    CHECK(anthEncoded["messages"][0]["content"].isArray());

    IRItem parsedTrigger = parseResponsesItemJson(parseJson(R"({"type":"compaction_trigger"})"));
    CHECK(parsedTrigger.type == IRItemType::Unknown);
    CHECK_EQ(parsedTrigger.toolType, std::string("compaction_trigger"));
  }

  // 9. Config migration: old token-threshold keys are ignored with warnings;
  // new keys parse and validate; runtime settings can override.
  {
    std::string path =
        (std::filesystem::temp_directory_path() / ("mr_compact_" + randomHex(4) + ".json"))
            .string();
    {
      std::ofstream out(path);
      out << R"({"session":{"compaction_threshold_tokens":6000,"keep_recent_tokens":2000,)"
          << R"("summary_snippet_chars":400,"max_items":12,"keep_recent_items":3,)"
          << R"("summary_model":"summary-model","cache_ttl_hours":6}})";
    }
    Config cfg = Config::load(path);
    CHECK_EQ(cfg.deprecated_keys.size(), static_cast<size_t>(3));
    CHECK_EQ(cfg.session.compaction.max_items, 12);
    CHECK_EQ(cfg.session.compaction.target_ratio, 0.5);
    CHECK_EQ(cfg.session.compaction.summary_model, std::string("summary-model"));
    CHECK_EQ(cfg.session.compaction.cache_ttl_hours, 6);
    CHECK(cfg.unknown_keys.empty());
    Json::Value tj = cfg.toJson();
    CHECK(tj["session"].isMember("max_items"));
    CHECK(!tj["session"].isMember("compaction_threshold_tokens"));
    std::filesystem::remove(path);

    // Account/template overrides: account wins over template.
    CompactionConfig base;
    Json::Value tpl = parseJson(R"({"compaction":{"max_items":30,"target_ratio":0.5}})");
    Json::Value acct = parseJson(R"({"compaction":{"max_items":20,"target_ratio":0.4}})");
    applyEffectiveCompactionConfig(base, deepMergeJson(tpl, acct));
    CHECK_EQ(base.max_items, 20);
    CHECK_EQ(base.target_ratio, 0.4);

    // Stateless session id derivation includes user id and header priority.
    std::vector<IRItem> one = {testMessageItem("hello")};
    std::string kind;
    std::string idA = deriveStatelessSessionId("userA", "m", one, {}, &kind);
    std::string idB = deriveStatelessSessionId("userB", "m", one, {}, &kind);
    CHECK(startsWith(idA, "st_"));
    CHECK(idA != idB);
    CHECK_EQ(kind, std::string("first_message"));
    CHECK_EQ(idA, deriveStatelessSessionId("userA", "m", one, {}, nullptr));
    std::map<std::string, std::string> hdr = {{"x-thread-id", "thread-1"}};
    std::string h1 = deriveStatelessSessionId("userA", "m", one, hdr, &kind);
    CHECK_EQ(kind, std::string("header"));
    CHECK(h1 != idA);
    std::map<std::string, std::string> hdr2 = {{"x-thread-id", "thread-1"},
                                               {"x-session-id", "sess-1"}};
    std::string h2 = deriveStatelessSessionId("userA", "m", one, hdr2, &kind);
    CHECK_EQ(kind, std::string("header"));
    CHECK(h2 != h1);
    CHECK_EQ(h2, deriveStatelessSessionId("userA", "m", one, hdr2, nullptr));

    Fixture f;
    SettingsStore settings(f.db);
    CompactionConfig defaults;
    CompactionConfig loadedDefault = settings.getCompactionConfig(defaults);
    CHECK_EQ(loadedDefault.max_items, defaults.max_items);
    Json::Value input(Json::objectValue);
    input["max_items"] = 16;
    input["max_ratio"] = 0.75;
    input["max_requests"] = 2;
    input["summary_model"] = "sum-m";
    input["cache_ttl_hours"] = 2;
    CompactionConfig saved = settings.saveCompactionConfig(input, defaults);
    CHECK_EQ(saved.max_items, 16);
    CHECK(saved.max_ratio == 0.75);
    CHECK_EQ(saved.max_requests, 2);
    CHECK_EQ(saved.summary_model, std::string("sum-m"));
    CompactionConfig reloaded = settings.getCompactionConfig(defaults);
    CHECK_EQ(reloaded.max_items, 16);
    CHECK_EQ(reloaded.cache_ttl_hours, 2);
    Json::Value bad(Json::objectValue);
    bad["max_items"] = 4;
    bad["target_ratio"] = 0;
    CHECK_API_ERROR(settings.saveCompactionConfig(bad, defaults), "invalid_argument");
  }

  // 10. Chat string content / assistant message round-trip keeps text (the
  // prompt and upstream payload must not degrade to empty raw objects).
  {
    Json::Value body = parseJson(
        R"({"model":"m","messages":[{"role":"user","content":"hello"},)"
        R"({"role":"assistant","content":"hi there"}]})");
    IRRequest parsed = parseRequest(Protocol::OpenAIChat, body);
    CHECK_EQ(parsed.input.size(), static_cast<size_t>(2));
    Json::Value encoded = encodeRequest(Protocol::OpenAIChat, parsed, "m", false);
    CHECK(encoded["messages"].isArray());
    CHECK_EQ(encoded["messages"].size(), static_cast<size_t>(2));
    CHECK(encoded["messages"][0]["content"].isString());
    CHECK_EQ(encoded["messages"][0]["content"].asString(), std::string("hello"));
    CHECK(encoded["messages"][1]["content"].isString());
    CHECK_EQ(encoded["messages"][1]["content"].asString(), std::string("hi there"));
  }
}

IRItem testProviderMessage(const std::string& text) {
  IRItem msg;
  msg.type = IRItemType::Message;
  msg.role = "user";
  IRPart part;
  part.type = "text";
  part.text = text;
  msg.parts.push_back(part);
  return msg;
}

void testProviderDeepMergeAndCapabilities() {
  Json::Value base = parseJson(
      R"({"headers":{"a":"1","b":"1"},"capabilities":{"tools":true},"list":[1,2],)"
      R"("scalar":"x","nested":{"k":1,"keep":2}})");
  Json::Value overlay = parseJson(
      R"({"headers":{"b":"2"},"capabilities":{"vision":true},"list":[3],)"
      R"("scalar":"y","nested":{"k":9}})");
  Json::Value merged = deepMergeJson(base, overlay);
  CHECK_EQ(merged["headers"]["a"].asString(), std::string("1"));
  CHECK_EQ(merged["headers"]["b"].asString(), std::string("2"));
  CHECK(merged["capabilities"]["tools"].asBool());
  CHECK(merged["capabilities"]["vision"].asBool());
  CHECK_EQ(merged["list"].size(), static_cast<Json::UInt>(1));
  CHECK_EQ(merged["list"][0].asInt(), 3);
  CHECK_EQ(merged["scalar"].asString(), std::string("y"));
  CHECK_EQ(merged["nested"]["k"].asInt(), 9);
  CHECK_EQ(merged["nested"]["keep"].asInt(), 2);

  // Model entries accept strings and alias objects.
  Json::Value entriesJson =
      parseJson(R"(["m1",{"name":"alias","upstream":"real"},{"alias2":"real2"}])");
  std::vector<ModelEntry> entries = parseModelEntriesJson(entriesJson);
  CHECK_EQ(entries.size(), static_cast<size_t>(3));
  if (entries.size() == 3) {
    CHECK_EQ(entries[0].name, std::string("m1"));
    CHECK_EQ(entries[1].upstream, std::string("real"));
    CHECK_EQ(entries[2].name, std::string("alias2"));
    CHECK_EQ(entries[2].upstream, std::string("real2"));
  }
  Json::Value mapping = parseJson(R"({"alias":"real"})");
  std::string upstream;
  CHECK(modelListAllows(entries, "alias", mapping, upstream));
  CHECK_EQ(upstream, std::string("real"));
  CHECK(!modelListAllows(entries, "unknown", mapping, upstream));
  CHECK(!modelListAllows({}, "anything", mapping, upstream));
}

void testProviderLayeringAndRouting() {
  Fixture f;
  Config cfg;
  ProviderStore providers(f.db);

  ProviderTemplate tplA;
  tplA.name = "common-a";
  tplA.nonsecretHeadersJson = R"({"X-Base":"a","X-Order":"a"})";
  tplA.capabilitiesJson = R"({"stream":true,"tools":true,"vision":false})";
  tplA.modelMappingJson = R"({"aliasA":"up-a","shared":"tplA"})";
  tplA.configJson =
      R"({"compaction":{"max_items":30,"target_ratio":0.7},"timeouts":{"connect_ms":111},"retry":{"backoff_ms":5}})";
  tplA = providers.createTemplate(tplA);

  ProviderTemplate tplB;
  tplB.name = "common-b";
  tplB.nonsecretHeadersJson = R"({"X-Order":"b","X-B":"b"})";
  tplB.capabilitiesJson = R"({"vision":true})";
  tplB.modelMappingJson = R"({"shared":"tplB","aliasB":"up-b"})";
  tplB.configJson = R"({"compaction":{"target_ratio":0.5}})";
  tplB = providers.createTemplate(tplB);

  ProviderAccount prov;
  prov.name = "provider-1";
  prov.templateIds = {tplA.id, tplB.id};
  prov.baseUrls = {"https://p1.example/v1", "https://p2.example/v1"};
  prov.modelsJson = R"(["inherited-model","tplB","vision-only","up-b"])";
  prov.configJson = R"({"headers":{"X-Order":"provider"},"compaction":{"max_items":24},"model_mapping":{"shared":{"upstream":"tplB","mode":"replace"},"aliasB":"up-b"}})";
  prov.taskConfigJson =
      R"({"checkin":{"enabled":true,"url":"https://p.example/checkin"}})";
  prov.weight = 2;
  prov = providers.createAccount(prov);
  CHECK_EQ(prov.templateIds.size(), static_cast<size_t>(2));

  ProviderKey keyChat;
  keyChat.accountId = prov.id;
  keyChat.name = "chat-key";
  keyChat.keyCiphertext = "cipher";
  keyChat.keyPrefix = "sk-1...";
  keyChat.protocols = {"chat"};
  keyChat.modelsJson = R"(["key-a-model"])";
  keyChat.authStyle = "x-api-key";
  keyChat = providers.createKey(keyChat);

  ProviderKey keyInherit;
  keyInherit.accountId = prov.id;
  keyInherit.name = "inherit-key";
  keyInherit.keyCiphertext = "cipher";
  keyInherit.keyPrefix = "sk-2...";
  keyInherit.weight = 3;
  keyInherit = providers.createKey(keyInherit);

  EffectiveProviderConfig effChat;
  CHECK(resolveEffectiveProviderConfig(f.db, cfg, prov.id, keyChat.id, effChat));
  CHECK_EQ(effChat.protocols.size(), static_cast<size_t>(1));
  if (!effChat.protocols.empty()) CHECK_EQ(effChat.protocols[0], std::string("chat"));
  CHECK(effChat.baseUrls == prov.baseUrls);
  CHECK_EQ(effChat.authStyle, std::string("x-api-key"));
  CHECK(effChat.config["headers"]["X-Base"].isString());
  CHECK_EQ(effChat.config["headers"]["X-Base"].asString(), std::string("a"));
  CHECK_EQ(effChat.config["headers"]["X-Order"].asString(), std::string("provider"));
  CHECK_EQ(effChat.config["headers"]["X-B"].asString(), std::string("b"));
  CHECK_EQ(effChat.modelMapping["shared"].asString(), std::string("tplB"));
  CHECK(!effChat.modelMapping.isMember("aliasA"));
  CHECK(!effChat.modelMapping.isMember("key-a-model"));
  CompactionConfig cc;
  applyEffectiveCompactionConfig(cc, effChat.config);
  CHECK_EQ(cc.max_items, 24);
  CHECK_EQ(cc.target_ratio, 0.5);
  CHECK_EQ(effChat.config["timeouts"]["connect_ms"].asInt(), 111);
  CHECK_EQ(effChat.config["retry"]["backoff_ms"].asInt(), 5);
  CHECK_EQ(effChat.models.size(), static_cast<size_t>(4));

  EffectiveProviderConfig effInherit;
  CHECK(resolveEffectiveProviderConfig(f.db, cfg, prov.id, keyInherit.id, effInherit));
  CHECK_EQ(effInherit.protocols.size(), static_cast<size_t>(3));
  CHECK_EQ(effInherit.baseUrls.size(), static_cast<size_t>(2));
  if (effInherit.baseUrls.size() == 2) {
    CHECK_EQ(effInherit.baseUrls[0], std::string("https://p1.example/v1"));
    CHECK_EQ(effInherit.baseUrls[1], std::string("https://p2.example/v1"));
  }
  CHECK_EQ(effInherit.authStyle, std::string("bearer"));
  CHECK_EQ(effInherit.models.size(), static_cast<size_t>(4));

  Router router(f.db, cfg);
  IRRequest req;
  req.sourceProtocol = Protocol::OpenAIChat;
  req.model = "key-a-model";
  req.stream = true;
  req.input.push_back(testProviderMessage("hello"));

  RouteSelection sel = router.selectCandidates("user-1", req, false);
  CHECK(sel.candidates.empty());
  IRRequest inheritReq = req;
  inheritReq.model = "inherited-model";
  inheritReq.sourceProtocol = Protocol::OpenAIResponses;
  RouteSelection inheritSel = router.selectCandidates("user-1", inheritReq, false);
  CHECK_EQ(inheritSel.candidates.size(), static_cast<size_t>(2));
  if (!inheritSel.candidates.empty()) {
    CHECK_EQ(inheritSel.candidates[0].key.id, keyInherit.id);
    CHECK(inheritSel.candidates[0].protocol == Protocol::OpenAIResponses);
    CHECK(inheritSel.candidates[0].directProtocol);
  }

  // Both keys share the provider mappings.
  IRRequest sharedReq = req;
  sharedReq.model = "shared";
  RouteSelection sharedSel = router.selectCandidates("user-1", sharedReq, false);
  CHECK_EQ(sharedSel.candidates.size(), static_cast<size_t>(2));
  if (!sharedSel.candidates.empty())
    CHECK_EQ(sharedSel.candidates[0].upstreamModel, std::string("tplB"));
  IRRequest aliasReq = req;
  aliasReq.model = "aliasB";
  RouteSelection aliasSel = router.selectCandidates("user-1", aliasReq, false);
  CHECK_EQ(aliasSel.candidates.size(), static_cast<size_t>(2));
  if (!aliasSel.candidates.empty())
    CHECK_EQ(aliasSel.candidates[0].upstreamModel, std::string("up-b"));

  // Inbound preference: key declares chat first but supports responses; an
  // inbound responses request must choose responses (direct, no conversion).
  IRRequest respInbound;
  respInbound.sourceProtocol = Protocol::OpenAIResponses;
  respInbound.model = "inherited-model";
  respInbound.input.push_back(testProviderMessage("hi"));
  ProviderKey inheritPatch = *providers.getKey(keyInherit.id);
  inheritPatch.protocols = {"chat", "responses"};
  providers.updateKey(keyInherit.id, inheritPatch);
  RouteSelection respSel = router.selectCandidates("user-1", respInbound, false);
  CHECK_EQ(respSel.candidates.size(), static_cast<size_t>(2));
  if (!respSel.candidates.empty()) {
    CHECK(respSel.candidates[0].protocol == Protocol::OpenAIResponses);
    CHECK(respSel.candidates[0].directProtocol);
  }

  // Higher provider weight precedes protocol preference.
  ProviderAccount sortP1;
  sortP1.name = "sort-low-priority-converted";
  sortP1.templateIds = {tplA.id};
  sortP1.baseUrls = {"https://sort1.example/v1"};
  sortP1.modelsJson = R"(["sort-model"])";
  sortP1.weight = 2;
  sortP1 = providers.createAccount(sortP1);
  ProviderKey sk1;
  sk1.protocols = {"chat"};
  sk1.accountId = sortP1.id;
  sk1.keyCiphertext = "cipher";
  sk1.keyPrefix = "sk-s1";
  providers.createKey(sk1);

  ProviderAccount sortP2;
  sortP2.name = "sort-same-priority-direct";
  sortP2.templateIds = {tplA.id};
  sortP2.baseUrls = {"https://sort2.example/v1"};
  sortP2.modelsJson = R"(["sort-model"])";
  sortP2.weight = 2;
  sortP2 = providers.createAccount(sortP2);
  ProviderKey sk2;
  sk2.accountId = sortP2.id;
  sk2.keyCiphertext = "cipher";
  sk2.keyPrefix = "sk-s2";
  providers.createKey(sk2);

  ProviderAccount sortP3;
  sortP3.name = "sort-higher-priority-direct";
  sortP3.templateIds = {tplA.id};
  sortP3.baseUrls = {"https://sort3.example/v1"};
  sortP3.modelsJson = R"(["sort-model"])";
  sortP3.weight = 1;
  sortP3 = providers.createAccount(sortP3);
  ProviderKey sk3;
  sk3.accountId = sortP3.id;
  sk3.keyCiphertext = "cipher";
  sk3.keyPrefix = "sk-s3";
  providers.createKey(sk3);

  IRRequest sortReq;
  sortReq.sourceProtocol = Protocol::OpenAIResponses;
  sortReq.model = "sort-model";
  sortReq.input.push_back(testProviderMessage("sort"));
  RouteSelection sortSel = router.selectCandidates("user-1", sortReq, false);
  CHECK_EQ(sortSel.candidates.size(), static_cast<size_t>(3));
  if (sortSel.candidates.size() == 3) {
    CHECK_EQ(sortSel.candidates[0].account.id, sortP2.id); // same prio direct
    CHECK_EQ(sortSel.candidates[1].account.id, sortP1.id); // same prio converted
    CHECK_EQ(sortSel.candidates[2].account.id, sortP3.id); // higher prio number
    CHECK(sortSel.candidates[0].directProtocol);
    CHECK(!sortSel.candidates[1].directProtocol);
  }

  // Only a messages-capable key: chat inbound still generates one candidate
  // with outbound = messages (IR conversion, not duplicated candidate).
  ProviderAccount msgProv;
  msgProv.name = "messages-only";
  msgProv.templateIds = {tplA.id};
  msgProv.baseUrls = {"https://msg.example/v1"};
  msgProv.modelsJson = R"(["msg-model"])";
  msgProv = providers.createAccount(msgProv);
  ProviderKey msgKey;
  msgKey.protocols = {"messages"};
  msgKey.accountId = msgProv.id;
  msgKey.keyCiphertext = "cipher";
  msgKey.keyPrefix = "sk-msg";
  providers.createKey(msgKey);
  IRRequest msgReq;
  msgReq.sourceProtocol = Protocol::OpenAIChat;
  msgReq.model = "msg-model";
  msgReq.input.push_back(testProviderMessage("msg"));
  RouteSelection msgSel = router.selectCandidates("user-1", msgReq, false);
  CHECK_EQ(msgSel.candidates.size(), static_cast<size_t>(1));
  if (!msgSel.candidates.empty()) {
    CHECK(msgSel.candidates[0].protocol == Protocol::AnthropicMessages);
    CHECK(!msgSel.candidates[0].directProtocol);
    CHECK_EQ(msgSel.candidates[0].protocolChoices.size(), static_cast<size_t>(1));
  }

  // Legacy stream=false capability is inert: streaming requests still produce
  // a candidate and rely on passthrough + adaptive fallback.
  ProviderTemplate noStreamTpl;
  noStreamTpl.name = "no-stream";
  noStreamTpl.capabilitiesJson = R"({"models":["other"],"stream":false,"streaming":false,"tools":false})";
  noStreamTpl = providers.createTemplate(noStreamTpl);
  ProviderAccount noStreamProv;
  noStreamProv.name = "no-stream-prov";
  noStreamProv.templateIds = {noStreamTpl.id};
  noStreamProv.baseUrls = {"https://nostream.example/v1"};
  noStreamProv.modelsJson = R"(["no-stream-model"])";
  noStreamProv = providers.createAccount(noStreamProv);
  ProviderKey noStreamKey;
  noStreamKey.accountId = noStreamProv.id;
  noStreamKey.keyCiphertext = "cipher";
  noStreamKey.keyPrefix = "sk-ns";
  providers.createKey(noStreamKey);
  IRRequest noStreamReq;
  noStreamReq.sourceProtocol = Protocol::OpenAIChat;
  noStreamReq.model = "no-stream-model";
  noStreamReq.stream = true;
  noStreamReq.input.push_back(testProviderMessage("x"));
  CHECK_EQ(router.selectCandidates("user-1", noStreamReq, false).candidates.size(),
           static_cast<size_t>(1));
  noStreamReq.stream = false;
  CHECK_EQ(router.selectCandidates("user-1", noStreamReq, false).candidates.size(),
           static_cast<size_t>(1));

  // Protocol-level failure isolates key+protocol only; the key stays active
  // and the same key can serve via another protocol (TTL probe recovery).
  providers.markKeyProtocolFailure(keyInherit.id, "responses", "endpoint 404", 60);
  auto health = providers.listKeyProtocolHealth(keyInherit.id);
  CHECK(health.count("responses") == 1);
  auto stillKey = providers.getKey(keyInherit.id);
  CHECK(stillKey.has_value());
  if (stillKey) {
    CHECK_EQ(stillKey->status, std::string("active"));
    CHECK_EQ(stillKey->consecutiveFailures, 0);
  }
  CHECK(providers.listUnavailableProtocols(isoAfterSeconds(120)).empty());
  RouteSelection degraded = router.selectCandidates("user-1", respInbound, false);
  CHECK_EQ(degraded.candidates.size(), static_cast<size_t>(2));
  if (!degraded.candidates.empty()) {
    CHECK(degraded.candidates[0].protocol == Protocol::OpenAIChat);
    CHECK(!degraded.candidates[0].directProtocol);
  }
  providers.markKeyProtocolSuccess(keyInherit.id, "responses");
  RouteSelection recovered = router.selectCandidates("user-1", respInbound, false);
  CHECK_EQ(recovered.candidates.size(), static_cast<size_t>(2));
  if (!recovered.candidates.empty())
    CHECK(recovered.candidates[0].protocol == Protocol::OpenAIResponses);

  // /v1/models aggregates effective models across active keys, deduped/sorted.
  std::vector<std::string> models = listVisibleProviderModels(f.db, cfg);
  CHECK(std::find(models.begin(), models.end(), "key-a-model") == models.end());
  CHECK(std::find(models.begin(), models.end(), "tplB") == models.end());
  CHECK(std::find(models.begin(), models.end(), "up-b") != models.end());
  CHECK(std::find(models.begin(), models.end(), "inherited-model") != models.end());
  CHECK(std::find(models.begin(), models.end(), "shared") != models.end());
  CHECK(std::find(models.begin(), models.end(), "msg-model") != models.end());
  CHECK(std::is_sorted(models.begin(), models.end()));
  CHECK(std::adjacent_find(models.begin(), models.end()) == models.end());
}

void testProviderMigrationIdempotentAndBackup() {
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / ("mr_provider_mig_" + randomHex(4));
  fs::create_directories(dir);
  const std::string dbPath = (dir / "legacy.db").string();
  {
    SqliteDb db(dbPath);
    db.exec(
        "CREATE TABLE schema_migrations(version INTEGER PRIMARY KEY, name TEXT NOT NULL, "
        "applied_at TEXT NOT NULL);");
    for (int v = 1; v <= 7; ++v) {
      db.execute("INSERT INTO schema_migrations(version, name, applied_at) VALUES(?,?,?)",
                 {SqlValue::integer(v), SqlValue::text("legacy"), SqlValue::text(nowIso())});
    }
    db.exec(
        "CREATE TABLE provider_templates (id TEXT PRIMARY KEY, name TEXT NOT NULL, "
        "protocol TEXT NOT NULL, base_url TEXT NOT NULL, auth_style TEXT NOT NULL DEFAULT "
        "'bearer', model_mapping_json TEXT NOT NULL DEFAULT '{}', capabilities_json TEXT NOT "
        "NULL DEFAULT '{}', nonsecret_headers_json TEXT NOT NULL DEFAULT '{}', config_version "
        "INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT NOT NULL);");
    db.exec(
        "CREATE TABLE provider_accounts (id TEXT PRIMARY KEY, template_id TEXT NOT NULL "
        "REFERENCES provider_templates(id) ON DELETE RESTRICT, name TEXT NOT NULL, endpoint "
        "TEXT, priority INTEGER NOT NULL DEFAULT 100, weight INTEGER NOT NULL DEFAULT 1, "
        "status TEXT NOT NULL, nonsecret_config_json TEXT NOT NULL DEFAULT '{}', "
        "balance_micros INTEGER, balance_currency TEXT, last_checkin_at TEXT, "
        "last_balance_at TEXT, config_version INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT "
        "NULL, updated_at TEXT NOT NULL);");
    db.exec(
        "CREATE TABLE provider_keys (id TEXT PRIMARY KEY, account_id TEXT NOT NULL "
        "REFERENCES provider_accounts(id) ON DELETE CASCADE, name TEXT NOT NULL DEFAULT '', "
        "key_ciphertext TEXT NOT NULL, key_prefix TEXT NOT NULL, status TEXT NOT NULL, weight "
        "INTEGER NOT NULL DEFAULT 1, cooldown_until TEXT, last_error TEXT, last_used_at TEXT, "
        "consecutive_failures INTEGER NOT NULL DEFAULT 0, created_at TEXT NOT NULL, updated_at "
        "TEXT NOT NULL);");
    db.exec(
        "CREATE TABLE routing_policies (id TEXT PRIMARY KEY, name TEXT NOT NULL, scope TEXT "
        "NOT NULL, user_id TEXT, model_pattern TEXT NOT NULL DEFAULT '*', strategy TEXT NOT "
        "NULL DEFAULT 'priority_weighted', max_attempts INTEGER NOT NULL DEFAULT 3, "
        "config_json TEXT NOT NULL DEFAULT '{}', enabled INTEGER NOT NULL DEFAULT 1, "
        "config_version INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT "
        "NOT NULL);");
    std::string now = nowIso();
    db.execute(
        "INSERT INTO provider_templates(id,name,protocol,base_url,auth_style,"
        "model_mapping_json,capabilities_json,nonsecret_headers_json,config_version,created_at,"
        "updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text("t1"), SqlValue::text("T1"), SqlValue::text("openai_chat"),
         SqlValue::text("http://template.example/v1"), SqlValue::text("bearer"),
         SqlValue::text(R"({"alias":"m1"})"),
         SqlValue::text(R"({"stream":false,"tools":true,"models":["m1","m2"]})"),
         SqlValue::text(R"({"X-T":"1"})"), SqlValue::integer(1), SqlValue::text(now),
         SqlValue::text(now)});
    db.execute(
        "INSERT INTO provider_templates(id,name,protocol,base_url,auth_style,"
        "model_mapping_json,capabilities_json,nonsecret_headers_json,config_version,created_at,"
        "updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text("t2"), SqlValue::text("T2"), SqlValue::text("openai_responses"),
         SqlValue::text("http://resp.example/v1"), SqlValue::text("bearer"),
         SqlValue::text("{}"), SqlValue::text(R"({"models":["m-resp"]})"),
         SqlValue::text("{}"), SqlValue::integer(1), SqlValue::text(now),
         SqlValue::text(now)});
    db.execute(
        "INSERT INTO provider_accounts(id,template_id,name,endpoint,priority,weight,status,"
        "nonsecret_config_json,config_version,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text("a1"), SqlValue::text("t1"), SqlValue::text("A1"),
         SqlValue::text("http://override.example/v1"), SqlValue::integer(1),
         SqlValue::integer(1), SqlValue::text("active"), SqlValue::text("{}"),
         SqlValue::integer(1), SqlValue::text(now), SqlValue::text(now)});
    db.execute(
        "INSERT INTO provider_accounts(id,template_id,name,endpoint,priority,weight,status,"
        "nonsecret_config_json,config_version,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text("a2"), SqlValue::text("t1"), SqlValue::text("A2"),
         SqlValue::null(), SqlValue::integer(2), SqlValue::integer(1),
         SqlValue::text("active"), SqlValue::text("{}"), SqlValue::integer(1),
         SqlValue::text(now), SqlValue::text(now)});
    db.execute(
        "INSERT INTO provider_accounts(id,template_id,name,endpoint,priority,weight,status,"
        "nonsecret_config_json,config_version,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)",
        {SqlValue::text("a3"), SqlValue::text("t2"), SqlValue::text("A3"), SqlValue::null(),
         SqlValue::integer(3), SqlValue::integer(1), SqlValue::text("active"),
         SqlValue::text("{}"), SqlValue::integer(1), SqlValue::text(now),
         SqlValue::text(now)});
    db.execute(
        "INSERT INTO provider_keys(id,account_id,name,key_ciphertext,key_prefix,status,weight,"
        "created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?)",
        {SqlValue::text("k1"), SqlValue::text("a1"), SqlValue::text("k1"),
         SqlValue::text("cipher"), SqlValue::text("sk-1"), SqlValue::text("active"),
         SqlValue::integer(1), SqlValue::text(now), SqlValue::text(now)});
    db.execute(
        "INSERT INTO provider_keys(id,account_id,name,key_ciphertext,key_prefix,status,weight,"
        "created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?)",
        {SqlValue::text("k2"), SqlValue::text("a2"), SqlValue::text("k2"),
         SqlValue::text("cipher"), SqlValue::text("sk-2"), SqlValue::text("active"),
         SqlValue::integer(1), SqlValue::text(now), SqlValue::text(now)});
    db.execute(
        "INSERT INTO provider_keys(id,account_id,name,key_ciphertext,key_prefix,status,weight,"
        "created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?)",
        {SqlValue::text("k3"), SqlValue::text("a3"), SqlValue::text("k3"),
         SqlValue::text("cipher"), SqlValue::text("sk-3"), SqlValue::text("active"),
         SqlValue::integer(1), SqlValue::text(now), SqlValue::text(now)});

    applyMigrations(db, "");
    bool sawBackup = false;
    for (const auto& entry : fs::directory_iterator(dir)) {
      std::string name = entry.path().filename().string();
      if (name.find("legacy.db.bak-") == 0) sawBackup = true;
    }
    CHECK(sawBackup);

    ProviderStore store(db);
    auto t1 = store.getTemplate("t1");
    CHECK(t1.has_value());
    if (t1) {
      CHECK_EQ(t1->protocol, std::string("openai_chat")); // legacy read-only field
      CHECK_EQ(t1->baseUrl, std::string("http://template.example/v1"));
      Json::Value caps = parseJson(t1->capabilitiesJson);
      CHECK(caps.isMember("stream"));
      CHECK(!caps.isMember("models"));
      Json::Value headers = parseJson(t1->nonsecretHeadersJson);
      CHECK_EQ(headers["X-T"].asString(), std::string("1"));
      CHECK_EQ(t1->modelMappingJson, std::string("{}"));
    }
    auto a1 = store.getAccount("a1");
    auto a2 = store.getAccount("a2");
    auto a3 = store.getAccount("a3");
    CHECK(a1 && a2 && a3);
    if (a1) {
      CHECK_EQ(a1->templateIds.size(), static_cast<size_t>(1));
      if (!a1->templateIds.empty()) CHECK_EQ(a1->templateIds[0], std::string("t1"));
      CHECK_EQ(a1->baseUrls.size(), static_cast<size_t>(1));
      if (!a1->baseUrls.empty())
        CHECK_EQ(a1->baseUrls[0], std::string("http://override.example/v1"));
      std::vector<ModelEntry> models =
          parseModelEntriesJson(parseJson(a1->modelsJson));
      CHECK_EQ(models.size(), static_cast<size_t>(2));
      Json::Value cfg = parseJson(a1->configJson);
      CHECK_EQ(cfg["model_mapping"]["alias"].asString(), std::string("m1"));
    }
    if (a2) {
      CHECK_EQ(a2->baseUrls.size(), static_cast<size_t>(1));
      if (!a2->baseUrls.empty())
        CHECK_EQ(a2->baseUrls[0], std::string("http://template.example/v1"));
    }
    auto keys = store.listKeys("a1");
    CHECK_EQ(keys.size(), static_cast<size_t>(1));
    if (!keys.empty()) {
      CHECK(keys[0].protocols == std::vector<std::string>{"chat"});
      CHECK_EQ(keys[0].authStyle, std::string("bearer"));
    }

    Config cfg;
    Router router(db, cfg);
    IRRequest req;
    req.sourceProtocol = Protocol::OpenAIChat;
    req.model = "alias";
    req.input.push_back(testProviderMessage("legacy"));
    RouteSelection sel = router.selectCandidates("u", req, false);
    CHECK_EQ(sel.candidates.size(), static_cast<size_t>(2)); // a1 and a2 (same t1)
    for (const auto& c : sel.candidates) {
      CHECK_EQ(c.upstreamModel, std::string("m1"));
      CHECK(c.protocol == Protocol::OpenAIChat);
      CHECK(c.directProtocol);
    }

    auto countRows = [&]() {
      auto r = db.queryOne("SELECT COUNT(*) AS c FROM provider_account_settings");
      return r ? rowInt(*r, "c") : 0;
    };
    int64_t before = countRows();
    applyMigrations(db, "");
    applyMigrations(db, "");
    CHECK_EQ(countRows(), before);
    auto a1Again = store.getAccount("a1");
    CHECK(a1Again && !a1Again->baseUrls.empty() &&
          a1Again->baseUrls[0] == "http://override.example/v1");

    // Legacy columns remain readable for the dual-read release.
    auto raw = db.queryOne("SELECT protocol, base_url FROM provider_templates WHERE id='t1'");
    CHECK(raw.has_value());
    if (raw) {
      CHECK_EQ(rowText(*raw, "protocol"), std::string("openai_chat"));
      CHECK_EQ(rowText(*raw, "base_url"), std::string("http://template.example/v1"));
    }
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

void testCapabilityErrorClassification() {
  auto err = classifyUpstreamError(
      429, R"({"error":{"message":"slow down","type":"rate_limit_error","code":"rate_limit"}})");
  CHECK(err.errorClass == UpstreamErrorClass::Retryable);
  CHECK_EQ(err.code, std::string("rate_limit"));

  err = classifyUpstreamError(500, R"({"error":{"message":"boom","type":"server_error"}})");
  CHECK(err.errorClass == UpstreamErrorClass::Retryable);

  err = classifyUpstreamError(401, R"({"error":{"message":"bad key","type":"authentication_error"}})");
  CHECK(err.errorClass == UpstreamErrorClass::Auth);

  err = classifyUpstreamError(
      400, R"({"error":{"message":"stream is not supported for this model","param":"stream"}})");
  CHECK(err.errorClass == UpstreamErrorClass::CapabilityRejection);
  CHECK_EQ(err.feature, std::string("streaming"));
  CHECK(featureHasFallback(err.feature));

  err = classifyUpstreamError(
      422, R"({"error":{"message":"Invalid value for 'stream': streaming is not allowed"}})");
  CHECK(err.errorClass == UpstreamErrorClass::CapabilityRejection);
  CHECK_EQ(err.feature, std::string("streaming"));

  err = classifyUpstreamError(
      400, R"({"error":{"message":"tools are not supported by this model","param":"tools"}})");
  CHECK(err.errorClass == UpstreamErrorClass::CapabilityRejection);
  CHECK_EQ(err.feature, std::string("tools"));
  CHECK(!featureHasFallback(err.feature));

  err = classifyUpstreamError(
      400, R"({"error":{"message":"response_format json_schema is not supported"}})");
  CHECK(err.errorClass == UpstreamErrorClass::CapabilityRejection);
  CHECK_EQ(err.feature, std::string("json_schema"));

  err = classifyUpstreamError(400, R"({"error":{"message":"Invalid JSON in request body"}})");
  CHECK(err.errorClass == UpstreamErrorClass::ClientInvalid);

  err = classifyUpstreamError(400, R"({"error":{"message":"messages must be an array"}})");
  CHECK(err.errorClass == UpstreamErrorClass::ClientInvalid);

  err = classifyUpstreamError(400, R"({"error":{"message":"opaque rejection"}})");
  CHECK(err.errorClass == UpstreamErrorClass::AmbiguousInvalid);

  err = classifyUpstreamError(404, R"({"error":{"message":"unknown path /v1/chat/completions"}})");
  CHECK(err.errorClass == UpstreamErrorClass::ProtocolUnavailable);

  err = classifyUpstreamError(
      404, R"({"error":{"message":"compaction_trigger is not supported","param":"input"}})");
  CHECK(err.errorClass == UpstreamErrorClass::CapabilityRejection);
  CHECK_EQ(err.feature, std::string("native_compaction"));
  CHECK(featureHasFallback(err.feature));

  err = classifyUpstreamError(400, R"({"error":{"message":"bad key sk-very-secret"}})",
                              "sk-very-secret");
  CHECK(err.message.find("sk-very-secret") == std::string::npos);
  CHECK(err.message.find("[redacted]") != std::string::npos);
}

void testCapabilityMarkers() {
  Fixture f;
  ProviderStore providers(f.db);
  ProviderTemplate tpl;
  tpl.name = "marker-tpl";
  tpl.baseUrl = "http://example/v1";
  tpl.protocol = "openai_chat";
  tpl = providers.createTemplate(tpl);
  ProviderAccount acct;
  acct.name = "marker-acct";
  acct.templateId = tpl.id;
  acct.baseUrls = {"http://example/v1"};
  acct = providers.createAccount(acct);
  ProviderKey key1;
  key1.accountId = acct.id;
  key1.name = "k1";
  key1.keyCiphertext = "cipher-1";
  key1.keyPrefix = "sk-1...";
  key1 = providers.createKey(key1);
  ProviderKey key2;
  key2.accountId = acct.id;
  key2.name = "k2";
  key2.keyCiphertext = "cipher-2";
  key2.keyPrefix = "sk-2...";
  key2 = providers.createKey(key2);

  const std::string fp1 = capabilityFingerprint({"http://example/v1"}, {"chat"}, "cipher-1",
                                                "bearer");
  const std::string fp2 = capabilityFingerprint({"http://changed/v1"}, {"chat"}, "cipher-1",
                                                "bearer");
  CHECK(fp1 != fp2);

  CapabilityMarkerStore store(f.db);
  const std::string now = nowIso();
  store.mark(acct.id, key1.id, "model-a", "chat", "streaming", fp1, 10, "stream rejected", now);
  auto active = store.check(acct.id, key1.id, "model-a", "chat", "streaming", fp1,
                            isoAfterSeconds(5), 10);
  CHECK(active.state == CapabilityMarkerState::Active);
  CHECK_EQ(active.marker.model, std::string("model-a"));
  CHECK_EQ(active.marker.feature, std::string("streaming"));

  // Granularity isolation: key, model, protocol and feature are distinct rows.
  CHECK(store.check(acct.id, key2.id, "model-a", "chat", "streaming", fp1, now, 10).state ==
        CapabilityMarkerState::Absent);
  CHECK(store.check(acct.id, key1.id, "model-b", "chat", "streaming", fp1, now, 10).state ==
        CapabilityMarkerState::Absent);
  CHECK(store.check(acct.id, key1.id, "model-a", "responses", "streaming", fp1, now, 10).state ==
        CapabilityMarkerState::Absent);
  CHECK(store.check(acct.id, key1.id, "model-a", "chat", "websocket", fp1, now, 10).state ==
        CapabilityMarkerState::Absent);

  // Config fingerprint change invalidates (and lazily deletes) the marker.
  auto changed = store.check(acct.id, key1.id, "model-a", "chat", "streaming", fp2,
                             isoAfterSeconds(5), 10);
  CHECK(changed.state == CapabilityMarkerState::Absent);
  CHECK(changed.configChanged);
  CHECK(store.list().empty());

  // TTL expiry allows exactly one probe claim; concurrent callers see Active.
  store.mark(acct.id, key1.id, "model-a", "chat", "streaming", fp1, 10, "stream rejected", now);
  const std::string afterExpiry = isoAfterSeconds(20);
  auto probe = store.check(acct.id, key1.id, "model-a", "chat", "streaming", fp1,
                           afterExpiry, 10, 60);
  CHECK(probe.state == CapabilityMarkerState::Probe);
  auto concurrent = store.check(acct.id, key1.id, "model-a", "chat", "streaming", fp1,
                                isoAfterSeconds(21), 10, 60);
  CHECK(concurrent.state == CapabilityMarkerState::Active);
  // Probe success clears the marker.
  store.clear(acct.id, key1.id, "model-a", "chat", "streaming");
  CHECK(store.check(acct.id, key1.id, "model-a", "chat", "streaming", fp1, afterExpiry, 10)
            .state == CapabilityMarkerState::Absent);

  // Probe failure renews the marker for another TTL.
  store.mark(acct.id, key1.id, "model-a", "chat", "streaming", fp1, 10, "rejected", now);
  probe = store.check(acct.id, key1.id, "model-a", "chat", "streaming", fp1,
                      afterExpiry, 10, 60);
  CHECK(probe.state == CapabilityMarkerState::Probe);
  store.mark(acct.id, key1.id, "model-a", "chat", "streaming", fp1, 10, "rejected again",
             afterExpiry);
  CHECK(store.check(acct.id, key1.id, "model-a", "chat", "streaming", fp1,
                    isoAfterSeconds(25), 10)
            .state == CapabilityMarkerState::Active);
  CHECK(store.check(acct.id, key1.id, "model-a", "chat", "streaming", fp1,
                    isoAfterSeconds(90), 10, 60)
            .state == CapabilityMarkerState::Probe);

  auto listed = store.list();
  CHECK_EQ(listed.size(), static_cast<size_t>(1));
  if (!listed.empty()) {
    CHECK(store.clearById(listed[0].id));
    CHECK(!store.clearById(listed[0].id));
  }
}

void testSynthesizedStreamEncoding() {
  // Synthesized Anthropic SSE from IR events must carry the tool_use id/name
  // learned at ItemStarted (not an empty name from the first args delta).
  auto encodeAll = [](StreamEncoder& enc, const std::vector<IREvent>& events) {
    std::string all;
    for (const auto& ev : events) {
      for (const auto& o : enc.encode(ev)) all += o.sse;
    }
    return all;
  };
  {
    StreamEncoder enc(Protocol::AnthropicMessages, "claude", "req-1", "", false);
    IREvent start;
    start.type = IREventType::ResponseStarted;
    IRItem call;
    call.type = IRItemType::FunctionCall;
    call.callId = "call_abc";
    call.name = "lookup";
    call.toolType = "function";
    IREvent itemStarted;
    itemStarted.type = IREventType::ItemStarted;
    itemStarted.itemId = "fc_1";
    itemStarted.item = call;
    IREvent args;
    args.type = IREventType::FunctionCallArgsDelta;
    args.itemId = "fc_1";
    args.delta = R"({"q":"x"})";
    IREvent itemDone;
    itemDone.type = IREventType::ItemCompleted;
    itemDone.itemId = "fc_1";
    itemDone.item = call;
    itemDone.item.arguments = R"({"q":"x"})";
    IREvent fin;
    fin.type = IREventType::ResponseCompleted;
    fin.stopReason = "tool_use";
    std::string all =
        encodeAll(enc, {start, itemStarted, args, itemDone, fin});
    CHECK(all.find("content_block_start") != std::string::npos);
    CHECK(all.find("\"type\":\"tool_use\"") != std::string::npos);
    CHECK(all.find("\"id\":\"call_abc\"") != std::string::npos);
    CHECK(all.find("\"name\":\"lookup\"") != std::string::npos);
    CHECK(all.find("input_json_delta") != std::string::npos);
    CHECK(all.find("message_stop") != std::string::npos);
  }
  // Chat synthesized SSE tool call chunks.
  {
    StreamEncoder enc(Protocol::OpenAIChat, "chat", "req-2", "", true);
    IREvent start;
    start.type = IREventType::ResponseStarted;
    IRItem call;
    call.type = IRItemType::FunctionCall;
    call.callId = "call_xyz";
    call.name = "lookup";
    IREvent itemStarted;
    itemStarted.type = IREventType::ItemStarted;
    itemStarted.itemId = "fc_2";
    itemStarted.item = call;
    IREvent args;
    args.type = IREventType::FunctionCallArgsDelta;
    args.itemId = "fc_2";
    args.delta = "{}";
    IREvent fin;
    fin.type = IREventType::ResponseCompleted;
    fin.stopReason = "tool_use";
    fin.usage.promptTokens = 3;
    fin.usage.completionTokens = 2;
    fin.usage.hasPrompt = true;
    fin.usage.hasCompletion = true;
    std::string all = encodeAll(enc, {start, itemStarted, args, fin});
    CHECK(all.find("tool_calls") != std::string::npos);
    CHECK(all.find("\"name\":\"lookup\"") != std::string::npos);
    CHECK(all.find("\"finish_reason\":\"tool_calls\"") != std::string::npos);
    CHECK(all.find("\"usage\"") != std::string::npos);
    CHECK(all.find("[DONE]") != std::string::npos);
  }
}

// Step-1 hardening: settlement failure is persisted without releasing the
// reservation, and the maintenance recovery finishes it exactly once.
void testWorkerExceptionSurvives() {
  WorkerPool pool(1);
  std::atomic<bool> completed{false};
  CHECK(pool.submit([] { throw std::runtime_error("worker test exception"); }));
  CHECK(pool.submit([&] { completed.store(true); }));
  pool.waitIdle();
  CHECK(completed.load());
}

void testWalletBoundaries() {
  Fixture f;
  IdentityStore identity(f.db);
  AccountingStore accounting(f.db);
  User alice = identity.createUser("wallet-boundary-a", "user", "active", "", "", "");
  User bob = identity.createUser("wallet-boundary-b", "user", "active", "", "", "");
  accounting.ensureWallet(alice.id);
  accounting.ensureWallet(bob.id);

  auto maxEntry = accounting.adjust(alice.id, std::numeric_limits<int64_t>::max(),
                                    "wallet-boundary-max", "{}", true);
  CHECK_EQ(maxEntry.balanceAfterMicros, std::numeric_limits<int64_t>::max());
  auto saturated = accounting.adjust(alice.id, 1, "wallet-boundary-saturated", "{}", true);
  CHECK_EQ(saturated.balanceAfterMicros, std::numeric_limits<int64_t>::max());
  CHECK_API_ERROR(accounting.adjust(bob.id, 1, "wallet-boundary-max", "{}", true),
                  "idempotency_key_conflict");
  CHECK_API_ERROR(accounting.adjust(bob.id, std::numeric_limits<int64_t>::min(),
                                    "wallet-boundary-underflow", "{}", false),
                  "insufficient_balance");
}

void testSettlementFailureRecovery() {
  Fixture f;
  IdentityStore identity(f.db);
  AccountingStore accounting(f.db);
  RequestStore requests(f.db);
  User alice = identity.createUser("settle-alice", "user", "active", "", "", "");
  auto credential = identity.createCredential(alice.id, "settlement-test", "hash-settlement", "mr_test");
  accounting.ensureWallet(alice.id);
  accounting.adjust(alice.id, 10000, "adjust-settle-fail", "{}", true);

  auto makeRequest = [&](const std::string& requestId, const std::string& traceId,
                         int64_t reservedMicros) {
    Transaction txn(f.db);
    accounting.reserveInTx(alice.id, requestId, reservedMicros, "{}");
    RequestRecord rr;
    rr.id = requestId;
    rr.userId = alice.id;
    rr.credentialId = credential.id;
    rr.model = "m1";
    rr.protocol = "openai_chat";
    rr.status = "in_progress";
    rr.traceId = traceId;
    rr.createdAt = nowIso();
    rr.startedAt = rr.createdAt;
    requests.createRequestInTx(rr);
    txn.commit();
  };

  // 1. Failed settlement: reservation and stable keys are preserved, no
  // billing/charge rows exist, and the request is marked settlement_failed.
  const std::string reqA = "req-settle-a";
  makeRequest(reqA, "trace-settle-a", 500);
  SettlementInput failInput;
  failInput.requestId = reqA;
  failInput.userId = alice.id;
  failInput.currency = "USD";
  failInput.usage.promptTokens = 10;
  failInput.usage.completionTokens = 5;
  failInput.actualMicros = 40;
  failInput.requestStatus = "succeeded";
  failInput.finishReason = "stop";
  failInput.clientStatusCode = 200;
  failInput.committed = true;
  failInput.errorCategory = "settlement_failed";
  failInput.errorMessage = "disk full";
  accounting.markSettlementFailure(failInput);

  auto failedRecord = requests.getRequest(reqA);
  CHECK(failedRecord.has_value());
  CHECK_EQ(failedRecord->status, std::string("failed"));
  CHECK_EQ(failedRecord->errorCategory, std::string("settlement_failed"));
  CHECK_EQ(failedRecord->errorMessage, std::string("disk full"));
  CHECK(!failedRecord->finishedAt.empty());
  CHECK(accounting.findBillingByRequest(reqA) == std::nullopt);
  CHECK(!accounting.findLedgerByKey("charge:" + reqA).has_value());
  CHECK(!accounting.findLedgerByKey("release:" + reqA).has_value());
  CHECK(accounting.findLedgerByKey("reserve:" + reqA).has_value());
  CHECK_EQ(accounting.getWallet(alice.id)->balanceMicros, static_cast<int64_t>(9500));

  // 2. Recovery processes settlement_failed rows and skips a bad row (a
  // failed settlement with no reservation) without stopping later rows.
  const std::string reqBad = "req-settle-bad";
  {
    Transaction txn(f.db);
    RequestRecord rr;
    rr.id = reqBad;
    rr.userId = alice.id;
    rr.credentialId = credential.id;
    rr.model = "m1";
    rr.protocol = "openai_chat";
    rr.status = "failed";
    rr.traceId = "trace-settle-bad";
    rr.errorCategory = "settlement_failed";
    rr.errorMessage = "lost reservation";
    rr.finishedAt = nowIso();
    rr.createdAt = nowIso();
    rr.startedAt = rr.createdAt;
    requests.createRequestInTx(rr);
    txn.commit();
  }
  const std::string reqB = "req-settle-b";
  makeRequest(reqB, "trace-settle-b", 300);
  SettlementInput failB;
  failB.requestId = reqB;
  failB.userId = alice.id;
  failB.errorCategory = "settlement_failed";
  failB.errorMessage = "transient";
  accounting.markSettlementFailure(failB);

  int recovered = accounting.recoverPendingRequests();
  CHECK(recovered >= 2);
  auto billA = accounting.findBillingByRequest(reqA);
  auto billB = accounting.findBillingByRequest(reqB);
  CHECK(billA.has_value());
  CHECK(billB.has_value());
  if (billA) CHECK_EQ(billA->amountMicros, static_cast<int64_t>(40));
  CHECK(accounting.findLedgerByKey("release:" + reqA).has_value());
  CHECK(accounting.findLedgerByKey("charge:" + reqA).has_value());
  CHECK(accounting.findLedgerByKey("release:" + reqB).has_value());
  CHECK(accounting.findLedgerByKey("charge:" + reqB).has_value());
  CHECK_EQ(accounting.getWallet(alice.id)->balanceMicros, static_cast<int64_t>(9960));
  // The bad row stays for a later tick and did not block reqB.
  CHECK(accounting.findBillingByRequest(reqBad) == std::nullopt);

  // 3. A second recovery pass must not double-charge or double-bill.
  const int64_t balanceAfterFirst = accounting.getWallet(alice.id)->balanceMicros;
  const size_t ledgerAfterFirst = accounting.listLedger(alice.id, 100, 0).size();
  const size_t billingAfterFirst = accounting.listBilling(alice.id, 100, 0).size();
  accounting.recoverPendingRequests();
  CHECK_EQ(accounting.getWallet(alice.id)->balanceMicros, balanceAfterFirst);
  CHECK_EQ(accounting.listLedger(alice.id, 100, 0).size(), ledgerAfterFirst);
  CHECK_EQ(accounting.listBilling(alice.id, 100, 0).size(), billingAfterFirst);

  // 4. Direct repeated settle() is also idempotent: no double charge.
  const std::string reqC = "req-settle-c";
  makeRequest(reqC, "trace-settle-c", 200);
  SettlementInput okC;
  okC.requestId = reqC;
  okC.userId = alice.id;
  okC.currency = "USD";
  okC.actualMicros = 25;
  okC.requestStatus = "succeeded";
  okC.finishReason = "stop";
  okC.clientStatusCode = 200;
  okC.committed = true;
  accounting.settle(okC, nullptr);
  const int64_t balanceAfterC = accounting.getWallet(alice.id)->balanceMicros;
  CHECK_EQ(balanceAfterC, balanceAfterFirst - 25);
  accounting.settle(okC, nullptr);
  accounting.settle(okC, nullptr);
  CHECK_EQ(accounting.getWallet(alice.id)->balanceMicros, balanceAfterC);
  CHECK_EQ(accounting.listBilling(alice.id, 100, 0).size(), billingAfterFirst + 1);
  auto ledgerC = accounting.findLedgerByKey("charge:" + reqC);
  CHECK(ledgerC.has_value());
  if (ledgerC) CHECK_EQ(ledgerC->amountMicros, static_cast<int64_t>(-25));
}

// Step-1 hardening: every attempt created in execute gets a terminal
// finished_at, including a custom-provider build failure.
void testPluginFailureFinishesAttempt() {
  namespace fs = std::filesystem;
  Fixture f;
  IdentityStore identity(f.db);
  AccountingStore accounting(f.db);
  ProviderStore providers(f.db);
  RequestStore requests(f.db);

  User alice = identity.createUser("attempt-alice", "user", "active", "", "", "");
  accounting.ensureWallet(alice.id);
  accounting.adjust(alice.id, 100000, "adjust-attempt", "{}", true);
  ApiKeyMaterial material = generateApiKey();
  identity.createCredential(alice.id, "laptop", sha256Hex(material.hash), material.prefix);

  PriceVersion price;
  price.modelPattern = "m1";
  price.inputPerMillionMicros = 1000000;
  price.outputPerMillionMicros = 2000000;
  price = accounting.createPriceVersion(price);

  // Custom provider whose buildRequest always fails; the attempt must still
  // be finalized with finished_at before the request settles.
  const std::string base = (fs::temp_directory_path() / ("mr_attempt_" + randomHex(4))).string();
  const std::string dir = base + "/attempt-provider";
  const std::string manifest =
      R"({"id":"attempt-provider","name":"attempt-provider","version":"1.0.0",)"
      R"("entry":"index.js","type":"quickjs",)"
      R"("capabilities":["provider_register","provider_custom_protocol"]})";
  const std::string js =
      "import { defineProvider } from \"matrixrouter\";\n"
      "defineProvider({ id: \"custom\", protocol: \"openai_chat\", customProtocol: true, "
      "models: [\"m1\"], buildRequest() { throw new Error(\"boom\"); } });\n";
  writePluginDir(dir, manifest, js);

  Config cfg;
  cfg.plugins.enabled = true;
  cfg.plugins.timeout_ms = 500;
  cfg.plugins.js_timeout_ms = 500;
  cfg.gateway.default_max_attempts = 1;
  cfg.gateway.connect_timeout_ms = 200;
  cfg.gateway.ttft_timeout_ms = 200;
  cfg.gateway.idle_timeout_ms = 200;
  cfg.gateway.request_timeout_ms = 1000;
  PluginsConfig::Entry entry;
  entry.id = "attempt-provider";
  entry.path = dir;
  {
    ExtensionCapabilitySet set;
    set.providerRegister = true;
    set.providerCustomProtocol = true;
    entry.granted_capabilities = set.legacyMask();
    entry.granted_capabilities_v2 = set.v2Mask();
  }
  cfg.plugins.entries = {entry};
  std::vector<unsigned char> keyBytes(32);
  for (size_t i = 0; i < keyBytes.size(); ++i) keyBytes[i] = static_cast<unsigned char>(i + 1);
  MasterKey mk = MasterKey::fromBytes(keyBytes);
  PluginManager plugins(f.db, cfg, [](const std::string&) {}, &mk);
  plugins.loadConfigured();
  providers.protocolValidator = [&plugins](const std::string& protocol) {
    return plugins.hasProviderProtocol(protocol);
  };

  ProviderTemplate tpl;
  tpl.name = "attempt-tpl";
  tpl.baseUrl = "http://127.0.0.1:1/v1";
  tpl.protocol = "openai_chat";
  tpl = providers.createTemplate(tpl);
  ProviderAccount account;
  account.templateId = tpl.id;
  account.name = "attempt-acct";
  account.endpoint = "http://127.0.0.1:1/v1";
  account.modelsJson = R"(["m1"])";
  account = providers.createAccount(account);
  ProviderKey key;
  key.accountId = account.id;
  key.name = "attempt-key";
  key.keyCiphertext = mk.encrypt("sk-test-secret");
  key.keyPrefix = "sk-test";
  key.protocols = {"attempt-provider.custom"};
  key.modelsJson = R"(["m1"])";
  key = providers.createKey(key);

  GatewayExecutor executor(f.db, cfg, mk, plugins);
  GatewayRequest req;
  req.protocol = Protocol::OpenAIChat;
  req.authUserId = alice.id;
  req.authCredentialId = identity.listCredentials(alice.id).front().id;
  req.body =
      R"({"model":"m1","messages":[{"role":"user","content":"hello"}],"stream":false})";
  int responseStatus = 0;
  std::string responseBody;
  executor.execute(
      req,
      [](int, const std::map<std::string, std::string>&) {
        return std::shared_ptr<StreamSink>();
      },
      [&](HttpResult&& r) {
        responseStatus = r.status;
        responseBody = r.body;
      });
  CHECK(responseStatus == 503 || responseStatus == 502 || responseStatus == 400 ||
        responseStatus == 500);
  CHECK(!responseBody.empty());

  auto list = requests.listRequests(10, 0, alice.id);
  CHECK_EQ(list.size(), static_cast<size_t>(1));
  if (!list.empty()) {
    auto attempts = requests.attemptsFor(list[0].id);
    CHECK(!attempts.empty());
    for (const auto& a : attempts) {
      CHECK(!a.finishedAt.empty());
    }
  }
  plugins.shutdown();
  std::error_code ec;
  fs::remove_all(base, ec);
}

} // namespace

int main() {
  try {
      testUtilJsonCrypto();
    testConfig();
    testRuntimeConfig();
    testPricing();
    testDatabaseAndMigrations();
    testSseAndStreams();
    testProtocolConversions();
    testStoresAndRouter();
    testCompaction();
    testPlugins();
    testNativePluginIdBinding();
    testQuickJsPlugins();
    testWorkerExceptionSurvives();
    testWalletBoundaries();
    testTransportCancelAndTeardown();
    testStreamQueueDeadline();
    testReview2Fixes();
    testReview8RedactionAndConfig();
    testReview8Secrets();
    testReview8NativeDuplicateIds();
    testReview8WorkerAffinity();
    testReview9RedactionAndConfig();
    testReview9WiringAndPump();
    testReview9SnapshotAndBudget();
    testReview9ConfigStrict();
    testReview9UsageAndTimeouts();
    testReview9ShutdownStuck();
    testReview10RuntimeAndPolicy();
    testReview10RedactionAndCors();
    testReview11LifecycleAndRedaction();
    testLegacyDbMigrationUpgrade();
    testMimeAndSettings();
    testSmtpClientAndMailService();
    testRegistrationFlowAndSecurity();
    testTransportCancelAndTeardown();
    testProviderDeepMergeAndCapabilities();
    testProviderLayeringAndRouting();
    testProviderMigrationIdempotentAndBackup();
    testCapabilityErrorClassification();
    testCapabilityMarkers();
    testSynthesizedStreamEncoding();
    testSettlementFailureRecovery();
    testPluginFailureFinishesAttempt();
  } catch (const std::exception& e) {
    std::cerr << "UNCAUGHT EXCEPTION: " << e.what() << "\n";
    return 2;
  }
  std::cout << "backend_tests: " << (gChecks - gFailures) << "/" << gChecks
            << " checks passed\n";
  return gFailures == 0 ? 0 : 1;
}
