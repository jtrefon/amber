"""A tag and a version that disagree is how v0.8.3 became a GitHub release with
no distro package behind it: `release.yml` rewrote `version.txt` from the tag,
`packages.yml` refused to build when the two differed, and only one of those can
be right.

These pin the single owner. The tag has to match the stamped version, no
workflow may write `version.txt` at build time, and both release workflows must
run the identical comparison -- two copies that can drift is how the split
started.
"""

import hashlib
import os
import subprocess
import sys
import tempfile
import unittest

from harness import REPO_ROOT, load

release = load("release_check")

RELEASE_YML = os.path.join(REPO_ROOT, ".github", "workflows", "release.yml")
PACKAGES_YML = os.path.join(REPO_ROOT, ".github", "workflows", "packages.yml")

# The comparison both workflows run, verbatim. It reads the tag from a `tag`
# shell variable, which each job sets from its own trigger, so the same line
# works for a tag push and for a `workflow_dispatch`.
ASSERTION = 'test "$(cat version.txt)" = "${tag#v}"'


def read(path):
    with open(path, encoding="utf-8") as handle:
        return handle.read()


class TagShape(unittest.TestCase):
    def test_a_release_tag_loses_its_v(self):
        self.assertEqual(release.normalize_tag("v0.8.4"), "0.8.4")
        self.assertEqual(release.normalize_tag("0.8.4"), "0.8.4")

    def test_a_suffix_is_part_of_the_version(self):
        self.assertEqual(release.normalize_tag("v0.9.0-rc.1"), "0.9.0-rc.1")

    def test_a_branch_is_not_a_release_tag(self):
        """`workflow_dispatch` takes a branch name too, and a branch must never
        resolve to a version."""
        for bad in ("main", "v0.8", "release/0.8.4", "v", ""):
            with self.assertRaises(ValueError, msg=bad):
                release.normalize_tag(bad)


class Comparison(unittest.TestCase):
    def test_matching_versions_are_accepted(self):
        self.assertIsNone(release.compare("0.8.4", "0.8.4"))

    def test_a_mismatch_names_both_versions(self):
        problem = release.compare("0.8.2", "0.8.4")
        self.assertIn("0.8.2", problem)
        self.assertIn("0.8.4", problem)

    def test_the_unstamped_tag_that_shipped_nothing_is_a_mismatch(self):
        """The real case: v0.8.3 was cut on a commit whose version.txt said
        0.8.2, so nothing reached the repositories."""
        self.assertIsNotNone(release.compare("0.8.2", "0.8.3"))


class FormulaVersion(unittest.TestCase):
    def test_the_formula_version_is_read(self):
        with tempfile.TemporaryDirectory() as root:
            os.makedirs(os.path.join(root, "homebrew"))
            with open(os.path.join(root, "homebrew", "amber.rb"), "w", encoding="utf-8") as handle:
                handle.write('  version "1.0.0"\n')
            self.assertEqual(release.read_formula_version(root), "1.0.0")

    def test_a_missing_formula_is_a_failure_when_metadata_is_required(self):
        with tempfile.TemporaryDirectory() as root:
            with self.assertRaises(release.FormulaError):
                release.read_formula(root)

    def test_a_stale_formula_is_a_mismatch(self):
        problem = release.compare_formula("0.7.0", "1.0.0")
        self.assertIn("0.7.0", problem)
        self.assertIn("1.0.0", problem)

    def test_the_pre_tag_diagnostic_does_not_ask_for_an_impossible_digest(self):
        """The immutable tarball does not exist before the tag, so a diagnostic
        that tells the releaser to bump the formula's sha256 first is asking for
        a fabricated hash. Digest verification belongs to the post-build gate."""
        problem = release.compare_formula("0.7.0", "1.0.0")
        self.assertNotIn("and its sha256", problem)
        self.assertIn("sha256", problem)
        self.assertIn("after", problem)

    def test_a_matching_formula_is_accepted(self):
        self.assertIsNone(release.compare_formula("1.0.0", "1.0.0"))


DEFAULT_URL = (
    "https://github.com/jtrefon/amber/releases/download/v#{version}/"
    "amber-#{version}-darwin-arm64.tar.gz"
)
ARTIFACT_NAME = "amber-1.2.3-darwin-arm64.tar.gz"
PAYLOAD = b"immutable release bytes\n"


def write_version(root, version):
    with open(os.path.join(root, "version.txt"), "w", encoding="utf-8") as handle:
        handle.write(f"{version}\n")


def write_formula(root, version="1.2.3", sha256="a" * 64, url=None,
                  fields=("version", "url", "sha256")):
    os.makedirs(os.path.join(root, "homebrew"), exist_ok=True)
    lines = ["class Amber < Formula", '  desc "test fixture"']
    if "version" in fields:
        lines.append(f'  version "{version}"')
    if "url" in fields:
        lines.append(f'  url "{url or DEFAULT_URL}"')
    if "sha256" in fields:
        lines.append(f'  sha256 "{sha256}"')
    lines.append("end")
    with open(os.path.join(root, "homebrew", "amber.rb"), "w", encoding="utf-8") as handle:
        handle.write("\n".join(lines) + "\n")


