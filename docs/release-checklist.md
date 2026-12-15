# Release checklist

Run this in order. Every command must succeed before the next step.

## 1. The release commit

- [ ] `version.txt` is stamped with the release version (`X.Y.Z`).
- [ ] Committed version metadata agrees with `version.txt`:
      `python3 tools/release_metadata.py --expected X.Y.Z` checks
      `debian/changelog`, both `rpm/*.spec`, `packaging/arch/PKGBUILD`, the
      `homebrew/amber.rb` version and the website's `version.txt` derivation.
      The package workflows still stamp the copied source changelog/spec from
      the tag at build time, but the committed tree must agree before a tag is
      cut. A stale literal is a readiness blocker and fails closed; it is not
      rewritten by the gate. Do not bump these tracked values merely to make
      the check pass before the version/scope decision and stamp commit.
- [ ] `homebrew/amber.rb` has the release version. Its sha256 comes from the
      immutable artifact described in §4 and is populated only in a proposed
      formula copy that has been reviewed before promotion. The tracked formula
      and checksum stay untouched until a release decision is approved.
- [ ] `python3 tools/release_check.py --tag vX.Y.Z --check-formula` and
      `python3 tools/release_metadata.py --expected X.Y.Z` pass (both are run
      by `make release-check TAG=vX.Y.Z`). This is the **pre-tag version-only**
      gate: it requires `version.txt`, the tag and the committed metadata to
      agree, and rejects a missing or malformed source. It verifies no digest,
      because the artifact that digest describes does not exist until the tag
      has been built. A stale candidate is expected to fail this gate until the
      release decision is made; report that failure rather than changing the
      tracked metadata to make it pass.
- [ ] `SECURITY.md`, `docs/UPGRADING.md` and `docs/release-checklist.md` are in
      the tree.

## 2. Local gates

- [ ] `make preflight` (or `make verify` plus `make check-compilers` when the
      journey suites cannot run here; `make verify-container` when the pinned
      analyzers are not installed).
- [ ] `make coverage BASE=origin/main` (instrumented build; restore afterwards
      with `./configure && make clean && make`).
- [ ] `make test` includes the pty suite and the plugin conformance tests.
- [ ] `make check` and `make verify-quick` are clean.
- [ ] `make flake-release-check` passes on the release candidate; attach
      `artifacts/flake-release.md` to the release issue. It names the numeric
      budget, the repeated subset and journeys, every quarantine entry (issue,
      date, reason) and the known unmeasured behaviours (#621). A stale or
      overdue entry fails: remove it, or record why it must stay.
- [ ] `make upgrade-check UPGRADE_OLD=<0.8.9>/usr/local/bin/amber` passes on the
      release candidate, including the rollback phase (relaunch 0.8.9 on the
      upgraded tree, then the candidate again); record the output and the 0.8.9
      tarball name.
- [ ] `make journey-matrix-release` is green: no `deferred:` cell remains.
- [ ] The committed live artifact has its `corpus_manifest.json` generated from
      the clean candidate (`make bench-expected-manifest VERSION=X.Y.Z
      BENCH_PROFILE=<profile>`) beside it, and `make bench-release-check
      VERSION=X.Y.Z` is green (or the first baseline was recorded through an
      explicitly approved `initial_baseline` dispatch, which is a non-claim).
- [ ] Every manual cell claimed for 0.9 in `docs/platform-support.md` has a
      recorded result in #698 (Terminal.app, iTerm2, GNU screen, plain ssh,
      WSL2 and any other named xterm-256color emulator); unrecorded cells are
      named as unverified in the release notes.
- [ ] `make docs`/website build and smoke if the site changed.

### Compatibility and upgrade evidence (gated vs host-artifact-dependent)

