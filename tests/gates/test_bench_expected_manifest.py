"""The expected-manifest generator binds the trusted candidate, not the artifact."""

import json
import os
import tempfile
import unittest
from pathlib import Path

from harness import load

gate = load("bench_expected_manifest")


def effective_config(provider="local", model="m", profile="release",
                     temperature=0.2, thinking="on", thinking_budget=None,
                     reasoning_effort="off", task_policy="join 30000ms"):
    return {
        "provider": provider,
        "model": model,
        "profile": profile,
        "parameters": {
            "temperature": temperature,
            "thinking": thinking,
            "thinking_budget": thinking_budget,
            "reasoning_effort": reasoning_effort,
            "task_policy": task_policy,
        },
    }


def fake_binary(directory, engine="0.9.0", digest=None, revision="a" * 40, dirty=False,
                compiled_revision=None, binary_matches_checkout=True,
                source_observed=True, attestation="binary-digest", config=None,
                require_live=True):
    """A candidate that answers `manifest` with its own digest and provenance."""
    path = Path(directory) / "fake-bench"
    digest_line = (
        f'digest = "{digest}"' if digest else "digest = hashlib.sha256(me).hexdigest()"
    )
    config = config if config is not None else effective_config()
    compiled = revision if compiled_revision is None else compiled_revision
    body = f'''#!/usr/bin/env python3
import hashlib, json, sys
from pathlib import Path
if {require_live!r} and "--live" not in sys.argv:
    sys.stderr.write("manifest must be invoked with --live" + chr(10))
    sys.exit(3)
me = Path(__file__).read_bytes()
{digest_line}
entries = [{{"id": "tools/s-0", "source": "tools/s-0.json", "variant": "",
            "source_sha256": "b" * 64, "inputs_sha256": "c" * 64}}]
canonical = json.dumps(entries, sort_keys=True, separators=(",", ":"))
corpus = hashlib.sha256(canonical.encode()).hexdigest()
manifest = {{
    "manifest_version": 1,
    "kind": "bench-corpus-manifest",
    "engine_version": "{engine}",
    "binary_sha256": digest,
    "corpus_sha256": corpus,
    "entries": entries,
    "selection": {{"profile": "release", "model": "m", "suite": "model"}},
    "effective_config": json.loads({json.dumps(json.dumps(config))}),
    "build": {{
        "engine_version": "{engine}",
        "binary_sha256": digest,
        "source_revision": "{revision}",
        "source_dirty": {dirty!r},
        "source_observed": {source_observed!r},
        "compiled_revision": "{compiled}",
        "binary_matches_checkout": {binary_matches_checkout!r},
        "attestation": "{attestation}",
    }},
}}
print(json.dumps(manifest))
'''
    path.write_text(body, encoding="utf-8")
    path.chmod(0o755)
    return path


class ExpectedManifestTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.profiles = self.dir / "profiles.json"
        self.profiles.write_text(
            json.dumps({"release": {"model": "m", "temperature": 0.2, "thinking": "on"}}),
            encoding="utf-8",
        )

    def tearDown(self):
        self.tmp.cleanup()

    def test_binds_revision_digest_and_effective_config(self):
        binary = fake_binary(self.dir)
        manifest = gate.generate(binary, "0.9.0", "release", self.profiles, provider="local")
        self.assertEqual(manifest["expected_revision"], "a" * 40)
        self.assertEqual(manifest["binary_sha256"], gate.sha256_file(binary))
        config = manifest["effective_config"]
        self.assertEqual(config["model"], "m")
        self.assertEqual(config["profile"], "release")
        self.assertEqual(config["provider"], "local")
        self.assertEqual(config["parameters"]["temperature"], 0.2)
        self.assertNotIn("api_base", config)

    def test_rejects_version_mismatch(self):
        binary = fake_binary(self.dir)
        with self.assertRaises(gate.GenerationError):
            gate.generate(binary, "0.9.1", "release", self.profiles)

    def test_rejects_digest_mismatch(self):
        binary = fake_binary(self.dir, digest="d" * 64)
        with self.assertRaises(gate.GenerationError):
            gate.generate(binary, "0.9.0", "release", self.profiles)

    def test_rejects_dirty_source(self):
        binary = fake_binary(self.dir, dirty=True)
        with self.assertRaises(gate.GenerationError):
            gate.generate(binary, "0.9.0", "release", self.profiles)

    def test_rejects_ambiguous_endpoint(self):
        binary = fake_binary(self.dir)
        for endpoint in (
            "https://x.invalid/v1?key=1",
            "https://u:p@x.invalid/v1",
            "https://x.invalid/v1#frag",
        ):
            with self.assertRaises(gate.GenerationError):
                gate.generate(binary, "0.9.0", "release", self.profiles, api_base=endpoint)

    def test_cli_writes_the_manifest(self):
        binary = fake_binary(self.dir)
        out = self.dir / "corpus_manifest.json"
        code = gate.main([
            "--binary", str(binary), "--version", "0.9.0", "--profile", "release",
            "--profiles", str(self.profiles), "--out", str(out),
        ])
        self.assertEqual(code, 0)
        manifest = json.loads(out.read_text(encoding="utf-8"))
        self.assertEqual(manifest["effective_config"]["model"], "m")
        self.assertEqual(manifest["expected_revision"], "a" * 40)


    def test_candidate_config_must_match_the_trusted_profile(self):
        for config in (
            effective_config(model="other"),
            effective_config(profile="other"),
            effective_config(temperature=0.9),
            effective_config(thinking="off"),
        ):
            with self.subTest(config=config):
                binary = fake_binary(self.dir, config=config)
                with self.assertRaises(gate.GenerationError):
                    gate.generate(binary, "0.9.0", "release", self.profiles,
                                  provider="local")

    def test_candidate_provider_must_match_the_expected_provider(self):
        binary = fake_binary(self.dir, config=effective_config(provider="cloud"))
        with self.assertRaises(gate.GenerationError):
            gate.generate(binary, "0.9.0", "release", self.profiles, provider="local")

    def test_candidate_provider_is_recorded_when_no_provider_is_passed(self):
        binary = fake_binary(self.dir, config=effective_config(provider="cloud"))
        manifest = gate.generate(binary, "0.9.0", "release", self.profiles)
        self.assertEqual(manifest["effective_config"]["provider"], "cloud")

    def test_candidate_thinking_budget_matches_the_profile(self):
        self.profiles.write_text(
            json.dumps({"release": {"model": "m", "temperature": 0.2, "thinking": "on",
                                    "thinking_budget": 16384}}),
            encoding="utf-8",
        )
        binary = fake_binary(self.dir, config=effective_config(thinking_budget=16384))
        manifest = gate.generate(binary, "0.9.0", "release", self.profiles)
        self.assertEqual(manifest["effective_config"]["parameters"]["thinking_budget"], 16384)
        wrong = fake_binary(self.dir, config=effective_config(thinking_budget=8192))
        with self.assertRaises(gate.GenerationError):
            gate.generate(wrong, "0.9.0", "release", self.profiles)

    def test_missing_or_secret_effective_config_is_rejected(self):
        missing = fake_binary(self.dir, config=effective_config())
        path = Path(missing)
        body = "\n".join(
            line for line in path.read_text(encoding="utf-8").splitlines()
            if '"effective_config":' not in line
        )
        path.write_text(body + "\n", encoding="utf-8")
        with self.assertRaises(gate.GenerationError):
            gate.generate(path, "0.9.0", "release", self.profiles)
        secret = effective_config()
        secret["api_key"] = "sk-secret"
        with self.assertRaises(gate.GenerationError):
            gate.generate(fake_binary(self.dir, config=secret), "0.9.0", "release",
                          self.profiles)

    def test_stale_or_mismatched_provenance_is_rejected(self):
        cases = [
            dict(compiled_revision="f" * 40),
            dict(binary_matches_checkout=False),
            dict(source_observed=False),
            dict(attestation="none"),
            dict(dirty=True),
        ]
        for case in cases:
            with self.subTest(case=case):
                binary = fake_binary(self.dir, **case)
                with self.assertRaises(gate.GenerationError):
                    gate.generate(binary, "0.9.0", "release", self.profiles)

    def test_relative_binary_path_is_resolved_before_spawning(self):
        binary = fake_binary(self.dir)
        old_cwd = os.getcwd()
        try:
            os.chdir(self.dir)
            manifest = gate.generate(binary.name, "0.9.0", "release", self.profiles)
        finally:
            os.chdir(old_cwd)
        self.assertEqual(manifest["expected_revision"], "a" * 40)

    def test_missing_live_selection_flag_is_rejected_by_the_candidate(self):
        binary = fake_binary(self.dir)
        self.assertEqual(gate.generate(binary, "0.9.0", "release", self.profiles)
                         ["effective_config"]["profile"], "release")