def write_artifact(root, payload=PAYLOAD, name=ARTIFACT_NAME):
    path = os.path.join(root, name)
    with open(path, "wb") as handle:
        handle.write(payload)
    return path


class FormulaMetadata(unittest.TestCase):
    """Required formula metadata is parsed strictly, never assumed present."""

    def test_a_well_formed_formula_is_parsed(self):
        with tempfile.TemporaryDirectory() as root:
            write_formula(root, sha256="a" * 64)
            formula = release.read_formula(root)
            self.assertEqual(formula.version, "1.2.3")
            self.assertEqual(formula.sha256, "a" * 64)
            self.assertIn("#{version}", formula.url)

    def test_a_formula_without_version_is_rejected(self):
        with tempfile.TemporaryDirectory() as root:
            write_formula(root, fields=("url", "sha256"))
            with self.assertRaises(release.FormulaError):
                release.read_formula(root)

    def test_a_malformed_version_is_rejected(self):
        for bad in ("0.7", "v1.2.3", "1.2.3.4", "main", ""):
            with self.subTest(version=bad), tempfile.TemporaryDirectory() as root:
                write_formula(root, version=bad)
                with self.assertRaises(release.FormulaError):
                    release.read_formula(root)

    def test_a_formula_without_url_is_rejected(self):
        with tempfile.TemporaryDirectory() as root:
            write_formula(root, fields=("version", "sha256"))
            with self.assertRaises(release.FormulaError):
                release.read_formula(root)

    def test_a_url_that_does_not_interpolate_the_version_is_rejected(self):
        with tempfile.TemporaryDirectory() as root:
            write_formula(root, url="https://example.invalid/amber.tar.gz")
            with self.assertRaises(release.FormulaError):
                release.read_formula(root)

    def test_a_formula_without_sha256_is_rejected(self):
        with tempfile.TemporaryDirectory() as root:
            write_formula(root, fields=("version", "url"))
            with self.assertRaises(release.FormulaError):
                release.read_formula(root)

    def test_a_malformed_sha256_is_rejected(self):
        for bad in ("abc", "", "deadbeef", "z" * 64):
            with self.subTest(sha256=bad), tempfile.TemporaryDirectory() as root:
                write_formula(root, sha256=bad)
                with self.assertRaises(release.FormulaError):
                    release.read_formula(root)


class PreTagValidation(unittest.TestCase):
    """Version-only validation, run before the tag produces any artifact."""

    def test_a_matching_formula_version_is_accepted(self):
        with tempfile.TemporaryDirectory() as root:
            write_version(root, "1.2.3")
            write_formula(root)
            self.assertEqual(release.check_pre_tag(root, "v1.2.3", require_formula=True), [])

    def test_a_stale_formula_version_is_rejected(self):
        with tempfile.TemporaryDirectory() as root:
            write_version(root, "1.2.3")
            write_formula(root, version="0.7.0")
            problems = release.check_pre_tag(root, "v1.2.3", require_formula=True)
            self.assertTrue(any("0.7.0" in p and "1.2.3" in p for p in problems), problems)

    def test_a_missing_formula_is_rejected(self):
        with tempfile.TemporaryDirectory() as root:
            write_version(root, "1.2.3")
            problems = release.check_pre_tag(root, "v1.2.3", require_formula=True)
            self.assertTrue(any("formula" in p.lower() for p in problems), problems)

    def test_a_malformed_formula_is_rejected(self):
        with tempfile.TemporaryDirectory() as root:
            write_version(root, "1.2.3")
            write_formula(root, fields=("url", "sha256"))
            problems = release.check_pre_tag(root, "v1.2.3", require_formula=True)
            self.assertTrue(any("version" in p.lower() for p in problems), problems)

    def test_the_digest_is_not_checked_before_the_tag_builds_the_artifact(self):
        """A deliberately wrong, well-shaped digest must not fail the pre-tag
        gate: the immutable tarball does not exist yet, so requiring a match
        here would mean inventing a checksum. That is the circularity this
        split exists to remove."""
        with tempfile.TemporaryDirectory() as root:
            write_version(root, "1.2.3")
            write_formula(root, sha256="b" * 64)
            self.assertEqual(release.check_pre_tag(root, "v1.2.3", require_formula=True), [])

    def test_an_unstamped_tree_is_rejected_even_with_a_matching_formula(self):
        with tempfile.TemporaryDirectory() as root:
            write_version(root, "1.2.2")
            write_formula(root)
            problems = release.check_pre_tag(root, "v1.2.3", require_formula=True)
            self.assertTrue(any("version.txt" in p for p in problems), problems)

    def test_the_formula_stays_optional_without_the_switch(self):
        with tempfile.TemporaryDirectory() as root:
            write_version(root, "1.2.3")
            self.assertEqual(release.check_pre_tag(root, "v1.2.3"), [])


