#!/usr/bin/env python3
"""Independently executable, non-publishing release-candidate rehearsal.

This rehearses a *package*, not a release. It pins an exact candidate commit,
derives the version from that tree's `version.txt`, stages and archives using
the same `make install` and packing recipes the release workflows use, checks
the resulting artifact, and writes a manifest labelled REHEARSAL / NON-RELEASE.

It never creates a tag, a GitHub release, a package-repository push, a Homebrew
tap update, a signature or an upload to a production channel. It refuses flags
that would ask it to do any of those. A green rehearsal says the package is
sound; it explicitly does NOT say the release is ready -- formula promotion,
signed provenance and live benchmark evidence remain separate, recorded gates.

Usage:
  tools/release_rehearsal.py --root <checkout> --out <scratch> --commit <sha>
  tools/release_rehearsal.py ... --skip-build --skip-tests
"""

import argparse
import json
import os
import platform
import re
import shlex
import subprocess
import sys
from pathlib import Path

from release_check import PLAIN_VERSION, digest_file
from release_metadata import metadata_problems

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

FORBIDDEN_FLAGS = ("--publish", "--tag", "--sign", "--push", "--create-release",
                   "--release", "--tap", "--upload", "--install", "--dispatch")
COMMIT = re.compile(r"^[0-9a-f]{40}$")
ARCH_TOKEN = {"arm64": "arm64", "x86_64": "x86-64"}
LICENSES = ("LICENSE", "NOTICE", "THIRD_PARTY_LICENSES")
PLATFORM_COVERAGE = {
    ("Darwin", "arm64"):
        "rehearsal covers darwin-arm64 only; linux-x86_64 and apt/rpm package "
        "channels are not qualified by this run",
    ("Linux", "x86_64"):
        "rehearsal covers linux-x86_64 only; darwin-arm64 and Homebrew promotion "
        "are not qualified by this run",
}


def platform_limits(system):
    """The reproducibility limits that apply to this host platform."""
    limits = [
        "A locally built tarball is not the immutable published release asset.",
        "A SHA-256 match is an integrity check, not signature or provenance verification.",
        "A rehearsal covers only the host platform; other OS/architecture artifacts "
        "and distribution channels require their own recorded evidence.",
    ]
    if system == "Darwin":
        limits.insert(0, "macOS bsdtar has no GNU --mtime; mtimes come from the stage, "
                         "so only the double pack of one stage is byte-compared. "
                         "Cross-checkout byte identity is not claimed.")
    else:
        limits.insert(0, "The Linux pack pins name order, mtime, owner and gzip "
                         "timestamp; only the double pack of one stage is "
                         "byte-compared. Cross-checkout byte identity is not promised.")
    return limits


def derive_version(root):
    """The candidate version, read from the tree rather than from a tag."""
    with open(os.path.join(root, "version.txt"), encoding="utf-8") as handle:
        version = handle.readline().strip()
    if not PLAIN_VERSION.match(version):
        raise ValueError(f"version.txt does not name a release version: '{version}'")
    return version


def git_output(root, *args):
    result = subprocess.run(["git", *args], cwd=root, capture_output=True, text=True)
    if result.returncode != 0:
        return ""
    return result.stdout.strip()


def check_commit(root, expected):
    """None when HEAD is the requested SHA; the actual HEAD (or '') otherwise."""
    actual = git_output(root, "rev-parse", "HEAD")
    return None if actual == expected else actual


def publish_flags(argv):
    """Arguments that would turn a rehearsal into a publication attempt."""
    found = []
    for arg in argv:
        flag = arg.split("=", 1)[0]
        if flag in FORBIDDEN_FLAGS:
            found.append(flag)
    return found


def platform_asset(version, system, machine):
    """The asset name the release workflow would build for this host."""
    targets = {("Darwin", "arm64"): "darwin-arm64",
               ("Linux", "x86_64"): "linux-x86_64"}
    try:
        suffix = targets[(system, machine)]
    except KeyError as unknown:
        raise ValueError(f"unsupported rehearsal platform: {system} {machine}") from unknown
    return f"amber-{version}-{suffix}.tar.gz"


def archive_problems(names):
    """Reject absolute paths and parent traversal in an archive member list."""
    problems = []
    for name in names:
        normalized = name[2:] if name.startswith("./") else name
        parts = normalized.split("/")
        if normalized.startswith("/") or ".." in parts:
            problems.append(f"unsafe archive member: {name}")
    return problems


def license_problems(stage_root):
    """The staged tree must carry all three notices required by the release."""
    docs = list(Path(stage_root).glob("**/share/doc/amber-agent"))
    if len(docs) != 1:
        return [f"expected one staged license directory, found {len(docs)}"]
    missing = [name for name in LICENSES if not (docs[0] / name).is_file()]
    return [f"staged license missing: {name}" for name in missing]


