amber: a native C++ AI agent runtime and CLI harness

[![CI](https://github.com/jtrefon/amber/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/jtrefon/amber/actions/workflows/ci.yml)
[![CodeQL](https://github.com/jtrefon/amber/actions/workflows/codeql.yml/badge.svg?branch=main)](https://github.com/jtrefon/amber/actions/workflows/codeql.yml)
[![Release](https://img.shields.io/github/v/release/jtrefon/amber)](https://github.com/jtrefon/amber/releases)
[![License](https://img.shields.io/github/license/jtrefon/amber)](LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-00599C)](https://en.cppreference.com/w/cpp/17)
[![Platforms](https://img.shields.io/badge/platform-Linux%20%7C%20macOS-lightgrey)](https://github.com/jtrefon/amber/releases)
[![Homebrew](https://img.shields.io/badge/brew-jtrefon%2Famber%2Famber--agent-FBB040?logo=homebrew)](https://github.com/jtrefon/homebrew-amber)

Amber is an open-source C++17 AI agent runtime and CLI harness with an
extensible plugin architecture, multi-provider support, MCP, sub-agents and
terminal clients for Linux and macOS. Named profiles switch between accounts
without editing config or restarting ([spec](docs/spec/config/profiles.md)).
Supported OSes, terminals and manual checks are listed in
[docs/platform-support.md](docs/platform-support.md).

The core is deliberately extensible: providers, tools and UI capabilities
use the same plugin architecture, allowing Amber to grow without hardcoding
every integration into the runtime. Use the interactive terminal UI, run the
headless CLI in automation, or embed the native runtime in another C++
project.

## Mission and direction

**Mission:** To build an efficient, transparent and extensible native agent runtime that enables humans and AI to collaborate on complex, long-running tasks with persistent context, controlled autonomy and verifiable outcomes.

**Vision:** A model-independent, multipurpose agentic environment in which specialised workflows share a common execution engine, allowing software engineering, systems operations, scientific research and defensive security to operate through one coherent architecture.

Our next planned feature is persistent, human-steerable research: both
source-based scholarly investigation and controlled experimental engineering,
including model-architecture evaluation. These are roadmap goals, not shipped
features. Amber's existing software and systems tooling remains available.
The production milestone focuses on reliability, security, reproducibility
and compatibility. Defensive security workflows are a later discovery area.

See the [strategic roadmap](docs/plan/strategic-roadmap.md),
[research epic](https://github.com/jtrefon/amber/issues/758) and
[contributor guide](CONTRIBUTING.md). Contributions are welcome.

Install (Linux):

  Ubuntu (including WSL2) and Fedora install from the signed package
  repositories:

    curl -fsSL https://jtrefon.github.io/amber-packages/install.sh | sudo sh

  That verifies the archive signing key fingerprint, adds the apt or dnf
  repository and installs `amber-agent`, which brings the `amber` (TUI),
  `amber-cli` and `amber-bench` binaries, the plugins and the data tree they
  read at startup. Updates then arrive with `apt upgrade` / `dnf upgrade`;
  `amber-cli update` runs the right one for the system it is on.

  The key fingerprint is
  C373A7C2F4BB30ABEB1B35DAAAFCEAE6C29E0D1B and can be checked with
  `gpg --show-keys --with-fingerprint <key url>` before trusting anything.
  Read the script before running it; to remove the repository again, rerun it
  with `-s -- --uninstall` after the pipe.

Install (macOS):

  One-line installer (also installs Homebrew if you don't have it):

    /bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/jtrefon/homebrew-amber/main/install.sh)"

  Or with Homebrew directly:

    brew install jtrefon/homebrew-amber/amber-agent

  Both install the prebuilt `amber` (TUI), `amber-cli` (headless CLI) and
  `amber-bench` (benchmark harness) binaries with no compilation. Because
  amber ships as a Homebrew formula, there is no Gatekeeper prompt and no
  Apple Developer certificate needed. Apple Silicon only, Intel macOS
  builds are no longer distributed.

  Note: an unrelated project named `amber` (a Crystal web framework) is in
  homebrew-core, so always use the full name above, never bare
  `brew install amber`.

Build requirements:
  - A C++17 compiler (g++ or clang++)
  - GNU make
  - libcurl (development headers)
  - ncurses (development headers, for the TUI client)
  - OpenSSL (for HTTPS, pulled in by libcurl)
  - nlohmann/json is vendored under include/ (no separate install needed)

Layout:
  lib/        libagent_core.a + libagent_tools.a, harness core (LLM client,
              tool registry, agent loop, prompt/markdown loader, plugin
              framework). No UI dependency and no bundled plugin edge.
  plugins/    libagent_plugins.a, the shipped plugin set and its composition
              roots (bundled.cpp, default_tools.cpp).
  src/        amber-cli, headless CLI client linking the libraries.
  tui/        amber, ncurses TUI client linking the libraries.
  bench/      amber-bench, benchmark & KPI harness (scenarios, oracle scoring,
              static templates). Observer over AgentHooks; no engine changes.
  tools/      the pre-defined tools: read (paginated), write (patch-style),
              search (pluggable backend: grep or local semantic index),
              bash (shell execution subject to the configured authorization policy).

Building:
  ./configure
  make
  make check      # static gates; does not build or run the tests
  make test       # build and run the unit, pty and plugin suites
  make install    # optional, honors --prefix

Run:
  ./amber
  ./amber-cli --help
  ./amber-cli --research help  # bounded research CLI, see docs/spec/cli/research.md
  ./amber-cli --support-bundle DIR
                           # write a redacted local diagnostic bundle to DIR
                           # (no credentials/transcripts/upload; see
                           # docs/spec/security/support-bundle.md)
  ./amber-bench run        # hermetic benchmark corpus (no model needed)
  ./amber-bench run --live # benchmark against your configured model
  make agent-eval          # CLI journeys, policy matrix, trace and long-horizon baselines
  make tui-agent-e2e       # the TUI agent journeys (real binary on a pty)
  make trace-check         # replay every committed provider trace
  make long-horizon-check  # multi-module repository journeys with hidden tests
  make fuzz-run            # libFuzzer targets (needs a clang with libFuzzer)
  ./amber-bench report bench/results/*.json --format markdown
                           # render the published KPI report (see BENCHMARK.md)

  Pass --yes to auto-approve requests that would otherwise prompt in the
  headless CLI. In Write mode, commands classified as benign may execute
  without prompting; requests that require approval are denied on a
  non-interactive terminal unless authorized. Read mode restricts tools;
  Yolo mode bypasses approval. Pass
  --wait-tasks N to wait up to N seconds for background commands and watches;
  a completion brings one follow-up turn, and a task still running at the
  deadline exits 3 with its record persisted.

Deterministic evaluation (no live model):
  Correctness is gated by hermetic scenarios (`make bench-check`), the policy
  zoo (`make policy-matrix-check`), provider trace replay (`make trace-check`),
  CLI journeys (`make agent-e2e-check`), the TUI pty journeys
  (`make tui-agent-e2e`), long-horizon repository changes
  (`make long-horizon-check`), and the fault/seeded-fuzz matrix. `make
  agent-eval` is the local umbrella for the same four targets the `agent-e2e`
  CI job runs; `make preflight` adds the TUI journeys and the
  dual-compiler build. Contracts: docs/spec/benchmark/corpus.md,
  docs/spec/benchmark/agent-simulation.md,
  docs/spec/benchmark/trace-replay.md, docs/spec/tui/e2e-testing.md. The
  live-model runs in BENCHMARK.md are manual; CI never calls a model.

Streaming:
  The LLM client supports OpenAI-compatible SSE streaming; token deltas are
  surfaced via AgentHooks::on_token for live TUI rendering. Disable with
  --no-stream (CLI) or AMBER_STREAM=0.

Coverage:
  `make coverage BASE=origin/main` is the authoritative measurement: an
  instrumented build, the full suite, an 80% floor over `lib/`, `tools/` and
  `plugins/`, a patch gate over added lines, and a TUI floor that asserts the
  pty harness ran. Codecov is a dashboard, not a gate.

Search backends:
  The search tool delegates to a pluggable SearchBackend. mode="grep" (default)
  wraps `grep -rnI`; mode="semantic" builds a local, dependency-free lexical
  index (hashing-trick vectors + IDF-weighted cosine ranking) over the tree.
  The `embed()` step is the single point to swap for a real embedding model.

Security model:
  The agent executes tools on behalf of an LLM, so treat model output as
  untrusted input.
  - Filesystem confinement: the read and write tools resolve every path and
    refuse anything outside the workspace root. The root defaults to the
    process working directory and can be overridden with AMBER_WORKSPACE.
    Absolute paths and "../" traversal that escape the root are rejected.
  - Search: the grep backend passes the query and root as single-quoted
    arguments (shell metacharacters are neutralized), so a crafted query
    cannot inject shell commands.
  - Shell execution: bash runs commands with the host user's privileges.
    Read mode restricts tools to their declared read-only capability. In Write
    mode with policy approval enabled, read-only and benign in-workspace shell
    commands may run without prompting; destructive or outside-workspace
    commands consult the scoped approval policy. Yolo and disabling policy
    approval bypass approval prompts. Requests that require approval fail
    closed without an authorizing host. See docs/spec/agent-loop/mode-system.md.
  - Workspace path checks and shell classification are application-level
    controls, not an OS sandbox. Shell commands, local executable plugins
    and MCP subprocesses can act with the host user's permissions. Treat
    project configuration, source content and external tool results as
    untrusted data; inspect integrations before enabling them.
  - Remote providers and MCP integrations may receive prompts, context or
    tool data needed for requests. Review configuration and data sensitivity;
    redact credentials and private material before sharing logs.
  - Run the agent as an unprivileged user, ideally in a container or
    dedicated working directory, and review write operations for anything
    you would not run yourself.
  - Report a suspected vulnerability privately via SECURITY.md, not a public
    issue.
  - Full trust boundaries, assets, severity criteria and the prioritized test
    matrix: docs/spec/security/threat-model.md.

License:
  Apache License 2.0. See LICENSE and NOTICE. Bundled third-party
  components are listed in THIRD_PARTY_LICENSES (nlohmann/json and md4c are
  MIT).
