<- The **Plugins** admin page accepts QuickJS ZIP packages containing `manifest.json` and `index.js`, or native plugin DLLs. Installed packages are persisted and activated in the current process. Native plugins can also be hot-unloaded from the admin page. Use `plugin-sdk/scripts/package_native.ps1` to create an uploadable native package.
a id="readme-top"></a>

**English** | [简体中文](README.md)

<!-- PROJECT SHIELDS -->
[![License][license-shield]][license-url]
[![C++][cpp-shield]][cpp-url]
[![Node.js][node-shield]][node-url]
[![Platform][platform-shield]][platform-url]

<!-- PROJECT LOGO -->
<br />
<div align="center">
  <a href="https://github.com/originalFactor/MatrixRouter">
    <img src="assets/logo.svg" alt="MatrixRouter logo" width="120" height="120">
  </a>

  <h3 align="center">MatrixRouter</h3>

  <p align="center">
    Single-node, multi-protocol AI API gateway with cross-protocol conversion, prepaid wallet accounting and an embedded admin console.
    <br />
    <a href="docs/deployment.md"><strong>Explore the docs »</strong></a>
    <br />
    <br />
    <a href="https://github.com/originalFactor/MatrixRouter/issues/new?labels=bug&template=bug-report---.md">Report Bug</a>
    &middot;
    <a href="https://github.com/originalFactor/MatrixRouter/issues/new?labels=enhancement&template=feature-request---.md">Request Feature</a>
  </p>
</div>

<!-- TABLE OF CONTENTS -->
<details>
  <summary>Table of Contents</summary>
  <ol>
    <li>
      <a href="#about-the-project">About The Project</a>
      <ul>
        <li><a href="#built-with">Built With</a></li>
      </ul>
    </li>
    <li>
      <a href="#getting-started">Getting Started</a>
      <ul>
        <li><a href="#prerequisites">Prerequisites</a></li>
        <li><a href="#installation">Installation</a></li>
        <li><a href="#prebuilt-release">Prebuilt Release</a></li>
      </ul>
    </li>
    <li><a href="#usage">Usage</a></li>
    <li><a href="#testing">Testing</a></li>
    <li><a href="#repository-layout">Repository Layout</a></li>
    <li><a href="#documentation">Documentation</a></li>
    <li><a href="#roadmap">Roadmap</a></li>
    <li><a href="#contributing">Contributing</a></li>
    <li><a href="#license">License</a></li>
    <li><a href="#contact">Contact</a></li>
    <li><a href="#acknowledgments">Acknowledgments</a></li>
  </ol>
</details>

<!-- ABOUT THE PROJECT -->
## About The Project

> **Project status: temporarily suspended (Suspend for personal reasons).** Maintenance and development are currently paused for personal reasons. The resumption date will be announced later.

MatrixRouter is a single-node, single-instance AI API gateway (Windows x64/MSVC first, SQLite persistence) that exposes OpenAI Chat Completions, OpenAI Responses and Anthropic Messages on one ingress, with SSE and Responses WebSocket on `/v1/responses`.

Features:

