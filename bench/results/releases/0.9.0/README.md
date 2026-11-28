# 0.9.0 live baseline

**Status:** in progress — the gate is not yet green; see the re-run note below.
All measurements are on the free Kilocode gateway; no paid inference and no
change to the fixed local `:8081` service, which remains inactive and inviolate.

## Profile and procedure

- Engine: `0.9.0` (stamped `version.txt`, rebuilt before the run).
- Model: `nvidia/nemotron-3.5-lightning:free`, pinned with `--model` (the
  artifact's `profile` is empty; the comparator key is the model id).
- Corpus: current 56 model scenarios, `--cat model --repeat 3`.
- Command: `amber-bench run --live --model nvidia/nemotron-3.5-lightning:free
  --cat model --repeat 3 --out <artifact>`, with `AMBER_API_BASE` and
  `AMBER_API_KEY` exported from the local Kilocode provider config. No key is
  stored in the tree.
- Comparator: `bench/results/releases/0.8.9/kilo-nemotron-lightning-r3.json`,
  a matched-pair re-measurement of the released 0.8.9 binary on the same model
  and profile (51 scenarios, score 675.3/1000, CI ±17.6).

## Run 1 (2026-11-28), `kilo-nemotron-lightning-r3.json`

- 56 scenarios, 25 passed, model score **675.8/1000** (95% CI ±18.8).
- Top score is within +0.5 of the 0.8.9 artifact. On the **common 51-scenario
  corpus** the mean score is 697.6 -> 688.1 (**-9.5**), cost tokens -21.9% and
  tool calls -30.0%, with no compaction/hard-stop failure.
- `make bench-release-check VERSION=0.9.0` is **red** on two findings: the
  common-corpus drop exceeds the 5-point band, and only 16 scenarios are
  comparable successes (cost floor 30).
- The run log contains 10 `HTTP 429` rate-limit responses from the free gateway
  during the serial run, plus six wall-clock budget failures. This is an
  infrastructure condition, not model quality, and is the recorded reason for
  one planned repeat under `docs/release-benchmark.md`'s re-run policy. Both
  runs are reported here; this one is not silently discarded.

## Run 2, `kilo-nemotron-lightning-r3.json` (accepted measurement)

A repeat with `--repeat-gap-ms 3000` paced the free gateway; it produced no
HTTP 429 responses. Both runs are reported above; neither was re-rolled for a
low score.

- 56 scenarios, 30 passed, model score **683.5/1000** (95% CI ±20.0).
- Versus the matched 0.8.9 artifact: top score **+8.2**; the common 51-scenario
  corpus mean is 697.6 -> 700.4 (**+2.7**, inside the 5-point band); cost tokens
  **-16.1%** and tool calls **-10.1%**; no compaction or hard-stop failures.
- `make bench-release-check VERSION=0.9.0` is **red on one finding**: only 21
  scenarios are comparable successes, against the gate's 30-scenario floor.
  Both artifacts were measured on a much weaker free model than the one the
  floor was calibrated on (0.8.9 cloud: 37/51 successes), so the overlap is 21
  even though the score and cost axes improved. This is a measurement-coverage
  limitation, not a regression; the decision on the floor is recorded in the
  release issue before any tag.