def readiness_blockers(root, version, system=None, machine=None):
    """Known reasons this candidate is not ready to be released.

    These are reported, never folded into the package rehearsal verdict. The
    rehearsal can pass while readiness is explicitly not assessed.
    """
    blockers = metadata_problems(root, expected=version)
    blockers.append("strict live release qualification not assessed; historical evidence is insufficient")
    if system is not None and machine is not None:
        coverage = PLATFORM_COVERAGE.get((system, machine))
        if coverage:
            blockers.append(coverage)
    evidence = Path(root, "bench", "results", "releases", version)
    if not evidence.is_dir() or not any(evidence.iterdir()):
        blockers.append(f"no live benchmark evidence for {version} (NOT MEASURED)")
        return blockers
    for text in evidence.glob("*.md"):
        if "NOT MEASURED" in text.read_text(encoding="utf-8", errors="replace").upper():
            blockers.append(f"live benchmark evidence for {version} is NOT MEASURED")
            break
    return blockers


def make_manifest(commit, version, system, machine, blockers, checks):
    """The manifest is local evidence with a non-release label and no readiness claim."""
    return {
        "kind": "release-candidate-rehearsal",
        "label": "REHEARSAL / NON-RELEASE",
        "commit": commit,
        "version": version,
        "platform": {"system": system, "machine": machine},
        "checks": checks,
        "release_readiness": {
            "ready": False,
            "status": "not_assessed",
            "blockers": blockers,
        },
        "reproducibility_limits": platform_limits(system),
    }


def version_reported(output, version):
    """Whether --version output contains the exact version token."""
    tokens = output.replace("(", " ").replace(")", " ").split()
    return version in tokens


def run(cmd, cwd, env, log):
    with open(log, "a", encoding="utf-8") as handle:
        handle.write(f"\n$ {' '.join(cmd)}\n")
        result = subprocess.run(cmd, cwd=cwd, env=env, stdout=handle,
                                stderr=subprocess.STDOUT)
    return result.returncode


def pack(stage, archive, system, epoch, env):
    """The exact double-packed recipe from release.yml, on this host."""
    source, target = shlex.quote(str(stage)), shlex.quote(str(archive))
    if system == "Darwin":
        recipe = f"tar -C {source} --uid 0 --gid 0 -cf - . | gzip -n -9 > {target}"
    else:
        recipe = (f"tar --sort=name --mtime=@{epoch} --owner=0 --group=0 "
                  f"--numeric-owner -C {source} -cf - . | gzip -n -9 > {target}")
    return subprocess.run(["bash", "-o", "pipefail", "-c", recipe],
                          env=env, capture_output=True, text=True).returncode


def binary_in(stage):
    found = sorted(Path(stage).glob("**/bin/amber-cli"))
    return found[0] if found else None


