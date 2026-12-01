# Per-attempt benchmark evidence (report schema 3)

`amber-bench` reports are measurements, not a single headline number. A
repeated scenario keeps the median representative for presentation, but the
representative is only one attempt: without the others, a passing median can
conceal a hard stop, a compaction failure or a failed token budget. Schema 3
adds an `attempts` array to every scenario so every attempt survives
serialization.

## Contract

- `schema_version` is `3`. Readers accept legacy files with no `attempts` key
  and no schema version; those files keep their old fields and have no attempt
  records. No attempt is inferred from `repeat_scores`, `score_median` or the
  other legacy aggregates — those describe the representative run, not the
  population. A malformed record (no 1-based `ordinal`, no finite numeric
  `score`) is skipped, never repaired from surrounding data.
- `ScenarioReport.attempts` is ordered: `ordinal` is the stable 1-based index
  of the attempt within its scenario's repeat sequence. Repetition count
  (`repeat_n`) and the median/σ fields are unchanged; `attempts.size()` is the
  count of records that were actually observed and preserved.
- Each record carries `score`, `success`, `failures`, `failure_categories`,
  `hard_stop`, `compaction_failures`, `tool_calls`, `tool_failures`,
  `tool_denied`, `retries`, `wall_ms` and `ttft_ms`. All are copied from the
  runner's KPI; none is reconstructed. `ttft_ms = -1` means the endpoint gave
  no first-token time. A non-finite engine score cannot be serialized, so it
  is recorded as `0` with the `invalid_score` category.
- `failure_categories` contains only labels backed by an observed signal:
  `hard_stop`, `compaction_failure`, `tool_denied`, a key from the runner's
  tool-failure taxonomy (`error` / `timeout`), `invalid_score`, or the generic
  `failure` when an unsuccessful attempt has no finer reason. No category is
  invented from a missing field.
- `prompt_tokens`, `completion_tokens`, `baseline_rss_kb`, `peak_rss_kb` and
  `cpu_ms` are nullable. `null` means the information was unavailable; `0`
  means it was observed and was zero. Prompt and completion usage are
  independent: a response can report one and omit the other. The recorder
  treats `-1` from `agent::Stats` as "not reported" and preserves the
  distinction through `Kpi` into the attempt record.
- Attempt records hold no transcripts, final answers, tool arguments or
  credentials. Storage grows linearly with attempts and their scalar
  counters, not with conversation length.
- Text summaries remain descriptive: `repeat_suffix` shows a failed-attempt
  count when stored attempts disagree with the representative, so a median
  pass does not read as proof that every attempt passed. The legacy
  `repeat_*` arrays and aggregate fields stay intact for presentation
  compatibility.
- Singleton runs (`--repeat 1`, the hermetic default) emit one attempt record
  as well. A run that could not start still yields a record with its observed
  failure reason and no telemetry, rather than an anonymous zero.

## Complete versus partial usage

A channel total is reported only when it covers every request. The recorder
counts one request per `on_stats` callback and independently counts how many of
those reported prompt and completion usage; an `LLM error - retrying` status is
an observable request that produced no stats. Coverage is:

- `complete`: every observed request reported the channel and no request is
  known to be missing — the total is the sum and is emitted as a number.
- `partial`: some requests reported it — the total is `null`, and the observed
  sum stays in `*_tokens_subtotal` with coverage `partial`.
- `unknown`: no request reported it — both the total and subtotal are `null`
  with coverage `unknown`.

A zero reported by the endpoint is a measured zero, not missing data. The
legacy `repeat_prompt_tokens`/`repeat_completion_tokens` arrays keep their old
meaning: only fully measured attempts contribute a token sample, and every
partial or unknown attempt increments `repeat_unmeasured`. Re-rendering a
parsed artifact keeps its original `schema_version`, so a legacy report stays
readable but never becomes release-eligible evidence.

## Release gate validation (`tools/bench_release_check.py`)

The raw schema-3 artifact is validated before any comparison:

- exactly three ordered, unique, 1-based attempt records per scenario; exact
  field types, finite scores in 0..100, non-negative counters and timings,
  `ttft_ms >= 0` bounded by wall time (or `-1`), nullable usage with matching
  coverage, and a reason for every unsuccessful attempt;
- consistency between the attempts and `repeat_scores`, `repeat_median`, the
  representative score, `repeat_unmeasured` and the legacy token arrays;
- infrastructure evidence in **any** attempt — hard stop, compaction failure,
  `invalid_score`, or a hard-stop/wall-budget failure reason — blocks. Tool
  errors and denials are not infrastructure: a recovering scenario is a
  legitimate model-quality outcome, reported as a nonmedian failure count;
- all-attempt spend, resource totals and missing-measurement counts are printed
  per scenario. When any attempt has incomplete usage, no cost non-regression
  claim is made for that scenario;
- a comparator must be a valid, earlier, version-named release bound to the
  same `releases` directory, with a unique matched model/profile. Same-version,
  future-version, malformed, ambiguous and legacy comparators fail closed. A
  legacy comparator is explicitly reported as a non-claim: historical artifacts
  are immutable and cannot be upgraded to qualify a full schema-3 comparison.

## Limitations

This slice adds strict validation to the gate but does not bind exact corpus
identity, runner expansion or build provenance; those remain #774/#756. A
historical artifact from before schema 3 contains no per-attempt evidence and
cannot be reconstructed. A report whose endpoint never reported usage carries
`null` usage forever — the emitter does not estimate or backfill a token count.
No predeclared waiver or floor change was added to turn missing evidence green.
