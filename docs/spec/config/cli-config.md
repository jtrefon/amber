## Spec: CLI Config (Flags)

### Purpose
Process command-line flags for both the headless CLI (`amber-cli`) and the TUI
(`amber`). Flags override config file values and are themselves overridden
by environment variables.

### Ownership
- **Source files**: `src/main.cpp` (`parse_args`, `load_run_config`,
  `apply_cli_config_overrides`), `tui/tui_main.cpp` (`parse_tui_args`,
  `apply_tui_cli_overrides`), `lib/config.cpp` (flag application)
- **Test files**: `tests/bench_test.cpp`
  (`binary_driver_cli_flags_beat_the_workspace_amber_conf`),
  `tests/tui_pty_test.cpp` (`tui_cli_flags_beat_the_workspace_amber_conf`).

---

### Contract

| Dimension | Detail |
|-----------|--------|
| **Input** | `argc`/`argv` |
| **Output** | `Config` fields set from flags |
| **Error states** | Unknown flag → usage message + exit. |
| **Invariants** | See below. |
| **Thread safety** | Startup only. |

### Invariants

1. `--model` sets `model_explicit = true`.
2. `--config FILE` loads an additional config file over the current state.
3. `--yes` / `--yolo` enables auto-approval (CLI only).
4. `--no-stream` disables SSE streaming in both hosts.
5. CLI flags override file config but are overridden by environment variables.

---

### Scenarios

#### [CC-01] CLI — `--model` sets explicit

- **Input**: `amber-cli --model gpt-4`
- **Expected**: `cfg.model = "gpt-4"`, `cfg.model_explicit = true`. Server auto-detect does not override.
- **On failure**: `model_explicit` remains false.

#### [CC-02] CLI — `--yes` auto-approves

- **Input**: `amber-cli --yes --prompt "run command"`
- **Expected**: `auto_approve = true`. Approval hook returns `AllowSession` for all gated tools.
- **On failure**: User prompted on non-TTY.

#### [CC-03] CLI — `--config` chain-loads

- **Input**: `amber-cli --config custom.conf`
- **Expected**: `cfg.load("custom.conf")` called after defaults and `amber.conf` but before env vars.
- **On failure**: File not found → silent (same as `load()` behaviour).

#### [CC-04] TUI — `--no-stream`

- **Input**: `amber --no-stream`
- **Expected**: `cfg.stream = false`. Agent uses buffered chat instead of SSE.
- **On failure**: Stream still enabled.

#### [CC-05] Unknown flag

- **Input**: `amber-cli --bogus`
- **Expected**: Usage message printed. Program exits.
- **On failure**: Crash or silent ignore.

#### [CC-06] `--help` / `--version`

- **Input**: `amber-cli --help` or `amber-cli --version`
- **Expected**: Prints usage/version string, exits.
- **On failure**: Continues execution.

---

### Cross-references

- **Depends on**: `config/merge-semantics.md`
- **Depended on by**: `config/ui-config.md`
- **Test coverage**: `tests/bench_test.cpp`
  (`binary_driver_cli_flags_beat_the_workspace_amber_conf`),
  `tests/tui_pty_test.cpp` (`tui_cli_flags_beat_the_workspace_amber_conf`).

### Known gaps

1. **No `--temperature` or `--max-tokens` flags** — These can only be set via config file or env var.
2. **No `--verbose` or `--debug` flag** — Debug logging requires config file or env var.
