# Amber 0.9.0 live benchmark

The maintainer approved a first schema-3 baseline on a free model only on 22 December 2026 (#774). The [report](openrouter-nemotron-550b-r3.json) and [manifest](corpus_manifest.json) record the clean engine revision `37ae67935dc617ef53621a296bee42d77a640614` from #844. The provider was OpenRouter and the pinned model was `nvidia/nemotron-3-ultra-550b-a55b:free`.

The model scored **807.5/1,000**. The median result passed in 44 of 56 scenarios. Of 168 individual attempts, 132 passed and 36 failed. Every attempt recorded both prompt and completion tokens. This baseline does not establish non-regression against 0.8.9.

```sh
./amber-bench run --live --profile nemotron-550b --cat model --repeat 3 --repeat-gap-ms 8000 --out bench/results/releases/0.9.0/openrouter-nemotron-550b-r3.json
make bench-expected-manifest VERSION=0.9.0 BENCH_PROFILE=nemotron-550b
make bench-release-check VERSION=0.9.0 BENCH_INITIAL_BASELINE=1
```

The earlier Kilocode attempt was rejected after free-tier throttling left six scenarios without measured token arrays. It contributes no results to this baseline. The [November measurements](historical-2026-11-28/) and their decision remain unchanged and do not qualify this release.

The squash merge `184c85af8e8bae1ec3a18892f5b257dfa40994e2` has the same Git tree as the measured commit. The follow-up adds only qualification evidence.
