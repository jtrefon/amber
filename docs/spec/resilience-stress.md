# Bounded baseline resilience stress

- **Status:** baseline contract for #759's bounded stress item. It predeclares
  the host constraints, scenarios, metrics and ceilings of the short local
  harness (`make stress`). It is **not** the final 24-hour qualification: the
  final duration and ceilings for each OS remain maintainer-agreed before that
  run.
- **Owner:** runtime maintainers.
- **Harness:** `tests/resilience_stress_main.cpp` (binary
  `$(BUILD_DIR)/resilience_stress`), shared measurement/ceiling logic in
  `tests/stress_support.{h,cpp}`, targeted ceiling and guard tests in
  `tests/resilience_stress_test.cpp`. No live model, no paid call, no endpoint
  change, no network, no Docker.
- **Issue:** #759. The #621 tab-switch/redraw freeze and the final
  research-enabled candidate repeat stay separate items.

## Purpose and scope

The baseline stress item asks whether the runtime stays bounded under
repeated, overlapping use of the paths that hold state or threads: concurrent
workers and sessions, streaming, provider switching, cancellation and shutdown,
restart, interrupted writes, stale completion messages, checkpoint/rollback,
and migration. The unit, pty and benchmark suites pin each behaviour; this
harness runs them together in bounded steps and measures process RSS, open
file descriptors, thread count, scratch disk use and step responsiveness
against ceilings declared **before** the run.

It is deliberately one process, one deterministic fake world, short by
default. It is a baseline detector for leaks, hangs and recovery regressions,
not a soak, not a throughput benchmark and not evidence about model quality.

## Supported host constraints and guards

The harness supports Linux (glibc, `/proc`) and macOS (Darwin, Mach task info)
with `git` available. It refuses to start (exit 2) when any guard fails:

| Guard | Rule | Sampling |
|---|---|---|
| Memory headroom | >= 30% available, fail closed if unknown | macOS `sysctl kern.memorystatus_level`; Linux `/proc/meminfo` `MemAvailable` / `MemTotal` |
| Free disk on scratch | >= 512 MiB for the scratch tree, fail closed if unknown | `statvfs` on the created scratch directory |
| Required tool | `git --version` succeeds | `git` argv exec |
| Bounded parallelism | `--workers` in `1..16`; `--steps` in `1..200` | arguments validated before work |
| Bounded duration | `--max-seconds` in `(0, 300]`; default 45 s; hard watchdog at `ceil(max-seconds) + 5` s | steady clock + `alarm` backstop |

The guard has no bypass flag. The shared-host rule from the operator
instructions applies: below 30% memory headroom or low disk, stop or free the
resource instead of running. A ceiling override (`--max-rss-mib` and friends)
is allowed for experimentation and for exercising the failure path; host
guards remain mandatory.

## Proposed bounded workload

`make stress` runs `--steps 12 --workers 4` by default (override with
`STRESS_ARGS`). Every step exercises each scenario once in a fresh or
persistent scratch tree under `$TMPDIR/amber-stress-XXXXXX`; the scratch tree
is removed on normal exit. All fakes are in-process (`LLMClient` implementations
and a real `StreamDecoder`); no socket or external service is opened.