- **Cross-protocol conversion** — unified IR built on the Responses item model (`backend/include/matrixrouter/protocol/ir.h`); ingress supports Chat Completions (non-stream/SSE), Responses (non-stream/SSE/WebSocket) and Anthropic Messages (non-stream/SSE); egress supports Chat (SSE), Responses (SSE/WebSocket) and Anthropic (SSE); unsupported semantic fields are rejected explicitly, while requests are passed through without capability pre-gating.
- **Streaming and adaptive fallback** — Chat/Responses/Anthropic SSE plus Responses WebSocket (`/v1/responses`, multiplexed via `stream_id` lanes); egress defaults to streaming and non-streaming ingress aggregates IR events. If an upstream rejects `stream=true`, the gateway retries once with `stream=false` on the same candidate and synthesizes valid SSE (usage/finish/tool-call chunks); WebSocket upgrade rejection falls back to HTTP/SSE; native compaction trigger rejection falls back to `/responses/compact` → summary → pack. Learned markers (`provider+key+model+protocol+feature`, SQLite, default 24h TTL with single-probe refresh and config-fingerprint invalidation) are visible and clearable in the admin console; bounded queues, byte/chunk caps and client-liveness cancellation.
- **Prepaid wallet accounting** — integer micro-unit money, append-only ledger and idempotent terminal settlement.
- **Persistent sessions and auto compaction** — After `max_items` is exceeded, `target_ratio` guides how much history to retain. Set `max_ratio` to force further compression. Native compaction, the current provider’s `/responses/compact` and summarization share `timeout_ms`. Summaries and local packs retain their full text. Set `max_requests` to rotate upstream IDs independently while keeping the client session stable. Persistent caching, manual compaction and SQLite savepoint isolation are supported.
- **Provider key pool** — Providers share base URLs, routing weight and model mappings across keys. A populated provider model list applies to the entire pool. Otherwise each key uses its own list or discovers models from upstream. Keys have independent protocols and authentication, AES-256-GCM encryption, health tracking, cooldowns, protocol-level isolation and bounded pre-commit retries. Higher provider weights go first.
- **Model catalog and custom routes** — The catalog can independently expose `provider/model` provider models and `model` automatically aggregated models. Custom IDs can target one or more provider or aggregated models, with selection based on provider priority, session stickiness, health and weight.
- **QuickJS plugins** — embedded quickjs-ng plugin runtime with a generic check-in example at `plugins/examples/checkin-demo`, a preset adapter extracted from magpie-autocompact at `plugins/builtin/magpie-presets`, and the Telegram MTProto plugin at `plugins/telegram`. The `plugins/builtin/` directory loads by default when plugins are enabled. Manifests can declare versioned dependencies, and plugins with unsatisfied dependencies are skipped. The runtime includes a restricted Node compatibility shim for common `buffer`, `crypto`, and timer APIs. Filesystem and process capabilities remain disabled. Plugin fetch uses `libcurl-impersonate` with a Chrome fingerprint for outbound HTTP requests. The Node sidecar has been removed. Choose a plugin for each provider account’s check-in and balance tasks, then fill in its preset and credentials. Select the Telegram account required by a check-in preset in the API key settings. Telegram TCP connections still use the administrator network allowlist and private-address policy. See the [plugin tutorial](docs/tutorials/08-quickjs-plugin.md) and [`plugins/telegram/README.md`](plugins/telegram/README.md).
- Plugin task forms support string inputs and enum selects, with separate check-in inputs stored for each provider API key. When check-in is enabled, the task runs independently for every active key. Telegram check-in presets send commands, parse replies and perform redemption in the check-in plugin, while the Telegram plugin provides account connections and message APIs. Session and auth keys are excluded from task config and logs. The standalone plugin build, API table, and real-account checklist are in [`plugins/telegram/README.md`](plugins/telegram/README.md).
- **Native plugins** — in-process C ABI v1 plugins with optional SHA-256 verification and synchronous hooks.
- **Plugin-to-plugin APIs** — QuickJS and native plugins can expose JSON APIs to one another after both sides receive the `plugin_api` capability. QuickJS callers use `plugin.call(pluginId, method, args)`, while native callers use `gw_host_api_v2::plugin_call`. See [`docs/features/plugins.md`](docs/features/plugins.md).
- **SMTP and email registration** — curl-impersonate asynchronous SMTP delivery queue, admin test-mail endpoint and open email-verification registration (disabled by default; domain allowlist, expiry and rate limits).
- **Embedded admin console** — Vue 3 SPA served at the root path (`/dashboard`) with 24-hour charts and a provider monitor showing requests, success rate, latency and recent errors by provider, key and 15-minute bucket. On desktop, global error notifications appear in the lower-right corner of the viewport. Settings, provider tasks and overrides, templates, and routing lists use accordion cards. Open one card per group or select its heading again to collapse it. Switching cards preserves draft input. Submitting a form reveals the first invalid configuration section.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

### Built With

