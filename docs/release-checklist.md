# Release checklist

Run this in order. Every command must succeed before the next step.

## 1. The release commit

- [ ] `version.txt` is stamped with the release version (`X.Y.Z`).
- [ ] `debian/changelog` and both `rpm/*.spec` versions are either updated or
      left to the CI stamp; verify the CI stamp still matches `version.txt`.
- [ ] `homebrew/amber.rb` has the release version. Its sha256 is measured only
      after the immutable macOS tarball exists (see §4). A candidate may
      deliberately fail readiness until the version is stamped; the tracked
      formula and checksum are left alone until a release decision is approved.
- [ ] `python3 tools/release_check.py --tag vX.Y.Z --check-formula` passes. This
      is the **pre-tag** gate: it requires `version.txt`, the tag and the
      formula's version metadata to agree, and rejects a missing or malformed
      formula. It deliberately verifies no digest, because the artifact the
      digest describes does not exist until the tag has been built.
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
      release candidate; record the output and the 0.8.9 tarball name.
- [ ] `make journey-matrix-release` is green: no `deferred:` cell remains.
- [ ] Every manual cell claimed for 0.9 in `docs/platform-support.md` has a
      recorded result in #698 (Terminal.app, iTerm2, GNU screen, plain ssh,
      WSL2 and any other named xterm-256color emulator); unrecorded cells are
      named as unverified in the release notes.
- [ ] `make docs`/website build and smoke if the site changed.

## 3. Tag

- [ ] `git tag vX.Y.Z` on the release commit.
- [ ] `git push origin vX.Y.Z`.
- [ ] `release.yml` builds, tests, stages `make install`, verifies the licence
      files, attests and signs the artifacts, and publishes the GitHub release.
- [ ] `packages.yml` builds the `.deb`/`.rpm`, signs them, verifies a fresh
      install from the repository, and publishes the apt/dnf indexes.
- [ ] Confirm the release is not a pre-release unless the tag has a suffix.

## 4. Homebrew

- [ ] Download `amber-X.Y.Z-darwin-arm64.tar.gz` and its `.sha256` sidecar from
      the published, immutable release -- not a locally rebuilt tarball.
- [ ] Run `python3 tools/release_check.py --root <tree> --tag vX.Y.Z
      --check-artifact <downloaded tarball>`. This is the **post-build** gate:
      the formula's pinned asset name and SHA-256 must match that exact file. A
      missing artifact, a tarball for another platform, a placeholder digest or
      a checksum mismatch all fail closed.
- [ ] Only after that gate passes, copy the measured digest into
      `homebrew/amber.rb` and mirror the change to the
      `jtrefon/homebrew-amber` tap. The pre-tag gate never asks for a digest:
      inventing one to satisfy it is the circularity this split removes.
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

### Local macOS package rehearsal (no publication)

A rehearsal is local evidence, never a release: it installs nothing, pushes no
tap and creates no tag.

- [ ] Use a scratch checkout of the exact candidate commit; record the SHA,
      `uname -m`, compiler and SDK versions.
- [ ] Configure with Homebrew ncurses on `PKG_CONFIG_PATH`, build and test.
- [ ] `make install DESTDIR=<scratch>/stage`; pack twice with the same
      `tar --uid 0 --gid 0 ... | gzip -n -9` recipe `release.yml` uses, `cmp` the
      two archives, and record `shasum -a 256`.
- [ ] Verify the binary architecture (`file`/`lipo`), the embedded version from
      `--version`, the licenses under `share/doc/amber-agent`, and that
      `tar -tzf` contains no absolute or `..` member paths.
- [ ] Extract into a fresh directory with isolated `XDG_*` roots and run
      `amber-cli --version` from there. Leave any existing user installation
      untouched.
- [ ] Record the reproducibility limit: bsdtar has no GNU `--mtime`, so mtimes
      come from the stage. Two builds from different checkouts are not promised
      byte-identical on macOS; only the double pack of one stage is compared.

## 5. Website and announcement

- [ ] The website version reads the tagged `version.txt` and the build/smoke
      jobs are green.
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
