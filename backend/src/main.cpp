#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

#include <drogon/drogon.h>

#include "app/app_state.h"
#include "app/log.h"
#include "control/admin_routes.h"
#include "plugins/scheduler.h"
#include "control/static_routes.h"
#include "ingress/gateway_routes.h"
#include "ingress/plugin_routes.h"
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
#include "matrixrouter/mail/service.h"
#include "matrixrouter/persistence/db.h"
#include "matrixrouter/persistence/migrations.h"
#include "matrixrouter/plugins/manager.h"
#include "matrixrouter/plugins/plugin_store.h"
#include "matrixrouter/provider/store.h"
#include "matrixrouter/session/store.h"

namespace {

using namespace mr;

std::string envString(const char* name) {
  const char* v = std::getenv(name);
  return v ? std::string(v) : std::string();
}

trantor::Logger::LogLevel drogonLogLevel(const std::string& level) {
  if (level == "trace") return trantor::Logger::kTrace;
  if (level == "debug") return trantor::Logger::kDebug;
  if (level == "warn" || level == "warning") return trantor::Logger::kWarn;
  if (level == "error") return trantor::Logger::kError;
  if (level == "fatal" || level == "off") return trantor::Logger::kFatal;
  return trantor::Logger::kInfo;
}

void ensureParentDir(const std::string& file) {
  std::filesystem::path p(file);
  if (p.has_parent_path()) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
  }
}

struct CliOptions {
  std::string configPath;
  bool help = false;
};

CliOptions parseArgs(int argc, char** argv) {
  CliOptions o;
  o.configPath = envString("MR_CONFIG");
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--help" || a == "-h") {
      o.help = true;
    } else if (a == "--config" && i + 1 < argc) {
      o.configPath = argv[++i];
    } else if (a.rfind("--config=", 0) == 0) {
      o.configPath = a.substr(9);
    } else if (!a.empty() && a[0] != '-') {
      o.configPath = a;
    }
  }
  return o;
}

} // namespace

