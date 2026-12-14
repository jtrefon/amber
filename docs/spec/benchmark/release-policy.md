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
2. A matched comparator: the same model, profile and effective non-secret
   configuration, an earlier version-named release, and identical input
   identities (corpus manifest, prompt, template, oracle, build revision and
   binary digest). Same, future, malformed, ambiguous and legacy-schema
   comparators are refused; each refusal is a non-claim, not a weaker pass.
3. Complete attempt evidence. A failed attempt is not hidden by a median pass,
   an unreported counter is not zero, and a schema-3 report must carry every
   repeat attempt.
4. Observable effective configuration and build identity. A schema-3 report
   records `effective_config` (provider, model, profile, and the observed
   `temperature`, `thinking`, `thinking_budget`, `reasoning_effort` and
   `task_policy`). It never records API keys or endpoint credentials; the
   top-level `api_base` stays public or omitted. The build block records the
   compiled revision as well as the observed checkout, and the gate requires a
   clean observed checkout, a matching compiled revision, a binary digest
   attestation and the expected manifest's trusted revision and digest.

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
and it cannot later qualify a release as evidence of non-regression. A tag push
never sets that flag; the release workflow invokes the gate without it, and
recording a first baseline is a deliberate maintainer action, never a workflow
default.

## Recording a first baseline

A first baseline is recorded only by an explicit action: a `workflow_dispatch`
of the release workflow with `initial_baseline` selected (the workflow passes
`BENCH_INITIAL_BASELINE=1` to `make bench-release-check`, which forwards
`--initial-baseline`), or `make bench-release-check BENCH_INITIAL_BASELINE=1`
directly. A tag push never selects it. The maintainer records the approval
with the run, and the gate labels the result *non-regression not proven*.

## Generating the expected corpus manifest

The expected manifest is generated from the trusted candidate, never from the
release artifact: `make bench-expected-manifest BENCH_PROFILE=<profile>` runs
the candidate's `manifest --live --cat model --profile <profile>` command and
binds the release version, the binary digest, the trusted source revision and
the candidate-observed effective non-secret configuration
(provider/model/profile/parameters). The generator refuses a candidate whose
effective configuration disagrees with the trusted `bench/profiles.json`
profile, whose build is dirty, stale or unattested, or whose manifest omits the
configuration. The endpoint is never recorded in the manifest; a CLI endpoint
that carries userinfo, a query or a fragment is refused. The result is
committed as `corpus_manifest.json` beside the artifact, and the gate fails
closed when it is absent, malformed, secret-bearing or does not match the
artifact's corpus, effective configuration, build revision and binary digest.
The release workflow invokes the gate with its default manifest lookup beside
the artifact, so a tag cannot pass without the committed expected manifest.

## Live qualification

The hermetic gate tests and generator checks do not substitute for a live
qualification run. Fresh live evidence is authorization-gated under #761/#732
and is not produced by this policy's tooling.
