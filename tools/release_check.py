#!/usr/bin/env python3
"""One version, one owner -- and two distinct release validations.

`version.txt` is the only place the release version is written, and a release
tag must agree with it. Both release workflows build from a tag, and they used
to disagree about who wins: `release.yml` overwrote `version.txt` from the tag
while `packages.yml` refused to build when the two differed. A tag cut without
the stamp therefore published a GitHub release and no distro package -- v0.8.3
did exactly that, and `amber update` kept installing 0.8.2.

There are two validations, and they run at different times:

  * pre-tag (``--check-formula``) checks the tag, `version.txt` and the
    Homebrew formula's **version** metadata. The formula must exist and be
    well formed. It deliberately does NOT check the formula's sha256: the
    immutable artifact does not exist until the tag has been built, so asking
    for a digest match here would mean inventing a hash.

  * post-build (``--check-artifact PATH``) checks the formula's sha256 against
    the actual built tarball and the asset name its url pins. A missing
    artifact, a different asset or a mismatched digest all fail closed. This
    is the only phase that verifies a checksum, and it never claims to verify
    a signature -- see ``docs/release-checklist.md`` for that distinction.

Usage:
  tools/release_check.py --tag v0.8.4
  tools/release_check.py --tag v0.8.4 --root /path/to/tree --check-formula
  tools/release_check.py --root /path/to/tree --check-artifact dist/amber-0.8.4-darwin-arm64.tar.gz
"""

import argparse
import hashlib
import os
import re
import sys
from dataclasses import dataclass

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

VERSION_PATTERN = r"[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?"
TAG = re.compile(rf"^v?{VERSION_PATTERN}$")
PLAIN_VERSION = re.compile(rf"^{VERSION_PATTERN}$")
FORMULA_VERSION = re.compile(r'^\s*version\s+"([^"]+)"', re.MULTILINE)
FORMULA_URL = re.compile(r'^\s*url\s+"([^"]+)"', re.MULTILINE)
FORMULA_SHA256 = re.compile(r'^\s*sha256\s+"([^"]+)"', re.MULTILINE)
SHA256 = re.compile(r"^[0-9a-fA-F]{64}$")
UNSET_SHA256 = "0" * 64

FORMULA_PATH = os.path.join("homebrew", "amber.rb")


class FormulaError(ValueError):
    """The formula is absent or its required metadata cannot be trusted."""


@dataclass(frozen=True)
class Formula:
    version: str
    url: str
    sha256: str


def normalize_tag(tag):
    """The version a release tag names, or ValueError when it names none."""
    if not TAG.match(tag or ""):
        raise ValueError(f"'{tag}' is not a release tag")
    return tag.lstrip("v")


def read_version(root):
    """The stamped version: the first line of version.txt, whitespace removed."""
    with open(os.path.join(root, "version.txt"), encoding="utf-8") as handle:
        return handle.readline().strip()


def read_formula_version(root):
    """The version pinned by the in-tree formula, or None when absent.

    Retained for callers that only need a best-effort read; the strict gate
    uses `read_formula`, which refuses a missing or malformed formula.
    """
    path = os.path.join(root, FORMULA_PATH)
    if not os.path.exists(path):
        return None
    with open(path, encoding="utf-8") as handle:
        match = FORMULA_VERSION.search(handle.read())
    return match.group(1) if match else None


def compare(stamped, version):
    """None when the tag and the tree agree, otherwise what a build must say."""
    if stamped == version:
        return None
    return (f"version.txt says {stamped}, the tag says {version}: "
            "stamp version.txt and commit it before cutting the tag")


def compare_formula(formula, version):
    """None when the formula agrees with the tag, otherwise the mismatch.

    The digest is out of scope here on purpose: it is verified against the
    immutable artifact after the tag has built it.
    """
    if formula == version:
        return None
    return (f"homebrew/amber.rb pins {formula}, the tag says {version}: "
            "stamp the formula version before cutting the tag; its sha256 is "
            "verified against the built artifact after the tag")


def _field(pattern, text, name, path):
    match = pattern.search(text)
    if not match or not match.group(1).strip():
        raise FormulaError(f"{path}: missing {name}")
    return match.group(1).strip()


def _valid_url(url):
    return url.startswith("https://") and "#{version}" in url and url.endswith(".tar.gz")


