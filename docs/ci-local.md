# Local CI parity: why pushes fail, and the one command that prevents it

This page exists because a run of eleven pipeline failures over two days had
four causes, and three of them were decidable before the push. The gates are
stricter than the local loop was; this page makes the local loop match them.

Measured over the 200 most recent CI runs (2026-11-16 to 2026-11-18):

| Cause | Failures | Deterministic? | Local signal that existed |
|---|---:|---|---|
| Hermetic wall-time ceiling (`t-07-planning-multi-file`, 113 ms baseline, 763–1012 ms observed) | 4 | no: shared-runner scheduling | none; the ceiling was too tight for its own noise |
| Coverage per-file **branch ratchet** (`lib/prompt_assembler.cpp`, 22 uncovered decisions, baseline 0, slack 3) | 2 | yes | `make coverage`, but the ratchet only *enforced* with `BRANCH_RATCHET_ENFORCE=true` |
| macOS-only pty timing (`a click outside the menu did not close it`) | 1 | no: UI timing on a loaded runner | pty suite, but only on a Mac and only once |
| clang++ warning-as-error (`-Wmismatched-tags`: class vs struct) | 1 | yes | the default build used one compiler; the dual-compiler build was CI-only |
| A cancelled gating job read as red (`ci-gate`) | 2 | no: watchdog / merge-train cancellation | none; a cancelled job is not a code verdict |
| Watchdog infrastructure failure | 1 | no | none |

Two conclusions:

1. **Four of eleven were a gate measuring noise, not code.** Wall time is
   machine-dependent even with a fake LLM; a 2x+500 ms ceiling on a 113 ms
   scenario turns one scheduling slice into a red main. The gate now keeps the
   ratio for long scenarios and adds an absolute `+2000 ms` headroom floor for
   short ones. Tokens and calls remain the precise axes.
2. **The other deterministic failures were locally checkable but not in the
   pre-PR loop.** The loop said `make verify`; the pipeline also builds two
   compilers with `-Werror`, enforces per-file branch coverage, and runs the
   macOS pty suite. Only the last is genuinely CI-only.

The local mirror also had two holes that only macOS exposed, and both made
`make check` red on the development host:

- five `install-deps` gate tests failed because the script expanded empty arrays
  under `set -u`; bash 3.2 (macOS) treats `"${empty[@]}"` as unbound where bash 5
  does not. The script now uses the `${arr[@]+"${arr[@]}"}` idiom, so the gate
  tests pass on both shells.
- seven prompt-library blocks were Linux-only (`readelf`, ELF `.so` naming,
  GCC `-fopt-info-vec`/`-fanalyzer`, GNU `sed`) or tripped `pipefail` through
  `grep -q`'s SIGPIPE. The checker now honours `# platform: linux` and
  `# requires: <tool>` (reported as `skip`, never as `pass`), the portable
  entries use POSIX-safe `sed`/`grep`, and `make check` passes on macOS with 5
  explicit skips instead of 7 failures.

## The one command

```sh
make preflight
```

It runs, in order:

| Step | What it proves | CI job it mirrors |
|---|---|---|
| `make verify` | static gates (including the gate tests, `library-check` and the journey matrix), `make test`, `bench-check`, full `lint`, `analyze`, `smoketest` | `static-gates`, `content-gates`, `build-hygiene`, `journey-matrix`, `build-and-test`, `bench-efficiency`, `lint`, `analyze` |
| `make check-compilers` | the whole tree builds under `g++` and `clang++` with `WERROR=1` | `build-and-test (g++)`, `build-and-test (clang++)` |
| `make agent-eval` | the CLI journeys, policy-zoo separation, trace corpus and long-horizon repository journeys, each against its committed baseline | `agent-e2e` |
| `make tui-agent-e2e` | the TUI journeys, if the change can reach them | `tui-agent-e2e` (Linux) and the macOS repeat |
| `./tests/tmux_smoke.sh ./amber` | the real binary in a real tmux pane (`screen-256color`), if tmux is installed | `build-and-test-macos` |

`make preflight` is deliberately not part of `make test`: it is slow, it cleans
the tree twice, and it is a pre-push ritual, not a per-commit one. Before each
push, `make verify-quick` is still the fast loop.

### Prerequisites

The analyzers are pinned to what CI runs. On a Homebrew Mac the pinned LLVM is
keg-only, so `clang-tidy`/`clang-format` may not be on PATH even when llvm@18 is
installed:

