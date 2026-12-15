"""A release-candidate rehearsal is evidence, not a release.

These pin the version-independent, non-publishing rehearsal contract: an exact
candidate SHA, a version derived from `version.txt`, platform-correct artifact
naming, archive safety, required licenses, and an explicit separation between
"the package rehearsal passed" and "the release is ready". They also pin the
read-only CI workflow so a future edit cannot quietly give it publishing power.
"""

import subprocess
import tempfile
import unittest
from pathlib import Path

from harness import REPO_ROOT, load
from test_release_metadata import write_formula, write_valid_tree

rehearsal = load("release_rehearsal")
WORKFLOW = Path(REPO_ROOT, ".github", "workflows", "rc-rehearsal.yml")
TOOL = Path(REPO_ROOT, "tools", "release_rehearsal.py")


def git(root, *args):
    return subprocess.run(["git", *args], cwd=root, check=True,
                          capture_output=True, text=True).stdout.strip()


def scratch_repo(version="1.2.3"):
    """A committed tree with an exact HEAD, for SHA-pinning tests."""
    root = tempfile.TemporaryDirectory()
    Path(root.name, "version.txt").write_text(f"{version}\n", encoding="utf-8")
    git(root.name, "init", "-q")
    git(root.name, "-c", "user.email=t@example.invalid", "-c", "user.name=t",
        "add", "-A")
    git(root.name, "-c", "user.email=t@example.invalid", "-c", "user.name=t",
        "commit", "-qm", "candidate")
    return root, git(root.name, "rev-parse", "HEAD")