gate_check = load("bench_release_check")


def gate_artifact(manifest, engine="0.9.0"):
    """A gate-shaped artifact whose corpus and config are the generated manifest's."""
    from test_bench_release_check import artifact

    corpus = {
        key: manifest[key]
        for key in (
            "manifest_version",
            "kind",
            "engine_version",
            "binary_sha256",
            "corpus_sha256",
            "entries",
            "selection",
        )
    }
    build = {
        "engine_version": engine,
        "binary_sha256": manifest["binary_sha256"],
        "source_revision": manifest["expected_revision"],
        "source_dirty": False,
        "source_observed": True,
        "compiled_revision": manifest["expected_revision"],
        "binary_matches_checkout": True,
        "attestation": "binary-digest",
    }
    config = json.loads(json.dumps(manifest["effective_config"]))
    return artifact(engine=engine, scenarios=1, manifest=corpus, build=build,
                    model=config["model"], profile=config["profile"], config=config)


class GeneratedManifestEndToEndTest(unittest.TestCase):
    """The generator's manifest is the gate's oracle: hermetic, no inference."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.binary = fake_binary(self.dir)
        self.profiles = self.dir / "profiles.json"
        self.profiles.write_text(
            json.dumps({"release": {"model": "m", "temperature": 0.2}}),
            encoding="utf-8",
        )
        self.manifest = gate.generate(self.binary, "0.9.0", "release", self.profiles)
        self.results = self.dir / "results"
        self.results.mkdir()

    def tearDown(self):
        self.tmp.cleanup()

    def check(self, data):
        (self.results / "run.json").write_text(json.dumps(data), encoding="utf-8")
        return gate_check.check(
            self.results,
            "0.9.0",
            min_scenarios=1,
            comparable_floor=0,
            initial_baseline=True,
            expected_manifest=self.manifest,
        )

    def test_generated_manifest_passes_the_gate(self):
        report = self.check(gate_artifact(self.manifest))
        self.assertEqual(report.code, 0, "\n".join(report.lines))

    def test_mutated_corpus_digest_fails(self):
        data = gate_artifact(self.manifest)
        data["corpus"]["corpus_sha256"] = "f" * 64
        self.assertEqual(self.check(data).code, 1)

    def test_mutated_row_identity_fails(self):
        data = gate_artifact(self.manifest)
        data["scenarios"][0]["id"] = "tools/other"
        self.assertEqual(self.check(data).code, 1)

    def test_mutated_binary_digest_fails(self):
        data = gate_artifact(self.manifest)
        data["build"]["binary_sha256"] = "9" * 64
        self.assertEqual(self.check(data).code, 1)

    def test_mutated_engine_version_fails(self):
        data = gate_artifact(self.manifest)
        data["engine_version"] = "0.9.1"
        self.assertEqual(self.check(data).code, 1)

    def test_mutated_effective_config_fails(self):
        data = gate_artifact(self.manifest)
        data["effective_config"]["parameters"]["temperature"] = 0.9
        self.assertEqual(self.check(data).code, 1)

    def test_missing_effective_config_fails(self):
        data = gate_artifact(self.manifest)
        data.pop("effective_config")
        self.assertEqual(self.check(data).code, 1)

    def test_secret_effective_config_fails(self):
        data = gate_artifact(self.manifest)
        data["effective_config"]["api_key"] = "sk-secret"
        self.assertEqual(self.check(data).code, 1)

    def test_stale_build_provenance_fails(self):
        data = gate_artifact(self.manifest)
        data["build"]["compiled_revision"] = "f" * 40
        data["build"]["binary_matches_checkout"] = False
        self.assertEqual(self.check(data).code, 1)

    def test_expected_revision_mismatch_fails(self):
        data = gate_artifact(self.manifest)
        data["build"]["source_revision"] = "f" * 40
        data["build"]["compiled_revision"] = "f" * 40
        self.assertEqual(self.check(data).code, 1)


if __name__ == "__main__":
    unittest.main()
