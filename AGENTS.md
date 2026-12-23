# Repository Guidelines

## Project Overview

MatrixRouter is a single-node, multi-protocol AI API gateway. It exposes OpenAI Chat Completions (`/v1/chat/completions`), OpenAI Responses (`/v1/responses`), and Anthropic Messages (`/v1/messages`)—plus SSE and WebSocket variants under `/v1/ws/*`—with cross-protocol conversion, prepaid wallet accounting, persistent session compaction, encrypted provider-key pools, routing/cooldown/retry, native C ABI v1 plugins plus embedded QuickJS (quickjs-ng) plugins with per-plugin worker threads, and an embedded Vue 3 admin console at `/admin/`.

- First-release scope is single-instance, single-node, with SQLite.
- Native plugins run in-process; capability flags are not a security sandbox, and there is no hot unload.
- Build, test, and packaging workflows target Windows x64/MSVC. POSIX `#ifdef` fallbacks exist in source, but scripts and e2e are Windows-first.
- Documentation is Simplified Chinese: `docs/` (including `docs/spec.md` and `docs/plan.md`) and `README.md` are written in Simplified Chinese; `README-en.md` is the maintained English counterpart and must be kept in sync with `README.md`. Code comments are English. All future documentation must be written in Simplified Chinese.

## Architecture & Data Flow

**Core modules**

- **Entry/bootstrap** — `backend/src/main.cpp`, `backend/src/app/app_state.{h,cpp}`: config, DB/migrations, master key, stores, admin bootstrap, plugin loading, worker pool, executor, route registration, periodic cleanup + plugin task scheduler/timer threads, shutdown.
- **Ingress/control** — `backend/src/ingress/{gateway_routes,ws_controller,http_helpers,plugin_routes}.cpp`, `backend/src/control/{admin_routes,static_routes}.cpp`: HTTP/WS gateway endpoints, admin JSON API, plugin routes/frontend assets, embedded SPA serving.
- **Execution** — `backend/src/execution/executor.cpp`, `pool.cpp`, `stream_sink.cpp`, `store.cpp`: blocking request state machine on `WorkerPool`, admission/concurrency limits, retries, streaming, terminal settlement.
- **Protocol/routing/transport** — `backend/src/protocol/*`, `backend/src/routing/router.cpp`, `backend/src/transport/upstream.cpp`: normalized protocol model, cross-protocol encode/decode, candidate selection/cooldowns, custom blocking HTTP/TLS/WS client.
- **Persistence/domain** — `backend/src/{accounting,persistence,session,provider,identity,audit,plugins}/`: SQLite stores, immutable ledger, pricing in micros, sessions/compaction, provider key health, audit, plugin KV/tasks/secrets/config.
- **Plugins** — `backend/src/plugins/manager.cpp`, `plugin-sdk/include/mr/gw_plugin.h`: pure C ABI v1, allowlist/SHA-256/capability checks, synchronous hooks.
- **Clients** — `frontend/src/` (Vue admin SPA) calling gateway HTTP APIs; plugin frontends are iframe pages served from plugin packages.

**Data flow**

1. `handleGatewayHttp` validates body size and submits blocking `GatewayExecutor::execute` work to the `WorkerPool`; WebSocket frames use the same worker path.
2. `execute` authenticates the gateway key, parses/normalizes the request, applies rate limits/session lookup/pricing, then atomically reserves wallet funds, creates the request record, and ensures the session row in one SQLite transaction.
3. The attempt loop invokes plugin `onRequest`/`onUpstreamSelect`, calls `Router::selectCandidates`, decrypts the selected provider key, encodes the upstream request, and uses `UpstreamConnection`. Non-streaming responses are parsed and re-encoded; streaming responses are decoded into `StreamEvent`s and re-encoded through a `BoundedStreamQueue` to the client SSE/WS sink.
4. Retries happen only before commit (connect/TLS/network/timeout without body sent, or configured retryable HTTP statuses). Never switch providers after an upstream 2xx or WebSocket upgrade.
5. Terminal `finalize` calls idempotent `AccountingStore::settle`, releasing the reservation and writing charge/usage/billing records; session turn commit runs in a SQLite SAVEPOINT so session failure cannot lose billing.
6. Admin handlers authenticate an admin session cookie/Bearer token, mutate stores, and write audit/config records. A background thread runs the plugin task scheduler, which executes `onPluginTask` on each QuickJS plugin's worker thread and writes results back to provider accounts; plugins call `fetch` through the host transport under the admin allowlist.
7. Startup order in `main.cpp`: load config → open SQLite + apply migrations → load master key → construct stores → bootstrap first admin → load plugins → start worker pool/executor → recover pending reservations → register routes → run Drogon loops/timers.

