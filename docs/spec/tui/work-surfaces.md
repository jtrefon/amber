# Spec: Work surfaces for background tasks and sessions

- **Status:** 0.8.0. `TaskService` is the one background-work inventory; `/tasks`
  is its command surface, the Work board shows the same rows, and the status bar
  has one task segment. The earlier job/agent/watch resource table is superseded
  by #377 (consolidation) and #380 (this surface).
- **Contract:** one identity, one state machine, one output path.
- **Related:** `command-namespace.md`, `command-shortcuts.md`,
  `plugins/watch-observer.md`, `docs/spec/agent-loop/background-tasks.md`.

## 1. Resource model

The Work board combines window-owned work and project studies.

| Kind | Lifetime | Owner | Can attach? | Lifecycle verb |
|---|---|---|---|---|
| `session` | conversation/window | host | already a window | `close`, `save`, `fork` |
| `task` | command/watch/worker backend | originating window | yes, read-only viewer | `cancel` |
| `research` | durable study | active project | inspect in place | review and confirm |

A task is one `TaskRecord`: `id`, `kind`, `state`, `label`, `owner`, times,
progress and a bounded result. `backend_id` maps it to the command, watch or
worker handle; the backend keeps the detail it needs and never keeps a second
list of what exists.

- command: `JobService` job, process group, stdout/stderr pipe;
- watch: `WatchService` worker, journal and report;
- worker: the subagent task record.

## 2. Status indicators

Three compact cells, left of the model cell, after the window count:

| Cell | Meaning | Tone |
|---|---|---|
| `[2/3]` | active chat position / open chat windows | `Banner` |
| `[t2]` | non-terminal tasks owned by the active window | `Warn` |
| `[t2!1]` | running tasks plus one completed-undelivered task | `Warn` |
| `[a1/2]` | active subagents / configured max | `Good` |

Rules:

- One `tasks` segment replaces the old `[j…]` and `[w…]` counters; a watch is a
  task, so a second watch counter would be two numbers for one set.
- The undelivered count comes from the owner's `TaskInbox` (`pending`), not from
  a UI-local copy.
- `[a…]` is hidden when the `delegate` tool is unavailable or workers are disabled.
- `[n/m]` counts chat windows only; resource viewers never inflate it.

## 3. Work board

- Open with `/work`. Tab cycles through **All**, **Sessions**, **Tasks** and **Research**. Shift+Tab cycles backwards.
- A task row is `format_task_row`: id, kind, state, elapsed, label, progress.
  `/tasks list` and the board use the same function for the active window.
- Actions:
  - `Enter` focus/switch a session; open the task viewer.
  - `a` attach/open a viewer.
  - `x`/`Del` cancel the selected task, with confirmation.
  - `n` new session; `/` filter; Up/Down/PgUp/PgDn navigate; `Esc` close.
- Live refresh: the board reads `TaskService::all()`/`generation()` on its timed
  tick; it never freezes while a task changes.
- No destructive action without confirmation. The viewer's close/detach is not
  a cancel.

### Research in the Work board

Start a [study in the CLI](../cli/research.md) and open Amber in the same
project with the same state directory. From `/work`, press Shift+Tab to reach
Research. Search with `/`, type an ID or part of the question, and press Enter
to finish filtering. Press Enter again to inspect the selected study. Esc
returns to the filtered board. A second Esc closes it.

The study list loads on board entry, on return from a study and on `R`.
The detail screen is a read-only snapshot. Press `r` to reload it. Scroll
with the arrows, Page Up, Page Down, Home or End. Inspection creates no window
or background task. The task inventory stays with TaskService.

- The header identifies the state, phase, charter revision and evaluator.
  Progress lists each leg, its state and its attempt count.
- Token charges include open reservations and the retained estimates for
  unknown usage. The open amount is part of the charge. Storage counts the
  study files. Wall time includes pauses and downtime while executing.
- The latest 64 readable evidence records show source locators, publishers,
  bounded excerpts and flags for unavailable or contradictory findings.
  Empirical records also show the baseline and candidate revisions.
- A busy store can be refreshed after the CLI finishes. Unreadable records
  and unsettled attempts need investigation. An open reservation alone does
  not prove a worker is alive. If results settled before a crash, use CLI
  `review` to check the recovery action. Opening or refreshing never advances
  a study, retries a read, grants access or repairs the saved state.

### Review a research decision

From the study detail screen, press `v` for the current review. Use the
arrow keys or Page Up and Page Down to read the full text. End or `G` moves
to the bottom. Once the final row is visible, the footer shows the available
choices. Esc returns to the study without committing a choice.

