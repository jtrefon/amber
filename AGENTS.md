# AGENTS.md, amber (cpp-agent)

C++17 AI agent harness: a core library (`libagent_core.a` + `libagent_tools.a`)
and the bundled plugin set (`libagent_plugins.a`), plus a headless CLI (`amber-cli`) and an ncurses TUI (`amber`, the flagship),
driven by an OpenAI-compatible LLM API.

## Build & verify

- `make` works from a fresh checkout: `GNUmakefile` auto-runs `./configure` to
  generate `Makefile` from `Makefile.in`. You rarely need to call `./configure`
  by hand.
- `make` builds everything (`lib cli tui`). The binaries and archive land in the
  repo root (`amber`, `amber-cli`, `libagent_core.a`, `libagent_tools.a`,
  `libagent_plugins.a`), in-tree, not in a `build/`.
- `make test` builds and runs the unit suite (`run_tests`). The binary is
  interrogable: `./run_tests --list` prints every test name, a positional
  argument is a substring filter (`./run_tests agent_loop`), and each test runs
  under a watchdog (`AMBER_TEST_TIMEOUT_MS`, default 120000) that names the
  hung test and exits non-zero instead of hanging the run. The TUI is driven
  end-to-end by `tui_pty_test`, which re-runs itself with
  `./tui_pty_test ./amber --repeat N` (each pass a fresh process) and refuses to
  pass when a session had to be SIGKILLed: a killed child never flushes gcov,
  so a green run would still report `tui/` as 0% covered. With `AMBER_EXIT_READY`
  set, the app prints `[amber] exit-ready` on the pty as the last thing it does;
  the harness treats a session that exits without that marker as failed, and its
  deadline for the whole quit path is `AMBER_PTY_EXIT_TIMEOUT_MS` (default 60000).
  `make check` is the **static gate umbrella**, not the whole pipeline: it runs
  `smoketest`, the `tests/build_hygiene.sh` invariants, the CI job inventory
  check (`ci-manifest`), class-size, nesting, debt, detach, prompt-lint,
  flake-lint, hygiene and header self-containment, the obfuscation guard, the gate tools'
  own tests, `library-check`, and a gate report that also runs complexity and
  duplicates. CI runs the same work as four jobs (`static-gates`,
  `content-gates`, `build-hygiene`, `journey-matrix`), so a class-size or
  nesting finding returns in minutes instead of queueing behind the header
  compile. It does not build the tree or run the tests. Use
  `make verify-quick` for the local mirror of the gating static jobs and
  `make verify` for the build/test/analyzer half; `make doctor` reports which
  analyzers cannot reproduce CI on this machine. **`make preflight` is the
  pre-push mirror**: it runs `verify`, then `make check-compilers` (a clean
  `WERROR=1` build under both `g++` and `clang++`, because the default build
  uses one compiler and the matrix uses two), then `make agent-e2e` and
  `make tui-agent-e2e`. The measured failure history and the CI-only remainder
  (coverage branch ratchet, macOS pty, fuzz, website audit) are in
  `docs/ci-local.md`. It also runs
  `tools/obfuscation_guard.py`, which scans tracked files for the signature of
  an injected payload (obfuscator markers, or a single line of code longer
  than 500 chars): every other gate reads a build or a metric, none of them
  reads file contents, which is how an obfuscated dropper sat in `website/`
  for months with a green build. The CI job has no `if:` — it runs on every
  PR, including docs- and website-only ones.
- **Measuring coverage:** `make coverage BASE=origin/main` performs the
  instrumented rebuild, runs the tests and then calls
  `tools/coverage_report.sh` — the same recipe as CI for the 80% project
  floor, the TUI floor and the patch gate; a local run cannot measure a
  different scope than the CI job. The per-file **branch ratchet is the
  exception**: it is report-only by default (`BRANCH_RATCHET_ENFORCE=false`)
  and its decision counts move with the compiler (CI pins gcc 13.3), so a
  local run does not faithfully reproduce it. Reproduce the ratchet with
  `BRANCH_RATCHET_ENFORCE=true make coverage` in the parity container; the
  rules and the measured failure history are in the branch-ratchet section
  below and `docs/ci-local.md`. A default argument on a gated declaration is
  a known trap: gcov attributes its construction branches to the declaration
  line, which the ratchet then counts as uncovered decisions. It is
  destructive (the normal objects are replaced); restore with
  `./configure && make clean && make`.
- **Functional coverage is a machine-checked matrix, not a doc.**
  `tests/journey_matrix.json` maps every documented command path, visible alias,
  bundled plugin capability, default tool, TUI-only action and interface surface
  to a journey, an `internal:`/`na:` reason, or a `deferred: #issue` gap.
  `make journey-matrix` (`tools/journey_matrix_check.py`, CI job
  `journey-matrix`) fails an unmapped source, a missing or unknown journey, a
  blank reason or an alias split from its target row;
  `make journey-matrix-release` refuses every deferred cell and is the 0.9
  release check. The capability inventory is generated from the live plugin
  declarations with `make capability-snapshot-update` and pinned by `make test`,
  so a new capability without a snapshot update and a matrix row is red twice.
  `docs/spec/tui/e2e-testing.md` is the one human-readable journey inventory
  (24 CLI, 27 TUI, 5 long-horizon).