**Key invariants**

- Blocking `GatewayExecutor::execute` and `UpstreamConnection` calls must stay on `WorkerPool` threads, never Drogon/Trantor IO threads. IO threads only drain bounded stream queues via `queueInLoop`/timers.
- SQLite uses one connection guarded by a recursive mutex, `BEGIN IMMEDIATE`, and intentionally rejects nested transactions. Methods ending in `...InTx` require an active `Transaction`.
- Money is integer micro-units (1e-6 currency unit); rates are stored per-million-token micros. The wallet ledger is append-only, and terminal settlement is idempotent per request.
- Protocol parsing rejects semantic unsupported fields instead of silently dropping them. Capability gating combines template capabilities with protocol expressiveness.
- Plugin ABI v1 is frozen/append-only. No STL/exceptions/RTTI across the boundary; borrowed pointers are valid only during a hook; hooks are synchronous and may be called concurrently. Policy hooks fail closed; observation hooks follow per-plugin `fail_policy` or global `observation_fail_policy`.

## Key Directories

- `backend/src/` plus `backend/include/matrixrouter/<domain>/` — C++20 implementation and public headers grouped by domain (`core`, `execution`, `protocol`, `routing`, `transport`, `accounting`, `persistence`, `session`, `provider`, `identity`, `audit`, `plugins`). Private headers live under `backend/src/{app,ingress,control}/`.
- `backend/tests/` — single backend test source, `core_tests.cpp`.
- `frontend/src/` — Vue 3 SFC/views/components, `store.js`, `api.js`; `frontend/dist` is generated Vite output consumed by CMake.
- `plugin-sdk/` — `include/mr/gw_plugin.h` (C ABI v1), C/C++ examples, and compile-only `tests/abi_header_test.c`.
- `migrations/` — embedded SQLite migrations named `NNNN_name.sql` (currently `0001_init.sql`). Add new numbered files rather than editing applied migrations; rebuild/reconfigure to embed.
- `manage.ps1` — unified project manager (`setup`, `build`, `publish`, `dev`, `help`).
- `scripts/` — configure-time Python asset/migration generators, mock upstream, and e2e harness.
- `docs/` — Simplified Chinese operational/design contracts; `docs/spec.md` and `docs/plan.md` are baseline/planning documents, not necessarily current layout.
- Generated or gitignored: `build/`, `dist/`, `frontend/dist/`, `frontend/node_modules/`, `vcpkg_installed/`, `data/`, `config.json`, `.env*`. Never hand-edit `build/generated/*.cpp`.

## Development Commands

Run from the repository root in PowerShell unless noted. Build prerequisites: Windows x64, MSVC Build Tools, Ninja, CMake ≥ 3.21, Python 3 at configure time, Node.js ≥ 20, and vcpkg dependencies under `vcpkg_installed/x64-windows`.

| Task | Command | Notes |
|---|---|---|
| Workspace setup | `powershell -ExecutionPolicy Bypass -File .\manage.ps1 setup` | Verifies MSVC/CMake/Ninja/Python/Node/vcpkg, installs vcpkg deps and frontend npm packages. |
| Build | `powershell -ExecutionPolicy Bypass -File .\manage.ps1 build` | Builds frontend (installing npm deps if missing) and backend; `-SkipFrontend` rebuilds backend only. |
| Build and run | `powershell -ExecutionPolicy Bypass -File .\manage.ps1 dev` | Builds frontend/backend and starts the gateway; accepts `-Config`, `-AdminPassword`, `-SkipFrontend`. |
| Frontend dev server | `cd frontend; npm run dev` | Vite at `127.0.0.1:5173`; proxies `/admin/api`, `/v1`, `/internal` to `127.0.0.1:8080`. |
| Run gateway | `.\build\matrixrouter.exe --config config.example.json` | First set `$env:MATRIXROUTER_ADMIN_PASSWORD = "<strong-password>"` (placeholder password; env name configured by `admin.bootstrap_password_env` in `config.example.json`). Also accepts `--config=<path>`, positional path, or `MR_CONFIG`; no config file is loaded implicitly. Admin UI: `http://127.0.0.1:8080/admin/`. |
| Backend tests | `ctest --test-dir build --output-on-failure` | Runs CTest target `backend_core` (`build/backend_tests.exe`). |
| E2E tests | `node scripts\e2e_test.mjs` | Requires built `build/matrixrouter.exe` and example plugin DLLs; writes artifacts under `build/e2e/`. |
| Full release gate | `powershell -ExecutionPolicy Bypass -File .\manage.ps1 publish [-Version 0.1.0] [-SkipTests]` | Builds frontend/backend, runs CTest + e2e unless skipped, stages and zips `dist/matrixrouter-<Version>-win-x64`. |
| Lint/format/typecheck | None configured | No ESLint/Prettier/tsconfig/clang-format/coverage/CI scripts exist. Compiler warnings (`/W3` on MSVC, `-Wall -Wextra` non-MSVC) and `npm run build` are the only static gates. |