class CandidateContract(unittest.TestCase):
    def test_version_is_derived_from_version_txt(self):
        with tempfile.TemporaryDirectory() as root:
            Path(root, "version.txt").write_text(" 9.8.7 \n", encoding="utf-8")
            self.assertEqual(rehearsal.derive_version(root), "9.8.7")

    def test_a_missing_version_fails_closed(self):
        with tempfile.TemporaryDirectory() as root:
            with self.assertRaises(FileNotFoundError):
                rehearsal.derive_version(root)

    def test_an_exact_commit_is_pinned(self):
        root, sha = scratch_repo()
        with root:
            self.assertIsNone(rehearsal.check_commit(root.name, sha))
            self.assertEqual(rehearsal.check_commit(root.name, "0" * 40), sha)

    def test_publish_flags_are_refused(self):
        for flag in ("--publish", "--tag", "--sign", "--push", "--create-release"):
            with self.subTest(flag=flag):
                self.assertEqual(rehearsal.publish_flags([flag]), [flag])

    def test_a_read_only_argument_list_is_clean(self):
        self.assertEqual(rehearsal.publish_flags(["--out", "/tmp/x", "--commit", "abc"]), [])

    def test_asset_name_follows_the_platform(self):
        self.assertEqual(rehearsal.platform_asset("1.2.3", "Darwin", "arm64"),
                         "amber-1.2.3-darwin-arm64.tar.gz")
        self.assertEqual(rehearsal.platform_asset("1.2.3", "Linux", "x86_64"),
                         "amber-1.2.3-linux-x86_64.tar.gz")

    def test_an_unsupported_platform_fails_closed(self):
        with self.assertRaises(ValueError):
            rehearsal.platform_asset("1.2.3", "Darwin", "x86_64")

    def test_archive_member_paths_are_safe(self):
        self.assertEqual(rehearsal.archive_problems(["./usr/local/bin/amber"]), [])
        for bad in ("/etc/passwd", "../escape", "usr/local/../../evil"):
            with self.subTest(path=bad):
                self.assertTrue(rehearsal.archive_problems([bad]))

    def test_all_three_licenses_are_required(self):
        with tempfile.TemporaryDirectory() as root:
            doc = Path(root, "usr/local/share/doc/amber-agent")
            doc.mkdir(parents=True)
            for name in ("LICENSE", "NOTICE"):
                (doc / name).write_text("notice\n", encoding="utf-8")
            self.assertTrue(rehearsal.license_problems(root))
            (doc / "THIRD_PARTY_LICENSES").write_text("notice\n", encoding="utf-8")
            self.assertEqual(rehearsal.license_problems(root), [])

    def test_readiness_reports_a_stale_formula_and_missing_live_evidence(self):
        with tempfile.TemporaryDirectory() as root:
            Path(root, "version.txt").write_text("1.2.3\n", encoding="utf-8")
            brew = Path(root, "homebrew")
            brew.mkdir()
            (brew / "amber.rb").write_text(
                '  version "0.7.0"\n'
                '  url "https://example.invalid/amber-#{version}-darwin-arm64.tar.gz"\n'
                '  sha256 "' + "a" * 64 + '"\n', encoding="utf-8")
            blockers = rehearsal.readiness_blockers(root, "1.2.3")
            self.assertTrue(any("formula" in b for b in blockers), blockers)
            self.assertTrue(any("live" in b for b in blockers), blockers)

    def test_a_not_measured_record_is_not_live_evidence(self):
        with tempfile.TemporaryDirectory() as root:
            Path(root, "version.txt").write_text("1.2.3\n", encoding="utf-8")
            brew = Path(root, "homebrew")
            brew.mkdir()
            (brew / "amber.rb").write_text(
                '  version "1.2.3"\n'
                '  url "https://example.invalid/amber-#{version}-darwin-arm64.tar.gz"\n'
                '  sha256 "' + "a" * 64 + '"\n', encoding="utf-8")
            evidence = Path(root, "bench", "results", "releases", "1.2.3")
            evidence.mkdir(parents=True)
            (evidence / "README.md").write_text("**Status:** NOT MEASURED\n", encoding="utf-8")
            blockers = rehearsal.readiness_blockers(root, "1.2.3")
            self.assertTrue(any("NOT MEASURED" in b for b in blockers), blockers)

    def test_historical_directory_does_not_establish_live_qualification(self):
        with tempfile.TemporaryDirectory() as root:
            evidence = Path(root, "bench", "results", "releases", "1.2.3")
            evidence.mkdir(parents=True)
            (evidence / "old.json").write_text('{"schema_version": 2}', encoding="utf-8")
            blockers = rehearsal.readiness_blockers(root, "1.2.3")
            self.assertTrue(any("not assessed" in b.lower() for b in blockers), blockers)

    def test_readiness_reports_each_stale_metadata_source(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root, "1.2.3")
            Path(root, "debian", "changelog").write_text(
                "amber-agent (0.8.0-1) stable; urgency=medium\n", encoding="utf-8")
            for name in ("amber-agent.spec", "amber-agent-release.spec"):
                Path(root, "rpm", name).write_text(
                    "Name: x\nVersion:        0.8.0\n", encoding="utf-8")
            Path(root, "packaging", "arch", "PKGBUILD").write_text(
                "pkgver=0.8.0\n", encoding="utf-8")
            write_formula(root, "0.7.0")
            blockers = rehearsal.readiness_blockers(root, "1.2.3")
            for needle in ("debian/changelog", "rpm/amber-agent.spec",
                           "rpm/amber-agent-release.spec",
                           "packaging/arch/PKGBUILD", "Homebrew formula"):
                self.assertTrue(any(needle in b for b in blockers), (needle, blockers))

    def test_readiness_reports_the_platform_not_covered_by_this_run(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root, "1.2.3")
            mac = rehearsal.readiness_blockers(root, "1.2.3", "Darwin", "arm64")
            linux = rehearsal.readiness_blockers(root, "1.2.3", "Linux", "x86_64")
            self.assertTrue(any("linux-x86_64" in b for b in mac), mac)
            self.assertTrue(any("darwin-arm64" in b or "Homebrew" in b for b in linux),
                            linux)

    def test_version_output_matches_the_exact_version_token(self):
        self.assertTrue(rehearsal.version_reported(
            "amber-cli 1.2.3 (2026-01-01)\n", "1.2.3"))
        self.assertFalse(rehearsal.version_reported(
            "amber-cli 1.2.30 (2026-01-01)\n", "1.2.3"))

    def test_reproducibility_limits_name_the_platform_rule(self):
        darwin = rehearsal.platform_limits("Darwin")
        linux = rehearsal.platform_limits("Linux")
        self.assertTrue(any("bsdtar" in line for line in darwin), darwin)
        self.assertFalse(any("bsdtar" in line for line in linux), linux)
        self.assertTrue(any("mtime" in line for line in linux), linux)

    def test_dirty_candidate_is_refused(self):
        root, sha = scratch_repo()
        with root, tempfile.TemporaryDirectory() as out:
            Path(root.name, "version.txt").write_text("1.2.3\n\n", encoding="utf-8")
            result = subprocess.run(
                ["python3", str(TOOL), "--root", root.name, "--out", out,
                 "--commit", sha, "--skip-build", "--skip-tests"],
                capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)
            self.assertIn("dirty", result.stderr.lower())

    def test_manifest_labels_rehearsal_and_separates_readiness(self):
        manifest = rehearsal.make_manifest(
            "abc123", "1.2.3", "Darwin", "arm64", ["stale formula"], {"build": "pass"})
        self.assertEqual(manifest["kind"], "release-candidate-rehearsal")
        self.assertIn("NON-RELEASE", manifest["label"])
        self.assertFalse(manifest["release_readiness"]["ready"])
        self.assertEqual(manifest["release_readiness"]["status"], "not_assessed")
        self.assertEqual(manifest["release_readiness"]["blockers"], ["stale formula"])
        self.assertEqual(manifest["checks"], {"build": "pass"})