class ArtifactValidation(unittest.TestCase):
    """Checksum validation, run against the built immutable artifact."""

    def test_a_matching_artifact_passes(self):
        with tempfile.TemporaryDirectory() as root:
            digest = hashlib.sha256(PAYLOAD).hexdigest()
            write_formula(root, sha256=digest)
            path = write_artifact(root)
            self.assertEqual(release.check_artifact(root, path), [])

    def test_a_tampered_artifact_fails(self):
        with tempfile.TemporaryDirectory() as root:
            digest = hashlib.sha256(PAYLOAD).hexdigest()
            write_formula(root, sha256=digest)
            path = write_artifact(root, payload=PAYLOAD + b"tampered\n")
            problems = release.check_artifact(root, path)
            self.assertTrue(any("sha256" in p.lower() for p in problems), problems)

    def test_a_missing_artifact_fails(self):
        with tempfile.TemporaryDirectory() as root:
            write_formula(root)
            missing = os.path.join(root, ARTIFACT_NAME)
            problems = release.check_artifact(root, missing)
            self.assertTrue(any("artifact" in p.lower() for p in problems), problems)

    def test_an_artifact_for_another_platform_fails(self):
        with tempfile.TemporaryDirectory() as root:
            digest = hashlib.sha256(PAYLOAD).hexdigest()
            write_formula(root, sha256=digest)
            path = write_artifact(root, name="amber-1.2.3-darwin-x86_64.tar.gz")
            problems = release.check_artifact(root, path)
            self.assertTrue(any("asset" in p.lower() for p in problems), problems)

    def test_an_unset_digest_is_rejected(self):
        with tempfile.TemporaryDirectory() as root:
            write_formula(root, sha256="0" * 64)
            path = write_artifact(root)
            problems = release.check_artifact(root, path)
            self.assertTrue(any("placeholder" in p.lower() for p in problems), problems)

    def test_a_formula_version_mismatch_fails_even_with_a_matching_digest(self):
        with tempfile.TemporaryDirectory() as root:
            write_version(root, "1.2.3")
            digest = hashlib.sha256(PAYLOAD).hexdigest()
            write_formula(root, version="0.7.0", sha256=digest)
            path = write_artifact(root)
            problems = release.check_artifact(root, path, tag="v1.2.3")
            self.assertTrue(any("0.7.0" in p for p in problems), problems)


class CommandLine(unittest.TestCase):
    def test_check_artifact_exit_codes_are_fail_closed(self):
        with tempfile.TemporaryDirectory() as root:
            digest = hashlib.sha256(PAYLOAD).hexdigest()
            write_formula(root, sha256=digest)
            artifact = write_artifact(root)
            cmd = [sys.executable, release.__file__, "--root", root, "--check-artifact"]
            self.assertEqual(subprocess.run(cmd + [artifact], capture_output=True).returncode, 0)
            write_artifact(root, payload=PAYLOAD + b"tampered\n")
            self.assertEqual(subprocess.run(cmd + [artifact], capture_output=True).returncode, 1)
            self.assertEqual(subprocess.run(cmd + [os.path.join(root, "absent.tar.gz")],
                                            capture_output=True).returncode, 1)


class StampedVersion(unittest.TestCase):
    def test_the_version_is_read_from_the_first_line(self):
        with tempfile.TemporaryDirectory() as root:
            with open(os.path.join(root, "version.txt"), "w", encoding="utf-8") as handle:
                handle.write("0.8.4\n")
            self.assertEqual(release.read_version(root), "0.8.4")

    def test_a_trailing_newline_or_stray_space_does_not_change_the_version(self):
        with tempfile.TemporaryDirectory() as root:
            with open(os.path.join(root, "version.txt"), "w", encoding="utf-8") as handle:
                handle.write("  0.8.4 \r\n")
            self.assertEqual(release.read_version(root), "0.8.4")

    def test_a_missing_version_file_fails_closed(self):
        with tempfile.TemporaryDirectory() as root:
            with self.assertRaises(FileNotFoundError):
                release.read_version(root)


class WorkflowPolicy(unittest.TestCase):
    def test_no_workflow_rewrites_the_version(self):
        """Writing version.txt at build time hides an unstamped tag: the GitHub
        release looks correct while every package channel quietly refuses."""
        for path in (RELEASE_YML, PACKAGES_YML):
            text = read(path)
            for line in text.splitlines():
                if line.lstrip().startswith("#"):
                    continue
                self.assertNotIn("> version.txt", line, f"{path}: {line.strip()}")

    def test_both_release_workflows_run_the_identical_check(self):
        for path in (RELEASE_YML, PACKAGES_YML):
            self.assertIn(ASSERTION, read(path), path)


if __name__ == "__main__":
    unittest.main()
