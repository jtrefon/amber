# Release baseline policy

The live baseline gate (`make bench-release-check`, `tools/bench_release_check.py`)
decides whether a release may claim measured non-regression. This page states the
rules the gate enforces and the ones a maintainer must apply around it. It is
policy, not a measurement: the evidence lives under `bench/results/releases/`.

## What a release claim requires

1. A committed live artifact under `bench/results/releases/<version>/` whose
   engine version matches the tag. A missing artifact is `NOT MEASURED`, not a
   pass; a docs/packaging-only tag may skip the live baseline by declaring
   `CHANGED_PATHS`, and the skip is recorded.
2. A matched comparator: the same model and profile, an earlier version-named
   release, and identical input identities (corpus manifest, prompt, template,
   oracle, build revision and binary digest). Same, future, malformed, ambiguous
   and legacy-schema comparators are refused; each refusal is a non-claim, not a
   weaker pass.
3. Complete attempt evidence. A failed attempt is not hidden by a median pass,
   an unreported counter is not zero, and a schema-3 report must carry every
   repeat attempt.

## Thresholds and exceptions

- The score band, cost band and scenario floor are declared on the command line
  and written into the check output **before** measurement. They are not
  adjusted after seeing the result.
- An exception is scoped to a version, profile and corpus, justified in the
  release record, and approved by the maintainer before measurement. No
  post-hoc floor lowering; a first baseline cannot prove prior non-regression.

## Initial baseline

A first qualified baseline has no comparator. It may be recorded only
explicitly (`--initial-baseline`), it is labelled *non-regression not proven*,
and it cannot later qualify a release as evidence of non-regression. The
release workflow invokes the gate without that flag; recording a first baseline
is a deliberate maintainer action, never a workflow default.

## Known limit

The release workflow (`release.yml`) currently exposes only the standard gate
path, so a first baseline is recorded outside it and the release record must
name that action. Closing this gap — an explicit, approved first-baseline
workflow input — remains open under #774.