class CommandLine(unittest.TestCase):
    def test_a_publish_flag_exits_two_with_an_explicit_message(self):
        result = subprocess.run(["python3", str(TOOL), "--publish"],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn("publish", result.stderr.lower())

    def test_a_commit_mismatch_exits_two_before_any_work(self):
        root, sha = scratch_repo()
        with root, tempfile.TemporaryDirectory() as out:
            result = subprocess.run(
                ["python3", str(TOOL), "--root", root.name, "--out", out,
                 "--commit", "0" * 40, "--skip-build", "--skip-tests"],
                capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)
            self.assertIn("commit", result.stderr.lower())


class WorkflowContract(unittest.TestCase):
    def setUp(self):
        self.text = WORKFLOW.read_text(encoding="utf-8")

    def test_only_manual_dispatch_is_allowed(self):
        self.assertIn("workflow_dispatch:", self.text)
        self.assertNotIn("tags:", self.text)
        self.assertNotIn("schedule:", self.text)

    def test_candidate_input_is_validated_before_checkout(self):
        self.assertIn("CANDIDATE_SHA: ${{ inputs.sha }}", self.text)
        self.assertIn("^[0-9a-f]{40}$", self.text)
        self.assertIn("persist-credentials: false", self.text)
        self.assertIn("merge-base --is-ancestor", self.text)
        for line in self.text.splitlines():
            if "${{ inputs.sha }}" in line:
                self.assertIn("CANDIDATE_SHA:", line)

    def test_permissions_are_read_only(self):
        self.assertIn("contents: read", self.text)
        self.assertNotIn("contents: write", self.text)
        self.assertNotIn("id-token: write", self.text)

    def test_no_publishing_verbs_or_release_environment(self):
        for forbidden in ("git push", "gh release", "cosign sign", "docker push",
                          "environment: release", "action-gh-release", "create-release"):
            with self.subTest(verb=forbidden):
                self.assertNotIn(forbidden, self.text)

    def test_the_workflow_runs_the_rehearsal_and_uploads_artifacts(self):
        self.assertIn("tools/release_rehearsal.py", self.text)
        self.assertIn("actions/upload-artifact", self.text)
        self.assertIn("macos-latest", self.text)
        self.assertIn("timeout-minutes", self.text)

    def test_rehearsal_covers_both_platforms_with_isolated_artifacts(self):
        for needle in ("ubuntu-24.04", "darwin-arm64", "linux-x86_64",
                       "- runner: macos-latest", "- runner: ubuntu-24.04",
                       "rc-rehearsal-${{ matrix.platform }}-${{ env.CANDIDATE_SHA }}"):
            self.assertIn(needle, self.text)

    def test_dependencies_are_installed_from_trusted_main_before_detaching(self):
        self.assertIn("ref: main", self.text)
        self.assertLess(self.text.index("Install dependencies"),
                        self.text.index("Select trusted candidate"))


if __name__ == "__main__":
    unittest.main()
