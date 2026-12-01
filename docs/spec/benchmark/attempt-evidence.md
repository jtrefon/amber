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

## Limitations

This is the emitter/reader slice only. Schema 3 alone does **not** qualify a
live release: the Python release-gate binder, exact corpus/build identity,
comparator/version/waiver policy and the expected repeat count remain the
work of #774/#756. A historical artifact from before schema 3 contains no
per-attempt evidence and cannot be upgraded to contain it. A report whose
endpoint never reported usage carries `null` usage forever — the emitter does
not estimate or backfill a token count.
