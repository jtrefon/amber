# 0.8.9 live baseline

**Measured:** 2026-11-09, engine 0.8.9, repeat 3, cloud profile `deepseek-chat`
(`https://api.deepseek.com/v1`), 51 live scenarios, 37 passed, model score
**675.9/1000** (95% CI ±11.3), **+18.0** against 0.8.8. Artifact:
`cloud-deepseek-chat-r3.json`. `make bench-release-check VERSION=0.8.9` is
green.

The fixed local `llama-turboq` service was inactive and is inviolate, so the
release records one configured cloud profile as its live minimum, as
`docs/release-benchmark.md` allows when a key is configured. The local fixed
profile remains the full-population review target; this artifact does not claim
to be it.

The run used an isolated XDG config selecting the DeepSeek provider
(`deepseek-chat`, thinking off, temperature 0.2), so no user config was edited:

```sh
XDG_CONFIG_HOME=<temp config with provider=deepseek, model=deepseek-chat> \
  ./amber-bench run --live --profile deepseek-chat --repeat 3 \
    --out bench/results/releases/0.8.9/cloud-deepseek-chat-r3.json
```

When the local service is confirmed up, the local run remains:

```sh
./amber-bench run --live --profile qwen38-27b-mtp --repeat 3 \
  --out bench/results/releases/0.8.9/local-qwen38-27b-mtp-r3.json
make bench-release-check VERSION=0.8.9
```

**Historical note (2026-11-23):** this artifact covers the 51-scenario corpus of
its release. The current model corpus is 56 model scenarios, so a retroactive
`make bench-release-check VERSION=0.8.9` expects the corpus floor to fail; the
0.9 release is checked against the 0.9.0 artifact, where the common-scenario
score and cost bands compare the two corpora.

## Matched-pair re-baseline (2026-11-28)

`kilo-nemotron-lightning-r3.json` is a **new measurement of the old release**,
not a rewrite of the original artifact. The local `:8081` service remains
inactive and inviolate; the DeepSeek account is exhausted. This run uses the
free Kilocode gateway so the 0.9 artifact has a comparable `(model, profile)`
pair and the score/cost ratchet measures something.

- Binary: the released `amber-0.8.9-linux-x86_64.tar.gz` (`amber-bench` 0.8.9).
- Model: `nvidia/nemotron-3.5-lightning:free`, pinned with `--model` (the
  artifact's `profile` is empty; the model id is the comparator key).
- Command: `amber-bench run --live --model nvidia/nemotron-3.5-lightning:free
  --cat model --repeat 3 --out <this file>`, with `AMBER_API_BASE` and
  `AMBER_API_KEY` exported from the local Kilocode provider config. No key is
  stored in the tree.
- Result: 51 scenarios, 31 passed, model score **675.3/1000** (95% CI ±17.6).
- The gateway is a free tier; there is no paid inference in this measurement.