| Scenario | What one step does | Invariant asserted |
|---|---|---|
| `concurrent_sessions_workers` | Spawns `workers` `SubAgentExecutor` tasks split across two owners, with a barrier in the fake client so they actually run concurrently; waits for every terminal record, verifies task persistence and worker transcripts, then shuts the executor down | Unique ids, one terminal `Succeeded` state per task, owner-scoped `list`, persisted record and non-empty transcript per task, executor active count 0, threads joined |
| `streaming_cancel` | Feeds an OpenAI SSE stream through the real `StreamDecoder` in small chunks; runs a real `Agent` turn through a chunked streaming fake client; then cancels a second streaming turn from another thread while the fake is emitting | Assembled content/chunk count/usage/finalize match; streamed reply and token hook count match; cancelled turn returns empty, records cancellation status and injects no fabricated error message |
| `provider_switch` | Saves two named profiles, runs a turn on the first, then switches the same `Agent` between profiles with `set_provider` and runs turns; fake clients tag the connection they were built with | Reply, snapshot provider/model/api_base and client request log follow the switch; conversation history and owner/session identity survive each switch |
| `cancellation_shutdown` | Runs `workers` blocked workers twice: first cancels each through `TaskService`, then shuts the executor down while workers are running | Every cancelled record is `Cancelled`; shutdown joins every executor thread and leaves no active workers; no unknown/hung task remains |
| `restart_recovery` | Persists `Running`, `Queued` and completed records, drops the service without shutdown (crash), restores in a new service (running -> `Unknown`, queued -> `Cancelled`, terminal unchanged), then exercises clean `shutdown()` (running -> `Interrupted`, queued -> `Cancelled`) and a second restore | State rules survive each restart and disk state matches memory; progress and terminal states are preserved |
| `interrupted_writes` | Saves good task records next to leftover `.tmp-crash` partials, malformed JSON and a newer-schema record; overwrites a profile and a private file while stale temp siblings exist | Good records load, malformed/future records are counted as skipped, atomic writes keep the newest profile/private content, and temp siblings never become records |
| `stale_messages` | Completes a task, takes the digest, posts a duplicate completion, acks it, then posts the same id again and sends late `started`/`progress`/`finish`/`cancel` transitions; completes another task without acking, restarts the service/inbox, seeds undelivered, acks once and restores again | Duplicate before ack stays one pending entry; acked id is not re-delivered; late transitions leave the terminal record unchanged; restart seeds only the undelivered record and never delivers an acked one again |
| `checkpoint_rollback` | In a real temporary git repository, snapshots an initial turn, modifies tracked and untracked files, creates post-turn checkpoints, simulates a stale private index lock on every third step, and rolls back to turn 0 with `CheckpointService` | Rollback restores turn-0 content, removes untracked files from the snapshot, clears the stale lock, and never moves user `HEAD` or the real index |
| `migration` | In an isolated XDG/project root, exercises first-run profile migration from legacy config and its non-clobber idempotency across steps, legacy project settings/session adoption without overwriting state, and repeated `secure_private_state()` mode narrowing | Default profile migrates once and preserves later edits; legacy originals stay and state copies are adopted once; private files/directories converge to 0600/0700 idempotently |

`stale_messages` means restart-duplicate task completions, inbox idempotency and
late task transitions. Provider prompt-history staleness and stale model
catalogue responses are covered by their existing unit tests, not here.

## Metrics, ceilings and pass/fail

Sampled at baseline, after every scenario step (for peaks) and at the end:

- **RSS:** current resident set and peak RSS (`getrusage` peak normalized to
  KiB; macOS bytes vs Linux KiB handled explicitly).
- **Open FDs:** count of `/proc/self/fd` (Linux) or `/dev/fd` (macOS).
- **Threads:** `/proc/self/status` `Threads:` (Linux) or Mach
  `task_basic_info.thread_count` (macOS).
- **Scratch disk:** recursive regular-file bytes under the scratch root.
- **Responsiveness:** wall time of every scenario step, summarized as p50,
  p99 and max; total run wall time.

Default ceilings (override each with the matching `--max-*-*` flag):