| Review | What to check | Effect of confirmation |
|---|---|---|
| Charter | Project, revision, objective, method, scope, limits, deliverables and digest | Approves that revision for planning. No study starts and no source is authorized. |
| Source | Publisher and exact local path, HTTPS URL or MCP server and resource URI | Attempts one read immediately under the [CLI source rules](../cli/research.md#authorize-a-remote-read). Only confirm free reads. A failed acquisition can use an attempt. |
| Proposal | Current and proposed charters, impact, objections and alternatives | Acceptance clears the old plan and approval. Review the revised charter separately. Rejection returns to the previous phase. |
| Outcome | Recommendation, uncertainty, evidence IDs, gaps and counterevidence | Confirms the recommended conclusion or, for a stop recommendation, cancels the study. |

Press `a` to proceed or `d` to decline. For a proposal, `d` selects rejection.
Both proposal choices require a nonblank rationale. Type it using printable
ASCII, edit with Backspace, then press Enter. Press `y` on the confirmation
screen to commit or `n` to return without changes. Declining a source or
charter leaves it pending. No grant carries over to another source.

Amber reloads the review under the same workspace lock used by the CLI.
If the decision has changed, reopen the review. While a confirmed operation
is running, the board shows its status and ignores further input until the
result arrives. Inspect the refreshed evidence for the outcome of a read.

Use the CLI to create studies, plan and run them, advance empirical trials,
propose a follow-up when a pivot or replan is recommended, and manage pause,
resume and cancellation outside a stop recommendation.

## 4. Resource viewer windows

A resource window is a `WindowKind::Resource`, not an Agent and not a saved
session.

- `task` is the background-work viewer: `format_task_detail` header plus the
  bounded backend output (command) or watch report, capped at 64 KiB.
- Created by `/tasks output <id>` or `/window attach task <id>`.
- Closing/detaching keeps the task running; `/tasks cancel <id>` (or `x` on the
  board) is the explicit stop.
- Closing a chat window cancels its non-terminal tasks and drops pending
  delivery; a cancelled task never wakes the window that just closed.
- Resource windows are excluded from sessions, autosave and run slots.

## 5. Background metadata

- `TaskService` owns the record, owner scope, state machine, caps, completion
  event and wait.
- `ProcessStartTool`, a `bash` timeout handoff and `watch start` all register a
  task before the backend can finish; the completion sink calls
  `TaskService::finish` outside every lock.
- `/tasks start` is the one host-initiated command spawn; it uses the same
  `start_command_task` path as `process_start`.
- The owner is captured from the run scope for tools and from the active window
  for `/tasks start`; `label` and `notify` travel on the record.
- `JobService` and `WatchService` remain execution backends; neither is an
  inventory.

## 6. Lifecycle matrix

| Event | Task | Session/viewer |
|---|---|---|
| Viewer close/detach | continues | viewer gone |
| Chat window close | non-terminal owner tasks cancel; delivery dropped | session closes |
| `cancel` | process group killed / watch asked to stop | n/a |
| Parent turn cancel | task continues | run cancelled |
| App exit | backend shutdown | sessions saved |
| Restart | no resume; a dead task is unknown | sessions restore |

No action silently kills work by closing its view.

## 7. Tests

- **WS-01** status renders `[2/3] [t2] [a1/2]`; `[t2!1]` carries undelivered;
  no `jobs` or `watch` counter remains.
- **WS-02** task owner/label is captured from the run scope; `/tasks start`
  captures the active window.
- **WS-03** subagent records show active/max/waiting and update while a task
  runs; the parent sees only the final tool result.
- **WS-04** the Work board lists sessions and tasks, filters, selects and
  performs confirm/cancel/attach; its task rows match `/tasks list`.
- **WS-05** viewer close detaches; `/tasks cancel` kills/cancels; a finished
  task is an error, not a state change.
- **WS-06** chat close cancels owner-bound non-terminal tasks and drops pending
  delivery; a busy window is rejected.
- **WS-07** PTY: `/tasks start`, `/job list` alias, task viewer, confirm/cancel,
  board open/close; no focus steal.
- **WS-08** no resource window is saved/restored as a session or emits a fake
  agent event.
- **WS-09** `work.auto_attach` still opens viewers for newly running jobs and
  sub-agents without moving focus; the task inventory is the status/board
  source. Finished automatic job and agent tabs count down for ten seconds
  before closing. Alt+number keeps the selected tab open while you read it.
  Leaving the tab starts a fresh ten seconds. An explicit `/window attach`
  keeps the viewer open. Closing a viewer preserves task output and history.
  Watch viewers retain their existing focus policy.
- **WS-10** the Research section of the board reopens a CLI-created study,
  filters and inspects budget, legs and evidence read-only, and confirms
  charter, source and outcome reviews (journeys `work-board-research` and
  `work-board-consent`; CLI journey `research-cli`).
