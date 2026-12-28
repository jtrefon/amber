# Reviewing a study (#766)

This service runs under the existing single-writer contract. The research
plugin is bundled; the CLI and the TUI Work board drive the review flow. No model or live provider is
needed for the review itself.

1. Call `ResearchService::review(id)` on an approved study in execution or
   review. Show the proposed action, reason, alternatives, gaps, uncertainty,
   counterevidence and evidence IDs. An absent review means no action is
   authorized. Investigate the stored state and evidence before retrying.
2. Pass the displayed token to `act(id, token, access)` for one step.
   Continue runs one bounded evaluation or checks one approved source.
   Supply source permissions on each call. Conclude records the cited outcome
   after confirmation. Stop cancels when further work lacks a valid clock.
3. For Replan or Pivot, submit a changed observational study through
   `propose_followup`. A replan keeps the question. A pivot may change it.
   Decide on the proposal explicitly. On acceptance approve the new charter
   digest, adopt its revision-specific plan and start execution again.
   After rejection refresh the review before taking any action.

The service recomputes the recommendation on confirmation. A changed
decision history, revision or evidence receipt invalidates the displayed
choice. Earlier revisions remain available for inspection. They do not
count toward the new study.

The empirical fixture compares matched holdout results after tuning.
A proposed observational pivot cannot reuse the holdout as new evidence.
Observational review checks exact statements and publisher labels. A copied
document adds no independent support. Conflicting statements trigger a pivot
even if one side has more sources. A conclusion describes the reviewed
evidence and does not promote a candidate or establish publisher independence.

Run `./run_tests research_review` after building the tests. The cases include
restart, stale confirmations, corruption, missing budgets, rejection and
fresh approval across strategies.
