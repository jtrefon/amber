#!/usr/bin/env python3
"""Generate the expected corpus manifest for a bench release qualification.

The manifest comes from the trusted exact candidate binary, never from the
release artifact: the binary's ``manifest --live`` command emits the selection,
the per-scenario identity and input digests, the build provenance and the
candidate-observed effective nonsecret configuration; this tool validates that
configuration against the trusted ``bench/profiles.json`` profile and binds the
release version, the binary digest and the trusted source revision. The
endpoint is never recorded, and an endpoint that carries userinfo, a query or a
fragment is refused.

Usage::

    python3 tools/bench_expected_manifest.py --binary ./amber-bench \\
        --version 0.9.0 --profile qwen38-27b-mtp \\
        --out bench/results/releases/0.9.0/corpus_manifest.json
"""

import argparse
import hashlib
import json
import subprocess
import sys
from pathlib import Path

from bench_release_check import (
    build_provenance_errors,
    effective_config_errors,
    endpoint_string_errors,
)

PROFILE_PARAMETERS = ("temperature", "thinking", "thinking_budget")


class GenerationError(Exception):
    """The trusted inputs cannot produce a qualified expected manifest."""


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def load_profile(profiles_path, name):
    data = json.loads(Path(profiles_path).read_text(encoding="utf-8"))
    profile = data.get(name) if isinstance(data, dict) else None
    if not isinstance(profile, dict):
        raise GenerationError(f"unknown profile {name!r} in {profiles_path}")
    return profile


def check_manifest(manifest, version, binary_sha256, profile, profile_data,
                   expected_provider=None):
    """The candidate's own manifest must describe exactly this candidate."""
    errors = []
    if not isinstance(manifest, dict):
        return ["manifest is not an object"]
    if manifest.get("manifest_version") != 1:
        errors.append("manifest_version must be 1")
    if manifest.get("kind") != "bench-corpus-manifest":
        errors.append("kind must be bench-corpus-manifest")
    if not isinstance(manifest.get("entries"), list) or not manifest.get("entries"):
        errors.append("the selection has no entries")
    if not isinstance(manifest.get("selection"), dict) or not manifest.get("selection"):
        errors.append("the selection is empty")
    if manifest.get("engine_version") != version:
        errors.append(
            f"engine_version {manifest.get('engine_version')!r} != {version!r}"
        )
    if manifest.get("binary_sha256") != binary_sha256:
        errors.append("the candidate binary digest does not match the manifest")
    errors.extend(build_provenance_errors(
        "candidate manifest",
        manifest.get("build"),
        engine_version=version,
        binary_sha256=binary_sha256,
        expected_revision=(manifest.get("build") or {}).get("source_revision")
        if isinstance(manifest.get("build"), dict) else None,
    ))
    config_problems = effective_config_errors("candidate manifest", manifest.get("effective_config"))
    errors.extend(config_problems)
    if not config_problems:
        config = manifest["effective_config"]
        if config.get("profile") != profile:
            errors.append(
                f"effective config profile {config.get('profile')!r} != {profile!r}"
            )
        if expected_provider is not None and config.get("provider") != expected_provider:
            errors.append(
                f"effective config provider {config.get('provider')!r} "
                f"!= expected {expected_provider!r}"
            )
        profile_model = profile_data.get("model")
        if profile_model is not None and config.get("model") != profile_model:
            errors.append(
                f"effective config model {config.get('model')!r} != profile model "
                f"{profile_model!r}"
            )
        params = config["parameters"]
        for key in PROFILE_PARAMETERS:
            if key in profile_data and params.get(key) != profile_data[key]:
                errors.append(
                    f"effective config {key} {params.get(key)!r} "
                    f"!= trusted profile {profile_data[key]!r}"
                )
    return errors


def generate(binary, version, profile, profiles_path=None, provider=None, api_base=None):
    """Run the candidate's manifest command and bind it to this release."""
    binary = Path(binary)
    if not binary.is_file():
        raise GenerationError(f"candidate binary not found: {binary}")
    # Resolve before spawning: a relative "./amber-bench" would otherwise be
    # looked up through PATH instead of the file the digest was read from.
    binary = binary.resolve()
    if profiles_path is None:
        profiles_path = Path(__file__).resolve().parent.parent / "bench" / "profiles.json"
    profile_data = load_profile(profiles_path, profile)
    if api_base is not None:
        problems = endpoint_string_errors(api_base)
        if problems:
            raise GenerationError("; ".join(problems))
    digest = sha256_file(binary)
    result = subprocess.run(
        [str(binary), "manifest", "--live", "--cat", "model", "--profile", profile],
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        raise GenerationError(f"manifest command failed: {result.stderr.strip()}")
    try:
        manifest = json.loads(result.stdout)
    except ValueError as exc:
        raise GenerationError(f"manifest command did not print JSON: {exc}") from exc
    problems = check_manifest(manifest, version, digest, profile, profile_data, provider)
    if problems:
        raise GenerationError("; ".join(problems))
    manifest = dict(manifest)
    manifest["expected_revision"] = manifest["build"].get("source_revision")
    return manifest


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, help="trusted candidate amber-bench")
    parser.add_argument("--version", required=True, help="release version the manifest is for")
    parser.add_argument("--profile", required=True, help="release profile from bench/profiles.json")
    parser.add_argument("--profiles", default=None, help="profile file (default: bench/profiles.json)")
    parser.add_argument("--provider", default=None,
                        help="expected effective provider; checked against the candidate")
    parser.add_argument("--api-base", default=None, help="endpoint to validate; never recorded")
    parser.add_argument("--out", default=None, help="write the manifest here (default: stdout)")
    args = parser.parse_args(argv)
    try:
        manifest = generate(
            args.binary,
            args.version,
            args.profile,
            args.profiles,
            args.provider,
            args.api_base,
        )
    except (GenerationError, OSError, ValueError) as exc:
        print(f"expected-manifest: {exc}", file=sys.stderr)
        return 2
    text = json.dumps(manifest, indent=2, sort_keys=True) + "\n"
    if args.out:
        Path(args.out).write_text(text, encoding="utf-8")
        print(f"expected-manifest: {len(manifest['entries'])} scenario(s) -> {args.out}")
    else:
        print(text, end="")
    return 0


if __name__ == "__main__":
    sys.exit(main())
