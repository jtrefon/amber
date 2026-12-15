#!/usr/bin/env python3
"""Check committed release metadata against the single version owner.

`version.txt` is the release version source. Committed packaging metadata,
the Homebrew formula and the website version source must agree with it or
derive from it. This check is read-only: it never stamps a candidate. A stale
or ambiguous source is reported explicitly and fails closed, so a release
decision cannot be made from a tree whose tracked metadata disagrees.

Sources checked:
  * debian/changelog (upstream version before the Debian revision)
  * rpm/amber-agent.spec and rpm/amber-agent-release.spec (`Version:` header)
  * packaging/arch/PKGBUILD (`pkgver=` assignment)
  * homebrew/amber.rb (`version`, through the strict formula parser)
  * website/src/data/site.ts (must read version.txt at build time)

Usage:
  tools/release_metadata.py [--root TREE] [--expected VERSION]
"""

import argparse
import os
import re
import sys

from release_check import (
    FORMULA_PATH,
    PLAIN_VERSION,
    FormulaError,
    normalize_tag,
    read_formula,
    read_version,
)

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

DEBIAN_CHANGELOG = os.path.join("debian", "changelog")
RPM_SPECS = (
    os.path.join("rpm", "amber-agent.spec"),
    os.path.join("rpm", "amber-agent-release.spec"),
)
PKGBUILD = os.path.join("packaging", "arch", "PKGBUILD")
WEBSITE_SOURCE = os.path.join("website", "src", "data", "site.ts")

DEBIAN_FIRST_LINE = re.compile(
    r"^amber-agent\s+\(([^)]+)\)\s+[^;]+;\s*urgency=\S+")
RPM_VERSION = re.compile(r"^Version:\s*(\S+)\s*$", re.MULTILINE)
PKGBUILD_VERSION = re.compile(
    r"^pkgver=(?:\"([^\"]*)\"|'([^']*)'|(\S+))\s*$", re.MULTILINE)
WEBSITE_VERSION_BINDING = re.compile(r"\bversion:\s*readVersion\(\)")


class MetadataError(ValueError):
    """A metadata source is absent, malformed or ambiguous."""


def _read_text(root, relative):
    path = os.path.join(root, relative)
    try:
        with open(path, encoding="utf-8") as handle:
            return handle.read()
    except OSError as missing:
        raise MetadataError(f"{relative}: missing or unreadable ({missing})") from missing


def _valid_version(raw):
    return bool(PLAIN_VERSION.match(raw))


def read_debian_version(root):
    """The upstream version from the first debian/changelog entry."""
    text = _read_text(root, DEBIAN_CHANGELOG)
    first = text.splitlines()[0] if text else ""
    match = DEBIAN_FIRST_LINE.match(first)
    if not match:
        raise MetadataError(
            f"{DEBIAN_CHANGELOG}: malformed first entry (expected "
            "'amber-agent (VERSION-REV) distribution; urgency=level')")
    full = match.group(1)
    if re.match(r"^\d+:", full):
        full = full.split(":", 1)[1]
    upstream, separator, revision = full.rpartition("-")
    if not separator or not revision:
        raise MetadataError(
            f"{DEBIAN_CHANGELOG}: missing Debian revision in '{match.group(1)}'")
    if not _valid_version(upstream):
        raise MetadataError(
            f"{DEBIAN_CHANGELOG}: malformed upstream version '{upstream}'")
    return upstream


def read_rpm_version(root, relative):
    """The literal Version: header from one RPM spec."""
    text = _read_text(root, relative)
    matches = RPM_VERSION.findall(text)
    if len(matches) != 1:
        raise MetadataError(
            f"{relative}: expected exactly one Version: line, found {len(matches)}")
    raw = matches[0].strip()
    if "%" in raw or "$" in raw or not _valid_version(raw):
        raise MetadataError(f"{relative}: malformed Version '{raw}'")
    return raw


def read_pkgbuild_version(root):
    """The literal pkgver assignment from the Arch PKGBUILD."""
    text = _read_text(root, PKGBUILD)
    assignments = PKGBUILD_VERSION.findall(text)
    if len(assignments) != 1:
        raise MetadataError(
            f"{PKGBUILD}: expected exactly one pkgver assignment, found {len(assignments)}")
    raw = next((group for group in assignments[0] if group), "").strip()
    if not raw or "$" in raw or "`" in raw or not _valid_version(raw):
        raise MetadataError(f"{PKGBUILD}: malformed pkgver '{raw}'")
    return raw


def website_problems(root):
    """The website version must derive from version.txt, not a literal."""
    try:
        text = _read_text(root, WEBSITE_SOURCE)
    except MetadataError as bad:
        return [f"website version source unusable: {bad}"]
    problems = []
    if "version.txt" not in text or "readFileSync" not in text:
        problems.append(f"{WEBSITE_SOURCE}: does not read version.txt at build time")
    if not WEBSITE_VERSION_BINDING.search(text):
        problems.append(f"{WEBSITE_SOURCE}: site.version is not bound to readVersion()")
    return problems


def _compare_source(problems, label, stamped, reader, root):
    try:
        found = reader(root)
    except MetadataError as bad:
        problems.append(str(bad))
        return
    if found != stamped:
        problems.append(f"{label} pins {found}, candidate is {stamped}")


def metadata_problems(root, expected=None):
    """Every disagreement between version.txt and committed metadata."""
    try:
        stamped = read_version(root)
    except OSError as missing:
        return [f"cannot read version.txt: {missing}"]
    if not _valid_version(stamped):
        return [f"version.txt does not name a release version: '{stamped}'"]

    problems = []
    if expected is not None and stamped != expected:
        problems.append(f"version.txt says {stamped}, expected {expected}")
    _compare_source(problems, DEBIAN_CHANGELOG, stamped, read_debian_version, root)
    for spec in RPM_SPECS:
        _compare_source(
            problems, spec, stamped,
            lambda candidate_root, relative=spec: read_rpm_version(candidate_root, relative),
            root)
    _compare_source(problems, PKGBUILD, stamped, read_pkgbuild_version, root)
    try:
        formula = read_formula(root)
    except FormulaError as bad:
        problems.append(f"Homebrew formula unusable: {bad}")
    else:
        if formula.version != stamped:
            problems.append(
                f"Homebrew formula ({FORMULA_PATH}) pins {formula.version}, "
                f"candidate is {stamped}")
    problems.extend(website_problems(root))
    return problems


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", default=REPO_ROOT,
                    help="tree whose version.txt and release metadata are checked")
    ap.add_argument("--expected", default=None,
                    help="expected release version or tag (defaults to version.txt)")
    args = ap.parse_args(argv)

    expected = None
    if args.expected is not None:
        try:
            expected = normalize_tag(args.expected)
        except ValueError as bad:
            print(f"release-metadata: {bad}", file=sys.stderr)
            return 2

    problems = metadata_problems(args.root, expected)
    for problem in problems:
        print(f"release-metadata: {problem}", file=sys.stderr)
    if problems:
        return 1
    version = expected or read_version(args.root)
    print(f"release-metadata: {version} agrees across debian/changelog, rpm specs, "
          "PKGBUILD, Homebrew formula and website source")
    return 0


if __name__ == "__main__":
    sys.exit(main())