| Surface | Gated in CI / locally | Manual or host-artifact-dependent |
|---|---|---|
| Plugin API source compatibility | `make api-check` (`tools/api_snapshot.py` + `tests/api/public_consumer.cpp`); `tests/gates/test_api_snapshot.py` | Compiling a consumer against an installed package prefix is package-review evidence, not proven by the source-tree compile |
| External plugin protocol v1 | `make test` (`plugin_protocol_test`, `plugin_test`, `plugin_runtime_test` tools-only tier assertion), `make fuzz-run` in CI (`plugin_protocol`) | A third-party plugin binary is outside this repository |
| 0.8.9 -> 0.9.0 upgrade orchestration, fallbacks, diagnostics | `tests/gates/test_upgrade_check.py` with fake old/new executables and scratch XDG tree (`make gates-test`) | `make upgrade-check UPGRADE_OLD=<0.8.9>` needs the released 0.8.9 binary; record its output and tarball in the release issue |
| Rollback after upgrade | Same hermetic fixture tests the 0.8.9 relaunch, state survival and candidate restart | Real 0.8.9 artifact rollback run is recorded per release; not assumed from the fixture |
| Packages / rehearsal / publication | `tools/release_rehearsal.py` (manual dispatch `.github/workflows/rc-rehearsal.yml`) stages, packs twice, checks licenses and isolated run (non-publishing); package harness #755 | Publication, apt/dnf/Homebrew promotion, provenance verification and installs on each channel are release decisions |
| Terminal / manual cells | `make tui-agent-e2e`, `make terminal-smoke` (tmux/screen), `make pty-matrix` per `docs/platform-support.md` | Terminal.app, iTerm2, plain ssh, WSL2, PuTTY and other emulators remain manual and unverified until recorded in #698; a pty run is not an emulator claim |

## 3. Tag

- [ ] `git tag vX.Y.Z` on the release commit.
- [ ] `git push origin vX.Y.Z`.
- [ ] `release.yml` builds, tests, stages `make install`, verifies the licence
      files, attests and signs the artifacts, and publishes the GitHub release.
- [ ] `packages.yml` builds the `.deb`/`.rpm`, signs them, verifies a fresh
      install from the repository, and publishes the apt/dnf indexes.
- [ ] Confirm the release is not a pre-release unless the tag has a suffix.

## 4. Homebrew (promotion order)

Do these in order. Each step consumes the output of the one before it; checking
the old formula first and then filling in its digest would be circular.

- [ ] Download `amber-X.Y.Z-darwin-arm64.tar.gz` and its `.sha256` sidecar from
      the published, immutable GitHub release for tag `vX.Y.Z` -- not a locally
      rebuilt tarball. Confirm the download URL, tag and asset name agree with
      the release and with the asset the formula's `url` interpolates; a
      different origin or platform fails promotion.
- [ ] Independently verify the artifact's signed provenance (cosign signature
      and build-provenance attestation, or the release key's recorded identity)
      before trusting the bytes or the digest. Record the command and result in
      the release issue. A digest match from an unverified origin is not
      provenance, and this checklist creates no signature evidence.
- [ ] Measure the artifact's SHA-256 and populate a **scratch/proposed formula
      copy** with that digest and the release version. Leave the tracked
      `homebrew/amber.rb` untouched at this point.
- [ ] Run `python3 tools/release_check.py --root <proposed-formula-tree> --tag
      vX.Y.Z --check-artifact <downloaded tarball>` against the proposed formula.
      This is the **post-build** gate: the proposed asset name and SHA-256 must
      match that exact file. A missing artifact, a tarball for another platform,
      a placeholder digest or a checksum mismatch all fail closed.
- [ ] Only after the provenance check and the artifact gate pass, submit the
      proposed version/digest for review and promote it to the tracked
      `homebrew/amber.rb` and the `jtrefon/homebrew-amber` tap. Promotion is a
      reviewed decision, not an automatic side effect of a green gate.
- [ ] `brew install jtrefon/homebrew-amber/amber-agent` in a clean shell, then
      `amber-cli --version` and a bootstrap run from an empty directory.
- [ ] Verify `share/doc/amber-agent` contains `LICENSE`, `NOTICE` and
      `THIRD_PARTY_LICENSES`.