- [C++20](https://en.cppreference.com/w/cpp/20)
- [CMake](https://cmake.org/)
- [Ninja](https://ninja-build.org/)
- [Drogon](https://github.com/drogonframework/drogon)
- [OpenSSL](https://www.openssl.org/)
- [Boost.Beast](https://www.boost.org/doc/libs/latest/libs/beast/doc/html/index.html)（上游 HTTP/WebSocket）
- [SQLite](https://www.sqlite.org/)
- [JsonCpp](https://github.com/open-source-parsers/jsoncpp)
- [curl-impersonate](https://github.com/lexiforest/curl-impersonate) (plugin fetch and SMTP)
- [Vue 3](https://vuejs.org/) + [Vite 6](https://vite.dev/)
- [Node.js](https://nodejs.org/) (e2e tests)

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- GETTING STARTED -->
## Getting Started

### Prerequisites

- Windows x64 with MSVC Build Tools
- CMake ≥ 3.21
- Ninja
- Python 3 (required at CMake configure time for asset/migration generators)
- Node.js ≥ 20
- vcpkg dependencies under `vcpkg_installed/x64-windows` (`drogon`, `openssl`, `sqlite3`, `boost-beast`, and the repository overlay port for `curl-impersonate`)
- QuickJS runtime sources: the repository pins `third_party/quickjs-ng` as a git submodule (v0.18.0; `.gitmodules` points at the quickjs-ng upstream). Run `git submodule update --init --recursive` after a fresh checkout; if the directory is missing, CMake configure falls back to cloning the same tag through FetchContent (requires network access). See `docs/deployment.md`.

### Installation

Use the unified project manager script from the repository root:

```powershell
# 1. Install workspace dependencies (vcpkg C++ packages, frontend npm packages)
powershell -ExecutionPolicy Bypass -File .\manage.ps1 setup

# 2. Build frontend + backend and start the gateway
powershell -ExecutionPolicy Bypass -File .\manage.ps1 dev

# 3. Build, test and package a release zip under dist/
powershell -ExecutionPolicy Bypass -File .\manage.ps1 publish -Version 0.1.0

# Or build frontend + backend without running
powershell -ExecutionPolicy Bypass -File .\manage.ps1 build
```

`dev` uses `config.json` when present (otherwise `config.example.json`) and bootstraps the admin account with `-AdminPassword` or `MATRIXROUTER_ADMIN_PASSWORD` (falling back to a local development password that it prints). Backend dev artifacts go under the isolated `.dev/build/` directory, leaving the regular `build/` untouched. Development builds use MSVC `cl.exe`, enable `sccache` when it is available, and use MSVC incremental linking. Embedded frontend assets are disabled, so Vite file changes do not trigger frontend asset generation or a full backend rebuild. Source changes are not watched automatically. In Vite dev mode, an administrator can use the “Rebuild & restart” action in the upper-right of the management dashboard to rebuild and restart the backend. Add `-SkipFrontend` to skip Vite. `publish` runs CTest, e2e, and a smoke check against a clean extracted package by default. Add `-SkipTests` to skip these checks.

`config.example.json` keeps only startup settings. After the first start, gateway runtime parameters are stored in SQLite and can be changed by an administrator under **Settings → Runtime parameters**. See [`docs/deployment.md`](docs/deployment.md) for details.

### Prebuilt Release

Extract the zip, set `MATRIXROUTER_ADMIN_PASSWORD`, then run:

```powershell
.\matrixrouter.exe --config config.example.json
```

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- USAGE -->
## Usage

Open `http://127.0.0.1:8080/` for the homepage, or `http://127.0.0.1:8080/dashboard` and sign in as `admin`.
At the template, account or key layer, `request_passthrough.headers` and `request_passthrough.body` independently forward extra client headers and unmodeled top-level request fields. Header forwarding excludes authentication, cookies, connection-management headers and MatrixRouter internal headers.

1. Configure shared headers, timeouts, retries and all context compaction settings in **Templates**. In **Providers**, enter base URLs and add keys with their protocols and authentication. List upstream IDs in the model list. For mappings, **Replace** hides the upstream name in `/v1/models` and **Alias** lists both names.
2. Add a price version in **Pricing** and (optionally) a routing policy in **Routing**.
3. Create a user in **Users & Wallet** and copy the invite link, then top up the wallet. The invited user activates the account and creates the gateway API key in **My Account**; or configure SMTP and enable email-code self-registration in **Settings**.
4. Call `/v1/chat/completions`, `/v1/responses` (including WebSocket Upgrade) or `/v1/messages`.

See [`docs/deployment.md`](docs/deployment.md) for configuration, master key rotation, backup/restore, plugin operations.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- TESTING -->
## Testing

```powershell
ctest --test-dir build --output-on-failure     # backend unit/integration tests
node scripts\e2e_test.mjs                      # live e2e: protocols, SSE, WS, accounting, sessions, layered routing, QuickJS/native plugins
```

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- REPOSITORY LAYOUT -->
## Repository Layout

```text
backend/        C++20 gateway (Drogon ingress, transport, protocol, routing, accounting, sessions, plugins (incl. QuickJS runtime))
frontend/       Vue 3 + Vite admin console (embedded into the gateway binary)
plugin-sdk/     C ABI v1 header, C/C++ example plugins, ABI compile test
migrations/     SQLite schema migrations (embedded at build time)
manage.ps1       Project manager (setup, build, publish, dev)
scripts/        Code generation, mock upstream and e2e test scripts
docs/           Spec, plan, decisions, protocol matrix, state machine, transport, performance, deployment/ops
```

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- DOCUMENTATION -->
## Documentation

> Detailed documentation under [`docs/`](docs/) is currently written in Simplified Chinese.

- [`docs/features/README.md`](docs/features/README.md) — feature documentation index (admin API, gateway API, protocols, routing, billing, providers, sessions, plugins, security, admin UI)
- [`docs/tutorials/README.md`](docs/tutorials/README.md) — step-by-step tutorials (first start, providers, users, first request, streaming/WebSocket, routing, sessions, plugins)
- [`docs/spec.md`](docs/spec.md) — system specification and design baseline
- [`docs/plan.md`](docs/plan.md) — phased implementation and acceptance plan
- [`docs/decisions.md`](docs/decisions.md) — frozen design decisions
- [`docs/protocol-matrix.md`](docs/protocol-matrix.md) — cross-protocol support matrix and rejection rules
- [`docs/state-machine.md`](docs/state-machine.md) — request/attempt/accounting state machine
- [`docs/transport.md`](docs/transport.md) — transport spike conclusion (Drogon ingress + Boost.Beast upstream adapter)
- [`docs/performance.md`](docs/performance.md) — performance targets and stress method
- [`docs/deployment.md`](docs/deployment.md) — deployment and operations manual

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- ROADMAP -->
## Roadmap

- See [`docs/plan.md`](docs/plan.md) for the phased implementation and acceptance plan.
- See the [open issues](https://github.com/originalFactor/MatrixRouter/issues) for proposed features and known issues.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- CONTRIBUTING -->
## Contributing

1. Fork the project.
2. Follow the conventions in [`AGENTS.md`](AGENTS.md) (code style, migrations, protocol/state updates, frontend routes).
3. Build and verify with `manage.ps1 build`, `ctest --test-dir build --output-on-failure`, and `node scripts\e2e_test.mjs` as applicable.
4. Open a pull request.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- LICENSE -->
## License

Licensed under the GNU Affero General Public License v3.0. See [LICENSE](LICENSE).

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- CONTACT -->
## Contact

Project: [https://github.com/originalFactor/MatrixRouter](https://github.com/originalFactor/MatrixRouter)

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- ACKNOWLEDGMENTS -->
## Acknowledgments

- [Best-README-Template](https://github.com/othneildrew/Best-README-Template)
- [Drogon](https://github.com/drogonframework/drogon)
- [OpenSSL](https://www.openssl.org/)
- [SQLite](https://www.sqlite.org/)
- [Vue 3](https://vuejs.org/) / [Vite](https://vite.dev/)
- [Shields.io](https://shields.io/)

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- MARKDOWN LINKS & IMAGES -->
[license-shield]: https://img.shields.io/badge/License-AGPL--3.0-blue.svg?style=for-the-badge
[license-url]: LICENSE
[cpp-shield]: https://img.shields.io/badge/C%2B%2B-20-blue.svg?style=for-the-badge
[cpp-url]: https://en.cppreference.com/w/cpp/20
[node-shield]: https://img.shields.io/badge/Node.js-%E2%89%A520-green.svg?style=for-the-badge
[node-url]: https://nodejs.org/
[platform-shield]: https://img.shields.io/badge/Platform-Windows%20x64-lightgrey.svg?style=for-the-badge
[platform-url]: docs/deployment.md
