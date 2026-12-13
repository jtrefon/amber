"""The expected-manifest generator binds the trusted candidate, not the artifact."""

import json
import tempfile
import unittest
from pathlib import Path

from harness import load

gate = load("bench_expected_manifest")


def fake_binary(directory, engine="0.9.0", digest=None, revision="abc123", dirty=False):
    """A candidate that answers `manifest` with its own digest and provenance."""
    path = Path(directory) / "fake-bench"
    digest_line = (
        f'digest = "{digest}"' if digest else "digest = hashlib.sha256(me).hexdigest()"
    )
    body = f'''#!/usr/bin/env python3
import hashlib, json
from pathlib import Path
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
    "build": {{
        "binary_sha256": digest,
        "source_revision": "{revision}",
        "source_dirty": {dirty!r},
        "source_observed": True,
        "compiled_revision": "{revision}",
        "binary_matches_checkout": True,
        "attestation": "binary-digest",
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
        self.assertEqual(manifest["expected_revision"], "abc123")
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
        self.assertEqual(manifest["expected_revision"], "abc123")


gate_check = load("bench_release_check")


def gate_artifact(manifest, engine="0.9.0"):
    """A gate-shaped artifact whose corpus is the generated manifest's."""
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
        "attestation": "binary-digest",
    }
    return artifact(engine=engine, scenarios=1, manifest=corpus, build=build)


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


if __name__ == "__main__":
    unittest.main()
