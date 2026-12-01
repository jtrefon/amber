# ADR: Persistent, bounded research workflow (R0)

Status: controller-approved for R1 pure domain and storage foundations after independent Linux and macOS reviews; runtime binding and experimental execution remain gated.
Owners: architecture controller, maintainer. Issues #763, #770, #758.
Baseline: 2627cac024260a83d9a8dd6ffe8d46de0955779c.
Release number deliberately unspecified pending maintainer decision (#754/#755).

## Decision and scope

Amber will provide an opt-in bundled research workflow for observational and empirical work. It will reuse the existing runtime, provider, authorization, worker, persistence and UI contracts rather than introduce a second agent runtime. Experimental engineering is the first vertical slice; source-based research is a second strategy on the same contract. No production claims follow from the ADR or a toy run. Existing developer workflows and defaults stay unchanged.

Three independent axes: domain/workflow (software, systems, research), authorization mode (Read/Write/Yolo), and inference configuration/profile. Research does not elevate permissions. Research admission is stricter than the user's generic mode: Yolo cannot bypass an approved research charter's scope, evaluator integrity, admission limits or promotion rule. Unsupported isolation or enforcement fails closed; the plugin is not a security sandbox.

## Existing seams and dependency direction

- `include/agent/extensions.h`: PluginServices owns registry access; HostServices exposes optional host-owned jobs, subagents, tasks and cancellation. Command, status, panel and prompt contributions are owner-tagged. Install/uninstall lifecycle belongs to the host. A null host port means capability unavailable, not fallback execution.
- `include/agent/task.h`, `lib/task_service.cpp`: TaskService is the sole inventory for Command/Watch/Worker; records already carry TaskOwner and terminal state. No Research TaskKind and no duplicate worker status registry.
- `include/agent/subagent.h`: SpawnRequest carries owner, goal, context, expectation and max turns; SubAgentExecutor::spawn accepts ToolRegistry and is asynchronous. A raw full-registry spawn is NOT sufficient for isolated empirical execution.
- `include/agent/task_inbox.h`: owner-scoped take/ack/drop; TaskInbox is the host's delivery mechanism, not a queue a plugin may steal. TaskCompletedEvent is a notification, not durable authority.
- `include/agent/run_scope.h`: captured scope contains borrowed pointers. It may cross a thread only while owners outlive the work. Copy identity/config into owned values at admission; do not retain borrowed RunScope pointers in a durable coordinator.
- `include/agent/rate_governor.h`: use RequestClass Interactive/Background and shared governor. A request class affects ordering, not a new account/token budget. Local serial inference can delay consultation; status/control never requires inference.
- `include/agent/agent.h`: IAgent has mutable conversational state. Each leg/consultation owns its agent instance; never run two threads through the same instance.

Proposed source layout: bundled research capability in plugins/research; durable pure domain objects/store/coordinator in that plugin, not libagent_core. New host-neutral interface only if existing HostServices cannot enforce scoped admission and task correlation. No dependency from core to bundled plugin. No change to external JSON-RPC v1 plugin ABI. Use existing registries for commands/status/UI where possible; no speculative general workflow registry. R1 must confirm composition and teardown in CLI and TUI with actual unit/PTY tests before binding runtime. API snapshot and plugin-free archive gate apply if public core seam changes.

```mermaid
flowchart TD
    U[Human / CLI / TUI] --> H[Host command and UI ports]
    H --> R[Research plugin: single-writer coordinator]
    R --> S[Durable charter, plan, evidence, decisions]
    R --> A[Observational or empirical strategy]
    A --> R
    R --> P[Scoped host admission and task correlation]
    P --> T[Existing TaskService / job / subagent]
    T --> G[Existing authorization and governor]
    T --> R
    H --> C[Independent consultation agent]
    S --> C
```

Arrows express calls and evidence flow, not new core dependencies. Host port is a proposed narrow contract, not an existing implementation.

## Durable domain contract

A research_id is stable across restarts. Charter revision and plan revision are monotonic; no mutation of accepted evidence. Store one per-project bounded namespace with exclusive writer/lock; no implicit global research database. R1 uses a schema-versioned atomic snapshot for charter/plan/state/decisions with separately immutable evidence blobs introduced in R2; the snapshot is the commit boundary, not a second database. Require atomic replacement and explicit durable write acknowledgement, checksummed content and schema validation; fsync file and parent directory where supported. Corrupt or unsupported schema is read-only/failed, never silently reset. No secrets in journal, artifact paths must be relative/canonical and checked against approved root; cap sizes/counts and reject oversize admissions. No multi-process concurrent writers; lock owner recovery must establish stale process/lock safely.

Minimum records:
- Charter: research_id, revision, owner/project identity, question/objective, optional hypotheses, methodology, evidence inclusion/exclusion, deliverables, completion criteria, permitted operations/roots/tools, resource ceilings (time, requests, tokens, cost when enforceable, legs, concurrency, storage), evaluator and baseline identity, approved_at and approval reference.
- Plan: revision, base charter revision, ordered DAG of leg_id, dependencies, strategy, inputs/expected outputs, budgets, retry policy and stop criteria. Cycles, unknown dependencies and inconsistent revisions reject.
- Attempt: research_id/leg_id/attempt_id/revision, intent hash, reservation, start/finish and task binding, status, observed counters with missingness, artifact references, failure reason. New attempt ID for a retry, never overwrite a failed attempt.
- Evidence: immutable evidence_id, source/artifact digest, locator/section/lines or run measurement, acquisition time, scope/revision, claims supported/contradicted/qualified, extraction/verification method, quality/uncertainty, source independence and related attempts. Evidence dedup by content and provenance; do not confuse multiple copies with independent corroboration.
- Decision: proposal ID, base revision, rationale, evidence IDs, impact on dependencies, cost and scope, alternatives, actor, explicit decision, resulting revision and time. Rejected proposals and superseded evidence retained; active view filters by revision, not deletion.

No raw hidden reasoning or transcripts required for provenance. Store bounded summaries and exact source/artifact pointers; capture failed and inconclusive results. Never reconstruct unobserved metrics.

## State machine and control

States: Draft, AwaitingCharterApproval, Active, AwaitingDecision, Paused, Interrupted, Completed, Failed, Cancelled. Active phase: Plan, Execute, Review. Terminal states immutable; continuation requires a new charter or explicit fork with link to prior evidence.

Draft -> AwaitingCharterApproval after validation; approval binds charter digest and budget -> Active. Active planning admits only ready, authorized legs within budget; review can propose next in-charter steps. Material changes to scope, methodology, metric, evaluator, budget or permissions -> AwaitingDecision, with typed proposal and base revision. Approval uses compare-and-swap at safe commit point; stale proposal re-review. Rejection retains previous charter and records decision. Unaffected already admitted attempts may complete, affected results retained as stale; use only after explicit adoption by new revision. Pause stops admission; in-flight work may finish or be cancelled per approved policy. Stop cancels through host; Cancelled means confirmed stop, unknown outcome -> Interrupted. On owner close pause and request cancellation of owned work according to existing host close semantics; no daemon, no ownership transfer implicitly. Resume explicitly binds a new session/owner after reconciliation and approval checks. Process loss -> Interrupted; restore never automatically repeats an unknown side effect.

## Dispatch and crash consistency

Single-writer coordinator admits intent after validation and reserves budget durably before dispatch. Host admission must enforce owned scope and restricted execution capability, and return task_id. Persist binding. Terminal event triggers TaskService.get(task_id), verify owner, attempt/revision and terminal state, then append evidence/outcome atomically and release reservation only with recorded accounting. Completion events may be duplicated, lost or reordered: poll/reconcile durable task snapshots and make outcome commit idempotent by attempt_id/task_id. Do not steal TaskInbox deliveries; host still delivers/acks its own notifications. A research completion acknowledgement is a separate internal commit fact, not a TaskInbox ack.

Cross-store atomicity cannot be assumed. If crash between intent and task mapping, reconcile by stable correlation where supported; otherwise mark Unknown/Interrupted and require explicit resolution, not blind replay. Proposed host admission contract: submit(owned intent, approved scope, correlation ID, limits) -> accepted task_id or refusal; snapshot(task_id, owner) -> immutable state; cancel(task_id, owner) -> confirmed/unknown. Correlation must be durably associated before externally visible side effect, or the operation is not safe for automatic recovery. Existing task fields do not guarantee this yet. R1/R3 decide the minimal generic addition only after integration test proves necessity. Don't promise exactly-once external effects.

Budget reservation must count queued and active attempts; reserve upper bound, reconcile observed usage and elapsed cost, missing measurement is unknown and cannot create extra budget. Enforce wall/time, leg/attempt count, max turns, concurrency, output/storage caps at admission/backend. Provider cost limits only claim enforceable with independently bounded metering and maximum reservation; unsupported resource constraints reject rather than simulate. No paid calls without explicit separate approval. Pause/stop/status deterministic, independent of model or provider queue.

## Interaction

Host UI reads immutable snapshots (state, active legs, blocked reasons, latest findings, budget used/reserved/unknown, proposed decision). Status is cheap, no inference and does not interrupt work. Consultation runs an independent IAgent instance over bounded retrieved evidence and snapshot; no shared mutable history, and no authority to alter plan. Human conversation can propose a pivot; coordinator validates and presents evidence-backed objection/alternatives/impact before explicit approval. Human decision controls within hard safety bounds. Admission and decision updates serialized; no lost updates. Existing governor prioritizes interactive requests, but never promise simultaneous inference on a serial backend. Long-running worker events routed by owner; closing/unloading plugin must stop admission, cancel/join owned tasks or record unknown, unsubscribe before destroying state; no callbacks into dead plugin.

## Strategy contract and first empirical slice

Strategies propose typed leg specifications and interpret returned evidence; only coordinator admits work and updates domain state. Observational strategy retrieves sources through existing tools, records provenance, contradictions, independence and uncertainty. Experimental strategy generates a proposal for a bounded change to an explicitly authorized external target project. Both produce the same evidence/decision shape. No new vector DB required for R1/R2; start with indexed metadata and bounded retrieval.

Empirical protocol: fix baseline commit/config, dataset split and fingerprint, seed(s), hardware, metric direction, evaluation version, resource ceilings and stop/acceptance rules before any candidate. Candidate may change approved files in isolated scratch target/worktree; cannot modify the evaluator, holdout, metric, budget, Amber itself or permissions. A worktree alone does not isolate a shell; first vertical slice permits only controlled fixture/allowlisted operations under independent evaluator boundary, no arbitrary agent bash, no candidate access to hidden data. If host cannot enforce filesystem/process/network scope, reject broader experiment admission. A trusted evaluator separate from candidate process/privileges produces immutable measurements and validates candidate diff, seed/config/environment. Record matched baseline and candidate, all attempts, failures, negative outcomes and uncertainty; classify improvement/regression/inconclusive/invalid against predeclared rule. Repeated comparisons on tuning split, held-out final evaluation independent of selection. No auto-merge, deploy, publish, spend, privilege escalation, model training or Amber self-modification. Human approval for promotion, with evidence and diff; first slice only reports the decision, no promotion action.

First demo uses a tiny deterministic scratch project with baseline and two candidates (one improvement or tie, one failed/invalid); controlled fake backend, budget and stop/resume exercise, no real model training or private data. Run same protocol through CLI/TUI later; evaluation remains independent.

## Acceptance and implementation sequence

R0 review: independent Linux/macOS review accepted for pure foundations. Remaining runtime seam review is a prerequisite to R3, not to R1 pure domain tests. No host binding, external effects or new core API before that review.

R1 (#764): durable charter/plan/state/decisions with deterministic transition tests, schema/corruption/atomicity/locking and simulated kill/restart. R2 (#765): immutable evidence ledger and bounded retrieval, provenance/duplicate/contradiction tests, stale revision, no secrets. Contract shared before parallel implementation; no shared writes to the same store format without review. R3 (#766): coordinator fake backend then real bounded host worker, admission and budget tests, duplicate/out-of-order/missing completion, crash gap, ownership/cancel and teardown; empirical toy strategy first. R4 (#767): deterministic status and independent consultation, revisioned steering, stale CAS and cancellation, serial-provider tests. R5 (#768): native CLI/TUI commands/workspace, actual manual journeys. R6 (#769): qualification across both OS, failure/recovery, evidence integrity and controlled empirical/observational protocols. Existing software journeys and plugin-free archive must remain green.

Unresolved review decisions: storage lock/durability implementation; exact host admission/correlation seam and restricted worker tool registry; explicit per-backend isolation guarantees; CLI lifecycle when caller exits; bounded budget support for provider-specific usage; safe artifact retention and user-facing schema migration. No unsupported capability may be advertised as available until tested. Later defensive event workflows are not part of this ADR.


## R0 review disposition — 2026-12-01

Independent reviews: #763 comments 7308108839 (macOS) and 7309391913 (Linux). Both support existing runtime reuse; the following decisions constrain implementation.

1. State root: use the existing XDG-style private workspace state root, not cache and not a new macOS-specific location. Durable research records must not rely on age/size-pruned task artifact cache; import validated evidence into private state before acknowledging research completion. R1 store receives a root explicitly; no global config or host dependency. Case-insensitive safe lowercase canonical IDs, private directory/file permissions, reject traversal/symlink escapes and ambiguous identity. Derived indexes may be regenerated in cache. Do not retain arbitrary raw transcripts.
2. Storage: one local writer per research ID, with nonblocking advisory flock on a stable lock file held open for store lifetime; no deleting/replacing lock inode. Unsupported filesystems/lock failure refuse writes. Same-directory exclusively created temp file, bounded serialization, flush/fsync file, atomic rename, fsync parent where supported. macOS APFS directory sync limitation must be surfaced as weaker durability, not claimed equivalent to proven power-loss safety; document actual observed guarantees. Use versioned checksum over canonical payload bytes, reject unknown schema/checksum/corruption without overwrite. Crash/kill tests distinguish last acknowledged commit from unacknowledged writes; no claims about physical disk persistence beyond observed OS primitives. Cap snapshot 4 MiB, charter text 64 KiB, plan 128 legs, decision history 256 entries for first slice; reject overflow, no silent eviction. These are conservative initial engineering defaults, not user-configurable policy yet.
3. Pure R1 domain: no runtime execution, external subprocess, model invocation or host registry. Define explicit typed lifecycle and legal transition table; monotonic revision; approval binds charter digest and revision; DAG validation; pause/resume/interrupt; stale CAS rejection; terminal immutable. Store validates persisted state independently of mutation path. R1 does not authorize experimental work. R2 evidence store contract follows after R1 review, with stable immutable references and no concurrent writers to snapshot.
4. Correlation: keep attempt_id/task_id mapping in research domain; do not extend TaskRecord or use display labels as authoritative IDs. TaskService::adopt_job/bind_backend illustrate pre-binding backend records but do not by themselves guarantee a safe durable dispatch. R3 must prove pre-effect correlation with actual host lifecycle or mark unknown and require human reconciliation. Running -> Unknown on restore, Queued -> Cancelled, running -> Interrupted on controlled shutdown; research acknowledgement separate from host TaskInbox ack. No unconditional replay.
5. Ownership: both hosts compose TaskService/SubAgentExecutor/PluginRuntime. CLI signal path skips task join; TUI plugin shutdown precedes TaskService shutdown. Explicit host close/disable boundary must stop admission, request cancellation, join only within supported bounded lifetime, unsubscribe and record unknown before state destruction. No new detach site. Install Background request class inside worker thread, not dispatch thread. A refused TaskService cap is not retryable. Restricted registry alone cannot contain arbitrary executable operations; first empirical slice is controlled fixture only.
6. Budget: default serial concurrency 1; host inventory caps are independent of research ceilings. Reserve before admission and retain unknown charges; no refund based on missing data, no provider-specific cost guarantee unless independently enforceable. Host workstation memory guard is an operational constraint, not a portable product feature.
7. R1 acceptance: deterministic state/transition tests (including illegal/stale approval, cyclic plan, immutable terminal, pause/interrupt/resume), roundtrip/unknown schema/checksum/truncation/oversize/path and exclusive writer tests, deterministic injected failure before/after rename and process-kill recovery where practical on both OS. No production runtime dependency, no core API changes, no new command/UI, no arbitrary execution. Build and verify with existing plugin-free archive gate. Controller approves bounded foundation implementation against this contract; R3 host port, evaluator isolation, paid/resource budgets and live integration still require explicit review.