## Code Conventions & Common Patterns

**C++ backend**

- C++20, 2-space indentation, `#pragma once`. Public headers live under `backend/include/matrixrouter/<domain>/`; private headers under `backend/src/`. Include public headers as `"matrixrouter/..."` and private ones as `"app/..."`, `"ingress/..."`, `"control/..."`.
- Naming: `PascalCase` types, `camelCase` functions/locals, trailing `_` for members (`db_`, `cfg_`), leading `k` for constants (`kNonceBytes`). JSON/config/DB keys are `snake_case`; protocol IDs are `openai_chat`, `openai_responses`, `anthropic_messages`.
- Errors: throw `ApiError(status, code, message, details)`, `ConfigError`, `CryptoError`, or `SqliteError`. HTTP/admin handlers catch `ApiError` and emit `errorResponse(...)`; unexpected exceptions become generic 500 responses without leaking internals. Plugin hooks return `GW_*` codes and must not throw across the ABI.
- Concurrency/async: request execution is blocking by design, isolated on `WorkerPool` threads. Streaming uses `BoundedStreamQueue` with byte/chunk caps and client-liveness checks. Guard shared state with `std::mutex`/`std::shared_mutex`/`std::atomic`, and honor explicit connect/request/TTFT/idle timeouts and cancellation.
- Dependency injection/state: no DI framework. Stores are lightweight objects constructed with `SqliteDb&`. `AppState` (`backend/src/app/app_state.h`) owns config, DB, master key, stores, executor, and plugins; access via `appState()`, initialized in `main.cpp`. Adding a service usually touches `AppState` and `main.cpp`.
- Persistence: hand-written parameterized SQL, no ORM. Use `...InTx` methods only inside an active `Transaction`; never nest transactions. Timestamps are UTC ISO-8601 ms strings, IDs are UUIDv4, trace IDs are 32 hex chars, and money values are integer micros.
- Config/secrets: `Config::load` reads JSON only when a path is supplied, then applies `MR_LISTEN`, `MR_PORT`, `MR_THREADS`, `MR_DB`. Secrets come from configured env names or `master_key_file`. Redact/sanitize untrusted values in logs; provider keys are AES-256-GCM encrypted, and gateway API keys are stored hashed.
- Migrations: add `migrations/NNNN_name.sql` (for example, `0002_add_feature.sql`). Migration SQL must not contain the raw-string terminator `)MRMIG"`.

**Frontend**

- Vue 3 SFCs use `<script setup>` and Composition API; plain ESM JavaScript, no TypeScript. No Vue Router/Pinia: pathname routing lives in `store.js` (`routeName`, `navigate`), `App.vue` (`VIEWS`), and `NAV_ITEMS`. New admin routes must stay in sync with `spaPaths` in `backend/src/control/static_routes.cpp`.
- Shared state is module-level `reactive(...)` in `frontend/src/store.js`. All HTTP calls go through `api()` in `frontend/src/api.js` (same-origin credentials, JSON, throws `ApiError`). Views keep local refs and clean up intervals/timers in `onUnmounted`.
- Vite `base` is `/admin/`, output is `frontend/dist`, target is `es2020`; there is no `VITE_*`/env usage.

**QuickJS plugins**

