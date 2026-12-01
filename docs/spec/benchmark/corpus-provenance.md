# Corpus identity and build provenance (release evidence)

A live release artifact must name exactly what it measured and which build
produced it. This slice adds one authoritative corpus selection, a canonical
manifest, per-row identity in the report, and a fail-closed gate check against
an independently generated expected manifest.

## One selection path

`bench::select_corpus()` is the only selection implementation. Both the model
axis (`amber-bench run --cat model|both`) and the no-inference
`amber-bench manifest` command call it. It applies, in order:

- depth-2 discovery under `bench/scenarios` (`<suite>/<name>.json`; template
  metadata below that is not a scenario);
- `--suite` / `--scenario` filters;
- journey-suite exclusion (`e2e`, `repo-long`) for the model corpus unless a
  suite filter names one;
- variant/matrix expansion (`--matrix`, `--variant`), with each cell's variant
  label carried in the identity;
- runnability: hermetic script/trace/policy present for a non-live run,
  platform support, declared model-profile applicability, and a structurally
  valid effective policy;
- duplicate identity rejection and missing template-directory rejection.

The runner calls the same `scenario_runnable()` predicate, so the manifest and
the executed set cannot drift. A non-runnable scenario is recorded in
`excluded` with its reason rather than silently dropped.

## Identity and digests

A scenario's stable identity is `suite/name` including the expanded variant
suffix (for example `tools/v@stream=on`). Each selected entry carries:

- `source`: canonical relative path under the scenarios root;
- `source_sha256`: SHA-256 of the scenario file bytes;
- `inputs_sha256`: SHA-256 of a canonical JSON of every effective field that
  changes execution or scoring (prompt, turns, setup, fake replies, policy,
  oracle, checks, budgets, template name, compression overrides, variants,
  provider/flavor/plugins, platform/profile declarations), plus the source
  digest and a sorted digest of the template tree. `@ROOT@`/checkout paths are
  normalized to `<ROOT>` so the digest is machine-independent.

`corpus_sha256` is the SHA-256 of the canonical ordered entry array. The same
canonicalization is implemented in `tools/bench_release_check.py`, so the gate
can recompute it and reject a tampered entry list.

## Manifest

`amber-bench manifest` writes (or prints) a schema-versioned manifest:

```json
{
  "manifest_version": 1,
  "kind": "bench-corpus-manifest",
  "engine_version": "0.9.0",
  "binary_sha256": "…",
  "selection": {"suite": "", "scenario": "", "matrix": false, "variant": "",
                "live": true, "profile": "…", "model_axis": true},
  "corpus_sha256": "…",
  "entries": [{"id": "tools/one", "source": "tools/one.json", "variant": "",
               "source_sha256": "…", "inputs_sha256": "…"}],
  "excluded": [{"id": "e2e/journey", "reason": "…"}],
  "build": {"engine_version": "…", "build_date": "…", "binary_sha256": "…",
            "source_revision": "…", "source_dirty": false,
            "source_observed": true, "attestation": "binary-digest"}
}
```

`run --out` embeds the same `corpus` object in the report and writes each
scenario row's `id`, `variant`, `source_sha256` and `inputs_sha256`, so the
gate can match rows to manifest entries exactly — not merely by count.

## Build binding

`observe_build()` records the running executable's SHA-256, the engine version
and build date, and the checkout state observed at run time (`git rev-parse
HEAD`, `git status --porcelain`). `attestation` is `binary-digest` only; this
is **not** a build-system attestation that the binary was compiled from the
observed revision. No API key or URL userinfo is recorded; `api_base` has
credentials stripped. Re-rendering a parsed report preserves its original
schema and provenance.

## Gate semantics

`tools/bench_release_check.py` requires `schema_version == 3`, a valid `build`
block (binary digest, observed and clean source, matching engine) and a
`corpus` object that matches `--expected-manifest` (default:
`corpus_manifest.json` beside the artifact):

- exact ordered identity equality, no missing/extra/duplicate/substituted rows;
- per-row source and input digests equal to the expected manifest;
- `corpus_sha256` self-consistent and equal on both sides;
- expected manifest binary digest equal to the artifact build digest.

An absent expected manifest, a dirty/unknown build, or a legacy artifact fails
closed. Comparators are matched on `id` **and** `inputs_sha256`; a row whose
inputs changed is excluded and reported as changed corpus, and a release with no
defensible matched corpus fails. A first qualified baseline is only accepted
with an explicit `--initial-baseline` and is reported as
`INITIAL BASELINE QUALIFIED; non-regression not proven`; the default remains a
failure when no comparator exists.

## Limitations

- Build provenance is binary-digest plus observed source state, not a
  reproducible-build attestation. Embedding a build revision at compile time
  and verifying the binary-to-source mapping needs shared build-system work and
  is recorded as the follow-on.
- Exact runner expansion/platform filtering is captured by the manifest, but
  the release corpus floor (`DEFAULT_MIN_SCENARIOS`) remains a defense, not a
  substitute for the expected manifest.
- Historical artifacts are immutable and remain readable; they are never
  promoted into qualified evidence.
