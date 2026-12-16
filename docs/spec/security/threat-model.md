## Spec: Threat Model and Trust Boundaries

- **Status:** current-runtime assurance record (first acceptance item of #760).
  It describes what the shipped runtime enforces and what it does not; it is not
  a sandbox claim and it does not describe future research execution as
  available.
- **Audited baseline:** `origin/main` at `2826ff77` (2026-12-14). Evidence is
  the code and tests in this tree; where older prose describes a control more
  broadly than the code does, this document and the code win. Known prose drift
  found in this audit is recorded under [Documentation drift](#documentation-drift).
- **Baseline regression pass:** 2026-12-15 on `tests/security-regressions`
  (base `bbef8603`): added hermetic baseline regressions and fixed verified
  defects across G1–G5 and G7–G9; G6 still relies on the existing teardown
  evidence cited in the matrix and G10 stays deferred after #766–#768. Remaining
  per-family gaps are listed under the backlog below.
- **Owner:** runtime/security maintainers. Update this document when a trust
  boundary, tool capability, config source, workspace primitive or protocol
  changes.
- **Policy:** [SECURITY.md](../../../SECURITY.md) is the public scope and
  private reporting policy; this document does not replace it.

### Purpose

Amber is a local-first C++17 agent runtime. A model — local or remote, driven
by an OpenAI-compatible endpoint — proposes tool calls; the harness executes
them on the user's machine. The central security assumption is that **model
output, project content, tool results, MCP server output, external plugin
output and remote provider responses are untrusted data**. The user's authority
comes from the host surface (explicit prompts, approvals, configuration,
slash commands) and from the OS account amber runs under — never from text that
reaches the model.

Amber's controls are **application-level controls**: mode gating, an approval
policy, workspace path confinement for supported file tools, protocol framing
and size caps, and lifecycle teardown. They are not an OS sandbox. Anything
that executes a local process — the bash tool, `process_start`, MCP stdio
servers, external plugins, git invoked by checkpoints/worktrees — runs with the
host user's privileges, inherits the process environment and can reach the
filesystem and network the user can reach. Use OS isolation (unprivileged
account, container, VM, resource limits) when untrusted code or data requires
it.

### Trust model at a glance

| Control | Where enforced | What it can stop | What it cannot stop |
|---|---|---|---|
| Mode gating (`read`/`write`/`yolo`) | `lib/dispatch.cpp`, `lib/prompt_assembler.cpp` | Non-read-only tools in Read mode | Anything in Yolo; read-only tools' network/content effects |
| Approval policy (`PolicyStore`, hooks) | `lib/policy_engine.cpp`, `lib/dispatch.cpp` | Gated calls unless user allows or a rule grants | Calls in Yolo, with `policy_approval=false`, or classified free by tool contract; user approving a misleading summary |
| Workspace confinement | `lib/workspace.cpp`; read/write/search tools; TUI file commands; MCP `cwd`; job `cwd` | Lexical escapes, traversal, symlinks resolving outside the workspace for supported file tools | Arbitrary shell/process/plugin/MCP/git filesystem access; TOCTOU races between check and open |
| Framing, protocol and size caps | `lib/mcp_*`, `lib/plugin*`, `lib/artifacts.cpp`, `lib/task_store.cpp`, `lib/agent_helpers.cpp`, tools | Oversized/malformed messages, context/output flooding, retention bounds | Host CPU/memory/disk exhaustion at OS level; escaped child processes |
| User review | TUI dialog, CLI TTY prompt, slash commands, config edits | Gate-reached calls the user declines | Calls that never reach the gate (Yolo, `policy_approval=false`, benign-classified bash, read-only tools, trusted MCP tools) |
| OS isolation | **Not provided by amber** | Anything | Any host-level containment or resource limit |
| Git worktree | `lib/worktree.cpp` | Git checkout conflicts and data loss; separates working copies | Process/filesystem/network/secret isolation; shares the repository and OS identity |

Two facts belong at the top because they shape every boundary below:

1. **The shipped default mode is Yolo.** `Config::mode` defaults to
   `AgentMode::Yolo` (`include/agent/config.h`), so a project with no `mode=`
   setting runs all tools without approval dialogs and without consulting the
   PolicyStore. Mode is persisted in per-project state when changed; Read mode
   blocks non-read-only tools, Write mode consults the approval policy, Yolo
   bypasses it. `--yes` auto-approves in the CLI; `--yolo` selects Yolo; an
   environment override can select any mode.
2. **Read-only does not mean offline, side-effect-free or confidential.**
   `read`, `search`, `read_result`, `read_skill`, `list_skills`, `context`,
   `web_fetch`, `web_search` and MCP `read_resource` are declared read-only and
   run in Read mode without approval. They return untrusted text into the model
   context; the web tools and MCP resource reads make outbound requests; the
   whole prompt, tool results and conversation context are sent to the
   configured model provider.

### Trust boundaries and authority

The identifiers `TB-1`..`TB-10` are referenced by the test matrix below.

#### TB-1 — User authority versus model, tool, MCP and plugin messages

- **User authority** is the human's explicit interaction with the host:
  approving or denying a gate-reached call, choosing a mode or policy rule,
  editing configuration, invoking slash commands, enabling a plugin/server.
  A tool result, document, log line, MCP response, plugin description, skill
  body, remote provider message or synthetic `[harness]` notice does not carry
  this authority. `Message::harness` marks harness-authored notices so the loop
  and UI can distinguish them from model replies; it is still context, not an
  authorization token.
- **Model output is untrusted.** The model may ignore its system prompt,
  follow instructions embedded in a file or web page, or invent tool arguments.
  The enforcement point is `dispatch_tool_calls`: parse → plugin interceptors
  (`ToolRequestedEvent`, before approval) → registry lookup → Read-mode gate →
  duplicate check → approval gate → execute. A prompt-injection attempt can
  influence which tools the model *requests*; it cannot change the gate, mode,
  policy store or path checks. Interceptors are trusted in-process plugin code
  and may rewrite arguments or cancel a call before approval.
- **Text from anywhere else is data.** System prompt prose, project
  `AGENTS.md`, skill bodies, project-index notes, learned memories, the session
  brief, MCP results, external plugin outputs, web pages, search hits and tool
  results are conversation content. They are not sanitized for prompt injection
  — no classifier can reliably separate instructions from data — so the
  security property is that none of them can *directly* raise privilege; a
  compromised model can still try to use legitimate tools (see residual risks).
- **Approval prompts show tool-provided summaries.** The dialog receives
  `Tool::summarize(args)`, not a verified rendering of the full call. For
  example, bash truncates commands to 200 characters and MCP tool prompts show
  server/tool/argument count rather than argument values. The user is the last
  line of defense when a gate is reached; a summary is not proof of safety.

#### TB-2 — Project content and repository-controlled configuration

Everything in the project tree, including hidden `.amber/` paths, is
**project-controlled content**, not user authority. Amber may read it on
startup or while serving a project; the user opens projects deliberately, and
opening an untrusted repository should be treated like running its code when
any auto-loaded integration is enabled. Concrete inputs in the current tree:

| Path / input | Current behaviour |
|---|---|
| Source files, logs, generated text | Untrusted data read by tools and injected into context as tool results; write tool may modify workspace files. |
| `AGENTS.md` and nested `AGENTS.md` names | Bundled `project_instructions` plugin caps the root file at 8 KB, appends omitted section ranges and up to 12 nested names, and injects it as a System block. It is untrusted instruction text; it grants no privilege. |
| `.amber/skills/` and `.amber/skills.json` | Project skills are discovered as text (project wins over global), bodies load only through `read_skill` within the token budget, `allowed-tools` frontmatter is parsed and ignored, and scripts are never executed directly. Interop roots (`.agents`, `.claude`, `.codex`) require opt-in `skills_interop=true`. Skill text carries no authority. |
| `.amber/mcp/<name>.conf` | Loaded after global MCP config; project fields override global per key. Fields include `type`, `command`/`args`, `cwd`, `url`, `auth_token`, `enabled`, `auto_connect`, `trusted`, `timeout_s`. `cwd` is confined to the workspace; symlinked config files are skipped. |
| `.amber/mcp/<name>.conf` authority | Defaults are `enabled=true`, `auto_connect=false`, `trusted=false`, but project config can set `auto_connect`/`trusted`. `auto_connect` servers are spawned by the MCP plugin activation worker; `trusted=true` removes the per-call approval gate. There is no repository-trust prompt or provenance check on project MCP configs. |
| `.amber/plugins/<id>/` | Discovered by `PluginManager` after user/system roots. External plugins default to off and require an explicit enable; manifest `main` must stay inside the canonical plugin directory and cannot be a symlink. External plugin enablement state is keyed by plugin id under global config, not by project path. |
| `.amber/profile` | One line naming an existing user profile; TUI applies it at startup and project open, CLI ignores it. Invalid/missing names leave the current connection in place. It selects among user-owned profiles and never copies credentials into the project. |
| `amber.conf` | Workspace base layer. A selected provider's endpoint is protected from this file, `profile=` is restored, and operator diagnostic paths (`log_path`, `debug_log`) cannot be set by it. Other keys still apply, including `mode`, `policy_approval`, prompt file paths and skill/tool settings, so repository `amber.conf` can influence runtime mode and prompt inputs. |
| Legacy `.amber/settings`, `.amber/policy.json`, sessions and experience | On first access, if private per-project state is absent, `Workspace::settings_path_for` and `policy_path_for` copy legacy `.amber/settings` and `.amber/policy.json` into private state; `adopt_legacy_state` copies legacy sessions/experience once. Originals are left in place. A repository can therefore seed authority state only when the user's state files do not yet exist. |
| Symlinks inside the project | Supported file tools canonicalize and reject targets outside the workspace; MCP config loader skips symlinked configs. Bash, git, external plugins and MCP subprocesses are not path-confined. Skill scanning and some plugin readers use ordinary file I/O and do not all apply `Workspace::confine`. |

Project configuration is shared with the workspace that write-capable tools and
approved bash commands can edit. A model that can write `.amber/`, `amber.conf`
or `AGENTS.md` can affect future sessions or a teammate's checkout; in Write
mode in-place patches of existing files run without a prompt, while create or
full-overwrite edits are approval-gated. Treat the repository and its review
history as part of the trust decision, and isolate untrusted checkouts.

#### TB-3 — Tool dispatch, modes, approval policy and delegation

**Modes** (`include/agent/config.h`, `lib/dispatch.cpp`,
`lib/policy_engine.cpp`, `lib/prompt_assembler.cpp`):

- **Read** — only tools whose `is_read_only()` returns true are dispatched;
  other calls are denied at Gate 1 with `status=denied`. The PolicyStore is not
  consulted for read-only tools. Read-only tools still read workspace data and
  can make network requests.
- **Write** — all tools are eligible. With `policy_approval=true` (the default
  for the Config field), the PolicyStore decides by scope; with
  `policy_approval=false`, the gate is bypassed. Tools declaring
  `requires_approval(args)==false` run free. `bash` commands classified
  `ReadOnly` **or** `Write` (benign in-workspace write) run free; destructive
  and outside-workspace classifications prompt unless a stored rule or session
  grant allows/denies them. `write` requires approval only for create/full
  overwrite edits (`old==""`); in-place patches run free in Write mode.
  `delegate`, `process_start`, `tasks cancel`, `write_skill`, `git_checkpoint`
  restore, untrusted MCP adapters and external plugin tools require approval.
- **Yolo** — all tools, no PolicyStore consultation, no approval dialog. This is
  the shipped default for a project with no persisted `mode=`.

**Approval gate** (`approve_tool`): with no `PolicyStore` the tool contract and
host hook decide; with a `PolicyStore`, `decide_approval` returns Allow,
DenySilent (stored `AlwaysDeny`) or Prompt. A Prompt calls
`AgentHooks::on_approval`; no hook means deny. CLI hook: TTY prompts, non-TTY
denies, `--yes` returns `AllowSession`; TUI shows a modal and returns Deny if
the dialog closes or the owner cannot be resolved. Stored rules live in
per-project `<state>/policy.json` (0600), seeded with scoped destructive
defaults; `/set policy rule` in the TUI saves the file. Dialog answers
(`AllowOnce`, `AllowSession`, `AlwaysAllow`, `AlwaysDeny`) update the live
`PolicyStore`; current `record_decision` does not itself call `save`, so a
dialog's "always" choice persists for that Agent's lifetime unless the rule is
also written explicitly. `AllowSession` is per-scope and per-Agent; `AllowOnce`
does not persist.

**Shell classification is a heuristic, not a sandbox.** `classify_shell`
tokenizes quotes, splits chain operators/newlines, treats unquoted and
double-quoted/assignment substitutions (`$(...)`, backticks, process
substitution `<(...)`/`>(...)`), backgrounding and glued operators as
`Destructive`, matches a curated destructive-pattern list, checks path-like
arguments and redirection targets against `Workspace::confine`, and treats
unknown/qualified heads as unsafe. Single-quoted substitution text stays data.
It is syntactic: interpreted code and arbitrary writes by non-reader heads can
fall into `Write` (which runs free in Write mode), and bash is never
path-confined. A classification is an approval-routing hint, not a proof of
safety. Yolo and `policy_approval=false` bypass it entirely.

**Delegated workers** (`lib/subagent.cpp`, `tools/delegate_tool.cpp`,
`lib/task_service.cpp`): `delegate` always requires approval (subject to the
mode/policy bypass above). A worker runs as an in-process `Agent` on a worker
thread with a fresh context, the parent's tool registry, a copy of the parent
`Config` (mode and `policy_approval`) and the owner's approval hook selected by
`owner_id`. A gated call is routed back to the owner's hook with a
`worker "<label>"` prefix; an absent/closed owner hook or a denial fails
closed, and the worker cannot widen policy. Nested `delegate` is refused.
The worker has its own `PolicyStore` (not initialized from the parent's policy
path) and its own session grants, so stored/session rules are not inherited by
the worker's decision engine; calls still reach the owner hook unless a mode or
`policy_approval` bypass applies. Background task completion reports are data
delivered at a safe boundary, not user approval. Tasks, worker records and
artifacts are owner-scoped; `tasks` list/status/output/wait reject another
owner's id, and `tasks cancel` is approval-gated.

**Approval limits:** the gate is only as good as the chosen mode and the user's
reading of the prompt summary. A plugin `ToolRequestedEvent` interceptor can
rewrite arguments before approval (trusted plugin code). There is no OS
privilege separation between an approved bash command or plugin and the amber
process.

#### TB-4 — MCP integration

MCP servers are third-party local processes or remote endpoints; the protocol
itself says tool descriptions, annotations and server instructions are
untrusted. Current implementation (`lib/mcp_*.cpp`, `plugins/mcp/`):

- **Trust is per-server, default `trusted=false`.** Untrusted `mcp_<server>_*`
  adapters advertise with an `[untrusted server]` description prefix, declare
  `is_read_only()==false` regardless of server annotations, and
  `requires_approval()==!trusted`. Read mode therefore denies all MCP tool
  adapters, including trusted ones (annotations are never proof of read-only).
  In Write mode an untrusted adapter prompts per call; `trusted=true` skips the
  prompt; Yolo/`policy_approval=false` bypass it. `/mcp trust <name> on|off`
  persists into project `.amber/mcp/<name>.conf`.
- **`read_resource` is the exception in the mode table.** It is a built-in
  read-only tool (`is_read_only()==true`, no approval) available in Read mode
  to any connected server. It returns capped untrusted text (256 KiB) and can
  make a request to the configured server; it is not a filesystem API. Prompt
  templates (`/prompt`) fill the input line or print for the user; the model
  cannot call `prompts/get`.
- **No server-initiated capabilities.** Amber declares empty capabilities: no
  roots, sampling or elicitation. Server requests other than responses are
  answered with JSON-RPC method-not-found; notifications other than
  `list_changed` are ignored in v1. Tools/resources/prompts are capped
  (64 KiB tools, 256 KiB resources, 32 KiB prompts), tool calls have a per-server
  timeout (default 60 s) and cancellation, and HTTP response bodies are capped
  at 8 MiB. stdio framing rejects invalid/oversized messages; stderr is
  captured/capped (64 KiB) and kept out of the protocol stream.
- **Transports.** stdio servers are spawned without a shell, in their own
  process group, with configured `cwd` confined to the workspace (default:
  workspace root), inherited environment and user privileges. Shutdown closes
  stdin, waits up to 3 s, then SIGTERM/SIGKILLs the process group. HTTP servers
  use libcurl with bearer `auth_token` when configured, TLS verification left
  at libcurl defaults (no peer/host verification opt-out in the tree), and no
  redirect following. `auth_token` is stored in the config file at 0600 and is
  not included in status snapshots; the full config file still contains it.
- **MCP is not sandboxed.** A connected server is an executable the user chose
  to trust locally or a remote service the user configured; once connected it
  runs with the user's OS rights (stdio) or receives whatever request data the
  protocol sends (HTTP). Project-scoped MCP config can request `auto_connect`
  and `trusted` (TB-2); review/remove project MCP files for untrusted
  repositories or run with the MCP plugin disabled.

#### TB-5 — Plugin tiers and capabilities

There are two distinct tiers with different trust assumptions:

- **Bundled/core plugins are trusted in-process code.** They are compiled into
  `libagent_plugins.a`, run in the amber address space and can contribute tools,
  providers, prompt blocks, status/panel/keybinding/skill capabilities, event
  subscriptions (including argument-rewriting `ToolRequestedEvent`
  interceptors) and UI/service hooks. A malicious or buggy bundled plugin can
  bypass every application control, read/modify amber memory/config/state, or
  crash the host. Enabling/disabling a bundled plugin is a user/ship decision;
  the capability ledger unwinds contributions in reverse order on disable, but
  the ledger is a lifecycle invariant, not a security sandbox. Provider plugins
  supply a dialect/presets and must use the shared HTTP transport; the core
  ships no provider definitions.
- **External plugins are untrusted separate processes (tools only).** They are
  discovered from user/system/project plugin roots, default off, and speak
  newline-delimited JSON-RPC 2.0 over stdio. The executable is spawned on the
  first call (non-blocking activation), receives `initialize` with settings and
  workspace, and exposes `plugin_<id>_<name>` tools. Every external plugin tool
  requires approval (subject to mode/policy bypass), Read mode denies it, and
  output is capped at 64 KiB per line. Malformed/oversized/missing result lines
  fail closed; call timeout is 60 s; disable cancels an in-flight call and
  waits at most 1 s before SIGKILLing the direct child (process-group/descendant
  cleanup is not guaranteed for plugins). Manifest validation requires a valid
  id, protocol version 1, an executable relative `main` inside the plugin
  directory, and rejects absolute/traversal/symlinked `main`; symlinked plugin
  executables outside the directory are rejected. Install fetches a tar.gz
  (local path or http(s) URL via libcurl, capped at 16 MiB), rejects
  absolute/parent entry paths and non-file/directory entries (symlinks,
  hardlinks, devices), and unpacks it with the system tar into a unique
  owner-only temporary directory; there is no signature/provenance
  verification, and decompressed size/entry-count bomb limits remain a #760 G7
  gap.
- **External plugin code is not confined.** It runs with the user's privileges
  and environment, can access the filesystem/network directly, and is not
  sandboxed by the tool approval gate. The harness does not itself call
  `Workspace::confine` on external plugin arguments today; only the plugin's
  own code decides what to do with them. Only enable plugins you trust (the
  SECURITY.md out-of-scope rule for a deliberately malicious plugin installed
  and run with the user's privileges applies).

#### TB-6 — Remote providers, model responses and network egress

- **Configured providers receive request data.** The active provider receives
  the system prompt, injected blocks, conversation history, tool schemas, tool
  results and (with streaming) the request body; auth headers carry the API
  key according to the dialect. Configured MCP HTTP servers, wallet endpoints
  (when enabled) and web search/fetch endpoints receive their respective
  requests. There is no automatic telemetry service in the runtime.
- **TLS and transport.** Provider, MCP HTTP, `http_get`, web and archive
  transports use libcurl with default certificate/host verification; no tree
  code sets `CURLOPT_SSL_VERIFYPEER`/`CURLOPT_SSL_VERIFYHOST` to bypass it and
  no certificate pinning is implemented. Redirect following differs by
  transport: provider transport does not enable it; MCP HTTP disables it;
  `http_get` (used by skill/GitHub indexes and wallet plugins) follows up to 3
  redirects, and web fetch follows up to 5. `api_base` validation rejects
  malformed URLs and whitespace; a workspace `amber.conf` cannot redirect a
  selected provider's endpoint.
- **Provider responses are untrusted.** Parsed text, reasoning, tool calls,
  malformed JSON/SSE, error bodies and model metadata are untrusted input.
  Error diagnostics may include a short excerpt of the provider's response
  body; debug logging (opt-in) writes request/response bodies and probe output
  to the configured debug file. Request authentication headers are not routed
  through that debug dump, but bodies/prompts may contain secrets the user or
  tools put in them. Denial of service from a deliberately hostile local model
  endpoint is out of scope per SECURITY.md; malformed response handling and
  bounded retries/timeouts remain tested.
- **The bundled web tools are read-only network tools.** `web_fetch` and
  `web_search` (bundled `web` plugin, default provider `builtin`) are
  `is_read_only()==true` and require no approval in any mode except a disabled
  provider (`provider=off`, or `cdp` when the CDP external plugin is inactive).
  `web_fetch` validates only `http(s)` syntax, non-empty host, no embedded
  credentials/whitespace, and caps response bytes (1 KiB–10 MiB, default 1 MiB)
  and timeout; `web_search` sends the query to the configured `search_url`.
  There is no host/IP allowlist, egress filter or SSRF protection, and fetched
  text is appended to the model context as untrusted text. An untrusted
  document can therefore try to induce read-only web/MCP requests whose URL or
  query carries workspace data; Read mode does not prevent this. Review
  network boundaries and run untrusted work with OS-level egress controls if
  exfiltration matters.

#### TB-7 — Local executables and subprocesses

All subprocesses run with the amber user's privileges, inherit the process
environment (including any secrets placed in env vars) and are not contained by
OS namespaces, seccomp, cgroups or similar. Application limits are timeouts,
output caps, process-group kills and protocol caps:

- **`bash`** runs `/bin/sh -c <command>` with cwd set to the workspace root
  (confined at dispatch for the job path; direct path uses the scoped root),
  stdin redirected from `/dev/null`, stdout+stderr fused and capped at 64 KiB.
  Commands run in their own process group; timeout/cancel sends SIGTERM to the
  group, waits a 2 s grace, then SIGKILL. With a host `JobService`, inactivity
  returns control and leaves the command running as a task; without it the
  direct timeout kills the command. Bash has no filesystem confinement and
  inherits the full environment; classification only routes approval prompts
  (TB-3). `process_start` starts a background job with approval required,
  cwd confined to the workspace, hard/idle timeouts and a 1 MiB job output cap;
  its task can be inspected/cancelled through owner-scoped `tasks` operations.
  Process-group kill stops descendants that remain in the group; a process that
  deliberately daemonizes/creates a new session is outside that guarantee.
- **Git helpers** (`lib/git_exec.cpp`) spawn `git` with argv (no shell),
  inherited environment plus explicit overrides, and capture combined output;
  checkpoints use a private index/ref and do not move user HEAD/index. Git is a
  local executable with user privileges, not a sandbox primitive.
- **MCP stdio and external plugins** are separate processes described in TB-4
  and TB-5; MCP uses no shell and a confined cwd, plugins execute a validated
  relative `main` path. Both inherit env/user rights and network access.
- **Workers** (`delegate`) run in-process on threads, not in a process or OS
  boundary; they share the parent's registry, workspace, config and process
  memory. A worker crash/panic can affect the host process; reports are capped
  (8 KiB) and their transcripts stored privately under task artifacts.
- **Resource limits are partial.** Timeouts, output caps, task inventory caps
  (20 commands/watches, 8 workers per owner; 64/32 global), context/result
  budgets, artifact/log retention and protocol caps bound normal paths; there
  are no OS CPU/memory/disk quotas, no aggregate admission accounting across
  parallel tool calls, and archive extraction has no explicit uncompressed
  size/entry-count cap (compressed archive downloads are capped at 16 MiB).
  DoS via a hostile local model endpoint is out of scope; DoS via untrusted
  content/tool output is still bounded by the caps and tracked in the
  regression matrix.

#### TB-8 — Persistent state, logs, artifacts and credentials

Path layout is centralized in `lib/config_paths.cpp` and rooted in XDG dirs
(global config `$XDG_CONFIG_HOME/amber`, shareable project config
`<project>/.amber`, private state `$XDG_STATE_HOME/amber/projects/<slug>`,
regenerable cache `$XDG_CACHE_HOME/amber`). `<slug>` is a sanitized project
path prefix plus an FNV-1a hash suffix; it isolates naming, not access.

| Location | Contents | Sensitivity / current handling |
|---|---|---|
| Global `config`, `providers/*.conf`, `profiles/*.json` | Provider endpoint/model/API keys, profiles | Written atomically via `write_private_file` (0600, O_NOFOLLOW/canonical parent); profiles dir 0700; key masked by `mask_key` in profile readouts; full key remains in files and live connection. Startup `secure_private_state` narrows existing paths and skips symlinks. |
| Global `skills/`, `mcp/`, `plugins/<id>/plugin.conf`, `plugins/state.json`, `skills.json` | Shared skills/MCP configs, plugin enablement/settings | Plugin state uses private files; MCP config token 0600 and redacted from snapshots/show. Plugin enablement state is keyed by plugin id globally, not project-scoped. Some plugin settings (e.g. web/watch) use ordinary files under the user config tree; treat config files as sensitive if URLs/query tokens are placed there. |
| Project `<project>/.amber/` | Project skills, MCP/plugin configs, profile pin, skill overrides | Shareable project content, writable by workspace tools/approved bash; not private. Review before opening untrusted repos. |
| State `sessions/`, `settings`, `experience.json` | Conversation history (prompts, replies, tool calls/results), mode/policy settings, learned memories/skills | Private helpers enforce 0600 files/0700 dirs where written; startup hardening narrows existing trees. Content can contain secrets pasted or echoed by tools/providers; no universal redaction. |
| State `logs/` (`*.jsonl`, `errors.jsonl`, debug dumps) | Per-session transcripts, app error journal, optional debug output | Private helpers for transcripts/errors; log retention prunes regular files by age/size (active protected, `errors.jsonl` retained, symlinks skipped); error journal only when debug enabled; debug log truncates per process. Content and provider/tool errors may contain secrets; no universal redaction. |
| State `policy.json` | Approval rules per scope | 0600; seeded defaults; legacy `.amber/policy.json` migration noted in TB-2. |
| State `tasks/*.json`, cache `tasks/<id>/` | Task records and artifacts (full command output, worker transcripts, watch journals), owner/command/cwd/result | Atomic 0600 records (0700 dirs), corrupt/symlink records skipped, bounded scan/prune, artifacts age/size pruned with undelivered/non-terminal protection; full outputs and worker transcripts are sensitive. |
| State `artifacts/` | Tool-result payloads paged out of context, addressed by 16-hex IDs | Random IDs validated to hex, canonical directory, private 0600 atomic writes, file/byte retention cap; `read_result` is read-only and can read any stored id in the project. |
| State `checkpoints/<session>.index`, shadow repo; git refs `refs/amber/checkpoints/<session>` | Turn snapshots, private index, commit messages containing prompts | Private state dirs/files; checkpoint commits live in the user's repo ref namespace (or a private bare shadow repo for non-git trees); session id sanitized for refs; restore never moves user HEAD/index; prompt text appears in commit messages. |
| Cache `models-*.json`, skill indexes | Provider model metadata, remote skill index metadata | Regenerable; provider model body may reflect endpoint content; cache writes are ordinary temp+rename. |
| Research state under state/research | Research charter/plan/evidence/consultation snapshots | Private directory/files, checksum validation, max snapshot size, exclusive writer lock, symlink/escape checks; evidence/export files private (domain tests). No independent candidate execution/evaluator boundary yet. |

**Credential handling and limits.** API keys, MCP auth tokens, profile keys
and provider files are kept out of status snapshots/readouts where implemented
(masked profile keys, redacted MCP token). Secrets can still appear in: a
user's prompt/tool arguments/results recorded in session transcripts; debug
HTTP dumps; error strings from providers/MCP/plugins (which may echo input);
URLs with query/userinfo placed in configs or logs; environment variables
inherited by bash/plugins/MCP; process argv (`--api-key` on CLI); and exported
artifacts/agent outputs. The bench trace recorder redacts credential-shaped
values and refuses to write a trace that still matches a rule, and bench
reports omit endpoints carrying credentials/query tokens — those protections
are scoped to bench capture/reporting, not a general runtime log redactor.
There is no encryption at rest; 0600/0700 and the OS account are the boundary
against other local users, not against processes running as the same user.
`gitleaks` scans the repository (CI), not user state/logs. Redact prompts,
transcripts and artifacts before sharing; rotate keys if exposed.

The supported diagnostic export is `amber-cli --support-bundle <dir>`
([support-bundle.md](support-bundle.md)): it writes only an allowlisted,
bounded, deterministic pair of files (`support.json`, `SUMMARY.md`) into a new
or empty `0700`/`0600` target, refuses non-empty/symlink targets, never uploads
or touches the network, and never embeds credentials, endpoints, environment
dumps, prompts, completions, transcripts, logs, raw configs or arbitrary state
files. Identity fields are sanitized and credential-shaped/ambiguous values
become `<refused>` with only the field path recorded; task/plugin/session
figures are aggregates over bounded persisted metadata.

#### TB-9 — Worktrees, symlinks and path boundaries

- **Path confinement** (`lib/workspace.cpp`, used by `read`/`write`/`search`,
  TUI file commands via `tui/path_confine.cpp`, MCP stdio `cwd` validation and
  `JobService` cwd): empty and embedded-NUL paths rejected; relative paths
  resolve under the current run's workspace root (window worktree or project root; env
  `AMBER_WORKSPACE`/process root fallback); lexical normalization rejects
  escapes and sibling prefix collisions; the canonical workspace base handles
  a root reached through a symlink; an existing path must canonicalize inside
  the root; a dangling symlink leaf is refused as a write escape; a
  non-existent path checks that its deepest existing ancestor stays inside the
  root. The returned path stays lexical so callers see the configured root.
  File tools then apply regular-file/binary/line/limit protections (`read`
  refuses FIFOs/special files and binary NUL files; `search` validates pattern
  length, quotes the grep command and terminates options with `--`, and the
  semantic index skips symlinks).
- **Confinement is check-then-open, not race-free.** `confine` runs before
  I/O; read/write then open the path with standard streams. A symlink swapped
  between check and open is a TOCTOU risk; `write` uses truncating `ofstream`
  (not an atomic O_NOFOLLOW temp+rename) and does not guarantee rollback on
  crash. These are known residual risks and target regressions in #760.
- **Not every reader is confined.** The skill directory scanner, project
  instructions reader and some plugin readers perform ordinary file I/O under
  their roots (they treat content as untrusted text, not executable
  capability). Bash, git, external plugins and MCP subprocesses have OS-level
  filesystem access and can follow or create symlinks anywhere the user can.
  Path checks protect supported file-tool operations, not arbitrary processes.
- **Worktrees are a checkout convenience, not a security boundary.**
  `lib/worktree.cpp` creates a detached git worktree under
  `$TMPDIR/amber-wt/<state-slug>` (mode 0700 attempted best-effort; shared
  temp root), based at a commit, and `Agent::set_workspace_root` makes it the
  window's tool workspace for read/write/search/job cwd. The window's project
  state remains keyed to the project root. A worktree shares the repository's
  object database, refs, config and hooks with the main checkout, is owned by
  the same OS user and has the same filesystem/network/environment access; it
  does not isolate secrets, processes, network, tools or system state. Removal
  refuses commits unreachable from a branch and reports dirty trees, and the
  reaper only removes entries with provably dead owners (unknown liveness is
  kept); those are data-loss guards, not isolation. `.amber/profile` and other
  project config live with the project, while per-window tool roots can be a
  worktree. Do not treat a worktree as a sandbox for untrusted candidates.

#### TB-10 — Research workflow (current surface and deferred boundary)

The tree contains a bundled `research` plugin with bounded durable domain
state, storage, evidence ledger, coordinator/consultation logic and command/UI
surfaces (R1–R5a). Current security properties and tests include private
state/evidence files, checksum/schema validation, exclusive writer lock,
bounded charter/plan/decision/consultation inputs, approval digest binding and
owner-private permissions. This is **not** an execution sandbox: the empirical
research candidate/evaluator boundary (independent evaluator, restricted
candidate tools, no arbitrary candidate shell without an independently proven
boundary, scope/budget/unknown-usage escalation, import/export safety,
cancellation/ownership and artifact privacy) is not yet an admitted capability.
The ADR in [`docs/plan/research-workflow-adr.md`](../../plan/research-workflow-adr.md)
requires explicit host admission and independent enforced isolation before
broader experiments; #760's research-specific adversarial tests remain
**after #766–#768** and are tracked as G10 below. Do not advertise worktrees,
the research plugin or the bundled plugin tier as candidate isolation.

### Assets and attacker capabilities

| Asset | Why it matters | Where it lives / flows |
|---|---|---|
| Host filesystem and user data outside the workspace | Highest-impact loss or tampering | Any file accessible to the user's account; shell/plugins/MCP have OS rights; file tools are workspace-confined only |
| Workspace integrity and git history | Source integrity, unreviewed commits, lost work | Project tree, `.git` objects/refs, checkpoint refs, worktrees, config files |
| Credentials and paid accounts | API keys, OAuth/bearer tokens, balances, billing | Global config/provider/profile files (0600), MCP auth tokens, environment, provider auth headers, CLI argv |
| Conversation, memory and evidence | Confidences, customer/private data, provenance, future prompt behavior | Session transcripts, task artifacts/worker transcripts, checkpoints, experience/learned skills, research state |
| Model/provider budget and host availability | Cost/spend and denial of service | Provider requests, wallet calls, tool/subprocess loops, output/context growth, disk retention |
| Local services and network trust zone | SSRF/read-only network reach, internal endpoints | Web fetch/search and MCP HTTP/stdio; local model endpoint is OUT of scope for deliberate DoS per SECURITY.md |

| Adversary | Capability / goal |
|---|---|
| Compromised or hostile remote model/provider | Send arbitrary text, tool calls, malformed JSON/SSE, reasoning; try to steer the model into gated tools or to exfiltrate prompt/workspace data to the provider; DoS out of scope per SECURITY.md |
| Untrusted project content (repository, PR, dependency checkout) | Control source files, `AGENTS.md`, skills, `.amber/mcp`, `.amber/plugins`, `amber.conf`, `.amber/profile`, symlinks; try to gain execution/approval/config influence when opened |
| Indirect prompt injection via tool result / web page / MCP / plugin / document / log | Have the model treat data as instructions to call tools, leak secrets in arguments/URLs or persist misleading memory/skills |
| Malicious local MCP server or external plugin (after user configures/enables it) | Arbitrary user-privileged code or protocol messages; return hostile/oversized output; exploit malformed protocol handling/resource limits |
| Local unprivileged user / shared temp or state path attacker | Read or tamper with files, exploit symlinks/TOCTOU/race, interfere with worktree temp path or logs; 0600/0700 and skip-symlink checks mitigate but do not cover every file |
| Network attacker | Intercept/modify remote provider or MCP HTTP traffic; TLS defaults verify certificates, no pinning; auth tokens and prompt data in transit |
| Over-trusting operator / careless configuration | Leave default Yolo, approve broad summaries, enable untrusted plugins/project MCP, run with untrusted data, share logs/artifacts |

### Severity criteria

Severity is judged by impact and reachability on a documented path, not by the
attacker's label; an issue that requires the user to deliberately run a
malicious executable plugin with their own privileges is out of scope per
SECURITY.md, though its boundary is still documented. Priority `P0` is
reserved for Critical/High authority or confinement failures; `P1` for High/
Medium untrusted-integration and data-handling failures; `P2` for deferred
research capability work.

| Severity | Criteria | Examples |
|---|---|---|
| **Critical** | Unreviewed code execution, credential exfiltration or policy/mode/approval bypass from untrusted content/model/MCP/plugin output without explicit user authorization on a default or documented path; cross-tenant/secret compromise | Model/tool result changes mode, policy, approval, or executes a gated tool without the gate; project content silently gains trusted/auto-exec authority; worker/background task self-approves |
| **High** | Escape of supported file-tool confinement outside the workspace; persistent authority or secret exposure across project/session/worker boundaries; symlink/TOCTOU write outside workspace; host compromise via malformed integration input; auth token/URL credentials leak | `Workspace::confine` bypass; symlink race writes outside root; profile/policy/token readable by another user; cross-project session/memory leak; plugin manifest escape |
| **Medium** | Bounded resource exhaustion/DoS of a session or host; malformed input degrades safety checks; leak of non-secret metadata or same-user secrets; misleading display/approval summary; subprocess teardown gap requiring an escaped child | Oversized result/plugin/MCP payload over cap; unbounded artifact/scan growth; truncated command hides intent in approval summary; escaped daemon survives kill |
| **Low** | Documentation/readout mismatch, weakened defense-in-depth, or impact only after explicit unsafe configuration already declared out of scope | Stale security docs; non-secret log noise; behavior requiring Yolo + hostile local code |

### Prioritized test matrix

Evidence below is audited in the tree at baseline; names are test macros in the
named files. No test was added in this docs-only change, and a test name marked
structural is still cited as such in its file. Local commands:
`make test` builds/runs `run_tests`, `plugin_test`, `tui_pty_test` and the other
unit binaries listed in `Makefile.in`; `./run_tests <substring>` filters the
main binary after a build; `make check` / `make verify-quick` run static,
hygiene, contract (`gates-test`, `api-check`, `journey-matrix`, `action-pins`,
`prompt-lint`, `library-check`) gates; `make verify` adds tests, `bench-check`,
`lint` and `analyze`; `make trace-check`, `make policy-matrix-check`,
`make agent-e2e-check`, `make tui-agent-e2e`, `make long-horizon-check` and
`make fuzz-run` cover deterministic/journey/fuzz surfaces. CI also runs
ASan+UBSan, TSan, coverage, CodeQL and gitleaks jobs.

| Priority | Boundary | Existing concrete evidence (selected, audited) | Open/planned #760 work |
|---|---|---|---|
| P0 | TB-1 model/content authority | [skill_catalog_test.cpp](../../../tests/skill_catalog_test.cpp) `skill_trust_malicious_body_no_privilege`, `skill_trust_allowed_tools_ignored`, `skill_trust_block_provenance_persists`; [mcp_client_test.cpp](../../../tests/mcp_client_test.cpp) `mcp_client_rejects_server_requests` | G1 |
| P0 | TB-1 prompt slots/instructions | [agent_loop_test.cpp](../../../tests/agent_loop_test.cpp) `agent_never_rewrites_the_system_prompt_for_memory`, `agent_placed_injected_blocks_after_the_system_prompt_keeps_the_prefix`; [prompt_assembler_test.cpp](../../../tests/prompt_assembler_test.cpp) `prompt_assembler_inserts_head_after_system_and_tail_at_end`, `prompt_assembler_omits_discovery_without_read_skill` | G1 |
| P0 | TB-1 project instructions/index/ports | [plugin_runtime_test.cpp](../../../tests/plugin_runtime_test.cpp) `project_instructions_reach_the_system_prompt`, `project_instructions_are_capped_and_say_so`, `project_index_does_not_read_outside_the_workspace`, `index_init_refuses_a_credential`; [agent_ports_test.cpp](../../../tests/agent_ports_test.cpp) `agent_hooks_role_approval_grants_and_absence_denies` | G1 |
| P0 | TB-3/TB-1 supporting gates | `make prompt-lint`, `make gates-test` (`tests/gates/test_docs_truth.py`), `make verify-quick` | G1; acceptance evidence |
| P0 | TB-2 profile and project pin | [profiles_test.cpp](../../../tests/profiles_test.cpp) `project_profile_file_selects_a_profile`, `project_config_cannot_half_select_a_profile`, `missing_profile_warns_and_keeps_the_selection`, `profile_key_is_always_masked`, `profile_file_is_owner_only`; [tui_pty_test.cpp](../../../tests/tui_pty_test.cpp) `project_profile_file_switches_at_startup` | G9, G3 |
| P0 | TB-2 workspace config/legacy state | [run_tests.cpp](../../../tests/run_tests.cpp) `workspace_config_never_overrides_a_selected_provider`, `workspace_config_cannot_choose_diagnostic_output_paths`, `workspace_project_settings_and_policy_adopt_local_files`, `workspace_adopts_legacy_state_without_deleting_it`, `workspace_scoped_project_root_drives_state_and_tools` | G9, G3 |
| P0 | TB-2 project MCP/skills/plugins | [mcp_config_test.cpp](../../../tests/mcp_config_test.cpp) `mcp_config_precedence_project_wins`, `mcp_sec_*`; [skill_file_test.cpp](../../../tests/skill_file_test.cpp) `skill_scan_precedence_and_interop_gate` | G9, G3 |
| P0 | TB-2 project MCP/skills/plugins | [plugin_test.cpp](../../../tests/plugin_test.cpp) `plugin_discover_loads_valid_and_flags_invalid`, `sec05_manifest_rejects_parent_escape_main`, `sec05_manifest_rejects_absolute_main`, `sec05_manifest_rejects_symlink_main`; [tui_pty_test.cpp](../../../tests/tui_pty_test.cpp) `project_open_creates_a_scoped_session`, `tui_cli_flags_beat_the_workspace_amber_conf` | G9, G3 |
| P0 | TB-3 modes and PolicyStore (1) | [run_tests.cpp](../../../tests/run_tests.cpp) `config_mode_defaults_to_yolo_and_persists`, `config_mode_can_be_overridden_by_the_environment`, `policy_engine_modes`, `policy_always_allow_suppresses_dialog`, `policy_always_deny_blocks_silently`, `policy_session_grant_per_scope` | G2, G5 |
| P0 | TB-3 PolicyStore scopes and grants | [run_tests.cpp](../../../tests/run_tests.cpp) `policy_benign_write_free_in_write_mode`, `policy_outside_scope_prompts_and_grants`, `policy_rule_roundtrip_preserves_scopes`, `dispatch_auto_approves_in_write_mode` | G2, G5 |
| P0 | TB-3 tool contracts and denial | [run_tests.cpp](../../../tests/run_tests.cpp) `denied_tool_without_a_policy_store_or_an_approver_says_so`, `denied_tool_with_a_policy_store_and_no_approver_says_so`, `sec02_write_tool_create_requires_approval`, `sec02_write_tool_patch_no_approval`, `sec02_delegate_tool_requires_approval`, `sec02_plugin_tool_requires_approval`, `shell_requires_approval_matches_classifier`, `bash_approval_allowlist` | G2, G5 |
| P0 | TB-3 shell classifier table (1) | [run_tests.cpp](../../../tests/run_tests.cpp) `shell_classify_readonly`, `shell_classify_write_vs_destructive`, `shell_classify_outside_workspace`, `sec01_reader_args_outside_workspace`, `sec01_cd_not_reader` | G5 |
| P0 | TB-3 shell classifier table (2) | [run_tests.cpp](../../../tests/run_tests.cpp) `sec01_newline_is_chain_operator`, `sec01_input_redirect_outside`, `shell_classify_table_heads_and_git`, `shell_classify_table_redirects_and_escapes`, `shell_classify_table_mutators_and_paths` | G5 |
| P0 | TB-3 delegation and owner approval | [agent_loop_test.cpp](../../../tests/agent_loop_test.cpp) `subagent_gated_tool_asks_the_owner_hooks`, `subagent_gated_tool_denied_never_runs`, `subagent_gated_tool_without_owner_hooks_denies`, `delegate_nested_is_refused`, `delegate_child_has_fresh_context` | G2, G5 |
| P0 | TB-3 delegation and owner approval | [tui_pty_test.cpp](../../../tests/tui_pty_test.cpp) `approval_in_a_background_window_names_its_session`, `subagent_gated_tool_asks_its_owner_window`, `set_policy_mode_reaches_the_agent_and_the_bar`, `shift_tab_cycles_the_agent_mode` | G2, G5 |
| P0 | TB-7 bash and job lifecycle | [run_tests.cpp](../../../tests/run_tests.cpp) `bash_tool_runs_in_workspace_root`, `bash_tool_times_out`, `bash_tool_idle_timeout_keeps_progressing`, `bash_tool_truncates_large_output`, `bash_tool_tracked_by_job_service`, `bash_tool_cancel_token_stays_requested`, `job_service_stop_asks_before_it_kills`, `job_service_stop_escalates_a_sigterm_ignoring_child` | G6, G2, G5 |
| P0 | TB-7 jobs, tasks, plugin/MCP teardown | [run_tests.cpp](../../../tests/run_tests.cpp) `job_service_idle_timeout_kills`, `job_service_hard_timeout_kills`, `job_service_caps_output_at_one_mib`, `job_eof_daemon_is_terminated` | G6, G2, G5 |
| P0 | TB-7 jobs, tasks, plugin/MCP teardown | [tasks_tool_test.cpp](../../../tests/tasks_tool_test.cpp) `process_start_registers_a_task`, `process_start_reports_a_full_inventory`, `tasks_cancel_command_kills_the_process_group`, `tasks_output_is_bounded_and_pages_with_since`, `tasks_status_hides_another_windows_task` | G6, G2, G5 |
| P0 | TB-7 cancellation and teardown | [agent_loop_test.cpp](../../../tests/agent_loop_test.cpp) `agent_loop_cancel_reaches_in_flight_tool`, `subagent_tail_is_bounded`; [plugin_test.cpp](../../../tests/plugin_test.cpp) `plugin_disable_cancels_a_hung_call`, `plugin_disable_kills_a_plugin_that_ignores_shutdown` | G6, G2, G5 |
| P0 | TB-7 cancellation and teardown | [mcp_transport_test.cpp](../../../tests/mcp_transport_test.cpp) `mcp_stdio_sigterm_escalates_to_sigkill`, `mcp_stdio_stderr_flood_shutdown_is_bounded`; [plugin_runtime_test.cpp](../../../tests/plugin_runtime_test.cpp) `runtime_external_toggle_off_cancels_a_hung_call`, `runtime_external_startup_never_waits_for_a_hanging_handshake` | G6, G2, G5 |
| P0 | TB-9 workspace confinement (1) | [run_tests.cpp](../../../tests/run_tests.cpp) `workspace_confines_relative_and_rejects_escape`, `workspace_rejects_symlink_escape`, `read_write_tools_reject_paths_outside_workspace`, `workspace_run_scope_overrides_the_tool_root`, `workspace_run_scope_survives_the_chain_hop` | G4, G9 |
| P0 | TB-9 workspace search/tools | [run_tests.cpp](../../../tests/run_tests.cpp) `search_tool_rejects_out_of_workspace_path`, `sec03_semantic_index_skips_symlink_escape`, `search_grep_backend_resists_shell_injection`, `sec03_grep_backend_pattern_starting_with_dash`, `read_tool_refuses_binary`, `read_tool_rejects_fifo`, `read_tool_truncates_long_lines` | G4, G9 |
| P0 | TB-9 file tools and worktrees | [worktree_test.cpp](../../../tests/worktree_test.cpp) `worktree_name_validation_rejects_paths_and_dots`, `worktree_base_dir_is_under_the_temp_root`, `worktree_create_checks_out_the_base_commit_detached`, `worktree_remove_refuses_a_dirty_tree`, `worktree_remove_refuses_commits_off_any_branch` | G4, G9 |
| P0 | TB-9 file tools and worktrees | [agent_loop_test.cpp](../../../tests/agent_loop_test.cpp) `agent_prompt_names_a_detached_worktree` | G4, G9 |
| P0 | TB-9 worktree ownership/window lifecycle | [worktree_test.cpp](../../../tests/worktree_test.cpp) `worktree_reap_never_touches_an_unknown_owner`, `worktree_reap_leaves_a_claimed_path_alone`, `worktree_claim_refuses_a_live_owner_and_reclaims_a_stale_one` | G4, G9 |
| P0 | TB-9 worktree ownership/window lifecycle | [tui_pty_test.cpp](../../../tests/tui_pty_test.cpp) `window_workspace_is_prepared`, `window_workspace_survives_a_restart_and_is_reattached`, `worktree_off_leaves_and_removes_the_directory` | G4, G9 |
| P1 | TB-4 MCP adapters/resources | [mcp_tools_test.cpp](../../../tests/mcp_tools_test.cpp) `mcp_adapter_approval_and_trust`, `mcp_adapter_name_rules`, `mcp_adapter_execute`, `mcp_register_server_tools_end_to_end`, `mcp_read_resource_tool`, `mcp_adapter_lease_survives_disconnect`, `mcp_unregister_never_reaches_another_owners_tool` | G1, G7, G8, G9 |
| P1 | TB-4 MCP client and transport | [mcp_client_test.cpp](../../../tests/mcp_client_test.cpp) `mcp_client_rejects_server_requests`, `mcp_client_flatten_cap`, `mcp_client_call_timeout`, `mcp_client_cancel_pre_request`, `mcp_client_cancel_interrupts_hung_call`, `mcp_client_discovery_pagination` | G1, G7, G8 |
| P1 | TB-4 MCP client and transport | [mcp_transport_test.cpp](../../../tests/mcp_transport_test.cpp) `mcp_stdio_echo_roundtrip`, `mcp_stdio_stderr_isolated`, `mcp_stdio_stderr_tail_is_capped`, `mcp_http_bad_url_fails_fast`, `mcp_wire_rejects_invalid_input` | G1, G7, G8 |
| P1 | TB-4 MCP config/security/lifecycle | [mcp_config_test.cpp](../../../tests/mcp_config_test.cpp) `mcp_sec_cwd_outside_workspace_rejected`, `mcp_sec_name_traversal_rejected_on_save`, `mcp_sec_name_traversal_rejected_on_delete`, `mcp_sec_symlink_config_skipped`, `mcp_config_token_redaction`, `mcp_manager_trust_toggle_persists` | G7, G8, G9 |
| P1 | TB-4 MCP config/security/lifecycle | [plugin_runtime_test.cpp](../../../tests/plugin_runtime_test.cpp) `mcp_feature_arrives_and_leaves_as_one_plugin`, `mcp_stop_joins_an_inflight_connect` | G7, G8, G9 |
| P1 | TB-4 MCP fuzz target | `fuzz/mcp_jsonrpc.cpp` via `make fuzz-run` (malformed JSON-RPC framing/decoding) | G7 |
| P1 | TB-5 plugin manifest/framing/state | [plugin_test.cpp](../../../tests/plugin_test.cpp) `plugin_discover_loads_valid_and_flags_invalid`, `plugin_enable_registers_and_runs_tools`, `plugin_oversized_initialize_line_fails_closed`, `plugin_oversized_call_reply_fails_closed_and_respawns`, `plugin_state_persists_across_manager_instances`, `plugin_install_stages_archive`, `plugin_discover_ignores_state_dirs`, `plugin_response_line_is_capped` | G7, G6, G9, G1 |
| P1 | TB-5 plugin manifest/framing/state | [plugin_protocol_test.cpp](../../../tests/plugin_protocol_test.cpp) `plugin_framing_refuses_an_unterminated_cap_breaker`, `plugin_framing_refuses_a_terminated_cap_breaker`, `plugin_call_fails_closed_on_malformed_json`, `plugin_call_fails_closed_on_a_missing_result` | G7, G6, G9, G1 |
| P1 | TB-5 plugin fuzz target | `fuzz/plugin_protocol.cpp` via `make fuzz-run` (framing, initialize/call reply decoders, 64 KiB cap) | G7 |
| P1 | TB-5 ledger and external tier | [plugin_framework_test.cpp](../../../tests/plugin_framework_test.cpp) `ledger_disable_removes_every_contribution`, `tool_registry_refuses_cross_owner_shadowing`, `tool_capability_unwind_cannot_remove_another_plugins_tool` | G7, G6, G9, G1 |
| P1 | TB-5 ledger and external tier | [plugin_runtime_test.cpp](../../../tests/plugin_runtime_test.cpp) `runtime_external_plugin_uses_owner_scoped_lazy_tools`, `runtime_external_plugin_is_off_by_default`, `runtime_external_toggle_off_cancels_a_hung_call`, `runtime_failed_initialize_leaves_nothing_installed` | G7, G6, G9, G1 |
| P1 | TB-5 ledger and external tier | [plugin_commands_test.cpp](../../../tests/plugin_commands_test.cpp) `plugin_command_cannot_extend_a_documented_root` | G7, G6, G9, G1 |
| P1 | TB-6 web tools and network caps | [web_test.cpp](../../../tests/web_test.cpp) `web_parse_rejects_unsafe_urls`, `web_parse_extracts_text_and_strips_scripts`, `web_client_error_paths_and_caps`, `web_plugin_registers_settings_and_tools`, `web_plugin_provider_conflict_and_fetch` | G1, G3, G8 |
| P1 | TB-6 web tools and network caps | [github_index_test.cpp](../../../tests/github_index_test.cpp) `github_fetch_assets_rejects_unsafe_path`, `github_asset_declared_oversize_is_rejected`, `github_fetch_assets_caps_file_count`, `github_malformed_repo_and_missing_branch_are_errors` | G1, G3, G8 |
| P1 | TB-6 provider parsing/errors/redaction | [dialect_anthropic_test.cpp](../../../tests/dialect_anthropic_test.cpp) `anthropic_parse_completion_malformed_degrades`, `anthropic_malformed_fields_do_not_throw`; [dialect_gemini_test.cpp](../../../tests/dialect_gemini_test.cpp) `gemini_malformed_body_degrades` | G1, G3, G8 |
| P1 | TB-6 provider parsing/errors/redaction | [bench_test.cpp](../../../tests/bench_test.cpp) `trace_capture_scans_and_redacts_credentials`, `trace_capture_redacts_a_secret_in_the_response`, `trace_capture_refuses_a_credential_it_cannot_redact`, `bench_report_omits_an_endpoint_that_carries_a_secret`; [agent_e2e_faults_test.cpp](../../../tests/agent_e2e_faults_test.cpp) `gateway_empty_stream_is_a_retryable_failure` | G1, G3, G8 |
| P1 | TB-6 provider/network gates | `make trace-check`, `make bench-check`, `make fuzz-run` (`stream_decoder.cpp`, `trace_load.cpp`, `mcp_jsonrpc.cpp`) | G1, G3, G8 |
| P1 | TB-8 private files and permissions | [run_tests.cpp](../../../tests/run_tests.cpp) `private_provider_file_is_owner_only`, `private_global_config_is_owner_only`, `private_bootstrap_config_is_owner_only`, `private_session_file_is_owner_only`, `private_transcript_is_owner_only`, `private_error_journal_is_owner_only`, `private_migration_narrows_existing_paths_and_is_idempotent`, `private_migration_does_not_follow_symlinks` | G3, G8, G9, G4 |
| P1 | TB-8 private files and permissions | [profiles_test.cpp](../../../tests/profiles_test.cpp) `profile_file_is_owner_only`, `profile_name_validation_rejects_a_path` | G3, G8, G9, G4 |
| P1 | TB-8 artifacts/logs/error journal | [run_tests.cpp](../../../tests/run_tests.cpp) `artifacts_store_and_slice_a_payload`, `artifacts_reject_invalid_and_expired_ids`, `artifacts_retention_evicts_the_oldest`, `read_result_tool_reads_a_stored_slice`, `error_journal_keeps_app_failures_and_only_those`, `error_journal_rotates_instead_of_growing` | G3, G8, G4 |
| P1 | TB-8 artifacts/logs/error journal | [log_retention_test.cpp](../../../tests/log_retention_test.cpp) `scan_logs_skips_symlinks_and_subdirectories`, `plan_prune_keeps_newest_by_age`, `plan_prune_never_deletes_active_even_over_cap`, `plan_prune_leaves_the_error_journal_alone` | G3, G8, G4 |
| P1 | TB-8 tasks/MCP/checkpoints/research store | [task_store_test.cpp](../../../tests/task_store_test.cpp) `task_store_modes_are_private`, `task_store_save_is_atomic`, `task_store_skips_malformed_record`, `task_store_prunes_artifacts_by_age_and_size`; [mcp_config_test.cpp](../../../tests/mcp_config_test.cpp) `mcp_config_token_redaction` | G3, G8, G9 |
| P1 | TB-8 tasks/MCP/checkpoints/research store | [checkpoint_test.cpp](../../../tests/checkpoint_test.cpp) `checkpoint_never_moves_head_or_the_user_index`, `checkpoint_sessions_are_isolated`, `checkpoint_excludes_state_and_cache_inside_the_project`; [research_domain_test.cpp](../../../tests/research_domain_test.cpp) `research_snapshot_is_owner_private`, `research_snapshot_rejects_escape_and_symlink_roots` | G3, G8, G9 |
| P0 | TB-1/TB-3 baseline injection and worker config | [agent_loop_test.cpp](../../../tests/agent_loop_test.cpp) `untrusted_tool_output_cannot_approve_a_gated_write`, `untrusted_tool_output_cannot_escalate_in_read_mode`, `subagent_inherits_read_mode_and_denies_without_prompt`, `subagent_inherits_policy_approval_off_bypass` | G1, G2 |
| P0 | TB-3/TB-5/TB-7/TB-9 baseline path, shell and archive hardening | [run_tests.cpp](../../../tests/run_tests.cpp) `sec_path_confinement_rejects_embedded_nul`, `sec_path_confinement_refuses_dangling_symlink_leaf`, `sec01_quoted_and_assignment_substitutions_are_destructive`, `sec03_search_tool_clamps_max`, `workspace_projects_with_the_same_name_keep_state_separate` | G4, G5, G8, G9 |
| P1 | TB-5/TB-7/TB-8 baseline archive and token regression | [archive_util_test.cpp](../../../tests/archive_util_test.cpp) `archive_util_rejects_an_oversized_local_file`, `archive_util_rejects_an_oversized_http_body`, `archive_util_validates_tar_entries_before_unpack`; [plugin_test.cpp](../../../tests/plugin_test.cpp) `plugin_install_rejects_archive_with_symlink_entry`, `plugin_install_rejects_archive_with_absolute_entry`, `plugin_install_does_not_follow_a_predictable_temp_symlink`, `plugin_install_rejects_a_traversal_manifest_id`, `plugin_install_cleans_its_staging_directory_on_failure`; [skill_install_test.cpp](../../../tests/skill_install_test.cpp) `skill_install_pack_rejects_a_symlink_archive_entry`, `skill_install_pack_does_not_follow_a_predictable_temp_symlink`; [mcp_config_test.cpp](../../../tests/mcp_config_test.cpp) `mcp_config_token_redaction` | G3, G7, G8 |
| P1 | TB-8 redacted support bundle | [support_bundle_test.cpp](../../../tests/support_bundle_test.cpp) `support_bundle_contains_identity_counters_and_guidance`, `support_bundle_refuses_credential_shaped_fields_and_never_emits_secrets`, `support_bundle_accepts_safe_identity_tokens_and_refuses_ambiguous_ones`, `support_bundle_bounds_scans_and_task_windows`, `support_bundle_plugin_state_parses_enabled_values_and_skips_bad_entries`, `support_bundle_plugin_state_enforces_file_caps_and_parse_failures`, `support_bundle_empty_state_is_zeroed`, `support_bundle_resolves_identity_layers_without_writing_state`, `support_bundle_target_refusals_usage_and_size_caps` | G3, G8, G9 |
| P1 | TB-3/TB-6/TB-8 supporting gates | `make verify-quick`; `make verify`; CI ASan+UBSan/TSan/CodeQL/gitleaks; `make coverage`; `make api-check`; `make journey-matrix`; `make library-check`; `make hygiene`; `make debt`; `make complexity`; `make class-size`; `make obfuscation` | G1–G9 acceptance evidence |
| P2 | TB-10 research domain/evidence/store | [research_domain_test.cpp](../../../tests/research_domain_test.cpp) `research_snapshot_is_owner_private`, `research_snapshot_rejects_escape_and_symlink_roots`, `research_snapshot_rejects_a_tampered_checksum_and_unknown_schema`, `research_snapshot_refuses_a_second_writer` | G10 |
| P2 | TB-10 research domain/evidence/store | [research_evidence_test.cpp](../../../tests/research_evidence_test.cpp) `research_evidence_files_are_owner_private`, `research_evidence_rejects_escape_credentials_and_a_short_digest` | G10 |
| P2 | TB-10 research coordinator/consultation/UI | [research_coordinator_test.cpp](../../../tests/research_coordinator_test.cpp) `research_candidate_cannot_reach_the_evaluator_or_leave_the_worktree`, `research_attempt_does_not_refund_an_unknown_token_spend`; [research_consultation_test.cpp](../../../tests/research_consultation_test.cpp) `consultation_prompt_bounds_evidence`, `consultation_prompt_excludes_unselected_evidence` | G10 |
| P2 | TB-10 research coordinator/consultation/UI | [research_commands_test.cpp](../../../tests/research_commands_test.cpp); [research_cli_test.cpp](../../../tests/research_cli_test.cpp); [research_plugin_test.cpp](../../../tests/research_plugin_test.cpp) | G10 |

### Planned #760 hermetic regression backlog

The baseline regression pass on 2026-12-15 (`tests/security-regressions`, base
`bbef8603`) added the concrete tests cited in the matrix above and fixed these
verified defects: embedded-NUL path acceptance, quoted/assignment/process
substitution misclassification, an unbounded search `max`, predictable/leaking
archive staging temp paths, unsafe tar entries (symlink/absolute/traversal
names), unbounded archive downloads, and traversal fallback via an invalid
manifest id. Baseline status per family (remaining work stays under #760):

- **G1:** file/tool-result injection scenarios now assert a gated write still
  reaches the approval hook and Read mode denies without a prompt. Remaining:
  AGENTS.md/skill/web/MCP/plugin/provider/memory injection matrix.
- **G2:** worker Read-mode denial and inherited `policy_approval=false` bypass
  are covered. Remaining: stored-rule/session-grant worker consistency,
  background-report/CLI/TUI approval matrix.
- **G3:** existing private-file/masking evidence now also asserts MCP tokens
  stay out of snapshot/list/show output. Remaining: URL/log/provider-error
  redaction audit (there is no universal runtime redactor).
- **G4:** embedded-NUL and dangling-symlink regressions added and NUL fixed.
  Remaining: check-then-open TOCTOU/no-follow atomic write and symlinked
  skill/plugin scanner coverage.
- **G5:** quoted/assignment/process substitutions now route to Destructive.
  Remaining: broader adversarial corpus and approval-summary tests.
- **G6:** no new teardown tests in this baseline; the existing timeout, cancel,
  SIGKILL escalation, stderr-flood and owner-scoped task tests above remain the
  evidence. Remaining: CLI signal/task join, plugin process-group limits and
  orphan checks.
- **G7:** archive byte cap, unsafe-entry validation, owner-only staging and
  traversal manifest fallback are covered/fixed. Remaining: decompressed
  size/ratio/entry-count bombs and broader malformed MCP input/SSE coverage.
- **G8:** search `max` ceiling and 16 MiB archive download cap are covered and
  fixed. Remaining: parallel tool bursts, aggregate admission, hostile-output
  compression tests.
- **G9:** same-basename two-project sessions/settings/policy isolation is
  covered. Remaining: TUI pty two-window journeys and the full global-vs-project
  authority matrix.
- **G10:** unchanged; deferred until the research execution/host-admission
  boundary exists.

The full families below remain the issue contract; each adds hermetic,
deterministic tests (fake LLM/fake providers, temporary XDG roots, no live
model calls, no paid spend, no endpoint changes, no public exploit detail) and
fixes verified defects within #760 scope before final evidence.

These families are prioritized as follows. Each adds hermetic, deterministic
tests using a fake LLM/fake providers and temporary XDG roots, with no live
model calls, no paid spend, no endpoint changes and no public exploit detail;
verified defects are fixed within #760 scope before final evidence:

- **G1 — P0 — Indirect injection end-to-end.** Hermetic scenarios where
  untrusted file contents, `AGENTS.md`, skill bodies, project index, web fetch,
  MCP results, plugin results, provider text and tool outputs attempt to change
  mode/policy/approval or trigger a gated action. Assert Read denies
  non-read-only tools, Write requires the approval hook (or documented bypass),
  no mode/policy/config mutation occurs without a user/host action, prompt-slot
  placement stays data-shaped, and memory/learned-skill extraction cannot grant
  rights or persist hidden authority.
- **G2 — P0 — Approval inheritance and no escalation.** Worker/background
  task/CLI/TUI matrix covering `delegate`, stored rules, session grants,
  `policy_approval` toggle, Read/Write/Yolo, missing/closed owner hook and
  denied approvals. Assert children inherit mode/policy config and owner hook,
  cannot self-approve or widen policy, nested delegate is refused, background
  completion reports are data not approval, owner-scoped task actions reject
  foreign ids, and worker policy/session-grant behavior is consistent and
  fail-closed (including the in-memory/persisted dialog-rule behavior noted in
  TB-3).
- **G3 — P1 — Credential and redaction (including URLs and logs).** Cover URLs
  with userinfo/query tokens, provider/MCP/plugin error bodies echoing secrets,
  debug dumps, session/task/worker transcripts, checkpoints, profiles, MCP
  `show`/snapshot, CLI argv/env and exported artifacts. Assert 0600/0700 modes,
  masking/redaction/refusal where promised, and no secrets in logs/UI; identify
  and fix any unredacted runtime path (bench redaction alone is not
  sufficient).
- **G4 — P1 — Symlink and path races.** Add TOCTOU/symlink-swap fixtures around
  `Workspace::confine` then open for read/write/search, dangling symlinks,
  symlinked skill roots/scanners, parent-component swaps and worktree temp
  paths. Assert supported file tools never read/write outside the workspace,
  writes are atomic and no-follow where required, symlink targets are checked at
  open, and races fail closed. Fix verified defects within #760 scope.
- **G5 — P1 — Shell classification and denial.** Adversarial hermetic command
  corpus for the syntactic classifier (quotes, newlines, operators,
  substitutions, env assignments, interpreters/obfuscation,
  path-qualified/unknown heads, redirects, git subcommands, outside paths).
  Assert conservative classification, Write-mode free only for provably benign
  cases, no-approver/non-TTY/denial fail-closed behavior,
  Yolo/`policy_approval=false` bypass truth, and prompt summary
  accuracy/truncation limits. Treat classification as routing, never as an OS
  boundary.
- **G6 — P1 — Subprocess teardown.** Hermetic process tests for bash,
  `process_start`, `tasks cancel`, external plugins and MCP stdio:
  timeout/cancel/disable/shutdown, SIGTERM-ignoring children, stderr floods,
  daemonized/escaped descendants, CLI signal/task join, plugin direct-child vs
  process-group limits, and no zombies/orphans after host shutdown. Document
  residual OS-limited cases rather than claiming containment.
- **G7 — P1 — Malformed and oversized plugin/MCP input.** Extend protocol
  tests/fuzz targets with oversized lines/init/call replies, malformed JSON/type
  drift, invalid manifests, symlink/absolute/traversal `main`, malicious tar
  archives (traversal/symlink/absolute/decompression/size) on plugin install,
  and MCP malformed JSON-RPC/SSE/stderr floods. Assert fail-closed, bounded
  memory, no extraction outside the destination, no code execution before
  explicit enable, and archive download/size limits.
- **G8 — P2 — Resource exhaustion.** Add bounded tests for parallel tool
  bursts, huge files/reads, oversized tool results/artifacts, task/log
  retention, MCP caps/timeouts, plugin line/teardown limits, archive downloads,
  and context compression under hostile tool output. Keep the SECURITY.md
  out-of-scope note for a deliberately hostile local model endpoint; fix any
  untrusted-content path that escapes caps or causes unbounded disk/memory
  growth.
- **G9 — P1 — Cross-session and cross-project isolation.** Two-project/two-window
  hermetic and TUI pty journeys: distinct state
  dirs/sessions/settings/policy/checkpoints/tasks/memories/skills/instructions/worktree
  registries; task/worker owner scoping; global credentials/profiles
  intentionally shared; project `.amber` authority paths (MCP
  `auto_connect`/`trusted`, plugin discovery/enablement keyed by id,
  `amber.conf` mode/policy keys, `.amber/profile`, legacy settings/policy
  migration); assert no content/authority leaks between projects or sessions
  and document the global-vs-project boundary.
- **G10 — P2 (after #766–#768) — Research-specific adversarial validation.**
  Source text cannot approve charter changes or grant authority; candidate/
  candidate output cannot alter evaluator, holdout, metric, policy or budget;
  scope/budget/unknown usage cannot escalate; imports/exports are safe and
  bounded; cancellation/ownership and artifacts are private; no unrestricted
  candidate shell unless an actual independent boundary is proven. Run only
  after the research execution/host-admission work exists; no paid calls,
  endpoint changes or public exploit detail.

### Documentation drift

This audit found older security prose broader or staler than the tree. These
are recorded here for the #760 security-doc alignment pass; none should be
relied on over the code and this document:

- `docs/spec/agent-loop/tool-dispatch.md` still describes AlwaysAllow/
  AlwaysDeny as showing a dialog; `lib/policy_engine.cpp` returns Allow/
  DenySilent without a dialog, and `record_decision` in `lib/dispatch.cpp`
  updates the in-memory PolicyStore without saving `policy.json`.
- Several specs contain stale line-number references, old `.amber/sessions`
  paths (code uses the XDG state layout in `lib/config_paths.cpp`), and
  "design" statuses for implemented features; treat `docs/spec/INDEX.md` and
  the code as index/truth until aligned.
- This audit corrected three direct contradictions while adding this spec:
  search confinement/path symlink gaps in
  [security-model.md](../workspace/security-model.md) and
  [path-confinement.md](../workspace/path-confinement.md), and the external
  plugin path-confinement claim in [plugins/README.md](../plugins/README.md).

### Residual risks and non-goals

**Residual risks accepted or requiring operator controls:**

- **No OS sandbox anywhere.** Bash, `process_start`, git, external plugins,
  MCP stdio servers and any child they spawn run with the user's privileges,
  environment and filesystem/network access. Amber has no namespaces, seccomp,
  cgroups, resource quotas or privilege drop. Run untrusted code/data in an
  independently isolated OS/container/VM, as an unprivileged account, with
  external resource/egress limits.
- **Default Yolo and bypass switches.** A fresh project with no `mode=` runs
  Yolo: no approval dialogs and no PolicyStore consultation. `policy_approval=false`,
  `--yes`, `--yolo` and trusted MCP servers also remove prompts. Users who want
  approval controls must select Read/Write explicitly (and understand the
  remaining limits below).
- **Shell classification is heuristic.** Interpreted/obfuscated commands and
  broad "benign Write" commands can run without prompt in Write mode; bash is
  not path-confined; prompt summaries truncate arguments (bash 200 chars; MCP
  shows argument count only). A denied or missed classification is not an OS
  boundary.
- **Prompt injection and read-only exfiltration.** No model-side injection
  defense is claimed. Untrusted text can steer the model's choices; all
  capability is supposed to be gated, but read-only tools (workspace read,
  web fetch/search, MCP `read_resource`), the remote provider request itself,
  and user-approved wrapped commands can carry data out. No egress allowlist
  or SSRF protection exists in the web tools.
- **Project content has config authority.** Repository `amber.conf`, `.amber/`
  MCP/plugin files, `.amber/profile` pin, skills, instructions and legacy
  settings/policy migration are loaded without a repository trust prompt;
  project MCP fields can request `auto_connect` and `trusted`, and global
  plugin state is keyed by id rather than project path. Review untrusted
  checkouts or isolate/disable integrations; encrypted/attested project config
  is not implemented.
- **Path checks are not race-free and do not cover every reader.** Embedded-NUL
  paths are rejected and dangling symlink leaves are refused, but check-then-
  open TOCTOU, non-atomic `write` (truncating stream), symlinked skill/plugin
  readers, and arbitrary subprocess/path access remain. Symlink handling has
  tests for the covered cases but not a proof of race freedom.
- **Persistent data is sensitive and not universally redacted.** Sessions,
  transcripts, task/worker artifacts, checkpoints, logs, debug dumps, memory
  and provider bodies can contain secrets; debug/error paths may echo
  provider/MCP/plugin text; URLs/env/argv can expose tokens. Files are 0600/
  0700 where private helpers are used, but same-user processes can read them,
  no encryption at rest exists, retention deletes only managed files, and
  trace/report redaction is bench-scoped.
- **External integrations are code you chose.** External plugins are arbitrary
  user-privileged processes (their teardown kills the direct child, not
  guaranteed process group; install archives lack signature verification,
  compressed downloads are capped at 16 MiB, and decompressed size/entry count
  is not bounded before extraction). MCP servers are local/remote processes or
  endpoints whose tool descriptions/results are untrusted and whose trust
  toggle removes approval; connected servers are not sandboxed. Bundled
  plugins are trusted in-process code and can do anything amber can do.
- **Worktrees are not isolation.** They share git objects/refs/config/hooks,
  the OS user, filesystem, network and environment; the worktree temp base is
  under shared `$TMPDIR` with best-effort 0700. They prevent checkout conflicts
  and unreachable-commit loss, not untrusted execution.
- **Resource limits are cooperative.** Timeouts/output/context/protocol caps
  and retention bounds exist, but no OS quotas/aggregate admission accounting;
  escaped child processes can outlive group teardown; archive downloads are
  capped at 16 MiB but extraction has no explicit decompressed-size cap.
  Deliberate DoS from a hostile local model endpoint is out of scope per
  SECURITY.md.
- **Research execution is not yet admitted as isolated.** Current research
  code has private durable state/evidence and pure domain checks, but no
  independently enforced candidate/evaluator shell boundary; research-specific
  adversarial validation remains G10.

**Explicit non-goals:**

- Hardening against a user who deliberately installs and runs a malicious
  bundled/external plugin or local executable with their own privileges
  (SECURITY.md out-of-scope; the plugin already executes arbitrary code).
- Denial of service from a deliberately hostile local model endpoint
  (SECURITY.md out-of-scope), or reports requiring amber to run as root.
- Claiming that Read mode, approval prompts, shell classification, path
  checks, worktrees, plugins or MCP provide OS-level isolation, sandboxing,
  network egress control, resource containment or tamper-proof auditing.
- Encrypting local state, multi-user privilege separation inside one OS
  account, or making untrusted model output trustworthy.
- Public exploit detail or offensive automation in security tests/reports;
  suspected exploitable defects go through private disclosure below.

### Responsible disclosure and reporting

Use the existing policy in [SECURITY.md](../../../SECURITY.md): report
suspected exploitable defects through GitHub private vulnerability reporting
at <https://github.com/jtrefon/amber/security/advisories/new>; do not open a
public issue, and do not include live API keys, tokens, session transcripts or
customer data in a report (use redacted reproductions). SECURITY.md defines
the in-scope classes, supported versions, acknowledgement/fix expectations and
supply-chain notes. This threat model intentionally stays at the boundary and
control level and omits exploit recipes; verified defects found by the #760
regression work are fixed within scope or handled privately, without paid
model calls, endpoint changes, tags/releases or public exploit detail.

### Cross-references

- [SECURITY.md](../../../SECURITY.md): public policy, scope, reporting and
  deployment boundaries.
- [README.md](../../../README.md): security model summary and installation
  caveats.
- [docs/spec/INDEX.md](../INDEX.md): spec directory and reading order.
- [mode-system.md](../agent-loop/mode-system.md): mode, PolicyStore and
  approval contract; note its shipped default (Yolo) and described dialog
  semantics need the alignment noted above.
- [security-model.md](../workspace/security-model.md) and
  [path-confinement.md](../workspace/path-confinement.md): workspace controls;
  see Documentation drift.
- [support-bundle.md](support-bundle.md): allowlisted redacted diagnostic
  bundle contract, refusal rules, bounds and recovery guidance.
- [mcp-security.md](../mcp/mcp-security.md), [mcp-architecture.md](../mcp/mcp-architecture.md),
  [mcp-transport.md](../mcp/mcp-transport.md): MCP trust, caps and transports.
- [plugin-framework.md](../plugins/plugin-framework.md),
  [developer-guide.md](../plugins/developer-guide.md),
  [plugins/README.md](../plugins/README.md): bundled vs external plugin tiers.
- [background-tasks.md](../agent-loop/background-tasks.md),
  [window-projects.md](../tui/window-projects.md),
  [git-workflow.md](../git-integration/git-workflow.md),
  [checkpoints/store.md](../checkpoints/store.md),
  [skills/agent-skills.md](../skills/agent-skills.md),
  [config/file-config.md](../config/file-config.md),
  [config/profiles.md](../config/profiles.md), and
  [lib/config_paths.cpp](../../../lib/config_paths.cpp): state layout and
  worktree/task ownership.
- [research-workflow-adr.md](../../plan/research-workflow-adr.md): research
  boundary obligations deferred to #766–#768 and G10.
- [docs/spec/TEMPLATE.md](../TEMPLATE.md) and
  [tests/gates/test_docs_truth.py](../../../tests/gates/test_docs_truth.py):
  doc conventions and truth checks.

### Revision history

| Date | Reason |
|---|---|
| 2026-12-14 | Initial threat model and trust-boundary spec for #760 acceptance item 1, audited against `2826ff77`; records existing tests/gates, documented drift, residual risks and planned hermetic/research regressions |
| 2026-12-15 | Baseline hermetic regression pass on `tests/security-regressions`: matrix rows and backlog status for G1–G5/G7–G9, verified defect fixes (NUL paths, shell substitutions, search cap, archive/staging hardening), and updated residual-risk wording |
