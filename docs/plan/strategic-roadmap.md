# Amber: mission, vision and strategic roadmap

Status: maintainer-approved direction, 2026-11-30. Planned functionality is
not a claim about the current release. The controlling roadmap is
[#754](https://github.com/jtrefon/amber/issues/754).

## Mission

To build an efficient, transparent and extensible native agent runtime that enables humans and AI to collaborate on complex, long-running tasks with persistent context, controlled autonomy and verifiable outcomes.

## Vision

A model-independent, multipurpose agentic environment in which specialised workflows share a common execution engine, allowing software engineering, systems operations, scientific research and defensive security to operate through one coherent architecture.

## Release policy

Patch releases correct defects, maintain and harden existing functionality.
Minor releases introduce meaningful capabilities. Major releases represent
substantial maturity, architectural evolution or compatibility-breaking
changes. Document compatibility changes explicitly. This is Amber's product
version policy, including the pre-1.0 line.

| Phase | Scope | Tracker |
| --- | --- | --- |
| A | Trustworthy release baseline: exact benchmark evidence, package integrity, rehearsal | #774, #755, #791 |
| B | Persistent research: empirical first, observational on the same engine | #758, #763–#769, #790 |
| C | Production assurance: resilience, security, live validation, compatibility | #759–#761, #562 |
| Minor release | Exact version and scope approval, release execution | #755, #732 |
| Post-1.0 | Defensive event-driven operations discovery, not a delivery commitment | #762 |

The audit of v0.8.9..main found meaningful features, so main is not eligible
for a patch. An urgent maintenance patch would branch from v0.8.9. The
0.9.0 release ships the current feature batch. Persistent research targets
0.10.0. Restore the bundled plugin, CLI entry point, TUI owner-close hook and capability inventory
together with the CLI and PTY journeys in #768 before qualification in #769.

No stamp, tag, publication or relabelled historical measurements without
explicit maintainer approval. #754 is the canonical dependency/assignment
register, not a session log. #756, #689 and #770 are historical superseded
trackers; outstanding requirements moved to the active issues.

Independent lanes: benchmark #774 after #789; durable state #764 after #790;
evidence #765; package rehearsal #791/#755; resilience #759; security #760;
qualification #761. R3 #766 depends on R1/R2 and reviewed host admission;
R4 #767 and R5 #768 precede R6 #769. Baseline assurance can proceed in
parallel; final acceptance is on the exact candidate. Keep one stable issue
per deliverable, claim branch and file ownership in comments, and create
new issues only for genuinely distinct work. Merge verified features through
the train; do not block independent lanes on unrelated PRs.

## Product architecture

Software engineering, systems operations and research are workflows, not
permission levels. Read/write/yolo remain authorization policy, independent
of workflow and provider profile. Keep the native plugin-free core archive,
existing task inventory, owner scoping, worker execution, rate governor and
event bus. No new engine per domain. Current systems tooling does not by
itself establish a fully separate systems workflow.

## Research: one workflow, two evidence acquisition strategies

The planned research workflow owns a durable charter (question, optional
hypotheses, methodology, limits, deliverables and stopping criteria), a
revisioned plan of bounded legs, evidence/claim and decision ledgers, and a
coordinator that evaluates structured results at safe boundaries. It can
resume from committed state rather than replaying a conversation. The model
proposes actions; deterministic code validates state transitions and policy.

- Observational research retrieves and assesses sources, including competing
  explanations, contradictory findings, provenance and uncertainty.
- Experimental engineering generates evidence with controlled changes to an
  explicitly authorized external project, runs and verified measurements.
  Model-architecture research is the initial priority workload, not a special
  case in the engine. Both strategies can coexist within one investigation.

### Experimental engineering vertical slice

The design target is bounded iterative improvement, not an open-ended
self-modifying agent. Define an objective, baseline revision, data splits,
seeds, evaluation protocol, available hardware, budget and stop conditions
before candidate execution. The experiment loop is:

1. Review existing evidence; propose a hypothesis and isolated candidate.
2. Prepare a scoped worktree and record code/config changes.
3. Run approved tests, training or evaluation commands through existing
   task/process tools, with bounded resources and cancellation.
4. Collect immutable measurements, failures and reproducibility metadata
   (revision, diff, configuration, dataset fingerprint, seed, environment,
   tool versions and resource counters).
5. Compare matched results against the baseline and uncertainty; retain or
   reject the candidate. Record negative results and rationale.
6. Review the next hypothesis or conclude with evidence, limitations and
   a candidate patch; promotion is a separate human decision.

Candidate changes must not control the trusted evaluator, holdout, success
criteria, authorization policy or Amber runtime. Keep final holdout access
separate, avoid repeated tuning against it, and record metric changes as
approved revisions. No automatic merges, deployments, publication, paid
compute or privilege escalation. The engine does not rewrite itself or
expand its mandate. Exact limits and interfaces are subject to R0 review
(#763, #766).

### Human steering

A separate consultation/control lane reads consistent snapshots and relevant
evidence without mutating the active inference context. Deterministic status
does not require inference. Discussion is advisory; material changes create
a revisioned proposal with evidence-based objections, alternatives and
impact. The user approves or rejects the proposal; the coordinator applies
it at a safe boundary and preserves superseded evidence. Pause/cancel are
direct controls. Endpoint serialization may queue consultation; do not claim
simultaneous inference on every provider. No daemon is required in the initial research release.

### Evaluation and production

Predeclare fixtures, metrics and resource ceilings. Test provenance,
contradiction handling, reproducibility, trusted evaluation separation,
negative results, interruption/resume, budget exhaustion, stale revisions
and steering. Measure success and resource use across failed attempts as well
as successes. Production assurance includes security boundaries, platform
compatibility, soak/recovery, package integrity and independent validation.
See #769 and #759–#761.

## Contributing

We welcome engineers, researchers, systems practitioners and contributors
who care about transparent, model-independent and verifiable automation.
Start with [the roadmap issue](https://github.com/jtrefon/amber/issues/754),
[research epic](https://github.com/jtrefon/amber/issues/758) and
[contributor guide](../../CONTRIBUTING.md). Follow
[AGENTS.md](../../AGENTS.md): small reviewed contracts, red-to-green changes,
one completed PR per feature/fix, evidence of verification, and green main.
