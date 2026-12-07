## Spec: Config Merge Semantics

### Purpose
Define the priority ordering and field-level override rules when multiple config
sources (file, env, flags, auto-detect) contribute to the final `Config` state.

### Ownership
- **Source files**: `src/main.cpp` (`parse_args`, `load_run_config`,
  `apply_cli_config_overrides`), `tui/tui_main.cpp` (`parse_tui_args`,
  `apply_global_config`, `apply_tui_cli_overrides`), `lib/config.cpp` (`load()`,
  `apply_environment()`, `save_global()`, `save_settings()`, `validate()`)
- **Test files**: `tests/run_tests.cpp` (config merge and intent preservation),
  `tests/bench_test.cpp` (`binary_driver_cli_flags_beat_the_workspace_amber_conf`),
  `tests/tui_pty_test.cpp` (`tui_cli_flags_beat_the_workspace_amber_conf`)

---

### Contract

| Dimension | Detail |
|-----------|--------|
| **Input** | Config file(s) + env vars + CLI flags + server auto-detect |
| **Output** | Single `Config` with deterministic field-level merge |
| **Error states** | Conflicting values → lower-priority source overwritten by higher. |
| **Invariants** | See below. |
| **Thread safety** | Startup only. |

### Invariants

1. Merge priority (highest to lowest): Env vars > `--config FILE` > CLI flags > `amber.conf` > `~/.config/amber/config` > defaults.
2. `model_explicit` and `context_explicit` flags prevent server auto-detect from overwriting user-specified values.
3. Provider fields (`api_base`, `api_key`, `model`, `context_size`) are stored in `~/.config/amber/config` only.
4. Non-provider fields are stored in `.amber/settings` only.
5. Server auto-detect only fills fields that are NOT marked explicit.
6. A workspace `amber.conf` is a **base layer**: its `api_base` is the endpoint only
   when no provider is selected. An explicit selection (`provider=` in the global
   config, `/set provider`) owns the endpoint and survives the load
   (`Config::load_workspace_defaults`), so a checkout that pins a local server
   cannot redirect a selected provider's traffic.
7. A named profile (`profile=` in the global config, or `<project>/.amber/profile`
   in the TUI) supplies the connection after the provider selection. The
   profile's model is authoritative over a stale global `model=`; the TUI applies
   the project pin after settings and before env. See `config/profiles.md`.

---

### Scenarios

#### [MS-01] Merge order — CLI flag overrides file

- **Given**: `amber.conf` has `model=qwen`, CLI flag `--model gpt-4`
- **Expected**: `cfg.model = "gpt-4"`, `cfg.model_explicit = true`.
- **On failure**: File value wins.

#### [MS-02] Merge order — env var overrides CLI flag

- **Given**: `AMBER_MODEL=claude`, CLI flag `--model gpt-4`
- **Expected**: `cfg.model = "claude"`.
- **On failure**: CLI flag wins.

#### [MS-03] Auto-detect only fills when not explicit

- **Given**: User set `model=gpt-4` explicitly, `context_size` left at 0
- **Input**: `apply_server_autodetect()` → server reports `model=llama`, `context_size=8192`
- **Expected**: `cfg.model = "gpt-4"` (unchanged), `cfg.context_size = 8192` (filled).
- **On failure**: User's explicit model overwritten.

#### [MS-03b] An explicit window is capped at the loaded window

- **Given**: `context_size=262144` explicit, server reports `context_size=194560`
- **Input**: `apply_server_autodetect()`
- **Expected**: `cfg.context_size = 194560`, `cfg.context_limit = 194560`; a lower
  explicit value still wins. A provider default is only a fallback and never
  sets `context_explicit`.
- **On failure**: A 262k budget is built for a 190k server.

#### [MS-04] Intent preservation on save

- **Given**: `model_explicit = false`, `context_explicit = false`
- **Input**: `cfg.save(path)`
- **Expected**: Saved file has `model=` (blank) and `context_size=0` — auto-detect will re-fire on next load.
- **Regression guard**: `config_save_preserves_autodetect_intent` test.

#### [MS-05] Provider vs project settings separation

- **Given**: `/set temperature 0.7` then `/model gpt-4`
- **Input**: Both commands
- **Expected**: `.amber/settings` contains `temperature=0.7`. `~/.config/amber/config` contains `model=gpt-4`. No cross-contamination.
- **On failure**: Provider fields leak into project settings or vice versa.

#### [MS-06] Both hosts load amber.conf as a base

- **Given**: `amber.conf` exists and pins `api_base`, global config has `provider=openrouter`
- **CLI and TUI**: the file is loaded through `load_workspace_defaults`, so the
  endpoint is openrouter's; every other key in the file applies
- **No provider selected**: the file's `api_base` is the endpoint
- **On failure**: a project file redirects the selected provider's traffic.

---

### Cross-references

- **Depends on**: `config/file-config.md`, `config/cli-config.md`, `config/ui-config.md`
- **Depended on by**: `llm-client/model-probe.md` (auto-detect)
- **Test coverage**: `tests/run_tests.cpp`: `config_save_preserves_autodetect_intent` (204), `config_blank_model_and_zero_context_stay_auto` (166), `autodetect_fills_only_auto_fields` (697), `workspace_config_never_overrides_a_selected_provider`;
  `tests/bench_test.cpp`: `binary_driver_cli_flags_beat_the_workspace_amber_conf`;
  `tests/tui_pty_test.cpp`: `tui_cli_flags_beat_the_workspace_amber_conf`.

### Known gaps

1. **No validation at merge time** — Invalid values from any source are only caught by `validate()` at the end.
2. **`save_settings()` omits `show_reasoning`** — Runtime-only toggle is not persisted across sessions.
