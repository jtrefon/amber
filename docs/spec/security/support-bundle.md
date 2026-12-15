# Spec: Redacted support bundle

- **Status:** implemented for the #761 diagnostics acceptance item (redacted
  support bundle; no credentials, no raw private transcripts/prompts, no
  automatic upload). The TUI slash-command surface is deliberately not part of
  this change; see [Surfaces](#surfaces).
- **Owner:** runtime/security maintainers. Update this document when the
  bundle schema, allowlist, bounds or redaction rules change.
- **Policy:** [SECURITY.md](../../../SECURITY.md) and
  [threat-model.md](threat-model.md) (TB-8) are the surrounding disclosure and
  state-handling contracts.
- **Code:** `include/agent/support_bundle.h`, `lib/support_bundle.cpp`,
  `src/main.cpp` (`--support-bundle`).
- **Tests:** `tests/support_bundle_test.cpp`.

## Purpose

A user reporting a defect needs a small, reviewable diagnostic artifact that
describes the build, host class and active connection without exposing the
things that make a transcript or log dangerous to share. The support bundle is
that artifact: an **allowlisted**, bounded, local directory written only when
the user explicitly asks for it.

It is not a crash reporter, telemetry client or log exporter. It has no network
code path, does not upload anything, does not call a model endpoint, and never
reads or embeds raw prompts, completions, session transcripts, task output,
watch journals, debug logs, error journals, state files or config file contents.

## Surface

```
amber-cli --support-bundle <dir>
```

The surface owns the invocation before the agent config is loaded for a run:
it answers before `detect_model`, plugin activation, `ensure_global_config` and
profile migration. It takes no other options and has no `--yes`/force path.
The TUI has no `/support` command yet; adding one later must follow the
command-tree mapper (`completions.json`, a handler bound to its leaf action, and
the pty journey rules) and can reuse the core writer.

### Exit codes

| Code | Meaning |
|---|---|
| `0` | Bundle written to a new or empty directory |
| `1` | I/O failure (cannot create the directory or write the files) |
| `2` | Usage error (missing/extra argument, empty or `-`-prefixed argument) |
| `3` | Target refused: exists non-empty, is a symlink, is not a directory, or is not a readable empty directory |
| `4` | Refused by a safety bound (the rendered bundle would exceed `bundle_bytes`) |

### Target handling

- A **new path** or an **existing empty plain directory** is accepted. The
  directory is created/narrowed to `0700`; both files are written atomically by
  `write_private_file` at mode `0600`.
- An existing **non-empty directory**, a **regular file**, a **symlink**, or an
  unreadable directory is refused with exit `3`; nothing is overwritten or
  removed.
- The two fixed filenames are `support.json` and `SUMMARY.md`. A failed second
  write removes the first file; no arbitrary path comes from configuration.
- Output is deterministic for identical local state: no wall-clock timestamp,
  no random id, stable key ordering (nlohmann object ordering and sorted
  `refused_fields`). Running twice into two new directories yields identical
  bytes.

## Bundle layout

Exactly two files:

| File | Contents |
|---|---|
| `support.json` | Machine-readable document, schema `amber-support-bundle`, version `1` |
| `SUMMARY.md` | Human-readable rendering of the same allowlisted fields plus the recovery guidance |

### `support.json` schema

```json
{
  "schema": "amber-support-bundle",
  "schema_version": 1,
  "engine": {
    "version": "<kVersion>",
    "build_date": "<kBuildDate>",
    "source_revision": "<kSourceRevision or empty>"
  },
  "platform": {
    "os": "Darwin",
    "os_release": "25.x",
    "arch": "arm64",
    "terminal": "xterm-256color",
    "stdin_is_tty": false,
    "stdout_is_tty": false
  },
  "provider": {
    "name": "custom",
    "model": "gpt-4o-mini",
    "profile": "default",
    "flavor": "openai"
  },
  "counters": {
    "sessions": {"count": 0, "capped": false},
    "tasks": {
      "records": 0,
      "window": 200,
      "truncated": false,
      "skipped": 0,
      "terminal": 0,
      "active": 0,
      "undelivered": 0,
      "by_kind": {"command": 0, "watch": 0, "worker": 0},
      "by_state": {
        "queued": 0, "running": 0, "succeeded": 0, "failed": 0,
        "cancelled": 0, "timed_out": 0, "interrupted": 0, "unknown": 0
      }
    },
    "plugins": {
      "configured": 0, "enabled": 0, "disabled": 0,
      "external_state_entries": 0, "skipped": 0, "capped": false
    }
  },
  "redaction": {"policy": "allowlist", "refused_fields": []},
  "limits": {
    "field_chars": 128,
    "task_record_window": 200,
    "directory_entries": 4096,
    "config_file_bytes": 65536,
    "bundle_bytes": 65536
  },
  "recovery": {
    "task_state_transitions": {
      "running_at_restart": "unknown",
      "queued_at_restart": "cancelled",
      "running_at_clean_shutdown": "interrupted",
      "terminal_states": ["succeeded", "failed", "cancelled", "timed_out", "interrupted", "unknown"]
    },
    "steps": ["...static guidance strings..."]
  }
}
```

`engine.source_revision` is the revision stamped by `./configure`; it is an
empty string when the build provenance was not recorded (for example a dirty
tree) and is never guessed from the current checkout. Unset optional dynamic
fields (`model`, `terminal`, etc.; empty identity field) are JSON `null` in
`support.json` and render as `(unset)` in `SUMMARY.md`.

### Identity resolution

`provider.*` mirrors the CLI's read-only config layering: global selection
(`apply_global_selection`, including a named profile and its provider files),
project `amber.conf` base layer (`load_workspace_defaults`), the global model
override, and allowlisted `AMBER_*` environment overrides
(`Config::apply_environment`). It intentionally does **not** run
`ensure_default_profile`, provider probes, model catalog refresh or any write.
The TUI project pin (`.amber/profile`) is not applied because this is the CLI
surface. Only `provider_name`, `model`, `profile_name` and `flavor` reach the
bundle; `api_base`, `api_key`, headers, environment dumps, `AMBER_API_KEY`,
wallet tokens and all other config fields are never emitted.

`platform` uses `uname` (sysname/release/machine), `TERM` and the two `isatty`
booleans. No username, hostname, distro, shell, workspace path or process argv
is collected.

### Counters and bounds

All counters are aggregates over persisted metadata only:

| Counter | Source and bound |
|---|---|
| `sessions.count` | Immediate plain `.json` files in `<state>/sessions`, excluding `index.json`/`workspace.json`; symlinks, directories and other names are skipped. No session file is parsed or opened. Directory entry scan capped at `directory_scan_limit` (4096); `capped=true` when the cap was reached, so the count is a lower bound. |
| `tasks.*` | `TaskStore::list()` reads valid record metadata through the existing retention window (newest `TaskStore::kRecordLimit = 200` records; its own scan cap is 4096). Only `kind`, `state`, `notify`, `delivered_at_ms` and terminal classification are read; label, command, goal, progress, result, error, paths and owner strings are never copied out. Malformed/new-schema records are skipped and counted in `skipped`. `window` is the effective cap (min of option and 200, floor 1); `truncated=true` when the returned list filled that window. `by_kind` and `by_state` cover the fixed enum sets, `terminal`/`active` split by the state machine, and `undelivered` counts persisted completions waiting for an inbox ack (terminal, non-silent, `delivered_at_ms == 0`). |
| `plugins.*` | Global `<config>/plugins/<id>/plugin.conf` files are parsed for an explicit `enabled=1|true|on` or `0|false|off` line; ids, comments and settings are never emitted. `configured = enabled + disabled`; malformed, empty, unreadable or oversized files count in `skipped`. `<config>/plugins/state.json` contributes only the number of top-level entries (`external_state_entries`) when it is a JSON object; oversized/malformed/non-object files count in `skipped`. Directory entry scan is capped and flags `capped`. |

Every persisted-state file read is bounded: `plugin.conf` and `state.json` are
read with a hard `config_file_bytes` (64 KiB) buffer before parsing; directory
scans stop at `directory_scan_limit`; task reads use the existing bounded
`TaskStore` API. The total rendered JSON + Markdown size is checked against
`bundle_bytes` (64 KiB) before any target directory is touched; exceeding it
returns exit `4`.

### State transitions and recovery guidance

Task records persist the **current** state, not a transition history. The
bundle therefore reports the current-state distribution and the documented
recovery transitions rather than inventing a history:

- A `Running` record from a previous process is restored as `Unknown` (ended at
  its last activity).
- A `Queued` record at restart becomes `Cancelled` (reason: host restarted
  before start).
- A clean shutdown moves `Running` to `Interrupted` and `Queued` to `Cancelled`.
- Terminal states (`succeeded`, `failed`, `cancelled`, `timed_out`,
  `interrupted`, `unknown`) are immutable.

`recovery.steps` is static, reviewed guidance: confirm version/build identity,
review the non-secret provider identity, inspect task counters and records
privately, enable `/set debug on` only for a minimal reproduction (debug logs
and transcripts may contain secrets and are not in this bundle), treat
`<refused>` as a withheld ambiguous/credential-shaped field, and remember the
bundle is local-only and never uploaded. See
[background-tasks.md](../agent-loop/background-tasks.md) for the full state
machine and [config paths](../config/file-config.md) for where the private
records live.

## Redaction contract

Never collected, read into the bundle, or emitted:

- API keys, OAuth/bearer tokens, wallet/balance tokens, headers, auth cookies;
- credential-bearing or userinfo URLs, endpoints, query strings;
- environment dumps, argv, shell history, usernames, hostnames, absolute
  workspace/home paths;
- raw prompts, completions, reasoning, session transcripts, checkpoints,
  memories, skills, MCP configs, plugin settings, task labels/commands/goals/
  progress/errors/output/artifacts, watch journals;
- error journals, debug/HTTP dumps, transcripts, raw log files, arbitrary file
  contents;
- raw config/state files (only allowlisted fields are materialized in memory).

Dynamic identity fields (`platform.os`, `os_release`, `arch`, `terminal` and
`provider.name`, `model`, `profile`, `flavor`) pass through one sanitizer:

- empty value -> JSON `null` (not refused);
- longer than `field_chars` (128) -> refused;
- any character outside `A-Z a-z 0-9 . _ : / + -` (no whitespace, control,
  quotes, `@`, `?`, `=`, `&`, `#`, `~`, backslash) -> refused;
- starts with `/` or contains `..` (path-like/ambiguous) -> refused;
- matches a known credential shape (`sk-...`, `AKIA...`, `AIza...`,
  `ghp_`/`gho_`/`ghu_`/`ghs_`/`ghr_...`, `xox...`, `Bearer ...`,
  `-----BEGIN ... PRIVATE KEY-----`, a JWT-shaped `eyJ...`, URL userinfo, or
  an opaque 40+ char token-shaped run) -> refused.

A refused value is replaced with the literal string `"<refused>"` and its
dotted path (for example `provider.model` or `platform.terminal`) is recorded
in `redaction.refused_fields` (sorted). The value itself, the matching rule and
any prefix/suffix of the refused value never appear. `SUMMARY.md` repeats the
same `<refused>` markers and field names. Static template text and build
constants are fixed at compile time; no free-form config/state string is ever
copied into either file.

## Tests

`tests/support_bundle_test.cpp` (hermetic; scratch XDG roots and project,
no model/network):

- `support_bundle_contains_identity_counters_and_guidance` — allowlisted
  schema/identity/platform/counters, private modes (`0700`/`0600`), determinism,
  task state/kind/queue counts, skipped malformed task, plugin state counts,
  and sentinel secrets in profile/transcript/log/task/plugin/env inputs absent
  from both files.
- `support_bundle_refuses_credential_shaped_fields_and_never_emits_secrets` —
  credential-shaped model/terminal refusal, sorted `refused_fields`, secret
  sentinels absent.
- `support_bundle_accepts_safe_identity_tokens_and_refuses_ambiguous_ones` —
  allowed punctuation accepted; long, whitespace, path-like, `..` and
  credential-shaped values refused; unset model/terminal render null/`(unset)`.
- `support_bundle_bounds_scans_and_task_windows` — directory and task window
  caps, `capped`/`truncated` flags, configured limits echoed.
- `support_bundle_plugin_state_parses_enabled_values_and_skips_bad_entries` —
  all enabled/disabled spellings, malformed/empty/comment/symlink/non-dir
  entries skipped, `state.json` object entries counted without settings.
- `support_bundle_plugin_state_enforces_file_caps_and_parse_failures` —
  oversized files and malformed/non-object `state.json` skipped.
- `support_bundle_empty_state_is_zeroed` — absent persisted state produces zero
  counters without creating directories.
- `support_bundle_resolves_identity_layers_without_writing_state` — global
  profile + project `amber.conf` + `AMBER_MODEL` precedence, and no profile
  migration/global config/state directory created.
- `support_bundle_target_refusals_usage_and_size_caps` — usage exit `2`, byte
  cap exit `4`, empty target accepted, non-empty/file/symlink/unreadable target
  refused with exit `3` and untouched contents, I/O failure exit `1`.

## Surfaces

| Surface | Status |
|---|---|
| `amber-cli --support-bundle <dir>` | Implemented; documented in `man/amber-cli.1`, README and SECURITY.md |
| TUI slash command | Not added. There is no `/support` node in `completions.json`; adding one later requires the mapper contract and a TUI journey/pty test. The core writer in `lib/support_bundle.cpp` is reusable, but no code-side command is registered eagerly. |

## Cross-references

- [SECURITY.md](../../../SECURITY.md): reporting policy; never include live
  keys, transcripts or customer data.
- [threat-model.md](threat-model.md): TB-8 state/credential boundaries; the
  support bundle is the supported redacted diagnostic export.
- [background-tasks.md](../agent-loop/background-tasks.md): task record,
  restart and retention rules summarized by the counters.
- [config/profiles.md](../config/profiles.md): profile storage and key
  masking; profiles are read only for non-secret identity fields.
- [config_paths.cpp](../../../lib/config_paths.cpp): the single layout source
  used to find sessions, tasks, logs and plugin state.
- [command-tree.md](../tui/command-tree.md): rules for a future TUI surface.
- [e2e-testing.md](../tui/e2e-testing.md): if a future CLI journey is added for
  the bundle, it belongs in the journey matrix and baseline like any other.

### Revision history

| Date | Reason |
|---|---|
| 2026-12-15 | Initial contract and implementation for #761 diagnostics: CLI-only redacted allowlisted bundle, bounds, refusal rules, deterministic output and hermetic tests |