### Checksum verification is not signature verification

The two checks answer different questions and neither substitutes for the other.

- A **SHA-256** check (`--check-artifact`, the formula's `sha256`) answers "are
  these bytes the asset the formula pins?" It catches corruption, a truncated
  download and a stale or wrong asset. The digest is published beside the
  artifact in the same release, so it authenticates nothing on its own: anyone
  able to replace the tarball can replace the sidecar too.
- A **signature or attestation** (cosign `.sig`/`.pem`, the build-provenance
  attestation, GPG-signed apt/dnf indexes) answers "who produced these bytes,
  and under which workflow or key?" Verify those against the release key or
  certificate identity as a separate, recorded step; `release.yml` creates them
  and `packages.yml` enforces the GPG chain for packages.

A matching digest is not evidence of a valid signature, and a valid signature
is not a substitute for the digest the formula pins. Tap promotion needs both.
`tools/release_check.py` performs only the digest gate and must not be reported
as signature verification.

### Candidate rehearsal is package evidence, not release readiness

A rehearsal runs against an exact candidate commit and answers one question:
does this tree build, stage and package cleanly? It never installs over the
host, pushes a tap, creates a tag or signs anything with production credentials.
`tools/release_rehearsal.py --root <checkout> --out <scratch> --commit <sha>`
performs the whole sequence and writes `rehearsal-manifest.json` labelled
`REHEARSAL / NON-RELEASE`. `.github/workflows/rc-rehearsal.yml` offers the same
sequence as a manual-only, read-only CI matrix on the two supported release
runners (`macos-latest` = `darwin-arm64`, `ubuntu-24.04` = `linux-x86_64`),
with isolated per-platform artifacts uploaded as CI artefacts. It installs
dependencies from trusted `main` before detaching to the candidate, and is not
dispatched before controller review.

- [ ] Pin an exact commit SHA; the rehearsal fails closed when HEAD resolves to
      another ref or when a publish/sign/tag flag is supplied.
- [ ] The version comes from the candidate's `version.txt`, never from a tag or
      a hardcoded constant, so the same tool works for any candidate.
- [ ] Reuse `make install DESTDIR=<scratch>` and the release tarball recipe;
      pack twice and `cmp`, then record the SHA-256 and size in the manifest.
- [ ] Check the host architecture, the embedded `--version`, all three license
      notices, archive member paths and an isolated extraction run with fresh
      `XDG_*` roots. Leave any existing user installation untouched.
- [ ] Record the reproducibility limit: bsdtar has no GNU `--mtime`, so mtimes
      come from the stage. Two builds from different checkouts are not promised
      byte-identical on macOS; only the double pack of one stage is compared.

A green rehearsal does **not** make the candidate releasable. The manifest
keeps `release_readiness.status` at `not_assessed` and lists blockers such as
each stale packaging/formula/website metadata source, the platforms and package
channels this host run did not cover, and missing live benchmark evidence.
Those must be resolved and signed off separately (§1-§3 and §4 above); the
package gate never silently promotes itself into a release decision.

## 5. Website and announcement

- [ ] The website version reads the tagged `version.txt`, the build/smoke jobs
      are green, and `tools/release_metadata.py` confirms the website source
      still derives its version from `version.txt`.
- [ ] Beta copy is replaced with the 1.0 status.
- [ ] Release notes list breaking changes, the plugin tier status, the
      coverage/floors actually measured and the flake state at the release
      commit: the `flake-release-check` verdict, any quarantined tests with
      their issues, and the known unmeasured behaviours (#621).
- [ ] The GitHub release, apt/dnf repositories and Homebrew tap all report the
      same version.

## 6. Post-release

- [ ] `amber update` on each channel reports the new version.
- [ ] A clean container installs from apt and dnf.
- [ ] A 0.8 -> 1.0 upgrade is exercised once, including plugin state.
- [ ] The 1.0 milestone is empty and `ci-gate` is green on `main`.
