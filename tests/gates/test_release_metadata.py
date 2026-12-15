"""Committed release metadata must agree with version.txt.

`version.txt` is the single release version owner. The packaging files and the
Homebrew formula are stamped by the release commit; until the version/scope
decision and stamp happen, stale tracked literals are readiness blockers, not
values a check may silently rewrite. These tests pin each source, malformed and
missing fail-closed behaviour, the CLI exit codes and the workflow wiring.
"""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from harness import REPO_ROOT, load

metadata = load("release_metadata")

FORMULA_URL = (
    "https://github.com/jtrefon/amber/releases/download/v#{version}/"
    "amber-#{version}-darwin-arm64.tar.gz"
)
WEBSITE_SOURCE = """\
import { readFileSync } from 'node:fs';

function readVersion(): string {
  return readFileSync('version.txt', 'utf8').trim();
}

export const site = {
  version: readVersion(),
};
"""


def write_formula(root, version="1.2.3"):
    path = Path(root, "homebrew", "amber.rb")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        "class Amber < Formula\n"
        f'  version "{version}"\n'
        f'  url "{FORMULA_URL}"\n'
        f'  sha256 "{"a" * 64}"\n'
        "end\n",
        encoding="utf-8")


def write_valid_tree(root, version="1.2.3"):
    root = Path(root)
    (root / "version.txt").write_text(f"{version}\n", encoding="utf-8")
    (root / "debian").mkdir(parents=True, exist_ok=True)
    (root / "debian" / "changelog").write_text(
        f"amber-agent ({version}-1) stable; urgency=medium\n\n"
        f"  * Upstream release {version}.\n\n"
        " -- Jacek Trefon <hello@trefon.com>  Fri, 30 Oct 2026 00:00:00 +0000\n",
        encoding="utf-8")
    (root / "rpm").mkdir(exist_ok=True)
    for name in ("amber-agent.spec", "amber-agent-release.spec"):
        (root / "rpm" / name).write_text(
            f"Name:           {name[:-5]}\nVersion:        {version}\n",
            encoding="utf-8")
    (root / "packaging" / "arch").mkdir(parents=True, exist_ok=True)
    (root / "packaging" / "arch" / "PKGBUILD").write_text(
        f"pkgname=amber-agent\npkgver={version}\npkgrel=1\n", encoding="utf-8")
    write_formula(root, version)
    (root / "website" / "src" / "data").mkdir(parents=True, exist_ok=True)
    (root / "website" / "src" / "data" / "site.ts").write_text(
        WEBSITE_SOURCE, encoding="utf-8")


class Consistency(unittest.TestCase):
    def test_matching_metadata_is_clean(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root)
            self.assertEqual(metadata.metadata_problems(root), [])

    def test_expected_version_must_match_version_txt(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root, "1.2.3")
            self.assertEqual(metadata.metadata_problems(root, "1.2.3"), [])
            problems = metadata.metadata_problems(root, "1.2.4")
            self.assertTrue(any("1.2.3" in p and "1.2.4" in p for p in problems), problems)

    def test_missing_or_malformed_version_txt_fails_closed(self):
        with tempfile.TemporaryDirectory() as root:
            problems = metadata.metadata_problems(root)
            self.assertTrue(any("version.txt" in p for p in problems), problems)
        with tempfile.TemporaryDirectory() as root:
            Path(root, "version.txt").write_text("main\n", encoding="utf-8")
            problems = metadata.metadata_problems(root)
            self.assertTrue(any("version.txt" in p for p in problems), problems)


