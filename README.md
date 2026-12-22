# MatrixRouter

Multi-protocol AI API gateway: OpenAI Chat Completions, OpenAI Responses and Anthropic Messages on one ingress, with cross-protocol conversion, SSE/WebSocket streaming, prepaid wallet accounting, persistent sessions with compaction, encrypted provider key pool, routing/cooldown/retry, Node check-in/balance sidecar, native plugin ABI v1, and an embedded Vue admin console with 24-hour charts.

## Quick start

```powershell
# 1. Build backend (MSVC Build Tools required; vcpkg dependencies in vcpkg_installed/)
scripts\build.bat

# 2. Build frontend (Vue 3 + Vite) and re-run build to embed it
powershell -ExecutionPolicy Bypass -File scripts\build_frontend.ps1
scripts\build.bat

# 3. Bootstrap admin and run
$env:MATRIXROUTER_ADMIN_PASSWORD = "ChangeMe-strong-password"
$env:MATRIXROUTER_SIDECAR_TOKEN = "optional-sidecar-token"
.\build\matrixrouter.exe --config config.example.json
```

Open `http://127.0.0.1:8080/admin/` and sign in as `admin`.

- Configure a provider template/account/key in **Providers & Keys**.
- Add a price version in **Pricing** and (optionally) a routing policy in **Routing**.
- Create a user in **Users & Wallet**, accept the invite link, top up the wallet, and create a gateway API key.
- Call `/v1/chat/completions`, `/v1/responses`, `/v1/messages` or the WebSocket endpoints `/v1/ws/chat/completions`, `/v1/ws/responses`, `/v1/ws/messages`.

See `docs/deployment.md` for configuration, master key rotation, backup/restore, sidecar and plugin operations.

## Tests

```powershell
ctest --test-dir build --output-on-failure     # backend unit/integration (207 checks)
cd sidecar; node --test test/                  # sidecar idempotency/queue/version tests
node scripts\e2e_test.mjs                      # live e2e: protocols, SSE, WS, accounting, sessions, sidecar, plugins
```

## Repository layout

```text
backend/        C++20 gateway (Drogon ingress, transport, protocol, routing, accounting, sessions, plugins, sidecar IPC)
frontend/       Vue 3 + Vite admin console (embedded into the gateway binary)
sidecar/        Node.js check-in/balance worker (no npm dependencies)
plugin-sdk/     C ABI v1 header, C/C++ example plugins, ABI compile test
migrations/     SQLite schema migrations (embedded at build time)
scripts/        Build, frontend, packaging, mock upstream and e2e test scripts
docs/           Decisions, protocol matrix, state machine, transport, performance, deployment/ops
```

## Documentation

- `docs/decisions.md` — frozen design decisions
- `docs/protocol-matrix.md` — cross-protocol support matrix and rejection rules
- `docs/state-machine.md` — request/attempt/accounting state machine
- `docs/transport.md` — transport spike conclusion (Drogon + custom upstream adapter)
- `docs/performance.md` — performance targets and stress method
- `docs/deployment.md` — deployment and operations manual