int main(int argc, char** argv) {
  using namespace mr;
  CliOptions opts = parseArgs(argc, argv);
  if (opts.help) {
    std::cout << "MatrixRouter gateway\nusage: matrixrouter [--config path.json]\n"
              << "env: MR_LISTEN, MR_PORT, MR_THREADS, MR_DB, MR_CONFIG\n";
    return 0;
  }

  try {
    Config cfg = Config::load(opts.configPath);
    setLogLevel(cfg.log_level);
    logInfo("starting MatrixRouter (listen=" + cfg.listen + ":" + std::to_string(cfg.port) +
            ", db=" + cfg.database + ")");
    for (const auto& key : cfg.unknown_keys) {
      logWarn("unknown config key ignored: " + sanitizeForLog(key, 128));
    }
    for (const auto& key : cfg.deprecated_keys) {
      logWarn("deprecated config key ignored: " + sanitizeForLog(key, 128));
    }

    ensureParentDir(cfg.database);
    if (!cfg.master_key_file.empty()) ensureParentDir(cfg.master_key_file);

    auto state = std::make_unique<AppState>();
    state->cfg = cfg;
    state->startedAt = std::chrono::steady_clock::now();
    state->db = std::make_unique<SqliteDb>(cfg.database);
    applyMigrations(*state->db, cfg.migrations_dir);
    state->settings = std::make_unique<SettingsStore>(*state->db);
    state->cfg = state->settings->getRuntimeConfig(state->cfg);
    cfg = state->cfg;
    setLogLevel(cfg.log_level);
    state->masterKey = std::make_unique<MasterKey>(
        MasterKey::load(cfg, [](const std::string& m) { logInfo(m); }));
    state->audit = std::make_unique<AuditStore>(*state->db);
    state->identity = std::make_unique<IdentityStore>(*state->db);
    state->accounting = std::make_unique<AccountingStore>(*state->db);
    state->providers = std::make_unique<ProviderStore>(*state->db);
    state->requests = std::make_unique<RequestStore>(*state->db);
    state->sessions = std::make_unique<SessionStore>(*state->db);
    state->pluginTasks = std::make_unique<PluginTaskStore>(*state->db);
    state->plugins = std::make_unique<PluginManager>(
        *state->db, state->cfg, [](const std::string& m) { logInfo(m); }, state->masterKey.get(),
        state->cfg.database);

    if (state->identity->countUsers() == 0) {
      std::string bootstrapPassword = envString(cfg.admin.bootstrap_password_env.c_str());
      if (!bootstrapPassword.empty()) {
        User admin = state->identity->createUser(
            cfg.admin.bootstrap_username, "admin", "active", passwordHash(bootstrapPassword), "",
            "", cfg.accounting.default_currency);
        state->audit->record("system", "bootstrap", "bootstrap_admin_created", "user", admin.id,
                             "{}");
        logInfo("bootstrap admin account '" + admin.username + "' created");
      } else {
        logWarn("no users exist; set " + cfg.admin.bootstrap_password_env +
                " to bootstrap the first admin account");
      }
    }

    try {
      state->plugins->loadConfigured();
    } catch (const std::exception& e) {
      logWarn(std::string("plugin loading error: ") + e.what());
    }

    state->pool = std::make_unique<WorkerPool>(cfg.gateway.worker_threads);
    state->executor = std::make_unique<GatewayExecutor>(*state->db, state->cfg, *state->masterKey,
                                                        *state->plugins);
    GatewayExecutor* executorPtr = state->executor.get();

    setAppState(std::move(state));
    AppState& st = appState();
    st.verificationCodes = std::make_unique<EmailVerificationStore>(*st.db);
    st.mail = std::make_unique<MailService>([&st]() {
      SmtpConfig smtp = st.settings->getSmtpConfig(*st.masterKey);
      smtp.caBundlePath = st.cfg.ca_bundle_path.value_or("");
      return smtp;
    });
    st.registration = std::make_unique<RegistrationService>(
        *st.db, *st.identity, *st.verificationCodes, *st.masterKey, *st.audit,
        [&st]() { return st.settings->getRegistrationConfig(); },
        [&st](const std::string& to, const std::string& subject, const std::string& text,
              const std::string& html, std::string* err) {
          return st.mail->send(to, subject, text, html, err);
        },
        st.cfg.accounting.default_currency);
    st.providers->protocolValidator = [&st](const std::string& protocol) {
      return st.plugins && st.plugins->hasProviderProtocol(protocol);
    };

    try {
      int recovered = executorPtr->recoverOnStartup();
      if (recovered > 0) {
        logInfo("recovered " + std::to_string(recovered) + " pending request(s)");
      }
    } catch (const std::exception& e) {
      logWarn(std::string("startup recovery failed: ") + e.what());
    }

    registerGatewayRoutes();
    registerAdminRoutes();
    registerStaticRoutes();
    registerPluginRoutes();

    auto& drogonApp = drogon::app();
    drogonApp.setThreadNum(cfg.threads);
    drogonApp.addListener(cfg.listen, cfg.port);
    drogonApp.setLogLevel(drogonLogLevel(cfg.log_level));
    // Keep Drogon above the administrator-controlled request limit. The
    // ingress handlers enforce the current runtime value per request.
    drogonApp.setClientMaxBodySize(64 * 1024 * 1024);
    drogonApp.enableServerHeader(false);
    drogonApp.setServerHeaderField("MatrixRouter");
    auto requestShutdown = []() {
      if (!appState().shuttingDown.exchange(true)) {
        logInfo("shutdown requested");
        drogon::app().quit();
      }
    };
    drogonApp.setTermSignalHandler(requestShutdown);
    drogonApp.setIntSignalHandler(requestShutdown);
    drogonApp.registerBeginningAdvice([]() {
      logInfo("listening on http://" + appState().cfg.listen + ":" +
              std::to_string(appState().cfg.port) + " (console at /dashboard)");
    });

    // Plugin task scheduler and timer sweep run on dedicated background
    // threads: they execute QuickJS on the plugin worker and may block for the
    // JS timeout, so they must never run on the Drogon IO event loop.
    std::thread pluginSchedulerThread([&appStatePtr = appState()]() {
      while (!appStatePtr.shuttingDown.load()) {
        try {
          runPluginTaskScheduler(appState());
        } catch (const std::exception& e) {
          logWarn(std::string("plugin task scheduler error: ") + e.what());
        }
        for (int i = 0; i < 50 && !appStatePtr.shuttingDown.load(); ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
      }
    });
    std::thread pluginTimerThread([&appStatePtr = appState()]() {
      while (!appStatePtr.shuttingDown.load()) {
        try {
          if (appStatePtr.plugins) appStatePtr.plugins->runDueTimers();
        } catch (const std::exception& e) {
          logWarn(std::string("plugin timer error: ") + e.what());
        }
        const int timerPollMs = std::max(50, appStatePtr.cfg.plugins.timer_poll_ms);
        for (int slept = 0; slept < timerPollMs && !appStatePtr.shuttingDown.load();
             slept += 25) {
          std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
      }
    });
    // Periodic maintenance uses a short fixed tick so the administrator can
    // change the effective cleanup interval without restarting the process.
    drogonApp.getLoop()->runEvery(10.0, []() {
      // Pending settlement recovery runs on every tick: failed settlements
      // keep their reservation and stable idempotency keys, and this retries
      // them in bounded batches without waiting for a restart.
      try {
        const int recovered = appState().accounting->recoverPendingRequests();
        if (recovered > 0) {
          logInfo("recovered " + std::to_string(recovered) +
                  " pending request(s) during maintenance");
        }
      } catch (const std::exception& e) {
        logWarn(std::string("pending settlement recovery error: ") + e.what());
      }
      static int64_t lastCleanupMs = 0;
      const int intervalSeconds = std::max(10, appState().cfg.session.cleanup_interval_seconds);
      const int64_t now = nowMs();
      if (lastCleanupMs != 0 && now - lastCleanupMs < intervalSeconds * 1000LL) return;
      lastCleanupMs = now;
      try {
        appState().sessions->cleanupExpired(nowIso());
        appState().executor->runRetentionCleanup();
        if (appState().registration) appState().registration->cleanupExpiredCodes();
      } catch (const std::exception& e) {
        logWarn(std::string("cleanup error: ") + e.what());
      }
    });

    drogonApp.run();

    AppState& st2 = appState();
    st2.shuttingDown.store(true);
    if (pluginSchedulerThread.joinable()) pluginSchedulerThread.join();
    if (pluginTimerThread.joinable()) pluginTimerThread.join();
    if (st2.mail) st2.mail->shutdown();
    st2.executor->cancelAll();
    if (st2.pool) st2.pool->shutdown();
    if (st2.plugins) st2.plugins->shutdown();
    clearAppState();
    logInfo("stopped");
    return 0;
  } catch (const std::exception& e) {
    logError(std::string("fatal: ") + e.what());
    return 1;
  }
}