| Metric | Default ceiling | Rationale |
|---|---:|---|
| Peak RSS | 256 MiB | generous absolute bound for one-process hermetic work; catches accumulation far above the binary's footprint |
| RSS growth (final - baseline) | 32 MiB | a steady workload should not retain steps' allocations; catches leaks across steps |
| Final open FDs | 128 | bounded descriptor use; also requires `final <= baseline + 16` |
| Open FD growth | 16 | catches an unclosed fd per step/worker |
| Peak threads | 32 | default 4 workers plus runtime threads; max workers is 16 |
| Final thread growth | 4 | workers are joined before the step returns; catches leaked/detached threads |
| Step latency p99 | 2000 ms | measured checkpoint steps run ~0.8 s from git subprocesses; 2 s still flags a blocked/frozen step under shared-runner noise |
| Step latency max | 5000 ms | absolute pathology bound for a single step |
| Total wall time | 45 s | default bounded run; configurable up to 300 s |
| Scratch disk | 64 MiB | artifacts/checkpoints/logs stay bounded; scratch is removed after the run |

Exit status: `0` all scenario invariants and ceiling checks passed; `1` a
scenario invariant or ceiling/duration/disk check failed; `2` usage error or a
mandatory host guard refused the run; `3` the hard watchdog fired because the
run hung past `ceil(max-seconds) + 5`. `--json PATH` writes the same metrics,
checks and failures as JSON for evidence without changing the verdict.

The harness does not compare against a committed RSS/latency baseline: wall
time and RSS move with the host and compiler, and a false-precision baseline is
the failure mode `docs/ci-local.md` records. Ceilings are absolute and growth
bounds; a regression is a failed invariant or a breach of a declared ceiling.

## Relationship to existing coverage

The harness complements, rather than replaces, the existing deterministic
evidence:

- tasks/workers/restart/inbox: `tests/task_service_test.cpp`,
  `tests/task_store_test.cpp`, `tests/task_inbox_test.cpp`,
  `tests/agent_loop_test.cpp` (`subagent_*`, `delegate_*`)
- streaming and cancellation: `tests/run_tests.cpp` (`llm_streaming_*`,
  `openai_stream*`), `tests/agent_loop_test.cpp` (`agent_loop_cancel_*`)
- provider switching: `tests/agent_loop_test.cpp`
  (`agent_provider_switch_*`), `tests/tui_agent_e2e_test.cpp`
- checkpoints/rollback: `tests/checkpoint_test.cpp`,
  `tests/worktree_test.cpp`
- migration: `tests/profiles_test.cpp`, `tests/run_tests.cpp`
  (`workspace_adopts_legacy_state_without_deleting_it`,
  `private_migration_*`), `tests/tui_pty_test.cpp`
  (`profile_migration_does_not_persist_the_environment`)
- endpoint/transport faults and platform journeys: `tests/agent_e2e_faults_test.cpp`,
  `tests/tui_agent_e2e_test.cpp`, `tests/tui_pty_test.cpp`

It is **not** added to `make test` or CI: the default run is short but it is
a manual evidence command, and a shared-runner resource ceiling must not become
a flaky merge gate. `make test` runs the ceiling/guard unit tests only.

## Remaining before final qualification

The following are explicitly **not** claimed by this baseline and need
maintainer agreement before the final 24-hour run:

1. **Duration and host allocation:** 24 hours per supported OS (Linux and
   macOS), on dedicated hosts, not shared with other agents; exact OS/build,
   filesystem and hardware recorded with the run.
2. **Final ceilings:** agree final RSS/peak/growth, FD, thread, latency,
   disk and retention ceilings from the baseline measurements; the defaults
   above are baseline bounds, not a 24h qualification promise.
3. **Workload rate and mix:** long-horizon cadence, pty/TUI session churn,
   loopback HTTP provider/streaming transport, external plugin/MCP subprocess
   teardown and process-group checks, real `JobService`/watch tasks, and log
   retention behavior over many hours.
4. **Final research-enabled candidate:** repeat against the accepted research
   candidate revision, recording durable recovery, cross-owner/process
   isolation, no lost/duplicated actions, plugin disable/close and exact
   revisions. No paid inference or endpoint changes; hermetic fixtures first.
5. **#621 freeze root cause:** separate lane; this harness does not diagnose
   or fix the TUI tab-switch/redraw freeze and does not count as its detector.