def rehearsal(args):
    """Run the package checks. Returns (checks, problems)."""
    root = args.root
    out = Path(args.out)
    (out / "stage").mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, MAKEFLAGS="")
    log = out / "rehearsal.log"
    log.write_text("release-candidate rehearsal (non-publishing)\n", encoding="utf-8")
    checks = {}
    problems = []

    if args.skip_build:
        checks["build"] = "skipped"
    elif run(["make", "-j1"], root, env, log):
        problems.append("native build failed (see rehearsal.log)")
        checks["build"] = "fail"
    else:
        checks["build"] = "pass"

    if args.skip_tests:
        checks["tests"] = "skipped"
    elif run(["make", "-j1", "test"], root, env, log):
        problems.append("native tests failed (see rehearsal.log)")
        checks["tests"] = "fail"
    else:
        checks["tests"] = "pass"

    if run(["make", "-j1", "install", f"DESTDIR={out / 'stage'}"], root, env, log):
        problems.append("staged install failed (see rehearsal.log)")
        return checks, problems

    binary = binary_in(out / "stage")
    if binary is None:
        problems.append("no staged amber-cli binary")
        return checks, problems
    checks["architecture"] = subprocess.run(
        ["file", "-b", str(binary)], capture_output=True, text=True).stdout.strip()

    name = platform_asset(args.version, args.system, args.machine)
    epoch = git_output(root, "log", "-1", "--format=%ct") or "0"
    a, b = out / "repro-a.tar.gz", out / "repro-b.tar.gz"
    if pack(out / "stage", a, args.system, epoch, env) or pack(out / "stage", b, args.system, epoch, env):
        problems.append("archive packing failed")
        return checks, problems
    same = subprocess.run(["cmp", str(a), str(b)], capture_output=True).returncode == 0
    checks["double_pack"] = "identical" if same else "differs"
    if not same:
        problems.append("double pack is not byte-identical")
    (out / name).write_bytes(a.read_bytes())
    a.unlink()
    b.unlink()
    checks["artifact"] = name
    checks["sha256"] = digest_file(out / name)
    checks["size_bytes"] = (out / name).stat().st_size

    members = subprocess.run(["tar", "-tzf", str(out / name)],
                             capture_output=True, text=True).stdout.splitlines()
    checks["member_count"] = len(members)
    problems.extend(archive_problems(members))

    problems.extend(license_problems(out / "stage"))

    isolated_env = dict(env, HOME=str(out / "home"), XDG_CONFIG_HOME=str(out / "config"),
                        XDG_STATE_HOME=str(out / "state"), XDG_CACHE_HOME=str(out / "cache"))
    for directory in ("home", "config", "state", "cache", "empty", "extract"):
        (out / directory).mkdir(exist_ok=True)
    version_out = subprocess.run([str(binary), "--version"], env=isolated_env,
                                 capture_output=True, text=True)
    checks["embedded_version"] = version_out.stdout.strip()
    if not version_reported(checks["embedded_version"], args.version):
        problems.append("staged binary does not report the candidate version")

    if subprocess.run(["tar", "-xzf", str(out / name), "-C", str(out / "extract")],
                      capture_output=True).returncode:
        problems.append("isolated extraction failed")
    else:
        extracted = binary_in(out / "extract")
        if extracted is None:
            problems.append("no binary in extracted tree")
        else:
            ran = subprocess.run([str(extracted), "--version"], cwd=out / "empty",
                                 env=isolated_env, capture_output=True, text=True)
            checks["isolated_run"] = ran.stdout.strip()
            if not version_reported(checks["isolated_run"], args.version):
                problems.append("isolated binary does not report the candidate version")
    return checks, problems


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    forbidden = publish_flags(argv)
    if forbidden:
        print(f"rehearsal: publishing flags are refused: {' '.join(forbidden)}",
              file=sys.stderr)
        return 2
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", default=REPO_ROOT, help="exact candidate checkout")
    ap.add_argument("--out", required=True, help="scratch directory for artifacts")
    ap.add_argument("--commit", required=True, help="exact candidate commit SHA")
    ap.add_argument("--skip-build", action="store_true", help="reuse an existing build")
    ap.add_argument("--skip-tests", action="store_true", help="skip the test leg")
    args = ap.parse_args(argv)

    if not COMMIT.match(args.commit or ""):
        print(f"rehearsal: --commit must be a 40-digit SHA: '{args.commit}'", file=sys.stderr)
        return 2
    mismatch = check_commit(args.root, args.commit)
    if mismatch is not None:
        print(f"rehearsal: commit mismatch: checkout HEAD is '{mismatch}', "
              f"requested '{args.commit}'", file=sys.stderr)
        return 2

    clean = subprocess.run(
        ["git", "status", "--porcelain", "--untracked-files=all"],
        cwd=args.root, capture_output=True, text=True)
    if clean.returncode or clean.stdout.strip():
        print("rehearsal: dirty or unverifiable candidate checkout; use a clean scratch tree",
              file=sys.stderr)
        return 2

    try:
        args.version = derive_version(args.root)
    except (OSError, ValueError) as bad:
        print(f"rehearsal: cannot derive version: {bad}", file=sys.stderr)
        return 2
    args.system, args.machine = platform.system(), platform.machine()
    try:
        platform_asset(args.version, args.system, args.machine)
    except ValueError as bad:
        print(f"rehearsal: {bad}", file=sys.stderr)
        return 2

    blockers = readiness_blockers(args.root, args.version, args.system, args.machine)
    checks, problems = rehearsal(args)
    checks["compiler"] = subprocess.run([os.environ.get("CXX", "c++"), "--version"],
                                        capture_output=True, text=True).stdout.splitlines()[0]
    if args.system == "Darwin":
        checks["sdk"] = subprocess.run(["xcrun", "--show-sdk-version"],
                                       capture_output=True, text=True).stdout.strip()
    manifest = make_manifest(args.commit, args.version, args.system, args.machine,
                             blockers, checks)
    out = Path(args.out)
    (out / "rehearsal-manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    for problem in problems:
        print(f"rehearsal: {problem}", file=sys.stderr)

    status = "FAIL" if problems else "PASS"
    print(f"rehearsal: REHEARSAL / NON-RELEASE package checks {status}; "
          f"release readiness NOT ASSESSED ({len(blockers)} blocker(s))")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