- `backend/src/plugins/quickjs/runtime.{h,cpp}`: one `JSRuntime`/`JSContext` + one `PluginJsWorker` thread per plugin; host provides the single `"matrixrouter"` native module (`fetch/kv/requestKv/log/metric/config/secret/timer/ctx/host/registerRoute/registerFrontend/defineProvider`). No `std`/`os` modules.
- Packaging: directory or `.zip` with `manifest.json` (`id,name,version,entry,type:"quickjs",capabilities,config_schema,fail_policy,priority,frontend`). Validate package digest (length-prefixed canonical sha256), zip entry limits/CRC, path safety, capability grant subset, config schema.
- Capabilities are checked at load AND per phase (`capabilityAllowsPhase`): a hook can only run when its phase capability is granted. Outbound fetch uses the admin allowlist entry (manifest list can only narrow); private IPs need admin `allow_private`. Secrets/task keys are opaque host-issued tokens resolved only inside `fetch`.
- JS never runs on caller threads: worker jobs capture `shared_ptr` state + value args, results flow through mutex-protected boxes, and timed-out jobs are cancelled and skipped.

**Change checklists**

- Config/default changes: update `config.example.json`, `backend/include/matrixrouter/core/config.h`, `backend/src/core/config.cpp`, and the config reference in `docs/deployment.md`.
- Protocol/state behavior: update `docs/protocol-matrix.md`, `docs/state-machine.md`, and relevant tests; record frozen design changes in `docs/decisions.md`.
- Plugin ABI: update `plugin-sdk/include/mr/gw_plugin.h` and `plugin-sdk/tests/abi_header_test.c`.
- Frontend or migration changes: run `powershell -ExecutionPolicy Bypass -File .\manage.ps1 build` so frontend assets and migrations are rebuilt and re-embedded.
- Documentation: write all documentation in Simplified Chinese; when setup, usage, or user-visible behavior changes, keep `README.md` and `README-en.md` in sync.

## Important Files

- **Entry/bootstrap:** `backend/src/main.cpp`; `backend/src/app/{app_state.h,app_state.cpp,log.h,log.cpp}`; `backend/src/persistence/{db.cpp,migrations.cpp}`; `migrations/0001_init.sql`.
- **Gateway core:** `backend/src/execution/executor.cpp` (high-risk state machine); `backend/src/execution/{pool,stream_sink,store}.cpp`; `backend/src/ingress/{gateway_routes,ws_controller,http_helpers}.cpp`; `backend/src/control/{admin_routes,internal_routes,static_routes}.cpp`.
- **Contracts/domain:** `backend/include/matrixrouter/protocol/normalized.h`; `backend/src/protocol/{protocol,normalized,stream,sse}.cpp`; `backend/src/routing/router.cpp`; `backend/src/transport/upstream.cpp`; `backend/src/accounting/{store,pricing}.cpp`; `backend/src/provider/store.cpp`; `backend/src/session/{store,compaction}.cpp`; `backend/src/plugins/manager.cpp`; `plugin-sdk/include/mr/gw_plugin.h`.
- **Client entry points:** `frontend/src/{main.js,App.vue,store.js,api.js}` and `frontend/src/views/*.vue`; plugin frontend examples under `plugins/examples/*/web/`.
- **Build/tooling:** `manage.ps1`, `CMakeLists.txt`, `vcpkg.json`, `frontend/package.json`, `frontend/vite.config.js`, `scripts/{gen_frontend.py,gen_migrations.py,e2e_test.mjs,mock_upstream.mjs}`.
- **Tests:** `backend/tests/core_tests.cpp`, `plugin-sdk/tests/abi_header_test.c`, `scripts/e2e_test.mjs`.
- **Docs/contracts:** `README.md`, `README-en.md`, `docs/{decisions,protocol-matrix,state-machine,transport,deployment}.md`, `docs/spec.md`, `docs/plan.md`; spec/plan are planning context.
- **Never edit generated outputs:** `build/generated/frontend_embedded.cpp`, `build/generated/migrations_embedded.cpp`, `frontend/dist/**`, `build/`, `dist/`.
- **Known doc drift:** prefer code/manifests when docs conflict. There is no `matrixrouter rekey` CLI (only `--help`/`--config`); `log_level` accepts only `debug|info|warn|error`; `docs/performance.md` references an absent `scripts/bench/`; README's fixed backend check count can lag the test binary.

## Runtime/Tooling Preferences