class Sources(unittest.TestCase):
    def test_debian_changelog_mismatch_is_reported(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root, "1.2.3")
            Path(root, "debian", "changelog").write_text(
                "amber-agent (0.8.0-1) stable; urgency=medium\n", encoding="utf-8")
            problems = metadata.metadata_problems(root)
            self.assertTrue(
                any("debian/changelog" in p and "0.8.0" in p and "1.2.3" in p
                    for p in problems), problems)

    def test_debian_epoch_and_prerelease_upstream_are_parsed(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root, "1.2.3-rc.1")
            Path(root, "debian", "changelog").write_text(
                "amber-agent (1:1.2.3-rc.1-1) stable; urgency=medium\n", encoding="utf-8")
            self.assertEqual(metadata.metadata_problems(root), [])

    def test_malformed_debian_changelog_fails_closed(self):
        cases = (
            "",
            "wrong (1.2.3-1) stable; urgency=medium\n",
            "amber-agent (1.2.3) stable; urgency=medium\n",
            "amber-agent (bad-1) stable; urgency=medium\n",
            "amber-agent (1.2.3-1) stable\n",
        )
        for content in cases:
            with self.subTest(content=content), tempfile.TemporaryDirectory() as root:
                write_valid_tree(root, "1.2.3")
                Path(root, "debian", "changelog").write_text(content, encoding="utf-8")
                problems = metadata.metadata_problems(root)
                self.assertTrue(any("debian/changelog" in p for p in problems), problems)

    def test_each_rpm_spec_mismatch_is_reported(self):
        for name in ("amber-agent.spec", "amber-agent-release.spec"):
            with self.subTest(spec=name), tempfile.TemporaryDirectory() as root:
                write_valid_tree(root, "1.2.3")
                Path(root, "rpm", name).write_text(
                    "Name: x\nVersion:        0.8.0\n", encoding="utf-8")
                problems = metadata.metadata_problems(root)
                label = f"rpm/{name}"
                self.assertTrue(
                    any(label in p and "0.8.0" in p and "1.2.3" in p for p in problems),
                    problems)

    def test_malformed_rpm_spec_fails_closed(self):
        cases = (
            "Name: x\n",
            "Version: %{version}\n",
            "Version: 1.2.3\nVersion: 1.2.3\n",
            "Version: 1.2\n",
        )
        for content in cases:
            with self.subTest(content=content), tempfile.TemporaryDirectory() as root:
                write_valid_tree(root, "1.2.3")
                Path(root, "rpm", "amber-agent.spec").write_text(content, encoding="utf-8")
                problems = metadata.metadata_problems(root)
                self.assertTrue(any("rpm/amber-agent.spec" in p for p in problems), problems)

    def test_pkgbuild_mismatch_is_reported(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root, "1.2.3")
            Path(root, "packaging", "arch", "PKGBUILD").write_text(
                "pkgname=amber-agent\npkgver=0.8.0\n", encoding="utf-8")
            problems = metadata.metadata_problems(root)
            self.assertTrue(
                any("packaging/arch/PKGBUILD" in p and "0.8.0" in p and "1.2.3" in p
                    for p in problems), problems)

    def test_a_quoted_pkgver_is_accepted(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root, "1.2.3")
            Path(root, "packaging", "arch", "PKGBUILD").write_text(
                'pkgver="1.2.3"\n', encoding="utf-8")
            self.assertEqual(metadata.metadata_problems(root), [])

    def test_malformed_pkgbuild_fails_closed(self):
        cases = (
            "pkgname=amber-agent\n",
            "pkgver=$version\n",
            "pkgver=0.8\n",
            "pkgver=1.2.3\npkgver=1.2.3\n",
            'pkgver=""\n',
        )
        for content in cases:
            with self.subTest(content=content), tempfile.TemporaryDirectory() as root:
                write_valid_tree(root, "1.2.3")
                Path(root, "packaging", "arch", "PKGBUILD").write_text(
                    content, encoding="utf-8")
                problems = metadata.metadata_problems(root)
                self.assertTrue(any("packaging/arch/PKGBUILD" in p for p in problems), problems)

    def test_formula_mismatch_is_reported(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root, "1.2.3")
            write_formula(root, "0.7.0")
            problems = metadata.metadata_problems(root)
            self.assertTrue(
                any("formula" in p.lower() and "0.7.0" in p and "1.2.3" in p
                    for p in problems), problems)

    def test_unusable_formula_fails_closed(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root, "1.2.3")
            Path(root, "homebrew", "amber.rb").write_text(
                'class Amber < Formula\n  version "1.2.3"\nend\n', encoding="utf-8")
            problems = metadata.metadata_problems(root)
            self.assertTrue(any("formula" in p.lower() for p in problems), problems)

    def test_missing_sources_fail_closed(self):
        for relative in ("debian/changelog", "rpm/amber-agent.spec",
                         "rpm/amber-agent-release.spec", "packaging/arch/PKGBUILD",
                         "homebrew/amber.rb", "website/src/data/site.ts"):
            with self.subTest(source=relative), tempfile.TemporaryDirectory() as root:
                write_valid_tree(root, "1.2.3")
                (Path(root) / relative).unlink()
                problems = metadata.metadata_problems(root)
                self.assertTrue(any(relative in p for p in problems), problems)

    def test_website_must_derive_from_version_txt(self):
        cases = (
            "export const site = { version: '0.8.0' };\n",
            "import { readFileSync } from 'node:fs';\n"
            "const v = readFileSync('VERSION', 'utf8');\n"
            "export const site = { version: v };\n",
        )
        for content in cases:
            with self.subTest(content=content), tempfile.TemporaryDirectory() as root:
                write_valid_tree(root, "1.2.3")
                Path(root, "website", "src", "data", "site.ts").write_text(
                    content, encoding="utf-8")
                problems = metadata.metadata_problems(root)
                self.assertTrue(
                    any("website/src/data/site.ts" in p for p in problems), problems)


class CommandLine(unittest.TestCase):
    def run_tool(self, *args):
        return subprocess.run(
            [sys.executable, str(Path(REPO_ROOT, "tools", "release_metadata.py")), *args],
            capture_output=True, text=True)

    def test_matching_tree_exits_zero(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root)
            result = self.run_tool("--root", root)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("1.2.3", result.stdout)

    def test_mismatch_exits_one_and_names_each_source(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root, "1.2.3")
            Path(root, "debian", "changelog").write_text(
                "amber-agent (0.8.0-1) stable; urgency=medium\n", encoding="utf-8")
            Path(root, "packaging", "arch", "PKGBUILD").write_text(
                "pkgver=0.8.0\n", encoding="utf-8")
            result = self.run_tool("--root", root, "--expected", "v1.2.3")
            self.assertEqual(result.returncode, 1)
            self.assertIn("debian/changelog", result.stderr)
            self.assertIn("packaging/arch/PKGBUILD", result.stderr)
            self.assertNotIn("Traceback", result.stderr)

    def test_an_invalid_expected_tag_exits_two(self):
        with tempfile.TemporaryDirectory() as root:
            write_valid_tree(root)
            result = self.run_tool("--root", root, "--expected", "main")
            self.assertEqual(result.returncode, 2)


class Wiring(unittest.TestCase):
    def test_the_release_workflow_checks_committed_metadata(self):
        text = Path(REPO_ROOT, ".github", "workflows", "release.yml").read_text(
            encoding="utf-8")
        self.assertIn("tools/release_metadata.py", text)
        self.assertIn("--expected", text)

    def test_make_release_check_runs_the_metadata_check(self):
        text = Path(REPO_ROOT, "Makefile.in").read_text(encoding="utf-8")
        self.assertIn("tools/release_metadata.py", text)


if __name__ == "__main__":
    unittest.main()
