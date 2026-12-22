# #702 — deferred live validations (0.9.0)

Attempted 2026-11-28 on the same free Kilocode endpoint and pinned model as the
release artifact (`nvidia/nemotron-3.5-lightning:free`, `--model`). No paid
inference was used and the fixed local service was not touched. **All three are
recorded as not-met**; none is claimed as a live validation.

## 1. Session brief A/B

- Attempted per the old procedure with
  `--scenario k-01-compression-stress`, `AMBER_SESSION_BRIEF=0/1`, `--repeat 3`.
- Both runs exited 0 with `model_score: 1000/1000`, `0/0 scenarios passed`, an
  empty `scenarios` array and `plugins: not recorded`. The selected scenario is
  `hermetic_only: true` in `bench/scenarios/compression/k-01-compression-stress.json`,
  so a live run measures nothing. The 1000/1000 was a false pass, not a result.
- `docs/release-benchmark.md` now names the live journey
  (`--suite e2e --scenario e2e-compression-mid-task`) instead.
- **Not met.** Consequence: the brief-injection A/B remains hermetic-only for
  0.9. The recorded deferral for 1.0 is #562; no live redundant-call or
  continuation numbers are claimed.

## 2. 32 KB tool-result budget

- A 2,000-line, ~160 KiB `big.txt` was read with the read tool at
  `AMBER_MAX_TOOL_RESULT_BYTES=0` and `=32768` through `amber-cli --config`, with
  the same prompt and workspace for both.
- Both runs hit the free gateway's hard limit:
  `HTTP 429 ... "Free model usage limit reached. Please try again later, or switch to a paid model or your own API key."`
  after the built-in governor's 3 retries (2 s, 3 s, then 9 s / 17 s / 65 s).
  Neither run reached a usable post-read request, so no last-request byte count,
  token count, step count or success comparison exists.
- **Not met.** Consequence: the 32 KB cap is validated hermetically only; the
  live long-read comparison is an open measurement gap, and no cost claim is
  made for it.

## 3. Plan/task default-on

- Default run: `--suite shaping --repeat 3` produced score 555/1000, 0/2 passed;
  both scenarios ended in `HTTP 429` rate limiting after 3 steps (131 s and
  228 s wall), with `(3 unmeasured)` token cells. No usable score/call
  comparison.
- Disabled run: `--disable tool_plan,tool_task` exited immediately with
  `unknown plugin: tool_task` for both scenarios, score 0/1000 and 0 steps — an
  invalid comparison. The bundled plugin ids are `tool_plan` and `tool_tasks`;
  `docs/release-benchmark.md` is corrected.
- **Not met.** Consequence: plan/task default-on has no live A/B for 0.9. The
  hermetic shaping journeys and the release artifact's tool-call cost axis are
  the only evidence.

## Why no retry

The free endpoint reported `Free model usage limit reached`. Retrying would
either keep hitting the same quota or require a paid profile, which is out of
scope for this work. Per #702's acceptance criteria each procedure is recorded
as not-met with its reason and consequence rather than claimed as validated.