- **Backend runtime/toolchain:** C++20, CMake ≥ 3.21, MSVC Build Tools x64 + Ninja; Drogon, OpenSSL, JsonCpp, SQLite. vcpkg manifest mode is used (`vcpkg.json`, pinned baseline); `vcpkg.json` directly lists `drogon`, `openssl`, `sqlite3` (JsonCpp is resolved transitively via Drogon). Python 3 is required at CMake configure time.
- **Frontend runtime:** Node.js ≥ 20/npm with Vue 3 and Vite 6; `frontend/package-lock.json` is authoritative (`npm ci`). Plain JS, no TypeScript config.
- **E2E runtime:** Node.js ≥ 20 (built-in modules only).
- **Package managers:** vcpkg for C++ dependencies; npm for frontend only. There is no root `package.json`, workspace tooling, Bun, Docker, Makefile, justfile, Taskfile, or CI configuration.
- **Code generation/build coupling:** CMake configure runs `scripts/gen_frontend.py` to embed `frontend/dist` and `scripts/gen_migrations.py` to embed `migrations/*.sql`. Missing `frontend/dist` still configures but embeds zero assets, leaving the admin UI unavailable. Re-run the build (`manage.ps1 build`) after frontend or migration changes.
- **Source discovery:** `backend/src/**/*.cpp` (except `main.cpp`) is globbed at CMake configure time. New backend `.cpp` files are picked up on reconfigure; new test `.cpp` files are not globbed and must be added explicitly to `backend_tests` in `CMakeLists.txt`.
- **Defaults:** gateway listens on `127.0.0.1:8080`, database is `data/matrixrouter.db`, master key file is `data/master.key`, and plugins are disabled by default. First admin is bootstrapped only when no users exist and `MATRIXROUTER_ADMIN_PASSWORD` (or configured `admin.bootstrap_password_env`) is set.
- **Plugin configuration:** `plugins.enabled` (default false), `plugins.js_timeout_ms`, `plugins.js_memory_mb`, `plugins.max_quickjs_plugins`, `plugins.route_*`, `plugins.circuit_breaker_seconds`; `plugins.allow[]` entries carry `id, path, sha256?, granted_capabilities, config, net_allowlist, allow_private, fail_policy, priority`. quickjs-ng is fetched by CMake (or a local `third_party/quickjs-ng`).
- **Quality tooling:** no lint, format, typecheck, coverage, pre-commit, or CI setup exists. Treat compiler warnings and package builds as the available static checks.

## Testing & QA

**Frameworks and running tests**

- **Backend:** `ctest --test-dir build --output-on-failure` runs one CTest test, `backend_core`, backed by `backend/tests/core_tests.cpp`. Tests use hand-rolled `CHECK`, `CHECK_EQ`, and `CHECK_API_ERROR` macros, migrated in-memory SQLite via `Fixture`, and real compiled example plugins passed through `MR_PLUGIN_C_PATH`/`MR_PLUGIN_CPP_PATH`. Add `testXxx()` functions in the anonymous namespace and register them manually in `main()`. `abi_header_test` is a compile-only object target built by CMake, not a CTest test.
- **E2E:** `node scripts\e2e_test.mjs` requires a built `build/matrixrouter.exe` and the Windows example plugin DLLs (`gw_example_c.dll`, `gw_example_cpp.dll`). It starts the mock provider in-process, spawns gateway process(es), and runs all phases sequentially (including QuickJS plugin/custom-provider checks). Artifacts/logs/DBs are written to `build/e2e/`; assertions pin concrete billing micros, token totals, session counts, retry, and plugin behavior—update them alongside intentional behavior changes.
- **Frontend:** no unit/component/e2e test framework or test scripts. `npm run build` (Vite build) is the only automated check; use `npm run dev` against a running gateway for manual QA.
- **All-in-one gate:** `powershell -ExecutionPolicy Bypass -File .\manage.ps1 publish` builds, runs CTest + e2e (unless `-SkipTests`), then stages/zips the release.

**Coverage and expectations**

- No coverage flags, reporting, thresholds, CI, or pre-commit hooks are configured. There is no backend test filter/watch mode and no per-function selection; e2e always runs the full script.
- For backend changes: rebuild, run `ctest --test-dir build --output-on-failure`, and run `node scripts\e2e_test.mjs` for ingress, streaming, accounting, session, or plugin behavior.
- For frontend changes: run `powershell -ExecutionPolicy Bypass -File .\manage.ps1 build` to rebuild and embed the frontend, then verify the admin UI/API against a running gateway.
- When changing edge-case behavior, add deterministic assertions to the relevant existing suite; keep tests isolated and cleanup-safe (temp files/dirs and ephemeral servers). Performance targets in `docs/performance.md` are not runnable because `scripts/bench/` is absent.