```sh
export PATH="$(brew --prefix llvm@18)/bin:$PATH"   # clang-tidy 18 / clang-format 18
make doctor      # names any analyzer that still cannot reproduce CI
make preflight
```

When the host cannot match the pin, `make verify-container` runs the same
mirror in the pinned image.

## The rules this adds

### 1. Wall time is a pathology check, not a benchmark

`make bench-check` compares prompt/completion tokens and tool calls at +10%,
and treats a scenario that passed and now fails as a regression. Those are
deterministic. Wall time is reported and compared at
`max(2 × baseline + 500 ms, baseline + 2000 ms)`. A short scenario may run a
second slower on a loaded runner without failing; a real hang, a synchronous
wait, or a filesystem regression still trips it. Do not add a `bench-allow:`
for wall time unless the measured regression is reproducible on an idle host.

A waiver is `bench-allow: <reason> until YYYY-MM-DD` in the PR body. It needs
the maintainer review recorded in the PR, expires within **30 days**, and an
expired or undated line fails the gate closed. The active waiver is printed in
the run summary and annotated on the PR, so it cannot be invisible. Only a
measured regression is waivable: a missing baseline scenario, a corpus below
the floor, or an additive cell is never covered.

A new scenario is additive until `make bench-baseline` graduates it into the
reviewed baseline; the baseline diff (tokens/calls per cell) is the review
evidence. A cell that must stay outside the baseline for one reviewed window
goes in `bench/results/harness-efficiency-additive.json` with an issue, a
reason and an expiry (maximum 30 days). The graduation prunes the record; an
unrecorded, expired or stale cell fails the gate.

### 2. A new decision branch needs a test for the path that did not happen

The per-file branch ratchet starts a new `lib/`, `tools/` or `plugins/` file at
zero uncovered decisions with 3 slack, and only shrinks. Line coverage at 80%
is not enough: a `return` that no test drives is exactly what the ratchet
catches (measured: `lib/prompt_assembler.cpp` had 94.3% added-line coverage and
22 uncovered decisions).

Reproduce it on Linux or in the parity container (it is destructive — gcov
rewrites every object):

```sh
# On a Linux host, or in a disposable clone that has the pinned toolchain:
BRANCH_RATCHET_ENFORCE=true make coverage BASE=origin/main
```

`make coverage` replaces every object with an instrumented one, so run it in a
disposable checkout or restore with `./configure && make clean && make`. From
macOS without a Linux host, use the parity image (`make parity-image`) with the
repository mounted; the gate itself is CI-authoritative.

If the uncovered branch is genuinely unreachable, that is a design finding:
remove the branch, or record the deliberate exception with
`make coverage-branch-baseline` and say why in the PR.

### 3. Both compilers build with warnings as errors

CI runs the matrix under `g++` and `clang++`; the default local build uses one.
A warning one compiler emits and the other does not is a CI-only surprise
(measured: `-Wmismatched-tags` on `class Config` vs `struct Config`). Run
`make check-compilers` before the PR, or `make verify-container` when the host's
clang is not the runner's version.

### 4. A cancelled job is not a code verdict

`ci-gate` treats `cancelled` as a failure because a cancelled gate measured
nothing. That is correct for the run, but it is not evidence about the commit:
the watchdog and the merge train cancel superseded runs. Before debugging a red
`ci-gate`, check whether the run was cancelled and whether a newer run exists
for the same branch and SHA (`gh run list --branch <branch> --limit 5`). Fix
the newer run, not the cancelled one.

### 5. A refreshed merge-train branch needs its `pull_request` run approved

`update-branch` with `GITHUB_TOKEN` creates a `pull_request` CI run for the new
head held at `action_required` (no jobs); a `workflow_dispatch` run finishes
green but does not attach checks to the PR, so `statusCheckRollup` stays empty
and the PR stays `BLOCKED`. The train's refresh step polls briefly for that
`pull_request` run, approves it (`POST /actions/runs/{id}/approve`), and only
falls back to `workflow_dispatch` with a warning annotation when no run appears
or approval is refused. If a labelled PR is stuck `BLOCKED` with an
`action_required` run, approving the run is the unblock; the re-arm step does
that automatically, and dispatches only when no `pull_request` run exists and
the head has zero check runs. Approval needs `actions: write`; a refusal is
visible in the run's warning annotation, not silent.

## What is genuinely CI-only