- **`w/` and `.wt/*` are separate git worktrees inside this tree**, not the
  project. They carry their own `run_tests`, `tools/`, and stale test results
  (e.g. `w/`'s `1105 passed, 9 failed`). The repo root is the only source of
  truth: build and test here, and never read a sibling worktree's artefacts as
  this project's state.
- `make lint` runs **clang-tidy** over every project source (third_party
  excluded) using the `.clang-tidy` config in the repo root. **CI runs this
  full-tree on every PR**: the `push` trigger covers only `main`/`master`, so a
  feature-branch push starts no workflow, and an incremental selector miss could
  only be found after the merge. `make lint-changed BASE=...` is the fast local
  loop (`tools/affected_tus.py`); it is not the CI gate. `make analyze` runs
  **cppcheck** as an independent, cross-TU second opinion (slower; runs in
  parallel and skips the vendored nlohmann/json header). Both must come back
  clean before a commit.
- `make lint` is a **ratchet**, not a cliff: `tests/lint_baseline.json` records
  how many findings each (file, check) pair has, and the gate fails only when a
  count **grows**. That is what lets a check with existing findings be switched
  on at all — `readability-function-cognitive-complexity` is enabled that way
  (CX1), with 31 known findings. Fix findings and lower the counts with
  `make lint-baseline-update`; the file can only shrink. The counts are per
  (file, check) rather than per line, so edits that move code do not churn it.
  `tools/lint_baseline.py --report` prints the current counts.
- CI blocks on `make && make test` under **both** `g++` and `clang++`
  (`CXX=g++` / `CXX=clang++`). Both those jobs, and the macOS job, set
  `WERROR=1`, so a compiler or linker warning fails the build; the tree is at
  zero and stays there. Local builds keep the default (`WERROR=0`) so a
  developer's newer toolchain cannot block unrelated work: `make WERROR=1`
  opts in. `tests/build_hygiene.sh` **P14** asserts the knob still expands to
  `-Werror` and the platform's fatal-warnings flag, so it cannot silently
  measure nothing.
- `make lint` (clang-tidy) and `make analyze` (cppcheck) gate CI as separate
  compiler-agnostic jobs (single run each, independent of the compiler matrix).
  `.clang-tidy` also enables the `misc-unused-*` family (dead-code surface).
  cppcheck is version-sensitive: checks such as `uninitMemberVarNoCtor` only
  exist from 2.21, so an older cppcheck reports fewer findings and the gate is
  quietly weaker. `CPPCHECK_MIN_VERSION` (Makefile.in) is the pinned floor —
  `make analyze` fails closed below it — and CI installs exactly that version
  from conda-forge, so bump the two together. Its build dir
  (`/tmp/cppcheck_amber`) is kept between runs and cached in CI: only changed
  files are re-analyzed, which is the difference between ~7 min and ~40 s.
  `rm -rf /tmp/cppcheck_amber` for a from-scratch run.
- `make duplicates` runs the cross-file duplicate-block detector
  (`tools/duplicate_detector.py`); it is a gating CI job, and scans `plugins/` and
  `bench/` as well as `lib/ tools/ tui/ tests/ src/`. `make
  format-check-changed BASE=origin/main` is the incremental clang-format gate
  (changed files only); full-tree `make format-check` stays informational.
  clang-format is version-sensitive and the runner pins **18.1.3** (Ubuntu's
  `clang-format`), which disagrees with 23.x *and* with 18.1.8 on braced-init
  and line-break placement — so a locally "clean" tree can fail CI. Match the
  runner (`pip install clang-format==18.1.3`) before reformatting.
- **Plugin API source compatibility is gated** (`make api-check`, part of
  `static-gates` and `verify-quick`). `tests/api_snapshot.txt` records every
  public declaration of `plugin.h`, `plugin_core.h`, `plugin_capability.h`,
  `extensions.h` and `events.h`; the gate fails when one disappears or changes
  signature, while an addition passes (the policy is "additive changes are
  allowed"). `tests/api/public_consumer.cpp` is compiled against only those
  headers as a second oracle. ABI is not promised, and the snapshot is a
  source-level check, not a proof over every template instantiation. Record a
  reviewed additive change with `make api-snapshot-update` in the same PR.
- `make nesting` is a **cliff** (`tools/nesting_gate.py`: control-flow nesting
  > 4 fails). It is separate from NLOC/CCN because a 20-line function can be
  unreadable at five levels of nesting while a 40-line straight-line function is
  fine. Both `nesting` and `complexity` share `_lizard_version_check`.
- `make gate-report` runs the static gates in `GATES_RUN` (complexity, nesting,
  class-size, debt, hygiene, detach, prompt-lint, obfuscation, duplicates) and
  writes
  `artifacts/GATE_REPORT.md` plus `artifacts/gate-report.json` — one table with
  those verdicts, so "what did the static gates say?" is one file instead of
  six job logs. Every gating job in `tools/gates_manifest.py` appears in that
  table: measured here, or `skipped` with the local command or reason it is
  CI-only, so a missing gate cannot read as a passing one. It is not the whole
  pipeline: lint, cppcheck, format, tests and coverage are separate jobs.
  `make check` produces it and CI uploads it as a
  build artefact (GitHub's equivalent of an ADO build
  artefact: attached to the run, listed on the run page, downloadable with
  `gh run download <run-id>`). It also appends the table to
  `$GITHUB_STEP_SUMMARY`, so the verdicts render **on the run page itself** — an
  artefact alone is easy to miss, since it sits in a panel at the bottom of the run
  below every job and has to be downloaded. The coverage job does the same with the
  line/function percentages. Only the table goes inline; the full gate output stays
  in the job log and the artefact. The report never gates: a failure there is exit 2
  — a reporting failure, distinct from a gate finding something.
- **Local parity is a gate invariant.** Every gating CI job must have a local
  command (`make verify-quick`, `make verify`, or a dedicated target) or an
  explicit reason it is CI-only. `make verify-quick` runs the static gate set,
  `make verify` adds `make test`, the full-tree `make lint` and `make analyze`,
  and `make doctor` reports
  analyzer versions that cannot reproduce CI. A gate dropped from the local
  mirror is invisible: `tests/build_hygiene.sh` **P15** pins the command list so
  the mirror cannot silently shrink. When an analyzer cannot be installed at
  CI's pin, run the gate in the parity container rather than trusting a local
  result from a different major version. When clang-tidy 18 or cppcheck 2.22
  cannot be installed on the host, `make verify-container` runs the full mirror
  in the pinned image (`tools/parity/Dockerfile`); `make verify-quick-container`
  is the fast half. `make coverage BASE=<ref>` is the local coverage gate.
- `make ci-manifest` compares `.github/workflows/ci.yml` with
  `tools/gates_manifest.py`: every job must be in the inventory, every gating
  job must be in `ci-gate.needs`, and every gating job must name a local command
  or a reason it is CI-only. It runs inside `make check` and `make verify-quick`.
  Without it, a job can be added to the workflow, report a check run, and never
  be judged by the merge gate. It also rejects a step `if:` that references
  `matrix.*` in a job with no `strategy.matrix`: GitHub evaluates the missing
  context as false, so the step silently never runs (the macOS tmux smoke was
  dead that way), and a green job then claims a gate that never executed.
- `make library-check` executes the `run` blocks in the prompt library
  (`prompts/domains/coding/library/**/*.md`). A block marked `# manual:` is
  skipped on purpose; `# platform: linux` (or `darwin`) and
  `# requires: <tool>` skip a block on a host it cannot run on, and the summary
  reports the skip rather than counting it as a pass. Anything else that no
  longer runs is stale knowledge and fails the check. It is part of `make check`
  and `make verify-quick`, so a library content edit is gated even when no C++
  changed.
- `make ncurses` is a **ratchet** (`tools/ncurses_ratchet.py`): only files listed
  in `tests/ncurses_baseline.json` may include a curses header, and the list can
  only shrink (`make ncurses-update` records a removal). The terminal adapter
  (`tui/terminal.cpp`) is the new exception; every other TUI module paints into
  `tui::Surface`. A missing baseline or a scan below the file floor exits 2, so
  a broken measurement cannot read as a pass.
- `make hygiene` is a **cliff** (`tools/hygiene_gate.py`): no `using namespace`
  in a header, no raw `new`/`delete` in owned source, `lib/` and
  `include/agent/` do not `#include` from `tui/`, `src/`, `tools/` or
  `plugins/` — there is no composition-root exception any more — a TUI module
  does not write to `stdout`/`stderr` itself (curses owns the screen; a stray
  `fprintf` lands on the last painted cell and a trailing newline scrolls the
  frame out from under ncurses, which is a live-session corruption with no crash
  to point at, and `tui_main.cpp` is the entry point that owns the terminal
  before `initscr` and after the guard restores it), and a
  source file's first line is functional (no SPDX/copyright boilerplate). Every
  header also compiles on its own. All of these measured clean first (0 / 3
  acknowledged / 0 layering / 0 terminal-write / 0 boilerplate / 0 failing
  headers; the two acknowledgements besides the private constructor are the
  zero-width OSC escape writes, which have to bypass ncurses; the
  self-containment check prints how many it compiled), so there are no baselines
  — only zero to stay at. A finding is suppressed by
  acknowledging it inline (`// hygiene-allow: private ctor`), matched **on that
  line**: a marker in a paragraph above would otherwise suppress whatever statement
  happened to follow. `--report` counts suppressions.
  Self-containment compiles each header with the exact flags the build uses, passed
  in by the Makefile — measuring with different flags turns failures into artefacts
  (it reported 9 broken `tui/` headers once, purely because `NCURSES_CFLAGS` was
  empty locally). `bench/scenarios/` is excluded: that is code the benchmark *agent*
  writes and an oracle scores.
- `make detach` is a **ratchet** (`tools/detach_gate.py`): the five existing
  `std::thread::detach()` sites are recorded in `tests/detach_baseline.json`.
  A new site fails; a reduction can be recorded with `make detach-update`. A
  detached thread outlives its captures and cannot be joined at shutdown.
- `make prompt-lint` enforces the prompting philosophy: the agent-facing prompts
  (`prompts/*.md`, `prompts/tools/`, `prompts/watch/`) must not open a sentence
  with `never`, `don't`, `do not` or `must`. `prompts/domains/coding/library/`
  is reference knowledge and is not scoped. The rule is sentence-initial on
  purpose: "what you do not know, you mark as such" is descriptive and passes;
  "Do not guess." is a prohibition and fails.
- `make debt` is a **cliff** (`tools/debt_gate.py`): no TODO/FIXME/HACK/XXX in
  owned C++ source. The tree is already at zero, so it is the cheapest debt
  ratchet there is — nothing to burn down, just stay at zero. A marker is
  suppressed by acknowledging it inline (`// TODO: x  (debt-allow: #412)`), and
  `--report` counts suppressions so they cannot accumulate silently. Vendored
  code (`include/nlohmann/json.hpp` has 13 of its own) is excluded.
- `make complexity` is the ratcheted gate (`tools/complexity_gate.py`:
  CCN>15, NLOC>40 or PARAM>6 via lizard, fail-closed). It **is** in `ci-gate`:
  the CCN and NLOC axes have empty baselines, so a new over-limit function fails
  the build rather than joining a list. It was advisory until the baselines
  emptied — with per-file counts it conflicted on every merge, which is what
  made gating it unsafe. The PARAM axis is newer and therefore *ratcheted*, not
  a cliff (18 accepted functions): a new wide function fails, an existing one
  may not get wider. Every CI
  job carries a `timeout-minutes`, and every Linux job runs on the pinned
  `ubuntu-24.04` image rather than `ubuntu-latest` (which is migrating to
  Ubuntu 26.04). The shared `install-deps` action runs
  `.github/actions/install-deps/install-deps.sh`: three bounded attempts per
  mirror inside a 5-minute update budget, `Acquire::Retries`/`ForceIPv4`, a
  documented fallback (`http://mirrors.edge.kernel.org/ubuntu`) used only when
  the primary is unreachable, and an apt archive/list cache restored by
  `actions/cache` so an outage can still install from `.debs` with
  `--no-download`. Install time has its own budget (30 minutes for the full
  toolchain, 10 for the base set) so retries cannot outlive the job. A mirror
  that never answers exits 75 with the last apt output and says it is an
  infrastructure failure, not a code failure; a package that does not exist
  exits 1 and names the package instead. `gh workflow run mirror-probe.yml`
  probes the primary and every fallback without installing.
  Jobs that need only `./configure`'s probes (complexity) pass
  `cpp_toolchain: 'false'` to skip clang/ncurses/pkg-config. To upgrade the
  image, change every `runs-on` together, let the full matrix and
  `mirror-probe` pass, and update `tests/gates/test_runner_pins.py`.
- **Installed-tree upgrades are checked, not assumed.** `make upgrade-check
  UPGRADE_OLD=<0.8.9>/usr/local/bin/amber` drives the previous release and the
  candidate through one scratch XDG tree and project and asserts session
  context, `profiles/default.json` migration, the `.amber/profile` pin,
  checkpoints, plugin state and missing/legacy config fallbacks. It is a
  release check, not CI: the previous artifact is not checked out there. Record
  the output and the artifact in the release issue.
- **A live benchmark is a release gate, not a dashboard.** `make
  bench-release-check VERSION=X` requires a committed live artifact under
  `bench/results/releases/X/`: mode live, engine X, the model corpus covered,
  zero failed scenarios, and no score drop beyond the recorded band against the
  previous release. It also enforces the cost/behaviour bands on the common
  successful corpus: prompt+completion tokens and tool calls within +10%,
  zero compaction/hard-stop failures, and a wall/TTFT pathology ceiling. No artifact prints `NOT MEASURED` and exits non-zero;
  docs/website/packaging-only tags skip via `CHANGED_PATHS`, which
  `release.yml` computes from the previous tag. The gate is tested in
  `tests/gates/test_bench_release_check.py`. The live run itself still follows
  `docs/release-benchmark.md`, and the inference service remains inviolate.
- **Fuzzing** (`make fuzz-run`) is the only gate that reaches input nobody wrote.
  Everything else -- the unit suite (`./run_tests --list` prints the current
  set), ASan/UBSan, TSan -- runs a fixed corpus, so a
  defect needing an input no test author imagined is unreachable by CI. Five targets,
  chosen because they are the parsers fed by bytes we do not control: `mcp_decode_line`
  (MCP JSON-RPC), `StreamDecoder::on_write` (SSE framing off the model endpoint),
  `md::render` (Markdown off model output), `plugin_take_line` /
  `plugin_decode_*` (external plugin stdio JSON) and `trace_load` (recorded
  trace JSON). Built with `-fsanitize=fuzzer-no-link` so
  libFuzzer is guided, under ASan+UBSan, with the whole Markdown path instrumented
  rather than just its entry function. `FUZZ_CC` needs a clang with libFuzzer: Apple's
  ships none, and `make fuzz` **fails closed** there rather than reporting a pass it could
  not have performed. Not part of `all`; the `fuzz` CI job gates in the `cpp` dimension.
  Seeds live in `fuzz/corpus/`; libFuzzer accumulates into a gitignored `.fuzz-build/`
  so a run does not dirty the tree with thousands of inputs. One consequence worth
  knowing: a seed *must* stay invalid UTF-8, and `git diff` then emits undecodable
  bytes, which crashed `coverage_gate.py` with `UnicodeDecodeError`. Git output is
  bytes, so both reads decode leniently now.
- **Mutation testing is advisory, not a gate.** `make mutation-check`
  (`.github/workflows/mutation.yml`, nightly and dispatch) installs Mull 0.38.0,
  mutates only the changed lines in `lib/`, `plugins/` and `tools/`, and runs
  the unit suite once per mutant, reporting the score and survivors. It is not
  in `ci-gate`: the suite is one test binary, the score moves with test
  selection (measured 37% vs 91% on one module), and timeout classification
  moves by one or two between identical runs. It is also destructive (an `-O0`
  clang + Mull rebuild, like `make coverage`). A survivor budget was **rejected**
  for 0.9: the nightly changed-line samples measured 43/43 and 14/14 with zero
  survivors, but zero is a cliff with a known equivalent mutant and the score
  is selection-dependent. `tests/gates/test_mutation_policy.py` pins the
  workflow outside `ci.yml`/`ci-gate`; the measurement, the two boundary gaps
  it found, and the conditions for ratcheting are in
  `docs/plan/mutation-testing-spike.md`.
- **Harness efficiency is gated hermetically** (`make bench-check`, CI job
  `bench-efficiency`). The fake-LLM scenarios are compared per scenario with
  `bench/results/harness-efficiency-baseline.json`: prompt + completion tokens
  and executed tool calls fail above +10%, a scenario that passed and now fails
  is a regression, and wall time has a `max(2x + 500 ms, baseline + 2000 ms)`
  pathology ceiling: the ratio catches a real slowdown on a long scenario and
  the absolute headroom stops a 113 ms scenario's scheduling noise from failing
  main (measured: 763-1012 ms on loaded runners). Wall time is machine-dependent
  even with a fake LLM; tokens and calls are the precise axes. A regression is
  waived for one reviewed PR with `bench-allow: <reason> until YYYY-MM-DD`:
  the waiver expires (maximum 30 days), an expired or undated one fails closed,
  and it is printed in the summary and annotated on the PR. It never rewrites
  the baseline and never covers a measurement or additive-record failure. A new
  scenario is additive until `make bench-baseline` graduates it; one that must
  stay outside the baseline for a reviewed window is recorded in
  `bench/results/harness-efficiency-additive.json` with an issue, a reason and
  an expiry (maximum 30 days), which the graduation prunes. This measures
  harness overhead, not model quality; live prompt evaluation stays manual.
- CI also runs an ASan+UBSan `make test` job, a **ThreadSanitizer** `make test`
  job (data races: the UI thread, per-window agent workers, the tool-dispatch
  hop and the detached catalog/plugin workers all share state, and ASan+UBSan
  cannot see races), a gcov coverage job uploading to
  Codecov (needs the `CODECOV_TOKEN` secret), and a separate CodeQL
  workflow (`security-and-quality` queries). The `changes` job gates every
  heavyweight job on which paths a PR touched — docs-only PRs skip the C++
  suite entirely. Branch protection requires only the `ci-gate` job, which
  aggregates the gating jobs and passes when they succeed or are legitimately
  skipped — a skipped job never reports a check run, so requiring the matrix
  jobs directly would leave meta-only PRs blocked on "Expected" forever.
- **`main` is locked, and it is worth knowing what that means before you try.**
  Branch protection on `main` requires a **pull request** (`required_approving_
  review_count: 0` — a PR is required, no approval needed), the `ci-gate` check
  with `strict` (so a green run on an older commit does not count), and it
  **applies to admins** (`enforce_admins: true`). Force-pushes, deletions and
  non-linear history are blocked, and PR conversations must be resolved.

  `enforce_admins` is the part that bit: with it off, protection does not apply
  to an admin, so a direct `git push origin main` sails past the required status
  check — required checks only gate *pull request merges*. Three consecutive
  red main commits got in that way before it was noticed. Verified by attempting
  the push and watching it be declined.

  So: **no direct pushes to `main`, including from an admin.** Feature branch,
  PR, wait for `ci-gate`. The escape hatch, if a gate is broken and an emergency
  push is genuinely needed, is
  `gh api -X DELETE repos/jtrefon/amber/branches/main/protection` — re-apply it
  afterwards, because a repo with protection removed will not notice.

  **A PR is armed, and stale PRs are refreshed by the train.** Auto-merge is on
  (`allow_auto_merge`), so `gh pr merge <n> --squash --auto` merges the moment
  the gates pass — no waiting on a terminal. `strict` checks still block a green
  PR once `main` has moved, and **GitHub's native merge queue cannot be enabled
  here**: the rulesets API rejects a `merge_queue` rule and no REST or GraphQL
  field turns it on. What stands in for it is the **labelled merge train**
  (`.github/workflows/merge-train.yml`, selection in `tools/merge_train.py`):
  when a CI run completes it lands at most one `CLEAN` PR carrying the
  `merge-train` label and updates the branches of the other labelled ones, so
  their gates re-run against the new `main` instead of waiting for somebody to
  press "Update branch". The update is a `GITHUB_TOKEN` push: GitHub creates a
  `pull_request` CI run for the refreshed head but holds it at `action_required`
  (no jobs), while a `workflow_dispatch` run finishes green without attaching
  checks to the PR or satisfying branch protection (seen on #829/#830 on
  2026-12-14). The train resolves the new head SHA, polls briefly for that
  `pull_request` run and approves it via `POST /actions/runs/{id}/approve` with
  the existing `actions: write` token, so real PR-attached checks run; a
  successful approval skips the redundant dispatch. If no run appears or approval
  is refused (the approve endpoint is documented for fork-PR runs; `GITHUB_TOKEN`
  permission is assumed from `actions: write`), it emits a warning annotation and
  falls back to `gh workflow run ci.yml --ref <branch>`. The re-arm step approves
  any `action_required` `pull_request` run for a labelled non-draft head, and
  only dispatches when no such run exists and the head has zero check runs (a
  refresh made by an older train version). `workflow_dispatch` remains a
  first-class event in `gate_needs_check.py` for that fallback and the post-merge
  validation, held to the push job set; without it a refreshed head with no
  `ci-gate` stays `BLOCKED`, which is what happened on 2026-10-27. The trigger is
  `workflow_run` completion, not a timer:
  the schedule is only a backstop: its runs arrive hours late, so nothing
  that needs to happen promptly may depend on them. It never touches an
  unlabelled PR, a draft, a `DIRTY` one, or one whose gates have not passed — a
  train cannot resolve a conflict, and merging past a red gate is the failure the
  gates exist to prevent. With feature-batched delivery there are only a handful
  of feature PRs in flight, so the train is a landing mechanism, not a queue for
  task PRs. After a merge it dispatches `ci.yml` on `main` itself:
  a merge made with `GITHUB_TOKEN` creates no push event, so without that the run
  that validates `main` (the full suite) would silently never start.

  `ci.yml` still triggers on `merge_group`, so enabling the native queue later
  needs no workflow change; `tools/gate_needs_check.py` holds that event to
  every job that applies there (only the `pull_request`-only jobs may skip), and
  its self-test covers both the legitimate skips and the bypasses. A skip policy
  that treated an unknown event as "not applicable" would let a merge-group run
  skip every gate and still pass, which is why the event is listed explicitly.
- **CI liveness watchdog.** `.github/workflows/ci-watchdog.yml` runs
  `tools/ci_watchdog.py` on every completed `CI` run (`workflow_run`, the prompt
  trigger) and every 15 minutes as a backstop: a run queued for more than 20
  minutes, or without progress for 90, is cancelled and re-run once; a second
  failure opens one `ci-stuck` issue and comments on the PR. A completed failed
  `CI` run blocked only by cancelled/abandoned jobs (not a test failure) is
  re-run on the same SHA, bounded by `--max-attempts`; a single cancelled gating
  job with a failed `ci-gate` uses the job re-run endpoint so `ci-gate` (its
  dependent) re-runs too. The latest completed `CI` run on `main` keeps exactly
  one `ci-red` issue open while red (including an overall `cancelled` run),
  updates title/body/comment on a new red SHA and closes it when green. A queued
  job has no `timeout-minutes` (it starts counting only when a runner picks the
  job up) and still holds the concurrency slot, which is the failure this
  covers. Dry run: `gh workflow run ci-watchdog.yml -f dry_run=true` (the
  `workflow_run` path always runs for real; `dry_run` only applies to dispatch).
- `make clean` removes in-tree `.o`/`.d`/binaries; `make distclean` also drops
  the generated `Makefile`.

## Gate integrity (why the gates can be believed)

The gates are the only thing protecting everything else, and until
`make gates-test` existed they had **no tests at all** — which is exactly how
the fail-open behaviour below survived. `tests/gates/` holds stdlib `unittest`
suites (no dependency install, so it runs in the `check` job via `make check`)
for every gating Python tool — `complexity_gate.py`, `class_size_gate.py`,
`lint_baseline.py`, `nesting_gate.py`, `debt_gate.py`, `coverage_gate.py`,
`hygiene_gate.py`, `library_check.py`, `gate_report.py`,
`duplicate_detector.py`, `obfuscation_guard.py`, `doctor.py`,
`ci_manifest_check.py`, `ci_watchdog.py`, `detach_gate.py`, `prompt_lint.py`,
`test_presence_gate.py`, `commit_lint.py`, `test_flake_lint.py`,
`flake_repeat.py`, `test_install_deps.py`, `test_runner_pins.py`,
`journey_sources.py` and `journey_matrix_check.py` — plus the shared
`cpp_source.py` lexer. `test_install_deps.py` drives the apt
retry/fallback script with a fake `apt-get`, `test_runner_pins.py` fails a
floating `ubuntu-latest` or an unlisted runner image, and `flake_repeat.py` /
`test_flake_lint.py` cover the repeated-test policy. When you change a gate,
change its tests in the same commit.

**A gate that measures nothing reports green.** Every gate here fails closed on a
degraded measurement, not just on a missing tool:

| failure mode | how it is caught |
|---|---|
| analyzer not installed / exits non-zero | version floor + explicit error (exit 2) |
| analyzer output format changed | `parse_lizard_output` counts lines it cannot parse; a non-zero count is an error |
| scan covered almost nothing | `MIN_FUNCTIONS_SANE` / `MIN_TYPES_SANE` floors, and a `--expect-tu` count for `lint` |
| a translation unit does not compile | `[clang-diagnostic-error]` is never counted as a finding, and fails the lint gate; `lint-baseline-update` refuses to record it |
| a brace-aware scanner lost sync | an unterminated type is reported as unscannable, not skipped |
| a function's extent cannot be closed | `nesting` reports it unmeasurable rather than scoring it zero |
| the coverage-matrix scan found almost nothing | `journey_sources` has per-family floors; a short scan exits 2 |

Two more found by **mutation testing the gates themselves** — deliberately breaking
each one and confirming it goes red. Everything in the table above is checked at
`make check` or on CI, but a gate can be wired up correctly and still measure nothing:

- **A skip is not a pass** — but a skip has *two* independent legitimate causes, and
  conflating them is how this gate broke main. `ci-gate` used to accept `skipped` for
  every gating job, so `if: false` on a gate — or a path filter that misclassifying a
  directory — turned the pipeline green with that gate never having run. Closing that by
  judging skips against the single `cpp` flag was wrong in the other direction: `lint`
  and `dependency-review` are `pull_request`-only **by design**, so every push to `main`
  skipped them legitimately and ci-gate failed. Three consecutive red main runs went
  unnoticed because ci-gate is usually watched on pull requests.
  A skip is therefore acceptable only when the diff cannot affect that job's
  **dimension** (`cpp` / `web` / `always`) *or* the job does not apply to this
  **event**. The decision lives in `tools/gate_needs_check.py` — 61 cases run as
  `build-hygiene` **P10** — because the first three versions of it were written inline
  in YAML, where none could be tested locally and every one of them was wrong. An
  unknown GitHub result counts as a failure, and a job absent from its dimension table
  defaults to `always`, so forgetting to list one cannot make its skip acceptable.
- **The path filter is an allowlist.** `tools/changed_paths.sh` answers "is this
  documentation?" and treats *any unrecognised path as code*, because the costs are
  asymmetric: a wrong "yes" costs CI minutes, a wrong "no" skips every C++ gate on a
  PR that changed C++. The old denylist (`lib/|src/|tui/|…`) answered "no" to anything
  it did not recognise, including a new top-level directory. Its 22 cases run as
  `build-hygiene` **P9** — which caught a bug in the allowlist itself on its first run,
  a generic `*.md` rule shadowing `.github/ISSUE_TEMPLATE/`. The script emits
  `cpp=` and `website=`, which must match the `changes` job's declared outputs exactly:
  they were `web=` and `website=`, so `changes.outputs.website` was **always empty**,
  `website-build` and `website-smoke` had never once run, and nothing noticed because a
  skip counted as a pass.
- **`format-check-changed` measured committed work only.** `git diff BASE...HEAD` sees
  nothing uncommitted, so it printed `no C++ changes, skipping` and exited 0 on the
  files you were editing. It now unions the merge-base, staged and unstaged diffs. The
  fix lives in **`Makefile.in`, never `Makefile`** — `Makefile` is generated by
  `./configure` and gitignored, so an edit made there is silently lost on the next
  configure. That happened once: the fix shipped in a PR description while never
  reaching the repository.
- **`lint-changed` had the same hole, one layer down.** Its selector
  (`tools/affected_tus.py`) diffed only `BASE...HEAD`, so on a dirty tree it
  printed `nothing affected, skipping` and linted no translation unit — a green
  gate on a working tree full of edits, caught on 2026-10-30 with a
  prompt-cache change uncommitted. It now unions the merge-base, the index, the
  working tree and untracked files, and its `--selftest` pins all four diffs.
- **Secret scanning** is the `gitleaks` action, a gating job in the `always`
  dimension. Nothing else here looked for a committed credential:
  `obfuscation-guard` reads tracked files for a payload signature, and CodeQL's
  C++ queries do not look for secrets. gitleaks rather than a hand-rolled regex
  scanner, because a scanner written here would be weaker than the maintained
  ruleset and would risk being a gate that looks like a check and measures
  nothing. `.gitleaks.toml` allowlists `tests/` (fixtures use realistic fake
  credentials on purpose, and they must keep looking like credentials for the
  redaction tests to test anything), `fuzz/corpus/` (arbitrary bytes), the npm
  integrity hashes, and vendored code.
- **Vendored third-party code is pinned by hash, and checked.** `md4c` was
  fetched from upstream `master`, so no revision was ever recorded — a known gap,
  not something to paper over with a plausible SHA. `build-hygiene` **P11**
  compares the vendored files against the sha256 table in
  `third_party/md4c/README.md` *and* requires the README to document it, so
  neither a silent edit to the vendored parser nor an undocumented update passes.
  Dependabot cannot see vendored code, which is the whole reason the table exists.
- **`duplicates` covers `plugins/` and `bench/`** (`bench/scenarios/` excluded via
  `--exclude`, for the same reason complexity and nesting exclude it).

Two consequences worth remembering:

- **`lint` emits a `lint-tidy-tu:<path>` sentinel per translation unit** and the
  gate is told how many to expect (`--expect-tu`). Zero findings is a legitimate
  result and cannot be told apart from a crashed run by counting; the sentinel
  count can. Without it the gate is green having measured nothing.
- **clang-tidy's exit status is meaningless** — it exits non-zero for ordinary
  findings, and `complexity` likewise ignores lizard's status because `-C 1 -L 1`
  makes every function a "warning" (`if 0 <= number < warning_count: return 1`).
  Success is judged from output, never from `$?`.

**Analyzer versions are pinned, because each is load-bearing.** `make analyze`
already pinned cppcheck and `format-check` pins clang-format 18.1.3; the same
reasoning now applies to the rest:

| tool | pin | why |
|---|---|---|
| cppcheck | 2.22.0, `CPPCHECK_MIN_VERSION` floor | older versions lack checks like `uninitMemberVarNoCtor`, so the gate is quietly weaker |
| clang-tidy | `clang-tidy-18`, `CLANG_TIDY_MIN_VERSION` floor | `.clang-tidy` enables whole families (`bugprone-*`, `readability-*`, …), so every check a new release adds is on; with an **empty** baseline that turns every PR red. Measured: 23 reports `bugprone-command-processor`, `readability-trailing-comma`, `readability-redundant-nested-if` and `readability-redundant-qualified-alias` that 18 does not |
| lizard | `lizard==1.24.0`, `LIZARD_MIN_VERSION` floor | the gate parses lizard's `-w` output with a regex, and its NLOC/CCN arithmetic has moved between releases — an older lizard makes every recorded size a lie |
| gcovr | `gcovr==8.6` | its report layout feeds `.codecov.yml` |
| clang-format | runner-provided (18.1.3) | 18.1.8 and 23.x disagree on braced-init and line breaks |
| gitleaks | `GITLEAKS_VERSION` pinned (8.30.1) | ships rules updates frequently, so the gate changes underneath you; the action also runs Node 20, which GitHub's runner stopped defaulting to in June 2026 |

## Gaps in the current gate set (measured, not assumed)

The 2026-11 audit and its issue map live in
`docs/plan/ci-quality-hardening.md` (epic #579). Known and deliberate gaps are
below, so nobody re-derives them:

- **Coverage is enforced twice, in-repo, and Codecov is not load-bearing.**
  Measured: the Codecov upload has been failing on every run with
  `Upload queued for processing failed: {"message":"Repository not found"}` (the
  Codecov GitHub App is not installed), hidden behind `fail_ci_if_error: false`,
  so **no Codecov status check is ever created** and the `patch: target: 80%` in
  `.codecov.yml` has never actually been evaluated. Rather than depend on it:
  `*.gcov` files are generated beside the sources and are gitignored and gated
  (`build-hygiene` **P20**); they are not part of the measurement or the tree —
  a coverage run that leaves a tracked `.gcov` behind fails the gate.
  - the **project** floor stays `gcovr --fail-under-line 80` over `lib/`,
    `tools/`, `plugins/` (measured 84.3% lines / 91.2% functions);
  - the **patch** rule the docs actually state ("new code paths must have ≥80%
    line coverage") is `tools/coverage_gate.py`, which reads the Cobertura report
    and the diff and fails below 80% of *added* lines. It fails closed: no
    report, no diff, or a report with no line data is an error, never a pass;
  - the **branch** rule: the same tool reads each line's `condition-coverage`
    and holds added conditions in `lib/`, `tools/` and `plugins/` to 50%, while
    `tests/branch_baseline.json` records each gated file's uncovered-branch
    count and fails only when one grows (a file the baseline does not name
    starts at zero).

  `fuzz/` is declared not-measured alongside `tests/`: the harnesses are test
  drivers, built by a separate libFuzzer invocation under sanitizers.

  Two consequences worth knowing. Only instrumented extensions count, so editing
  `ci.yml`, a prompt or Markdown cannot fail the gate — a gate that fails on
  documentation gets switched off. And gcovr's `--json-summary` cannot be used
  here: its entries have **no `lines` key**, so the gate reads Cobertura XML
  (`--xml-pretty`), which the job already produced. The Codecov upload is kept
  for the dashboard but is `continue-on-error` and must not be mistaken for a
  gate. To see patch coverage without blocking, set the repository variable
  `PATCH_COVERAGE_ENFORCE=false`.

  **It has already tripped real PRs** (runs `41085630081` and `41123092618`), so
  the "first PR will find the bugs" caveat is history. Two things
  to know: a changed line the report omits is *not executable* (gcovr drops comment,
  blank and brace lines, so demanding coverage of them is wrong — a bug this gate
  shipped with and caught on its own first run), while a changed `.cpp` absent from
  the report *entirely* was compiled but not measured, and that fails closed. And
  `tui/` is instrumented but only exercised by the pty/e2e harness, so new TUI code
  with no harness coverage will read 0% — which is the rule working, not a bug.

  **Branches are gated because a covered line can hide every decision.** The
  percentage and the ratchet catch different failures: the bar is a floor for a
  mixed patch, while the ratchet catches one untested branch hidden by ten
  covered ones. Only **decision lines** count: gcov reports constructor and
  exception edges as "jump" branches, which no test can reach, so `gcovr
  --exclude-throw-branches --exclude-unreachable-branches` drops what it can and
  the gate classifies the source line (`if`/`for`/`while`/`switch`/`case`/`catch`,
  `&&`/`||`/`?`, or a wrapped continuation). Without that, a new `std::string`
  or JSON construction would fail a well-tested patch. TUI, `src/` and `bench/`
  branches are printed per changed file but not enforced; the pty/e2e harness is
  what exercises them, and its branch reach is not comparable to the unit
  suite's in the core. The baseline is measured by the CI coverage job (gcovr
  8.6, gcc 13.3 on ubuntu-24.04), and decision counts still move with the
  compiler: raw branch counts shifted 88 of 211 files between GCC 13 and 15,
  and the decision filter reduced but did not erase that (one header moved by 4
  on the plugin worktree). The ratchet is therefore **CI-enforced and locally
  reported** — `make coverage` passes `--branch-ratchet-report-only`,
  `BRANCH_RATCHET_ENFORCE=true` reproduces the gate with the CI toolchain. The
  comparison allows a measured per-file slack of 3 uncovered decisions: two
  consecutive CI runs of the same commit moved `lib/dispatch.cpp` by 1 and
  `tools/bash_tool.cpp` by 2 from timing-dependent tests. The patch bar is what
  catches a single new untested branch; the ratchet catches a file that keeps
  getting worse. After tests start covering a file's branches, run
  `PATCH_COVERAGE_ENFORCE=false make coverage BASE=origin/main` (the ratchet
  fails first) and then `make coverage-branch-baseline`, deliberately — never to
  silence a finding.
- **Nesting is gated, but not by lizard.** `make nesting` measures it from the
  source with `tools/cpp_source.py` instead, because lizard's `ND` field is
  `max_nesting_depth` and is **0 for every C++ function** (the gate prints the
  count it scanned) — verified against
  a deliberately 6-deep function. Gating on lizard's number would have been a
  permanently green gate that measures nothing, which is the exact failure mode
  the section above exists to prevent. Cap 4, empty baseline (0 violations, 4
  functions *at* the cap, 39 at depth >= 3).
- **`make lint` cannot be reproduced locally without the pinned toolchain.**
  clang-tidy is not installed on a default macOS toolchain, and the two reachable
  builds disagree: CI installs `clang-tidy-18` (`1:18.1.3-1ubuntu1`) from apt,
  while the only pip wheel is `18.1.8`, and they did not agree on
  `bugprone-unchecked-optional-access` -- CI reported a finding the pip build did
  not. `make doctor` reports a different major as a blocker, because a clean
  local `lint-changed` on another major is not evidence about a finding. Matching
  the runner needs an LLVM 18 toolchain (`brew install llvm@18` and
  `CLANG_TIDY=/opt/homebrew/opt/llvm@18/bin/clang-tidy`) or
  `make verify-container` (`tools/parity/Dockerfile`).
- **Branching needs no separate axis**: CCN is the standard measure of decision
  points, and a branch count would be the same number twice.
- **`dependabot`: `http-cache-semantics` is open with no patched version.** The
  advisory is *high* -- "max-stale handling can disclose cross-user cached
  responses" -- and there is no fix to take, so it cannot be closed by an upgrade
  or an `overrides` pin. Measured rather than waved through: it is a transitive
  dependency of `astro` in `website/package-lock.json`, not dev-only, and the
  disclosure requires a shared HTTP cache in front of the server. The website is a
  static docs site built by Astro; the affected code path is the dev/preview
  server, which is not exposed to multiple users in CI or in normal use. Recorded
  here so the alert is not re-triaged from scratch each week, and revisited if the
  website ever gains a served-with-cache path.
- **No file-length cap.** Class size is gated (max type is 169/200), but total
  file length is not, so a file can grow by spreading across translation units.
- **The CCN axis is finished; the NLOC axis is not worth finishing.** CCN
  `15 -> 14` was tightened once the four functions sitting at 15 were cleared,
  and nothing is at or over 14 now, so it is a cliff on an empty baseline --
  which is what a cap is supposed to be. It stops there: measured CCN has
  median 3, p90 8, p99 12, max 13, so a cap anywhere near 13 says nothing true
  about the code, and the remaining 16 functions at CCN >= 13 are ordinary.
  The axis is exhausted; further burn-down there is theatre.

  NLOC is different, and the distinction matters. `NLOC_MAX` is still 40 with
  30 functions at >= 37 -- but **13 of those 30 have CCN <= 8**: flat, long,
  linear code (`loop_probe_fail_streak` is 39 lines at CCN 5). Reaching
  `NLOC_MAX = 36` means 41 refactors, most of them cosmetic, optimising a
  measure of *length* that has stopped tracking difficulty. The NLOC burn-down
  is deliberately stopped for that reason.

## Compilation gotchas

- Header dependency files (`.d`, via `-MMD -MP`) are generated, not committed
  (`*.d` is gitignored). If you change a struct layout or any header, rebuild,
  stale `.o` from missing `.d` entries silently causes ABI/heap-corruption bugs
  at runtime (called out in the Makefile). When in doubt, `make clean && make`.
  **The include list itself is gated**: `build-hygiene` **P19** fails when a
  `*_TEST_OBJ` list or `PLUGIN_OBJS` has no `-include`. A `.d` file that exists
  but is never read cannot cause a rebuild, and both cases were measured on
  2026-11-19: `core_only_test.o` hung on a futex and `plugins/default_tools.o`
  freed a `Config` with the wrong destructor (double free) after a member was
  added to the struct. The plugin wildcard also covers `plugins/*.d` now, not
  only `plugins/<id>/*.d`.
- `include/agent/version.h` is **generated** by `./configure` from
  `version.h.in`; do not hand-edit it, and don't commit a stale one.
- On macOS, `./configure` needs Homebrew ncurses on `PKG_CONFIG_PATH` or the
  TUI silently falls back to the SDK's non-wide ncurses and `mvaddnwstr`
  fails to compile. `GNUmakefile` sets this automatically when brew has ncurses,
  so a plain `make` works from a fresh checkout; a *manual* `./configure` still
  needs
  `PKG_CONFIG_PATH=/opt/homebrew/opt/ncurses/lib/pkgconfig ./configure`
  (check the emitted `NCURSES_CFLAGS` line mentions `ncursesw` + `-DNCURSES_WIDECHAR`).
- `compile_flags.txt` (for clangd/editors) is minimal; the real include paths
  (`-Iinclude -Isrc -Itools -I.`) and flags come from the Makefile/configure.

## Architecture boundaries

- `lib/` + `include/agent/` is the UI-free, plugin-free core: LLM client, tool
  registry, agent loop, prompt/markdown loader, plugin framework. It does not
  include `plugins/` and does not link a bundled plugin: `plugins/` (including
  the composition roots `plugins/bundled.cpp` and `plugins/default_tools.cpp`)
  is a separate archive, `libagent_plugins.a`. Keep UI concerns out.
- `src/amber-cli` is the headless CLI; `tui/` is the ncurses client (`amber`).
  Both *link* `libagent_plugins.a` + `libagent_tools.a` + `libagent_core.a`
  and communicate via `AgentHooks`. `tui/` must never be depended on by
  `lib/`.
- `bench/` is the benchmark & KPI harness (`amber-bench`): scenario loader,
  oracle scorer, recorder (an `AgentHooks` observer), KPI aggregation, static
  template engine. Same layering rules as the clients, `bench/` only links
  the libraries, never touches the engine. Hermetic mode (fake LLM) is
  deterministic and safe for CI; live mode targets any OpenAI-compatible
  endpoint. Specs: `docs/spec/benchmark/`.
- Tools live in `tools/` (read/write/search/bash). The search tool is
  pluggable: `mode="grep"` (default, wraps `grep -rnI`) or `mode="semantic"`
  (dependency-free lexical index). Swap only `embed()` to use a real model.
- System/tool prompts are Markdown in `prompts/` (`system.md`, `tools.md`),
  loaded at runtime, editing those changes agent behavior without recompiling.

## Plugin architecture

The plugin system is the harness extensibility backbone: plugins contribute
tools, LLM providers, prompt blocks, status segments, panels, wallets and
allowances, and observe the agent loop through typed events. Commands,
per-plugin settings and log sinks are **not** extension points (removed or
deferred, see the developer guide's availability table).

**Binding model (see the spec before touching any of it):**

- **Three mechanisms.** Contribution registries (things that *exist*), typed
  events (things that *happen*), host services (things the plugin needs the host
  to do). Registration never happens through events; UI state is pulled at render
  time, not pushed from worker threads.
- **Declare, don't install.** A core plugin declares typed `Capability` objects;
  the runtime installs each into its registry and records it in a per-plugin
  ledger. `disable()` unwinds the ledger in reverse order, if a contribution can
  survive deactivation, the ledger is broken and that is a tested invariant.
- **Typed events over the tested `EventBus`.** Payload structs in
  `include/agent/events.h`; no `void*` in the plugin-facing API. Unsubscribed
  `publish()` is a single atomic load, **no per-token events, ever**
  (streaming stays an `AgentHooks`/UI concern).
- **Two tiers.** Core plugins are compiled in (`plugins/<id>/`, registered in
  `make_bundled_plugins()`); external plugins are separate processes
  (`tools/plugins/`, JSON-RPC over stdio) and contribute tools only. Runtime
  loading (`dlopen`) is deferred but the registries and state layout
  (`~/.config/amber/plugins/<id>/plugin.conf`) are shaped for it.
- **Provider plugins are the flagship consumer, and the conversion is done.**
  Every provider amber ships (`plugins/custom|openrouter|kilocode|anthropic|gemini|…`)
  is a plugin, and the core declares **none**: with no plugins registered,
  `/provider list` is empty. A provider capability is flavor + optional dialect
  factory + presets; wire behavior lives in the `Dialect`
  (`docs/spec/llm-client/dialect.md`), a provider plugin must not open its own
  HTTP client, and `lib/dialect.cpp` registers only the transport's own `openai`
  protocol so a disabled provider plugin takes its protocol with it. The one
  provider name left in core is `Config::provider_name`'s default, a default
  *selection*, not a definition.
- **Status:** the framework runs. Typed events fire at the agent and tool sites,
  capabilities install into typed registries through the ledger, `/get plugin`
  and `/set plugin on|off <id>` control state persisted in
  `~/.config/amber/plugins/<id>/plugin.conf`, the status bar is composed from a
  registry, and both hosts (`src/main.cpp`, `tui/tui_main.cpp`) construct a
  `PluginRuntime`. The runtime lives in `lib/plugin_runtime.cpp`; the bundled set
  and its host composition root in `plugins/bundled.cpp`, the bare-host tools in
  `plugins/default_tools.cpp`, both in `libagent_plugins.a`.
- **1.0 boundary:** 1.0 ships a decomposed, plugin-extensible core with a real
  plugin-free archive: `libagent_core.a` carries the framework and the agent, and
  a host chooses the shipped set by linking `libagent_plugins.a` (the hosts and
  the benchmark do; `make core-only` proves the core boots without it). The
  external process tier is **tools-only** at 1.0 (no command namespaces), and
  external tools are owner-scoped through the runtime ledger. The long-term
  target remains a microkernel, amber as orchestrator plus plugin registry, so no
  change may add core domain state that a later extraction would have to unpick.
- Spec: `docs/spec/plugins/plugin-framework.md` (design record, decisions,
  scenarios).
- Tracker: `docs/plugin-framework-tracker.md` (phases PF-1..PF-6, decision log,
  deferred register with reasons).
- Contributor guide: `docs/spec/plugins/developer-guide.md` (its availability
  table is the single status surface).

## Conventions

- Style: `.clang-format` (LLVM-based, 4-space, no tabs, 100 cols). Run
  `clang-format -i <files>` on touched code. No comments that restate code.
- New source files need no copyright/SPDX header, keep the first line functional.
- Commits: imperative mood, scoped prefixes (e.g. `tui: fix drawer scroll`).
  `make commit-lint BASE=origin/main` is advisory (CI `commit-hygiene`) until
  the convention is adopted; it also warns when production changed without a
  `(red)` commit. The advisory job carries `continue-on-error` **on its step**,
  so it concludes success and the findings are `::warning::` annotations: a
  job-level flag alone keeps the workflow green but still reports a failed
  check that cannot block a merge, which teaches people to ignore red.
- Tests for behaviour changes go in the suite under `tests/` (the per-area
  `*_test.cpp`); `make test-presence` enforces that a production change touches
  the suite or carries `tests-allow: <reason>`.

## Security model (treat LLM output as untrusted)

- read/write confine paths to the workspace root (default cwd, override with
  `AMBER_WORKSPACE`); absolute paths and `../` escapes are rejected.
- bash tool is approval-gated and fail-safe (denied if no approver). CLI prompts
  on a TTY, denies when stdin is not a TTY unless `--yes`. TUI shows a dialog.
  Default timeout 60s, output capped 64 KiB.
- Keep the agent unprivileged (container / dedicated dir).

## Command tree architecture (JSON-driven, zero hardcoded completion)

`completions.json` is the **single source of truth** for slash-command
structure: namespace branches (unlimited nesting), short help (drawer),
man pages (`?` popup), and leaf `action`s (internal command mapping, what
the branch executes). Dispatch (`handle_slash`), completion
(`update_completions`), and the drawer (`draw_drawer`) all derive from the
tree in `SettingRegistry`; C++ handlers are pure `(action, arg)` closures.

- **Schema**: every node is `{help, man, action?, children{...}}`; the last
  leaf of a branch carries the `action` (e.g. `core.config.get.model.list`).
- **Namespaces are keyed by their full display path** (`get.model` ≠
  `set.model`); dotted `/get` lookups resolve exact → `get.<key>` →
  `set.<key>` (`resolve_key` in setting_registry.cpp).
- **Dynamic values are feed leaves**: runtime state and external
  integrations merge leaf subtrees via `merge_completions_json` (deep merge,
  static fields preserved, children unioned; MCP/plugin/feeds never clobber
  documented nodes). Each leaf carries a **generated action**
  (`<parent action>.<leaf key>`) and the feed registers the handler closure.
  Existing feeds: `refresh_model_list` (set.model), `refresh_policy_feed`
  (get/set policy rule, the permission system, unchanged, surfaced in the
  tree), `refresh_job_feed` (job kill/read), `refresh_plugin_feed`
  (get.plugin.info and set.plugin.on|off — ids hang under their verb so the
  drawers stay command lists however many plugins register), plus
  `mcp_completion_subtree`. New dynamic content = a new feed, never a C++
  completion lambda.
- `SettingRegistry::complete(ns)` returns the **direct children** of a
  namespace (tree-walked) so drawer rows and completions stay 1:1 for Enter
  dispatch. The legacy flat `palette::Command` carries display metadata only
  (name/aliases/usage/help); there is no `complete_arg`/`current_value`.
- **Two host-owned alias tiers in `completions.json`.** The `aliases` map holds
  the *visible* root spellings (`model`, `compress`, `clear`, `stop`, `save`,
  `sessions`, `mcp`, …): they complete and appear as drawer rows pointing at
  the domains they dispatch into (`(→ /set model)` hint), resolve/dispatch
  through the canonical path so help, man and actions are the target's own,
  and `resolve_key` probes them after the exact index and before the
  `get.`/`set.` fallbacks (`context`, `filter` and `help_for` follow them).
  The `legacy` map holds the *hidden* spellings: dispatch-only, never drawer
  or completion rows. Neither map accepts a key shadowing a documented root or
  dual-booked across maps, refusals count in `alias_collisions()`, and a feed
  or plugin merge naming either map is refused — only `completions.json`
  authors alias material.

### Hard rule: the JSON mapper is the only command surface (no exceptions)

`completions.json` is the single source of truth for every slash command, its
children, help/man, aliases, choices, ranges and action. The drawer, completion,
`?` help page and `handle_slash` are views of that tree. Code supplies
behaviour, never shape:

- **No code-side command surface.** No hardcoded command paths in handlers
  (`handle_slash` walks the tree and dispatches the deepest documented node's
  `action`; handlers are pure `(action, arg)` closures). No C++ completion,
  choice or usage lists. No `Setting` metadata in code: `Setting` is a dotted
  key plus getter/setter, and help/placeholder/type/range live in the mapper.
  A missing command is a missing JSON node, never an `if (arg.rfind(...))`.
- **No patching the tree in code.** `SettingRegistry` is the only writer;
  `load_completions_json` the only loader and `merge_completions_json` the only
  merge. Do not write `tree_` directly, rename nodes, or overlay fields after
  load.
- **Documented fields are immutable.** A merge may append children (a
  documented command may also be a namespace: `/set model` is the switch and
  the model list) and may refresh fields on nodes it introduced, but it never
  rewrites an `action`/`help`/`man`/`aliases`/`choices`/`range` that came from
  `completions.json`. Collisions are counted (`merge_collisions()`); the
  documented value wins. The index is rebuilt from the merged tree, so a
  blocked overwrite cannot leak into help or choices.
- **Dynamic namespaces are JSON subtrees, not code lists.** Feeds
  (`refresh_*_feed()`, `mcp_completion_subtree()`) build a
  completions.json-shaped subtree and merge it; they register only the leaf
  action closures (`register_action`).
- **Plugins contribute a JSON subtree, never a code-shaped patch.** External
  plugins supply `completion` in `manifest.json`; bundled plugins supply
  `CommandSpec::subtree`. A contribution merges additively like a feed: it may
  extend a documented namespace (the MCP plugin contributes `/get mcp`) and add
  children, but it never rewrites a documented `action`/`help`/`man` and it
  cannot name a core action — every action is host-derived as
  `plugin.<id>.<path>`. A field collision is counted (`merge_collisions()`);
  the documented value wins.
- **No dead legacy dispatch.** When a feed/tree supersedes a hand-written
  branch, delete the branch; a namespace's bare usage page is allowed only
  when its action is registered.

The command surface is `completions.json` + JSON-subtree feeds; anything a user
can type must be resolvable there. Full contract:
`docs/spec/tui/command-tree.md`.

## Context stack architecture (immutable, hash-chained)

The `Context` class (`include/agent/context.h`) is a **pure stack**: messages are
sealed on `push()` and can never be modified in-place. The only mutation
operations are:

| Operation | What it does |
|-----------|-------------|
| `push(msg)` | Append a sealed message to the **top** of the stack. |
| `pop()` | Remove the **most recently pushed** message (LIFO). |
| `clear()` | Remove all messages. Used by the compression rebuild after assembly. |
| `get_all()` | **Read-only** view of the entire stack. Asserts FNV-1a hash-chain integrity before returning. |

Every `push()` computes `h_i = FNV(prev_hash || msg)` and stores it in a parallel
deque. `pop()` restores the previous hash in O(1). `get_all()` recomputes the
entire chain from the stored messages, any in-place mutation (`const_cast`,
rogue `replace` method, direct deque access) breaks a link and crashes with
`assert` in debug builds.

**Rules:**
- NEVER add a mutation method (replace, insert, update, set_message, etc.).
  If you need to rebuild the context, call `clear()` then `push()` each message.
- NEVER modify a message after it has been pushed (including via `const_cast`).
- NEVER add a mutex inside `Context` or change `get_all()` to return a copy.
  Thread safety is by **single ownership**, not locking: exactly one thread
  (the agent/compress worker) mutates a given `Context`; every other consumer
  interacts only via immutable snapshots taken when the owner is quiescent, or
  via `ContextEventSource` events.
- The `assert(verify_chain())` in `get_all()` is the integrity gate. If you
  bypass `get_all()` to read the deque directly, you are responsible for
  verifying the chain yourself.
- See `tests/run_tests.cpp` (`context_hash_chain_integrity`) for the test that
  exercises every mutation path and verifies the chain survives.
- The compression pipeline is **pure**: it reads the context into a working
  copy and never pushes/pops the live deque. KV reuse between the classify and
  extract LLM calls comes from content-identical prefixes (the extract request
  replays the classify request), not from mutating the live context. The
  rebuild (`clear()` + `push()`) happens only on success, in `run_compression`.
- Full design: `docs/spec/context/context-ownership-and-parallel-compression.md`.

### Prompt caching is a wire contract, not a Context property

The provider cache is a **token-prefix** cache. `Context` immutability is
necessary but not sufficient: a dialect can produce a different first token from
an unchanged live context without touching it — that is how the memory-injection
bug came back after it had been fixed in the context layer.

- The request is built in three tiers, and the order is the cache: **stable
  prefix** (system prompt + tool schemas) → **conversation** (append-only) →
  **volatile injections** (brief, activated skills, plugin tail blocks,
  compression archive).
- Anything that changes between turns must not be `role=system`. Every dialect
  hoists system messages into the leading block, so a volatile system block
  rewrites the prefix and re-prefills the whole conversation behind it. The
  session brief, activated skill bodies and plugin tail blocks ride the user
  channel with `Message::harness` set.
- Anthropic caching is opt-in: the Messages dialect sends `cache_control`
  breakpoints (stable system block + newest turn). `Config::prompt_cache_ttl`
  (`/set provider cache 5m|1h|off`) selects the lifetime. OpenAI-compatible and
  Gemini endpoints cache automatically and need no directive.
- **Measure it.** Every dialect maps the provider's cache counters into
  `TokenUsage`/`Stats`; `/usage` shows them. `0 read` on a long session is a
  regression, and a change that adds a per-turn system block must come with a
  test asserting the cached prefix is unchanged
  (`tests/agent_loop_test.cpp`, `agent_placed_injected_blocks_after_the_system_prompt_keeps_the_prefix`).
- **`input_tokens` is not the prompt size.** Anthropic's three usage numbers are
  disjoint: `total = cache_read + cache_creation + input`, and `input` is only
  what sits after the last breakpoint. The context gauge, the compression gate
  and the governor all read `Stats::prompt_tokens`, so the dialect must sum the
  split (buffered and streamed) — reporting `input` alone is correct only while
  caching is broken, and it showed "4 tokens used" on a cached conversation.
  OpenAI's `prompt_tokens` already includes `cached_tokens`; Gemini's likewise.
- **A prefix under the model's minimum is cached not at all** — no error, `0`
  read / `0` write, identical to having sent no breakpoint. The minimums live in
  `ClaudeFamily::min_cacheable`, and `/get provider` reports the last measured
  prefix against the model's, plus the resolved **flavor** (the only place the
  wire protocol is visible: an OpenAI-flavored provider sends no breakpoints at
  all, whatever its endpoint speaks).
- Full contract and the list of deliberate prefix resets:
  `docs/spec/llm-client/prompt-caching.md`.

## Runtime / config

- `amber.conf` sets `api_base`/`model`/`system_prompt`/`tools_prompt`. Defaults
  point at a local OpenAI-compatible endpoint (`localhost:8081/v1`).
- Streaming via SSE; disable with `--no-stream` or `AMBER_STREAM=0`.
- Releases are tag-driven (`vX.Y.Z`; tags with `-` are pre-releases), see
  `.github/workflows/release.yml`. **A tag has to agree with `version.txt`**:
  land the `release: X.Y.Z` stamp commit, run `make release-check TAG=vX.Y.Z`,
  then tag that commit. `release.yml` and `packages.yml` run the same
  comparison and neither writes the file. v0.8.3 was tagged on an unstamped
  commit -- `release.yml` used to overwrite the version and published a GitHub
  release, `packages.yml` refused the tag, and the apt/dnf repositories stayed
  on 0.8.2 while `amber update` reported "already newest".
- **Actions are pinned by commit SHA**, with the tag in a trailing comment
  (`uses: actions/checkout@<sha> # v7`); `make action-pins` (part of
  `static-gates`) fails a mutable tag and also scans the composite
  `install-deps` action. Dependabot owns the pins (weekly, grouped) and the
  website's npm tree (monthly, grouped).
- **Release artefacts carry an SBOM and a reproducibility check.** Syft emits an
  SPDX SBOM for each tarball next to the signed assets; the Linux tarball is
  packed deterministically (name order, fixed mtime/owner, `gzip -n`) and packed
  twice with `cmp` before publishing. macOS packs the same stage twice with
  `cmp`, but bsdtar has no `--mtime`, so a cross-build byte comparison there is
  a documented gap rather than a promise.
- **A tag publishes unattended.** The `release` environment holds the archive
  signing key and is scoped by branch policy to `main` and `v*` tags, with no
  reviewer gate: the tag is the decision, so `sign-rpm`, `publish`, `verify`
  and the GitHub release run to completion on their own. It originally carried
  a required reviewer, and since a single-maintainer repository let the person
  who cut the tag approve their own deployment, the only thing it produced was
  a run parked in `waiting` that looked like a hung pipeline -- v0.8.4 sat
  there while the apt index stayed on 0.8.2. What guards the channel is the
  version assertion plus the tag's own access control, not a second prompt.

### Where amber keeps its own files

`agent::config_paths()` (`lib/config_paths.cpp`) is the single source of truth
for the layout; `/get config paths` prints it and the bundled `amber-config`
skill renders its body from it, so the two cannot disagree. The shape, per the
XDG base directories: global config in `$XDG_CONFIG_HOME/amber` (providers,
profiles, skills, MCP, plugin state), **shareable** project config in
`<project>/.amber` (skills, MCP, plugins, the `.amber/profile` pin -- created
only when something is added), **private per-project state** in
`$XDG_STATE_HOME/amber/projects/<slug>` (sessions, settings, logs, experience,
policy), and regenerable catalogues in `$XDG_CACHE_HOME/amber`. `$HOME` is not
special-cased: running amber there creates no project dir. Two consequences for
tests and debugging:

- Anything that touches a path must redirect the roots: `XdgGuard` in
  `tests/run_tests.cpp` sets config/state/cache, and the pty fixture sets
  `XDG_STATE_HOME`/`XDG_CACHE_HOME` for its child. A test that forgets one
  reads the developer's real state.
- The path resolvers are pure (asking creates nothing); callers create what
  they write, and `Workspace::adopt_legacy_state()` copies a pre-move artefact
  into the state dir once, never deleting the original.

### Checkpoints (git-integrated undo)

`CheckpointStore` (`include/agent/checkpoint.h`) snapshots a window's working
tree before and after a file-changing turn as a commit on
`refs/amber/checkpoints/<session>` (a private bare repo under the state dir for
a non-git project). It stages through a private index and updates only its own
ref, so the user's `HEAD`, branch and real index stay put. `CheckpointService`
owns the turn numbering, the pre/post phase and the rule that an undo restores
a tree and records the revert as a new checkpoint; `CheckpointTurn` is the
host adapter the TUI worker and the CLI use. The TUI surface is
`/session history|undo|rollback|diff` with `/history`, `/undo`, `/rollback` and
`/diff` as visible aliases, and the agent gets the `git_checkpoint` tool from
the bundled `tool_checkpoint` plugin (restore is approval-gated). Full
contract: `docs/spec/checkpoints/store.md`.

### The local inference service is INVOLATE, never touch it

The OpenAI-compatible endpoint on `:8081` is served by the **`llama-turboq`
systemd service** (`systemctl status llama-turboq`): a custom-built llama.cpp
with a fixed model and launch config (`/etc/systemd/system/llama-turboq.service`,
via `start-qwopus-turboq.sh`). Hard rules, no exceptions:

- **NEVER stop, restart, edit, or reconfigure the `llama-turboq` service.**
- **NEVER spawn a parallel/second inference server** (e.g. a manual
  `llama-server` instance on :8081, another port, or another GPU process) to
  "try" another model or configuration. There is one inference service; it is
  custom-built and fixed. It is not to be changed to run different models.
- If a task needs a different model, server flag, or endpoint behavior, that is
  a **change to the service** and is only possible after **explicit human
  approval** describing exactly what changes and why. Do not act on a pre-emptive
  assumption of approval.
- If you ever find an unexpected process serving :8081 (manual `llama-server`,
  etc.), treat it as a fault you must NOT have caused; do not "fix" or swap the
  service yourself, stop what you're doing and report it.
- Benchmark/model evaluation uses the service as-is. If the fixed model cannot
  represent the population under test, that is a finding to surface, not a
  reason to reconfigure inference.

## Engineering principles (mandatory)

These are hard requirements for every change. The bar is **zero technical debt**:
leave code in better shape than you found it (Boy Scout rule), never commit a
known mess, even in adjacent code.

- **SOLID** must hold:
  - *SRP*, a class has one reason to change.
  - *OCP*, open for extension, closed for modification (add tools/backends via
    new types, not edits to the loop).
  - *LSP*, subtypes (every `Tool`/`SearchBackend`) must be substitutable.
  - *ISP*, narrow interfaces (`Tool`, `SearchBackend`, `AgentHooks`) only.
  - *DIP*, depend on abstractions (`Tool`, `SearchBackend`, `LLMClient`), not
    concretions; wiring happens at the boundary (CLI/TUI).
- **KISS / DRY / YAGNI**: no speculative generality, no duplicated logic. If you
  copy a block, extract it. If a feature isn't required now, don't add it.
- **Size limits**:
  - A class/struct definition should stay **under 200 lines of code** —
    comments and blank lines do not count, because the cap is about how much a
    type declares and deleting the comments explaining a public interface must
    never be the cheapest way to pass. Split larger types (see Audit below).
    **Gated**: `make class-size` reports the offenders and `make check` fails
    when a type grows or a new one crosses the cap
    (`tools/class_size_gate.py` + `tests/class_size_baseline.json`, currently an
    empty baseline, so it is a cliff).
  - A method/function should stay **under 10 lines** with **minimal branching**.
    Extract loops, parsing, and branching into named helpers. The **enforced**
    cap is CCN 14 / 40 lines (`make complexity`); 10 lines is the aspiration,
    and `docs/complexity-burndown.md` records the gap.
- **Layering / isolation**: this repo uses a **hexagonal (ports & adapters)**
  style, not strict N-layer:
  - *Domain core* (`lib/` + `include/agent/`) defines the ports (`Tool`,
    `SearchBackend`, `LLMClient`, `AgentHooks`) and the agent use-case. No UI,
    no `main`, no linker dependency on `tui/` or `src/`.
  - *Adapters* live in `tools/` (tool adapters), `tools/search/` (search
    backends), and the clients `src/amber` (`main.cpp`) and `tui/` (ncurses).
    Adapters depend inward on the core; the core never depends outward.
  - Keep the dependency arrows pointing at the core. If `lib/` `#include`s
    anything from `tui/`, `src/`, or `tools/` (except the tool interface
    headers), that is an isolation violation.

## Development workflow

**A completed feature or bug fix is the unit of delivery; a commit is the unit
of progress.** Work is reviewed, gated and merged per finished feature or bug
fix. Tasks, red tests and refactors are commits inside that feature's pull
request — never their own PRs. A PR is a request to review finished work, not a
progress tracker: do not open one until the manual end-to-end test can be run.

A commit is still a snapshot of one completed step, and its subject is the index
you scan later: `<area>: <imperative summary>`, one area per commit. The
`git-timeline` skill carries the depth; the rule belongs in the history.

### Pre-push gate checklist (run before every push)

A green local build is not a green pipeline. For any change under `lib/`,
`tools/`, `plugins/`, `tui/` or `include/`, run these and put the results in the
PR body:

1. `make WERROR=1` — the compiler matrix builds with `-Werror`; a warning here
   is a red CI job there.
2. `make test` — the unit suite.
3. `make lint-changed BASE=origin/main` for the fast loop (CI runs full-tree
   clang-tidy 18). A newer local clang-tidy can report findings on lines CI
   does not; the CI job's list is authoritative for new findings.
4. `BRANCH_RATCHET_ENFORCE=true make coverage BASE=origin/main` when the change
   adds a decision branch (`if`, `for`, `while`, `&&`, `||`, `?:`) under
   `lib/`, `tools/` or `plugins/`. `make coverage` alone does not enforce the
   ratchet, and a new file starts at floor zero. An unreachable branch is a
   design finding — remove it or restructure it, do not raise the baseline.
   The local count moves with the compiler; read the patch section locally and
   let CI decide the per-file ratchet (`docs/ci-local.md` §2).
5. `make complexity` and `make class-size` — cheap, and both have blocked a PR.
6. `make format-check` — clang-format 18 is a CI job.

`make preflight` is the heavy mirror (both compilers, agent and TUI e2e) for a
release-facing merge.

### Feature, task, commit, PR

| Unit | What it is | Where it lives |
|---|---|---|
| **Milestone** | A coherent batch of features planned together ("context shaping", "observability") | a `docs/plan/` entry; may span several PRs |
| **Feature / bug** | One user-visible change or one defect fix; the review and merge unit | one branch, **one PR, opened only when complete and manually verified** |
| **Task** | An issue the feature/bug closes | one or more commits |
| **Step** | A red test, a green fix, a refactor, a doc correction | **one commit** |
| **PR** | The completed feature/bug's review and gate unit | opened once, after the manual E2E check; no draft progress board |

- **One PR per completed feature or bug fix.** The body lists the issues it
  closes (`Closes #…`). The milestone/tracker carries task status; the branch
  carries progress; the PR carries the finished diff. A milestone may span
  several PRs, but each opens at completion, never mid-flight.
- **Do not open the PR until it is reviewable.** Before opening: every task is
  green, `make preflight` is clean on the final commit (or `make verify` plus
  `make check-compilers` when the journey suites cannot run here), and the
  manual end-to-end test has been run with its steps and observed result
  recorded in the body. A unit test is not manual E2E. The remote branch,
  commits and issue/tracker are the progress signal; a draft PR is not.
- **Commit freely.** Push every completed step. A red commit followed by its
  green fix is the expected shape and survives in the PR's commit list. The
  next signed step starts as soon as that commit exists.
- **CI is a merge gate, not a checkpoint.** A push starts the workflow; keep
  working while it runs. A red run mid-feature is normal — the run that matters
  is the one on the completed feature. Use the tests that cover the change for
  the fast local loop. `make verify` runs once, before the pull request.
- **One proposal, one sign-off, one review** per feature/bug. The proposal is
  the `docs/plan/` entry or the issue description; do not re-propose per task.
- **A PR is a review request, not a progress board.** `pr-readiness`
  (`tools/pr_readiness.py`, CI job `pr-readiness`) rejects a draft, a body with
  no populated `## ...verification...` section, and a PR labelled `feature`,
  `bug`, `security` or `ci` without `review:approved`. Unlabelled and
  docs/dependency PRs (including Dependabot's) are gate-only. The label records
  the maintainer's review;
  the check cannot judge whether the evidence is good or whether the PR is one
  feature.
- **Squash-merge once**, when every issue the feature/bug closes is green and
  the PR's gates pass. `main` stays linear; one revert undoes one change.
- **Exceptions are about landing risk, not task size.** A security fix, a
  hotfix that must ship alone, or a change a reviewer cannot assess inside the
  larger feature gets its own PR. "It is a small task" is not an exception — it
  is a commit.

### Anti-pattern: one PR per task, or a PR before the work is finished

A PR per issue (one for the tests, one for the docs, one per file) is the
slowest way to work, and it happened here: on the compaction remediation each
task PR spent ~3 minutes of work behind ~3 hours of queueing, the feature was
never reviewable as a whole, and CI cost multiplied by the task count while
`main` gained a history of fragments.

The other failure is opening a PR early and pushing to it every few minutes.
Each push starts a CI run that takes roughly an hour here, the reviewer's queue
fills with drafts that cannot be reviewed yet, and the one reviewable state is
buried under a day of updates. On a single-maintainer repository the reviewer
has a finite review budget; ten updates a day is not a workflow.

Detection: if the PR is a draft, if its body is a task checklist rather than a
finished change, or if the next commit is "another issue done", the PR is early.
Keep the branch and the commits; open the PR when the feature or bug is complete
and manually verified. If a second PR exists for the same feature/bug, close it,
cherry-pick its commits onto the first branch, and continue there.

### Branching strategy

- **`main`** is the stable, release-ready branch. Always green. No direct pushes.
- **One branch per feature or bug**, named `<type>/<short-description>` (e.g.
  `fix/context-compaction`, `feat/context-shaping`), not `<type>/<micro-task>`
  and not one branch for a whole milestone. A milestone may span several
  branches, each with its own completed PR.
- Push to the branch as often as work completes, but open the PR only at
  completion. A branch lives for days, not weeks.
- Parallel sessions on the same feature push to the same branch and coordinate
  by file ownership (announced in the epic). They do not open sibling PRs; a
  second branch for the same feature is the anti-pattern above.

### Review capacity and human approval

Review time is the scarce resource. A feature/bug PR is reviewed by the
maintainer before merge; that is the point of opening it only when complete.
The repository currently has one collaborator, and GitHub does not allow
self-approval, so the native `required_approving_review_count: 1` cannot be
satisfied by the author. Issue #578 decides the mechanism: a second reviewer or
bot identity, an enforced `review:approved` label, or gate-only merges for
docs/dependency PRs. Until it lands, record the review explicitly in the PR body
(`Reviewed-by: @…`) and never merge a feature/bug PR without it.

### `main` is never pushed to, force-pushed, or merged red

Four rules. The first three are enforced by branch protection
(`enforce_admins: true`, `strict` `ci-gate`, no force-push, no deletions); the fourth
is a judgement the tooling cannot make, which is why it is written down.

1. **No direct push to `main`. By anyone.** Not an admin, not a maintainer, not an
   agent working in this repository. Every change lands through a pull request.
2. **No force-push to `main`, and no history rewrite.** Not to tidy a commit, not to
   unblock a gate, not to drop a file. The escape hatch for a genuine emergency is
   `gh api -X DELETE repos/jtrefon/amber/branches/main/protection`, and **re-applying
   that protection is part of the emergency, not a follow-up** — a repository with
   protection removed will not notice that it is unprotected.
3. **Squash-merge only**, so `main` stays linear and one revert undoes one change.
4. **Never merge a pull request whose `ci-gate` is red — or whose gating jobs were
   *skipped* in a way that leaves the change unmeasured.**

   Rule 4 is the one that gets violated by accident, because every component of it
   reports success. A docs-only diff correctly skips the C++ and website jobs; `ci-gate`
   then reports SUCCESS, and a summary that reads `7 pass, 18 skipping` looks like
   everything that mattered ran. **A skip is not a pass.** Read which jobs were skipped
   and confirm each one cannot be affected by the diff, rather than counting passes.

   This is not hypothetical: on 2026-10-06 PR #222 was merged with `website-build`
   skipped, and a newly published advisory (`GHSA-68fv-2mgg-jv7q`, `source-map-js`)
   failed the next push to `main`. The gate was right and the reading of it was wrong.
   The specific failure — a gate that only runs on paths it recognises cannot protect
   the mainline from an advisory published between runs — is why there is also a
   scheduled audit job in the `always` dimension.

   **Before merging, check the tip of `main`, not just the PR.** A green PR does not
   mean `main` is green, and "all my local gates pass" is not evidence about `main`.
- Every fix or feature lives on a **feature branch** named `<type>/<short-description>`:
  - `fix/detached-thread-use-after-free`
  - `refactor/cancel-token-to-core`
  - `docs/add-tdd-policy`
- Branches are short-lived (days, not weeks). Push as work completes, but open
  the PR only when the feature/bug is complete and manually verified; there is
  no draft PR as a progress board.
- Merge via **squash-merge** to keep `main` history clean. The squashed commit
  message must follow the imperative, scoped convention
  (e.g. `fix: cancel token now lives in core, not bash_tool globals`).

**Archived branches are prefixed `archive/`, never deleted.** 43 branches that
predate the squash-merge rule were renamed in place on 2026-10-05 rather than
deleted, and exported to
`~/Projects/amber-archive/branches-2026-10-05.bundle` (kept outside the repo so
7 MB of binary never enters git history; restore with
`git clone <bundle> amber-archive`).

The reason to keep rather than delete is a measurement, not sentiment:
`git cherry` reports a branch's commits as unique whenever a **squash**-merge
folded them into `main`, so "unique commit" does not mean "unmerged work".
`tui/god-code-decomposition` reports 31 unique commits and its artefacts are
all in `main`, because the work landed as #153. Measured across all 43, **72%
of their substantive added lines are already in `main`** (top branches 95-100%),
and the residual is doc text later rewritten — not code that never landed. 72%
is not 100%, so the branches are history, not pending work, and deleting them
on that measurement is the same mistake class the gate section above exists to
catch.

**A `git bundle` cannot capture uncommitted work.** Bundles record commits, so
anything staged or dirty in a linked worktree is invisible to one. The
`.commandcode/` files staged in `copilot-worktrees/amber/jtrefon-special-barnacle`
were therefore *not* covered by the bundle; they survived because the same
content already exists in the main worktree and `.commandcode/` is gitignored.
Capture uncommitted work as a patch or a commit, not as a branch ref.

### Feature workflow, Red → Proposal → Sign-off → Green → merge

Every bug fix and every feature follows this sequence. Steps 1 and 4 repeat per
task; steps 2, 3 and 5 happen once per feature.

```
┌───────────────────────────────────────────────────────────────┐
│  1. RED, per task. Write a failing test that reproduces the   │
│     bug or specifies the behaviour, and commit it on the      │
│     feature branch. Start the green commit for that test      │
│     immediately. CI will show the red run; do not wait for it.│
│                                                               │
│  2. PROPOSAL, per feature/bug. Draft the architecture in      │
│     the issue or a docs/plan entry (there is no PR yet),      │
│     describing the target state, not the diff.                │
│                                                               │
│  3. SIGN-OFF, per feature/bug. The reviewer approves the      │
│     architecture before production code is written.           │
│                                                               │
│  4. GREEN, per task. Implement the fix, make the test pass,   │
│     refactor to meet the Engineering Principles, and commit.  │
│     Keep the edit inside the gates as you go: zero warnings,  │
│     zero new debt, complexity and size caps held. Then start  │
│     the next signed task.                                     │
│                                                               │
│  5. OPEN + MERGE, per feature/bug. When every task is green,  │
│     run make verify once and perform the manual end-to-end    │
│     test. Only now open the PR with the E2E steps/result,     │
│     let the gates go green, and squash-merge. The reviewer    │
│     checks the commits against the proposal and the whole     │
│     diff as one change.                                       │
└───────────────────────────────────────────────────────────────┘
```

- Do NOT write production code before the failing test (step 1) exists.
- Do NOT implement without an approved proposal (step 3).
- A fix that "can't be tested" is a sign the architecture needs refactoring,
  not an excuse to skip the test.
- Lint and analysis findings are **blockers**, not suggestions. A feature PR with
  any new clang-tidy or cppcheck warning is rejected regardless of correctness.
  See the `make lint` / `make analyze` targets in the Build & verify section.
- Do not open a PR before the feature/bug is complete; do not open a second PR
  for the next task. Add the commit.

### Continuous execution

One sign-off covers the feature. The signed task list then runs through to the
last green commit. Each red commit is followed by its green commit, and each
green task is followed by the next signed task. CI runs in the background. The
work does not pause for another confirmation, and a status report is not a
checkpoint.

The shape of the work stays:

- **Spec first.** The issue or `docs/plan/` entry is the contract. A task that
  is not in that contract is not started.
- **Test first.** The failing test is committed before the production change
  that makes it pass. When the behaviour is already present, the new test is
  committed as the lock and production code stays untouched. Production code
  is not broken in order to manufacture a red run.
- **Green is gated.** The new test passes, and the edit stays inside the
  existing gates: warnings, debt, complexity, size, hygiene. The tests that
  cover the change run before that commit is pushed.
- **`make verify` is once per feature.** It runs when every signed task is
  green and the manual end-to-end check is next. It is not a pause between
  tasks. `make preflight` remains the pre-push mirror for the commit that
  opens the pull request.
- **The pull request opens when the feature is complete** and that check is
  recorded. A merge, a tag, a live-model spend and any change to the inference
  service still wait for an explicit decision.

Work stops when the signed spec cannot be carried out: it contradicts itself,
a gate cannot be made green, or the next action is a tag, a paid call, an
inference-service change, or a merge. Those are decisions. Every other signed
step continues.

### Code review checklist

Every PR reviewer MUST verify:

- [ ] **The PR is one completed feature or bug fix, not a task and not a draft.**
      It was opened only when complete and manually verified; a second PR for
      the same feature/bug is an anti-pattern (see above).
- [ ] **Manual end-to-end evidence is present and reproducible.** Steps,
      environment, expected vs observed. A unit or integration test is not
      manual E2E.
- [ ] **The review is recorded.** `Reviewed-by:` in the body, or the chosen
      mechanism from #578 once it lands.
- [ ] **The commits tell the story.** Each task has its red test before the
      green fix; steps are separate commits, not one squash of unrelated work.
- [ ] SOLID conformance: no new SRP violations, dependency direction is correct.
- [ ] Hexagonal boundaries intact: `lib/` never `#include`s from `tui/`, `src/`,
      or `tools/` (except tool interface headers).
- [ ] Size limits: classes ≤200 lines, methods ≤10 lines with minimal branching.
- [ ] Test sequence: the PR includes a red (failing) commit followed by a green
      fix commit for each task (or a clear explanation if not possible).
- [ ] The author ran `make verify-quick` before the final push and `make verify`
      before review (or the final CI run is green).
- [ ] Zero dead code: no commented-out code, no stubs, no speculative branches.
- [ ] No SPDX/copyright boilerplate, first line is functional (`#include`, `#ifndef`, etc.).
- [ ] No new clang-tidy or cppcheck warnings.
- [ ] **Context is a pure stack**: only `push()`, `pop()` (LIFO), `clear()`, `get_all()`. No mutation of sealed messages. No `replace()` or similar. The FNV-1a hash chain in `get_all()` asserts integrity, any bypass crashes in debug.

## Prompting philosophy (mandatory)

Prompts are **descriptive, not prohibitive**: describe the role, personality,
environment and tooling, and empower the agent to work, never force or
forbid behavior ("never", "don't", "must", "do not" are banned from
`prompts/`). `make prompt-lint` enforces the sentence-initial form;
`prompts/domains/coding/library/` is reference knowledge and is not scoped.
Conventions (like the closing `done` marker) are described as
the natural shape of finished work, not commands. A prompt change is a
behavior change: prove it with a before/after benchmark run (see
`BENCHMARK.md` "Prompt v2" section for the template). That proof is manual on
purpose: CI's hermetic bench uses a fake LLM, which cannot measure prompt
behavior, and there is no live model in CI — a green hermetic run would not be
evidence about a prompt.

## Coding standards

- **RAII**: ownership follows resource acquisition. Use `unique_ptr` for
  exclusive ownership, scoped objects on the stack, and `shared_ptr` only when
  ownership is genuinely shared. Never use raw `new`/`delete`.
- **Rule of Five / Zero**: prefer Rule of Zero (implicit special members are
  correct). When a destructor, copy constructor, copy assignment, move constructor,
  or move assignment is user-defined, explicitly declare all five or `= delete`.
- **`noexcept`**: mark pure accessors, trivial getters, and functions that
  never throw as `noexcept`. Only omit `noexcept` when the function legitimately
  throws. Every `Tool::name()`, `is_read_only()`, `requires_approval()`,
  `SearchBackend::name()`, `StreamDecoder::prompt_tokens()` should be `noexcept`.
  The accessors returning `std::string` are `noexcept` **by convention** even
  though allocating the result can throw `bad_alloc`: the convention is
  deliberate, so a mutating or allocating function that is *not* an accessor
  (`Context::push`, `parse_status`, `current_platform`, a `main()`, a
  destructor) must not claim `noexcept` — that is the case the rule forbids.
  `bugprone-exception-escape` cannot tell the two apart and is disabled for it
  (`.clang-tidy`), see `docs/issues.md` CX9.
- **Const-correctness**: mark member functions and parameters `const` wherever
  possible. Use `const&` for read-only parameters of non-trivial types.

## Error handling conventions

- **Tools**: always return errors via `ToolResult{false, "", error_msg}`.
  Never throw from `Tool::execute()`. Catch unexpected exceptions and convert
  to `ToolResult`.
- **Library functions**: may throw `std::runtime_error` for truly exceptional
  conditions (transport failure, corrupt config). Do not throw for expected
  states (empty results, missing files), return an error code, empty optional,
  or `ToolResult`.
- **Recoverable errors**: model errors (malformed JSON, HTTP 4xx/5xx) should
  be returned as assistant messages or error-flagged `ToolResult` so the LLM
  can self-recover.
- **Unrecoverable errors**: configuration corruption, libcurl init failure.
  Throw at construction; the host (CLI/TUI) catches and reports.
- **Assertions**: use `assert()` only for invariants that should never fire
  in a correct program. Never use asserts for input validation.

## TDD / Red-Green-Refactor (mandatory)

- **Bug fixes** must start with a failing test that reproduces the bug. Only
  then is the production code changed (Red → Green). After the fix passes,
  the test is committed alongside the fix.
- **New features** must follow the same cycle: write a failing test that
  specifies the desired behaviour, implement until green, then refactor.
- **Coverage threshold**: new code paths must have ≥80% line coverage. The
  coverage job's patch gate (`tools/coverage_gate.py`) enforces it; `make test`
  alone cannot answer it, because the measurement needs an instrumented build.
- **Branch coverage is part of the bar.** A new decision branch in `lib/`,
  `tools/` or `plugins/` needs a test for the path that did not happen. The
  per-file branch ratchet starts a new file at zero uncovered decisions with 3
  slack and only shrinks, so a well-covered line can still fail on an untested
  `return`. Reproduce it with `BRANCH_RATCHET_ENFORCE=true make coverage
  BASE=origin/main` on Linux or in the parity container; the gate and the
  measured failure that motivated this rule are in `docs/ci-local.md`.
- **Test presence is gated**: `make test-presence` (the CI `test-presence` job)
  fails a change that touches production code without touching `tests/`. A
  `tests-allow: <reason>` in the PR body or a commit message waives it. The gate
  cannot prove the test was written first — the commit list still has to.
- **Hermetic tests**: mock the LLM by testing the pure seams
  (`Dialect::parse_models_response` / `parse_completion` / `context_overflow_hint`,
  `merge_server_info`) directly; do not hit a live server in the unit suite.
- **Test granularity**: prefer many small `TEST(name)` blocks over a single
  large test function. Each test exercises one behaviour.
- **Test location**: behaviour changes go in the suite under `tests/`, normally
  the per-area `*_test.cpp` that already covers that module, or a new file
  (added to `UNITTEST_OBJ` in `Makefile.in`) when the area has no harness yet.
  `tests/run_tests.cpp` is the shared harness, not the only file the suite runs.

### Flake policy

- **Wait on conditions, not guesses.** `tests/test_wait.h` provides
  `agent::test::wait_until(predicate, budget)` (default 20 s) and
  `agent::test::elapsed_ms`. A test that observes another thread or process
  polls the thing it needs; a fixed `sleep_for` is a fixture delay, not
  synchronization.
- **Wall-clock bounds are reviewed.** `make flake-lint` fails an assertion with
  an upper bound below 15 s unless the statement carries
  `// flake-allow: <reason>`; `--report` prints every acknowledged bound. The
  reason names the regression the bound catches (a 60 s deadline, a synchronous
  handshake), not "CI is slow".
- **Repeat the flake-prone subset.** `make test-repeat` runs the
  external-plugin runtime tests, `plugin_test` and the pty suite
  `AMBER_TEST_REPEAT` times (default 3). `make test-repeat-nightly` adds the
  TUI journeys at the budget's `journey_repeat` (2) in fresh processes.
  `.github/workflows/flake-repeat.yml` runs the subset on PRs that touch
  `tests/`, `lib/`, `tui/`, `plugins/` or the Makefile, and the subset plus the
  journeys nightly; the report is uploaded as an artefact.
- **The budget is numeric.** `tests/flake_budget.json` holds the cadence and
  the limits: a quarantined failure above **15% of repeated executions**, more
  than **3** quarantine entries, or a **30-day**-old entry past review is over
  budget and fails the run. The report prints the failed-iteration rate, the
  quarantine count and every known unmeasured behaviour.
- **Quarantine is explicit.** A test that fails the repeat job gets one
  `flake-quarantine` issue (deduped by a marker). It is quarantined only by
  adding `{binary, test, issue, opened, reason}` to
  `tests/flake_quarantine.json`; the driver then prints `[ QUARANTINE ]` on
  every suppressed failure. A stale entry is reported, and removing it is a
  normal review step. `make flake-release-check` runs the same set in release
  mode and **refuses** a stale or overdue entry, so a suppression cannot ride
  into a release unnoticed. #621 is recorded as `known_unmeasured`: the
  `tab-switch-live` journey is its detector, and a detector failure is
  unquarantined budget spend.

## Design patterns in use

- **Strategy**: `SearchBackend` (`grep` vs `semantic`), selected at runtime by
  the `search` tool's `mode` arg without changing the schema.
- **Strategy + Registry (provider wire protocols)**: `Dialect` implementations
  (`openai`, `anthropic`, …) are selected once per client from `Config::flavor`
  through the `make_dialect` registry; the transport, agent loop, and UIs never
  branch on the protocol. Adding a provider protocol is one dialect file + one
  registry row (`docs/spec/llm-client/dialect.md`).
- **Factory**: `make_*_tool()` / `make_*_backend()` free functions return
  `unique_ptr<>` so the registry owns distinct instances; `register_default_tools`
  wires the standard set for every host.
- **Registry / Service Locator**: `ToolRegistry` owns and looks up tools by
  name for the agent loop and the LLM `tools[]` schema.
- **Observer**: `AgentHooks` (via `std::function` callbacks) lets UIs observe
  the agent loop without the core knowing about them. More precise than "Template
  Method" since the hooks are set, not subclassed. The aggregate can be built
  from role interfaces (`IAgentObserver`, `IToolApproval`, `IApiKeyProvider`,
  `ITelemetrySink`, `IDebugSink`), so a host implements only what it uses.
- **Port**: `IAgent` is the host-facing agent interface (`run`, `context`,
  `config_snapshot`, `request_cancel`, model/mode switches, hooks). Hosts hold
  `IAgent`, not the concrete engine; `AgentDeps` keeps the constructor below the
  parameter cap.
- **Command**: `ProcessStartTool` / `ProcessReadTool` / `ProcessStopTool` each
  encapsulate a background-process request as an object with a uniform `execute()`.
- **Protection Proxy**: `Workspace::confine()` guards filesystem access behind
  path-confinement checks, proxying the real filesystem.
- **Marker/Tag**: `Message::harness` tags the notices the harness itself authors
  (`[harness]` retry summaries, repair reports, budget and stop reasons) so the
  loop never mistakes one for the model's own reply and a UI can render it as
  the environment speaking.
- **Memento**: `run_compression()` (gate path) and `compress_now()` leave the
  live `context_` untouched when the pipeline fails (spec invariant 7); the
  rebuild via `clear()` + `push()` only happens on success, capturing and
  rolling back state atomically.
- **Adapter**: `LLMClient` adapts libcurl + the configured `Dialect` behind a
  small C++ interface; each `Dialect` adapts one provider wire protocol;
  `Workspace` adapts filesystem confinement behind a simple `confine()` port.
- **Facade**: `Agent` orchestrates client + registry + hooks + log into one
  `run()` use-case.
- **Pub/Sub**: `EventBus` (plugin framework) provides typed event subscription with
  intercept (modify/cancel) and observe (read-only) semantics. Plugins subscribe
  to agent lifecycle events without coupling to the agent loop.
- **Capability**: `IPlugin` declares `Capability` objects (tool, provider, hook,
  theme, completion, memory, search) that the `PluginRegistry` registers into
  the appropriate subsystem. New capability types extend without modifying the
  registry (OCP).

## Architecture audit (status: NON-CONFORMING on size limits)

Last reviewed against the limits above. The architecture and SOLID posture are
**sound** (clean hexagonal boundaries, correct abstraction, no core↔UI coupling),
but several files exceed the hard size limits and must be split before we can
claim 0-debt conformance. Line counts below are enforced by
`tests/build_hygiene.sh` (`make check`), if they drift, refresh the table:

| File | Lines | Issue |
|------|------:|-------|
| `tests/run_tests.cpp` | - | Test file; exempt from class-size rule but a candidate for per-area headers. |
| `lib/session.cpp` | 329 | Resolved, `list()` now uses `std::filesystem::directory_iterator`. |
| `tui/tui_render.cpp` | 127 | Method implementations (not a class); exempt from class-size rule; real rendering now in `render_engine.cpp` (FIX-026). |
| `tui/tui_input.cpp` | 4961 | Method implementations (not a class); exempt from class-size rule. |

### Resolved
- `lib/llm.cpp` (511 → 84): split into `stream_decoder` (formerly `sse_parser`),
  `dialect_openai` (the OpenAI wire format), `http_transport`, `model_probe`,
  `debug_log` (+ `llm.cpp` keeps the class). Provider wire protocols now live in
  `lib/dialect_*.cpp` behind the `Dialect` port, see
  `docs/spec/llm-client/dialect.md`.
- `lib/agent.cpp` (473 → 200, now 1,589): `run` decomposed into `advance_turn`,
  `fold_reply`, `recover_internal_failure`, `dispatch_tool_calls`,
  `agent_helpers`, `tool_recovery`; `compress_now` delegates to
  `CompressionPipeline::compress()` via `compression_->compress()`. The old
  `confirm_turn` probe was retired on 2026-10-18 (the turn contract: a reply
  with no tool calls ends the turn).
- `tui/tui.cpp` (1245 → 171, now 1,507): god-class `Tui` split into `tui.h` (declaration,
  +445 lines) + `tui_render.cpp`, `tui_input.cpp`, `tui_session.cpp`,
  `tui_main.cpp`. No file defines a class >200 lines.
- `tui/widgets.cpp` (333): split into `dialog.cpp`, `form_edit.cpp`,
  `info_dialog.cpp`, `menu_select.cpp`.
- `tools/search/semantic_backend.cpp` (227 → 126): free helpers extracted to
  `semantic_index.cpp` (107 lines) + `semantic_helpers.h`.
- `tools/bash_tool.cpp` (191 → 196): `execute()` decomposed into free helpers
  `run_with_timeout` + `drain_output` in the anonymous namespace.
- **Detached thread in `chat_once`** (Critical): replaced with synchronous
  extraction, `chat_once` no longer spawns a thread.
- **HTTP transport + tool-cancel globals** (Critical): `CancellationToken` in
  `include/agent/process.h`, used by `http_transport`; no module-level globals.
- **`Agent::run()` SRP** (High): decomposed into 4 named methods.
- **`Agent::compress_now()` SRP** (High): reuses `CompressionPipeline::compress()`
  via `compression_->compress()` with `CompressionObserver`.
- **Tool cancel globals** (High): instance-scoped `CancellationToken`.
- **Tools in `libagent.a`** (High): split into `libagent_core.a` +
  `libagent_tools.a` in `Makefile`.
- **Tests include TUI headers** (Medium): TUI tests moved to
  `tests/tui_tests.cpp`; `tests/run_tests.cpp` is TUI-header-free.

All items previously listed in "Current outstanding issues" have been resolved.
See `docs/issues.md` for the historical register and `docs/fix-tracker.md` for
fix details.

When refactoring to fix these, preserve behavior and keep `make test` green. Run
`make clean && make` after touching headers (see Compilation gotchas).