def read_formula(root):
    """The formula's required metadata, or FormulaError when it is unusable.

    Version, url and sha256 are all required here. Their *shape* is checked;
    whether the sha256 is the right digest is a separate, post-build question.
    """
    path = os.path.join(root, FORMULA_PATH)
    try:
        with open(path, encoding="utf-8") as handle:
            text = handle.read()
    except OSError as missing:
        raise FormulaError(f"formula is missing: {FORMULA_PATH} ({missing})") from missing

    version = _field(FORMULA_VERSION, text, "version", path)
    url = _field(FORMULA_URL, text, "url", path)
    sha256 = _field(FORMULA_SHA256, text, "sha256", path)
    if not PLAIN_VERSION.match(version):
        raise FormulaError(f"{path}: malformed version '{version}'")
    if not _valid_url(url):
        raise FormulaError(f"{path}: url must be an https release asset "
                           "interpolating #{version}")
    if not SHA256.match(sha256):
        raise FormulaError(f"{path}: malformed sha256 '{sha256}'")
    return Formula(version, url, sha256)


def asset_name(formula):
    """The release asset the formula's url pins, with the version filled in."""
    return os.path.basename(formula.url.replace("#{version}", formula.version))


def digest_file(path):
    """SHA-256 of a local artifact, streamed rather than buffered whole."""
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def check_pre_tag(root, tag, require_formula=False):
    """Version-only problems for a tree about to be tagged.

    A wrong-but-well-shaped formula sha256 is intentionally ignored: the
    tarball it describes does not exist yet, and demanding a match here is the
    circularity that used to push releasers toward a fabricated hash.
    """
    try:
        version = normalize_tag(tag)
    except ValueError as bad:
        return [str(bad)]
    try:
        stamped = read_version(root)
    except OSError as missing:
        return [f"cannot read version.txt: {missing}"]

    problems = []
    problem = compare(stamped, version)
    if problem:
        problems.append(problem)
    if require_formula:
        try:
            formula = read_formula(root)
        except FormulaError as bad:
            problems.append(str(bad))
        else:
            problem = compare_formula(formula.version, version)
            if problem:
                problems.append(problem)
    return problems


def check_artifact(root, artifact_path, tag=None):
    """Problems verifying the formula against a built, immutable artifact.

    With a tag, the pre-tag version checks are included as well. A matching
    digest proves the bytes are the asset the formula pins; it says nothing
    about who produced them -- signature verification is a separate step.
    """
    problems = []
    if tag is not None:
        problems.extend(check_pre_tag(root, tag, require_formula=True))
    try:
        formula = read_formula(root)
    except FormulaError as bad:
        problems.append(str(bad))
        return problems

    expected = asset_name(formula)
    name = os.path.basename(artifact_path)
    if name != expected:
        problems.append(f"artifact '{name}' is not the asset pinned by the formula ('{expected}')")
    if not os.path.isfile(artifact_path):
        problems.append(f"release artifact is missing: {artifact_path}")
        return problems
    if formula.sha256.lower() == UNSET_SHA256:
        problems.append("formula sha256 is an unset placeholder; it must be "
                        "measured from the built artifact")
        return problems
    actual = digest_file(artifact_path)
    if actual.lower() != formula.sha256.lower():
        problems.append(f"sha256 mismatch: formula pins {formula.sha256.lower()}, "
                        f"artifact is {actual}")
    return problems


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--tag", default=os.environ.get("TAG", ""),
                    help="release tag, e.g. v0.8.4 (defaults to $TAG)")
    ap.add_argument("--root", default=REPO_ROOT,
                    help="tree whose version.txt and homebrew/amber.rb are checked")
    ap.add_argument("--check-formula", action="store_true",
                    help="pre-tag: require well-formed formula metadata matching the tag")
    ap.add_argument("--check-artifact", metavar="PATH",
                    help="post-build: verify this artifact's asset name and sha256 "
                         "against the formula; implies formula validation")
    args = ap.parse_args(argv)

    if args.check_artifact:
        problems = check_artifact(args.root, args.check_artifact, tag=args.tag or None)
        for problem in problems:
            print(f"release-check: {problem}", file=sys.stderr)
        if problems:
            return 1
        print(f"release-check: artifact sha256 matches {FORMULA_PATH}")
        return 0

    try:
        version = normalize_tag(args.tag)
    except ValueError as bad:
        print(f"release-check: {bad}", file=sys.stderr)
        return 2
    problems = check_pre_tag(args.root, version, require_formula=args.check_formula)
    for problem in problems:
        print(f"release-check: {problem}", file=sys.stderr)
    if problems:
        return 1
    print(f"release-check: {version} matches version.txt")
    return 0


if __name__ == "__main__":
    sys.exit(main())