| Check | Why it cannot run locally | Closest local substitute |
|---|---|---|
| Coverage project/patch/branch gates | needs a gcov-instrumented rebuild with CI's gcc and gcovr 8.6; destructive. `tests/` and `bench/scenarios/` are declared not measured (the latter is oracle-scored template input, compiled by the benchmark at run time). | `make coverage BASE=origin/main` on Linux, or the parity container |
| macOS pty suite | needs the macOS ncurses/terminal stack | `make tui-agent-e2e REPEAT=2` on a Mac; the Linux pty suite still runs |
| Fuzzing | libFuzzer with a clang that ships it; Apple's does not | `make fuzz` on Linux; the seeds are checked in |
| Website audit | npm advisory database moves between runs | `cd website && npm run audit` |
| Wall-time pathology | shared-runner scheduling | the floored ceiling plus the reported ms on the run page |
| CodeQL | GitHub's C++ query pack runs only there; `cpp/path-injection` re-reports a moved sink as a new alert | keep the path read where it was, or dismiss with the measured reason (below) |
| Mutation (advisory, decided) | Mull 0.38 has no flag to ignore test stderr, and the suite prints diagnostics on purpose; the score moves with test selection | read the mutation report, not the check colour; it is outside `ci-gate` by the #703 decision |

Two of these are easy to misread as code failures:

- **CodeQL re-reports a moved path read as new.** PR #663 moved
  `agent.policy().init(agent::Workspace::policy_path())` into a helper; the
  behaviour was identical, but the workspace-derived path on its new line was a
  new `cpp/path-injection` alert and the check went red. An inline
  `// codeql[...]` suppression does not apply to that rule. Restoring the
  original statement shape turned it green. When a refactor moves a path
  expression, either leave the statement in place or dismiss the alert on the
  run page with the measurement that shows the path is confined.
- **The mutation workflow is red on ordinary test stderr.** Mull treats
  diagnostics from the test program as fatal ("Error messages are treated as
  fatal errors"), and `run_tests` prints them by design. The job is advisory and
  not in `ci-gate`: read the mutation report and the score, not the check.


## Before the PR

- [ ] `make preflight` is clean on the final commit.
- [ ] `make coverage BASE=origin/main` (or the container) is clean for a
      change in `lib/`, `tools/` or `plugins/`; new decision branches are
      exercised on both paths.
- [ ] `make agent-eval` for a harness/journey change; the journey report and
      the policy separation must be regression-free against their baselines.
- [ ] `make tui-agent-e2e REPEAT=2` for a TUI change; the pty suite was run
      twice, not once.
- [ ] `cd website && npm run audit` if the site or its dependencies changed.
- [ ] The PR body carries the manual end-to-end result (AGENTS.md requires it).
- [ ] A `bench-allow: <reason> until YYYY-MM-DD` is only for a reviewed change
      whose overhead is intended, expires within 30 days, and is not a way to
      quiet a flake. A new scenario either joins the baseline or has a dated
      additive record.

## Reading a failed job

| Job | First question |
|---|---|
| `complexity`, `nesting`, `class-size`, `debt`, `detach`, `hygiene`, `journey-matrix` | did you run `make verify-quick` on the final commit? |
| `build-and-test-macos` tmux step | run `./tests/tmux_smoke.sh ./amber` on a Mac with tmux |
| `bench-efficiency` | is the violation tokens/calls, or wall time? Only the first two are precise. |
| `coverage` | patch line/branch bar, or the per-file branch ratchet? |
| `build-and-test (clang++)` / `(g++)` | did `make check-compilers` pass locally? |
| `build-and-test-macos` | is the failing test pty/UI timing? Re-run with `--repeat`. |
| `agent-e2e` | a journey regressed: tokens/calls above +10%, a baseline journey missing or failing, or wall above the 2x + 500 ms ceiling. The table is on the run page. |
| `tui-agent-e2e` | did the pty journeys fail, or was a session force-killed? Re-run `make tui-agent-e2e REPEAT=2` on a Mac. |
| `ci-gate` | were any gating jobs *skipped* or *cancelled*? Read the run, not the summary. |
| `CodeQL` | did the diff move a path read? A moved sink is a new alert; restore the shape or dismiss it with the confinement measured. |
| `Mutation (advisory)` | is the report complete, and what is the score? A stderr message reddens the runner; the check is not a gate. |
| `website-build` | `npm run audit` before blaming the docs build. |
