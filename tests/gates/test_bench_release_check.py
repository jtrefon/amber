"""The live-baseline release gate fails closed on every way a release can lie.

A missing artifact, the wrong engine, a non-live run, a short corpus, a failed
scenario, a wrong model, and a regression beyond the recorded band are all
release blockers. A docs/packaging-only tag is the one legitimate skip.
"""

import json
import os
import tempfile
import unittest
from pathlib import Path

from harness import REPO_ROOT, load

gate = load("bench_release_check")


def attempt(ordinal, score=90.0, success=True, failures=None, categories=None,
            hard_stop=False, compaction=0, tool_calls=1, tool_failures=0, tool_denied=0,
            retries=0, prompt=100, completion=10, wall_ms=1000, ttft_ms=100,
            peak_rss_kb=10000, cpu_ms=10, prompt_coverage="complete",
            completion_coverage="complete"):
    """One schema-3 attempt record, consistent with the legacy aggregate arrays."""
    return {
        "ordinal": ordinal,
        "score": score,
        "success": success,
        "failures": list(failures or []),
        "failure_categories": list(categories or []),
        "hard_stop": hard_stop,
        "compaction_failures": compaction,
        "tool_calls": tool_calls,
        "tool_failures": tool_failures,
        "tool_denied": tool_denied,
        "retries": retries,
        "wall_ms": wall_ms,
        "ttft_ms": ttft_ms,
        "prompt_tokens": prompt,
        "completion_tokens": completion,
        "prompt_tokens_subtotal": prompt,
        "completion_tokens_subtotal": completion,
        "prompt_coverage": prompt_coverage,
        "completion_coverage": completion_coverage,
        "baseline_rss_kb": peak_rss_kb,
        "peak_rss_kb": peak_rss_kb,
        "cpu_ms": cpu_ms,
    }


def manifest_entry(i, source_sha="b" * 64, inputs_sha="c" * 64):
    return {"id": f"tools/s-{i}", "source": f"tools/s-{i}.json", "variant": "",
            "source_sha256": source_sha, "inputs_sha256": inputs_sha}


def effective_config(model="qwen38-27b-mtp", profile="qwen38-27b-mtp", provider="local",
                     temperature=0.2, thinking="on", thinking_budget=16384,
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


def expected_manifest_for(data):
    """The independently generated expected manifest for a gate artifact."""
    if not isinstance(data, dict):
        return {}
    manifest = json.loads(json.dumps(data.get("corpus", {})))
    build = data.get("build")
    if isinstance(build, dict):
        manifest["build"] = json.loads(json.dumps(build))
        manifest["expected_revision"] = build.get("source_revision", "")
    if "effective_config" in data:
        manifest["effective_config"] = json.loads(json.dumps(data["effective_config"]))
    return manifest


def corpus_digest(entries):
    import hashlib
    canonical = json.dumps(entries, sort_keys=True, separators=(",", ":"))
    return hashlib.sha256(canonical.encode("utf-8")).hexdigest()


def corpus_manifest(entries, engine="0.8.8", binary_sha="a" * 64):
    return {
        "manifest_version": 1,
        "kind": "bench-corpus-manifest",
        "engine_version": engine,
        "binary_sha256": binary_sha,
        "corpus_sha256": corpus_digest(entries),
        "entries": entries,
    }


def artifact(engine="0.8.8", model="qwen38-27b-mtp", profile="qwen38-27b-mtp",
             score=800.0, scenarios=49, failed=(), mode="live", token_scale=1.0,
             calls=1, wall_ms=1000, ttft_ms=100, compaction=0, failure="scenario failed",
             row_score=90.0, legacy=False, attempts=None, manifest=None, build=None,
             config=None):
    rows = []
    for i in range(scenarios):
        prompt = int(100 * token_scale)
        completion = int(10 * token_scale)
        row = {
            "name": f"s-{i}", "suite": "tools", "score": row_score, "success": True,
            "prompt_tokens": prompt, "completion_tokens": completion,
            "repeat_n": 3, "repeat_scores": [row_score] * 3,
            "repeat_unmeasured": 0, "failures": [], "hard_stop": False,
            "repeat_prompt_tokens": [prompt] * 3,
            "repeat_completion_tokens": [completion] * 3,
            "tool_calls_total": calls, "tool_calls": [{}] * calls,
            "wall_ms": wall_ms, "ttft_ms": ttft_ms,
            "compaction_failures": compaction,
        }
        if i in failed:
            row["success"] = False
            row["failures"] = [failure]
        if not legacy:
            row["score_median"] = row_score
            row["score_stddev"] = 0.0
            row["id"] = f"tools/s-{i}"
            row["variant"] = ""
            row["source_sha256"] = "b" * 64
            row["inputs_sha256"] = "c" * 64
            if attempts is None:
                row["attempts"] = [
                    attempt(a + 1, score=row_score,
                            success=(i not in failed),
                            failures=[failure] if i in failed else [],
                            prompt=prompt, completion=completion,
                            tool_calls=calls, wall_ms=wall_ms, ttft_ms=ttft_ms)
                    for a in range(3)
                ]
            else:
                row["attempts"] = [dict(a) for a in attempts]
        rows.append(row)
    out = {
        "engine_version": engine,
        "mode": mode,
        "model": model,
        "profile": profile,
        "model_score": score,
        "scenarios": rows,
    }
    if not legacy:
        out["schema_version"] = 3
        out["provider"] = "local"
        if manifest is None:
            out["corpus"] = corpus_manifest([manifest_entry(i) for i in range(scenarios)],
                                            engine=engine)
        else:
            out["corpus"] = manifest
        if build is None:
            out["build"] = {
                "engine_version": engine,
                "build_date": "2026-12-01",
                "binary_sha256": "a" * 64,
                "source_revision": "e" * 40,
                "source_dirty": False,
                "source_observed": True,
                "compiled_revision": "e" * 40,
                "binary_matches_checkout": True,
                "attestation": "binary-digest",
            }
        else:
            out["build"] = build
        out["effective_config"] = (config if config is not None else
                                   effective_config(model=model, profile=profile))
    return out


class Fixture:
    def __init__(self, name):
        self.root = Path(tempfile.mkdtemp(prefix=f"bench_release_{name}_"))

    def write(self, sub, filename, data):
        # Version-name comparator directories: a real release comparator lives
        # in releases/<version>, so the gate can enforce earlier-version order.
        sub = "0.8.7" if sub == "previous" else sub
        directory = self.root / sub
        directory.mkdir(parents=True, exist_ok=True)
        (directory / filename).write_text(json.dumps(data), encoding="utf-8")
        return str(directory)

    def write_raw(self, sub, filename, text):
        sub = "0.8.7" if sub == "previous" else sub
        directory = self.root / sub
        directory.mkdir(parents=True, exist_ok=True)
        (directory / filename).write_text(text, encoding="utf-8")
        return str(directory)

    def cleanup(self):
        import shutil

        shutil.rmtree(self.root, ignore_errors=True)


class CostBands(unittest.TestCase):
    def setUp(self):
        self.f = Fixture(self.id().rsplit(".", 1)[-1])

    def tearDown(self):
        self.f.cleanup()

    def run_check(self, current, previous, **kwargs):
        current_dir = self.f.write("current", "run.json", current)
        previous_dir = self.f.write("previous", "old.json", previous)
        kwargs.setdefault(
            "expected_manifest",
            str(Path(self.f.write("current", "corpus_manifest.json",
                                  expected_manifest_for(current)))
                / "corpus_manifest.json"),
        )
        kwargs.setdefault("min_scenarios", 2)
        kwargs.setdefault("comparable_floor", 2)
        return gate.check(current_dir, "0.8.8", previous_dir=previous_dir, **kwargs)

    def test_equal_cost_passes(self):
        report = self.run_check(artifact(scenarios=3), artifact(scenarios=3))
        self.assertEqual(report.code, 0, "\n".join(report.lines))
        self.assertIn("cost 3 common", "\n".join(report.lines))

    def test_token_regression_beyond_ten_percent_fails(self):
        report = self.run_check(artifact(scenarios=3, token_scale=1.2), artifact(scenarios=3))
        self.assertEqual(report.code, 1)
        self.assertIn("tokens up", "\n".join(report.lines))

    def test_token_growth_inside_the_band_passes(self):
        report = self.run_check(artifact(scenarios=3, token_scale=1.05), artifact(scenarios=3))
        self.assertEqual(report.code, 0, "\n".join(report.lines))

    def test_tool_call_regression_beyond_ten_percent_fails(self):
        report = self.run_check(artifact(scenarios=3, calls=2), artifact(scenarios=3, calls=1))
        self.assertEqual(report.code, 1)
        self.assertIn("tool calls up", "\n".join(report.lines))

    def test_failed_scenarios_are_excluded_from_cost(self):
        previous = artifact(scenarios=3)
        current = artifact(scenarios=3)
        current["scenarios"][0]["success"] = False
        current["scenarios"][0]["failures"] = ["final answer failed scenario checks"]
        current["scenarios"][0]["prompt_tokens"] = 10**9
        current["scenarios"][0]["repeat_prompt_tokens"] = [10**9] * 3
        report = self.run_check(current, previous)
        text = "\n".join(report.lines)
        self.assertNotIn("tokens up", text)

    def test_comparable_floor_fails_closed(self):
        report = self.run_check(artifact(scenarios=3), artifact(scenarios=3), comparable_floor=4)
        self.assertEqual(report.code, 1)
        self.assertIn("comparable successful", "\n".join(report.lines))

    def test_compaction_failure_blocks(self):
        report = self.run_check(artifact(scenarios=3, compaction=1), artifact(scenarios=3))
        self.assertEqual(report.code, 1)
        self.assertIn("compaction failure", "\n".join(report.lines))

    def test_hard_stop_blocks(self):
        report = self.run_check(
            artifact(scenarios=3, failed={0}, failure="hard stop: wall budget"),
            artifact(scenarios=3),
        )
        self.assertEqual(report.code, 1)
        self.assertIn("hard stop", "\n".join(report.lines))

    def test_wall_pathology_blocks(self):
        report = self.run_check(artifact(scenarios=3, wall_ms=100000), artifact(scenarios=3))
        self.assertEqual(report.code, 1)
        self.assertIn("wall", "\n".join(report.lines))

    def test_ttft_pathology_blocks(self):
        report = self.run_check(
            artifact(scenarios=3, wall_ms=60000, ttft_ms=50000), artifact(scenarios=3)
        )
        self.assertEqual(report.code, 1)
        self.assertIn("TTFT", "\n".join(report.lines))

    def test_corpus_change_uses_the_common_score(self):
        report = self.run_check(artifact(scenarios=4, score=700), artifact(scenarios=3, score=800))
        text = "\n".join(report.lines)
        self.assertEqual(report.code, 0, text)
        self.assertIn("corpus changed", text)
        self.assertIn("common score", text)

    def test_common_score_regression_fails(self):
        report = self.run_check(
            artifact(scenarios=4, score=800, row_score=80),
            artifact(scenarios=3, score=800),
        )
        self.assertEqual(report.code, 1)
        self.assertIn("common-corpus score", "\n".join(report.lines))

    def test_no_previous_fails_closed(self):
        data = artifact(scenarios=3)
        directory = self.f.write("current", "run.json", data)
        manifest = self.f.write("current", "corpus_manifest.json", expected_manifest_for(data))
        report = gate.check(directory, "0.8.8", min_scenarios=2,
                            expected_manifest=str(Path(manifest) / "corpus_manifest.json"))
        self.assertEqual(report.code, 1, "\n".join(report.lines))
        self.assertIn("cost bands not measured", "\n".join(report.lines))


class ReleaseDecision(unittest.TestCase):
    def setUp(self):
        self.f = Fixture(self.id().rsplit(".", 1)[-1])

    def tearDown(self):
        self.f.cleanup()

    def write(self, data):
        return self.f.write_raw("0.9.0", "release_decision.json", json.dumps(data))

    def test_a_recorded_decision_can_lower_the_cost_floor(self):
        directory = self.write({"version": "0.9.0", "comparable_floor": 21,
                                "reason": "both releases measured on the free model"})
        floor, error = gate.read_release_decision(directory, "0.9.0")
        self.assertIsNone(error)
        self.assertEqual(floor, 21)

    def test_a_decision_for_another_version_is_refused(self):
        directory = self.write({"version": "1.0.0", "comparable_floor": 21,
                                "reason": "another release"})
        _, error = gate.read_release_decision(directory, "0.9.0")
        self.assertIsNotNone(error)

    def test_a_decision_without_a_reason_is_refused(self):
        directory = self.write({"version": "0.9.0", "comparable_floor": 21})
        _, error = gate.read_release_decision(directory, "0.9.0")
        self.assertIsNotNone(error)


class ReleaseGate(unittest.TestCase):
    def setUp(self):
        self.f = Fixture(self.id().rsplit(".", 1)[-1])

    def tearDown(self):
        self.f.cleanup()

    def run_check(self, results, **kwargs):
        current = self.f.write("current", "run.json", results)
        kwargs.setdefault(
            "expected_manifest",
            str(Path(self.f.write("current", "corpus_manifest.json",
                                  expected_manifest_for(results)))
                / "corpus_manifest.json"),
        )
        kwargs.setdefault("min_scenarios", 2)
        if "previous_dir" not in kwargs:
            kwargs["previous_dir"] = self.f.write("previous", "old.json", results)
        return gate.check(current, "0.8.8", **kwargs)

    def test_check_passes_for_matching_artifact(self):
        report = self.run_check(artifact(scenarios=3))
        self.assertEqual(report.code, 0, "\n".join(report.lines))
        self.assertIn("release baseline green", "\n".join(report.lines))

    def test_release_decision_is_not_loaded_as_an_artifact(self):
        directory = self.f.write("current", "run.json", artifact(scenarios=3))
        self.f.write_raw("current", "release_decision.json", json.dumps(
            {"version": "0.8.8", "comparable_floor": 2, "reason": "test"}))
        artifacts, errors = gate.load_artifacts(directory)
        self.assertEqual([name for name, _ in artifacts], ["run.json"])
        self.assertEqual(errors, [])

    def test_check_fails_when_artifact_missing(self):
        report = gate.check(str(self.f.root / "empty"), "0.8.8", min_scenarios=2)
        self.assertEqual(report.code, 1)
        text = "\n".join(report.lines)
        self.assertIn("NOT MEASURED", text)
        self.assertIn("bench/results/releases/0.8.8", text)

    def test_check_fails_on_engine_mismatch(self):
        report = self.run_check(artifact(engine="0.8.7", scenarios=3))
        self.assertEqual(report.code, 1)
        self.assertIn("engine 0.8.7", "\n".join(report.lines))

    def test_check_fails_on_model_mismatch(self):
        report = self.run_check(artifact(model="other", scenarios=3), model="expected")
        self.assertEqual(report.code, 1)
        self.assertIn("model 'other'", "\n".join(report.lines))

    def test_check_fails_on_unexpected_scenario_failure(self):
        report = self.run_check(artifact(scenarios=4, failed={1}), min_scenarios=2)
        self.assertEqual(report.code, 1)
        self.assertIn("unexpected scenario failure", "\n".join(report.lines))

    def test_check_allows_a_model_quality_failure(self):
        data = artifact(scenarios=3)
        data["scenarios"][1]["success"] = False
        data["scenarios"][1]["failures"] = ["oracle not matched: 1/2 steps"]
        report = self.run_check(data)
        self.assertEqual(report.code, 0, "\n".join(report.lines))

    def test_check_allows_template_and_budget_outcomes(self):
        # The runner emits these for model-written code and model-driven loops.
        # They are scenario results, not setup/throw/infrastructure failures:
        # classifying them as the latter made a legitimate weak model unshippable.
        outcomes = [
            "artifact failed to compile",
            "hidden tests failed",
            "artifact behavior differs from reference",
            "wall-clock budget exceeded",
            "step budget exceeded",
        ]
        data = artifact(scenarios=len(outcomes) + 1)
        for index, reason in enumerate(outcomes, start=1):
            data["scenarios"][index]["success"] = False
            data["scenarios"][index]["failures"] = [reason]
        report = self.run_check(data)
        self.assertEqual(report.code, 0, "\n".join(report.lines))

    def test_check_fails_on_regression_beyond_band(self):
        previous = self.f.write("previous", "old.json", artifact(score=850.0, scenarios=3))
        report = self.run_check(artifact(score=800.0, scenarios=3), previous_dir=previous)
        self.assertEqual(report.code, 1)
        self.assertIn("below", "\n".join(report.lines))

    def test_check_accepts_a_drop_inside_the_band(self):
        previous = self.f.write("previous", "old.json", artifact(score=802.0, scenarios=3))
        report = self.run_check(artifact(score=800.0, scenarios=3), previous_dir=previous)
        self.assertEqual(report.code, 0, "\n".join(report.lines))

    def test_check_skips_for_docs_only_tag(self):
        report = self.run_check(
            artifact(scenarios=3),
            changed_paths=["docs/spec/MISSION.md", "website/package.json", ".github/workflows/ci.yml"],
        )
        self.assertEqual(report.code, 0)
        self.assertIn("not required", "\n".join(report.lines))

    def test_unknown_path_is_engine(self):
        self.assertTrue(gate.engine_touching([]))
        self.assertTrue(gate.engine_touching(["new-area/config.json"]))
        self.assertTrue(gate.engine_touching(["completions.json"]))
        self.assertFalse(gate.engine_touching(["docs/spec/MISSION.md"]))
        self.assertFalse(gate.engine_touching(["packaging/debian/control"]))

    def test_check_fails_when_not_live(self):
        report = self.run_check(artifact(mode="hermetic", scenarios=3))
        self.assertEqual(report.code, 1)
        self.assertIn("not 'live'", "\n".join(report.lines))

    def test_check_fails_when_corpus_is_short(self):
        report = self.run_check(artifact(scenarios=2), min_scenarios=5)
        self.assertEqual(report.code, 1)
        self.assertIn("corpus floor is 5", "\n".join(report.lines))

    def test_check_fails_on_unreadable_artifact(self):
        directory = self.f.write_raw("current", "broken.json", "{ not json")
        report = gate.check(directory, "0.8.8", min_scenarios=2)
        self.assertEqual(report.code, 1)
        self.assertIn("unreadable", "\n".join(report.lines))


    def test_unmatched_model_fails_closed(self):
        previous = self.f.write("previous", "old.json", artifact(model="different"))
        report = self.run_check(artifact(scenarios=3), previous_dir=previous)
        self.assertEqual(report.code, 1)
        self.assertIn("cost bands not measured", "\n".join(report.lines))

    def test_non_object_row_is_rejected(self):
        data = artifact(scenarios=3)
        data["scenarios"][0] = None
        report = self.run_check(data)
        self.assertEqual(report.code, 1)
        self.assertIn("not an object", "\n".join(report.lines))

    def test_duplicate_identity_is_rejected(self):
        data = artifact(scenarios=3)
        data["scenarios"][1]["name"] = data["scenarios"][0]["name"]
        report = self.run_check(data)
        self.assertEqual(report.code, 1)
        self.assertIn("duplicate scenario", "\n".join(report.lines))

    def test_nonfinite_score_is_rejected(self):
        for value in (float("nan"), float("inf"), True, -1, 1001):
            with self.subTest(value=value):
                data = artifact(scenarios=3, score=value)
                self.assertEqual(self.run_check(data).code, 1)

    def test_incomplete_repeat_is_rejected(self):
        data = artifact(scenarios=3)
        data["scenarios"][0]["repeat_scores"].pop()
        report = self.run_check(data)
        self.assertEqual(report.code, 1)
        self.assertIn("repeat_scores", "\n".join(report.lines))

    def test_invalid_failure_container_is_rejected(self):
        data = artifact(scenarios=3)
        data["scenarios"][0]["failures"] = 17
        report = self.run_check(data)
        self.assertEqual(report.code, 1)
        self.assertIn("failures", "\n".join(report.lines))

    def test_missing_usage_is_not_zero(self):
        data = artifact(scenarios=3)
        row = data["scenarios"][0]
        row["repeat_prompt_tokens"].pop()
        row["repeat_completion_tokens"].pop()
        row["repeat_unmeasured"] = 1
        row["attempts"][1].update(
            prompt_tokens=None, completion_tokens=None,
            prompt_coverage="unknown", completion_coverage="unknown",
        )
        previous = self.f.write("previous", "old.json", artifact(scenarios=3))
        report = self.run_check(data, previous_dir=previous)
        text = "\n".join(report.lines)
        self.assertEqual(report.code, 1)
        self.assertIn("incomplete telemetry", text)
        self.assertIn("not claimed", text)

    def test_invalid_usage_accounting_is_rejected(self):
        data = artifact(scenarios=3)
        data["scenarios"][0]["repeat_unmeasured"] = 1
        report = self.run_check(data)
        self.assertEqual(report.code, 1)
        self.assertIn("usage accounting", "\n".join(report.lines))

    def test_explicit_hard_stop_is_rejected(self):
        data = artifact(scenarios=3)
        data["scenarios"][0]["hard_stop"] = True
        report = self.run_check(data)
        self.assertEqual(report.code, 1)
        self.assertIn("hard stop", "\n".join(report.lines))

    def test_malformed_previous_is_rejected(self):
        previous = artifact(scenarios=3)
        previous["scenarios"][0]["repeat_scores"] = []
        path = self.f.write("previous", "old.json", previous)
        report = self.run_check(artifact(scenarios=3), previous_dir=path)
        self.assertEqual(report.code, 1)
        self.assertIn("repeat_scores", "\n".join(report.lines))

    def test_discover_previous_picks_the_highest_earlier_release(self):
        for version in ("0.8.8", "0.8.9", "0.9.0", "0.10.0"):
            self.f.write(f"releases/{version}", "run.json", {"model_score": 1})
        (self.f.root / "releases" / "not-a-version").mkdir()
        self.assertEqual(
            Path(gate.discover_previous(str(self.f.root / "releases/0.9.0"))).name, "0.8.9"
        )
        self.assertEqual(
            Path(gate.discover_previous(str(self.f.root / "releases/0.8.9"))).name, "0.8.8"
        )
        self.assertIsNone(gate.discover_previous(str(self.f.root / "releases/0.8.8")))
        self.assertIsNone(gate.discover_previous(str(self.f.root / "elsewhere")))

    def test_corpus_counts_only_real_scenarios(self):
        corpus = self.f.root / "corpus" / "suite"
        corpus.mkdir(parents=True)
        (corpus / "one.json").write_text(json.dumps({"name": "one", "prompt": "p"}))
        (corpus / "two.json").write_text(json.dumps({"name": "two", "prompt": "p"}))
        (corpus / "not-a-scenario.json").write_text(json.dumps({"note": "x"}))
        (corpus / "probe.json").write_text(
            json.dumps({"name": "probe", "prompt": "p", "hermetic_only": True})
        )
        (corpus / "e2e.json").write_text(
            json.dumps({"name": "e2e", "prompt": "p", "suite": "e2e"})
        )
        (corpus / "repo-long.json").write_text(
            json.dumps({"name": "repo-long", "prompt": "p", "suite": "repo-long"})
        )
        self.assertEqual(gate.corpus_count(str(self.f.root / "corpus")), 2)


class AttemptEvidence(unittest.TestCase):
    """Strict schema-3 evidence: a median pass cannot launder a bad attempt."""

    def setUp(self):
        self.f = Fixture(self.id().rsplit(".", 1)[-1])

    def tearDown(self):
        self.f.cleanup()

    def run_check(self, current, previous=None, **kwargs):
        current_dir = self.f.write("current", "run.json", current)
        kwargs.setdefault(
            "expected_manifest",
            str(Path(self.f.write("current", "corpus_manifest.json",
                                  expected_manifest_for(current))) / "corpus_manifest.json"),
        )
        kwargs.setdefault("min_scenarios", 2)
        kwargs.setdefault("comparable_floor", 2)
        if previous is not None:
            kwargs["previous_dir"] = self.f.write("previous", "old.json", previous)
        return gate.check(current_dir, "0.8.8", **kwargs)

    def test_legacy_artifact_is_not_release_evidence(self):
        data = artifact(legacy=True, scenarios=3)
        report = self.run_check(data, artifact(legacy=True, scenarios=3))
        text = "\n".join(report.lines)
        self.assertEqual(report.code, 1)
        self.assertIn("legacy", text.lower())
        self.assertIn("not", text.lower())

    def test_missing_attempt_is_rejected(self):
        data = artifact(scenarios=3)
        data["scenarios"][0]["attempts"].pop()
        report = self.run_check(data, artifact(scenarios=3))
        self.assertEqual(report.code, 1)
        self.assertIn("attempt", "\n".join(report.lines).lower())

    def test_duplicate_and_out_of_order_ordinals_are_rejected(self):
        for mutate in (lambda attempts: attempts[1].__setitem__("ordinal", 1),
                       lambda attempts: attempts[0].__setitem__("ordinal", 2)):
            with self.subTest():
                data = artifact(scenarios=3)
                mutate(data["scenarios"][0]["attempts"])
                report = self.run_check(data, artifact(scenarios=3))
                self.assertEqual(report.code, 1)
                self.assertIn("ordinal", "\n".join(report.lines).lower())

    def test_nonfinite_and_out_of_range_attempt_scores_are_rejected(self):
        for value in (float("nan"), float("inf"), -1, 101, True, "90"):
            with self.subTest(value=value):
                data = artifact(scenarios=3)
                data["scenarios"][0]["attempts"][1]["score"] = value
                self.assertEqual(self.run_check(data, artifact(scenarios=3)).code, 1)

    def test_negative_counter_and_bad_timing_are_rejected(self):
        for key, value in (("tool_calls", -1), ("compaction_failures", -1),
                           ("wall_ms", -5), ("ttft_ms", -2)):
            with self.subTest(key=key):
                data = artifact(scenarios=3)
                data["scenarios"][0]["attempts"][1][key] = value
                self.assertEqual(self.run_check(data, artifact(scenarios=3)).code, 1)

    def test_hidden_infrastructure_failure_in_nonmedian_attempt_blocks(self):
        for key, value in (("hard_stop", True), ("compaction_failures", 1),
                           ("failure_categories", ["invalid_score"])):
            with self.subTest(key=key):
                data = artifact(scenarios=3)
                data["scenarios"][0]["attempts"][2][key] = value
                report = self.run_check(data, artifact(scenarios=3))
                text = "\n".join(report.lines)
                self.assertEqual(report.code, 1, text)
                self.assertTrue(any(word in text.lower() for word in
                                    ("hard stop", "compaction", "invalid")))

    def test_tool_recovery_is_model_quality_not_infrastructure(self):
        data = artifact(scenarios=3)
        data["scenarios"][0]["attempts"][2].update({
            "success": False,
            "failures": ["oracle not matched: 1/2 steps"],
            "failure_categories": ["error", "tool_denied"],
        })
        report = self.run_check(data, artifact(scenarios=3))
        self.assertEqual(report.code, 0, "\n".join(report.lines))

    def test_mismatched_median_and_repeat_scores_are_rejected(self):
        for mutate in (lambda row: row.update(score_median=80.0),
                       lambda row: row["repeat_scores"].__setitem__(1, 80.0)):
            with self.subTest():
                data = artifact(scenarios=3)
                mutate(data["scenarios"][0])
                report = self.run_check(data, artifact(scenarios=3))
                self.assertEqual(report.code, 1)
                self.assertTrue(any(word in "\n".join(report.lines).lower() for word in
                                    ("median", "repeat_scores", "attempt")))

    def test_incomplete_usage_blocks_a_cost_claim(self):
        current = artifact(scenarios=3)
        attempt_row = current["scenarios"][0]["attempts"][1]
        attempt_row.update(prompt_tokens=None, completion_tokens=None,
                           prompt_coverage="partial", completion_coverage="unknown",
                           completion_tokens_subtotal=7)
        current["scenarios"][0]["repeat_prompt_tokens"].pop(1)
        current["scenarios"][0]["repeat_completion_tokens"].pop(1)
        current["scenarios"][0]["repeat_unmeasured"] = 1
        report = self.run_check(current, artifact(scenarios=3))
        text = "\n".join(report.lines)
        self.assertEqual(report.code, 1)
        self.assertIn("incomplete", text.lower())

    def test_all_attempt_spend_and_missingness_is_reported(self):
        report = self.run_check(artifact(scenarios=3), artifact(scenarios=3))
        text = "\n".join(report.lines)
        self.assertEqual(report.code, 0, text)
        self.assertIn("all-attempt", text)
        self.assertIn("incomplete", text)

    def test_same_future_and_malformed_comparators_are_rejected(self):
        for name, version in (("same", "0.8.8"), ("future", "0.9.0"),
                              ("malformed", "not-a-version")):
            with self.subTest(name=name):
                directory = self.f.write(f"releases/{version}", "old.json", artifact(scenarios=3))
                report = gate.check(
                    str(self.f.root / "releases/0.8.8"), "0.8.8",
                    previous_dir=directory, min_scenarios=2, comparable_floor=2,
                )
                text = "\n".join(report.lines)
                self.assertEqual(report.code, 1)
                self.assertIn("comparator", text.lower())

    def test_ambiguous_comparator_is_rejected(self):
        previous = artifact(scenarios=3)
        previous["scenarios"].append(dict(previous["scenarios"][0]))
        directory = self.f.write("previous", "old.json", previous)
        report = self.run_check(artifact(scenarios=3), previous)
        text = "\n".join(report.lines)
        self.assertEqual(report.code, 1)
        self.assertIn("ambiguous", text.lower())

    def test_legacy_comparator_cannot_qualify_a_full_release(self):
        report = self.run_check(artifact(scenarios=3), artifact(legacy=True, scenarios=3))
        text = "\n".join(report.lines)
        self.assertEqual(report.code, 1)
        self.assertIn("legacy", text.lower())
        self.assertIn("non-claim", text.lower())


class CorpusProvenance(unittest.TestCase):
    """Exact corpus identity and build provenance are release evidence."""

    def setUp(self):
        self.f = Fixture(self.id().rsplit(".", 1)[-1])

    def tearDown(self):
        self.f.cleanup()

    def check(self, current, previous=None, **kwargs):
        current_dir = self.f.write("current", "run.json", current)
        kwargs.setdefault("min_scenarios", 2)
        kwargs.setdefault("comparable_floor", 2)
        if previous is not None:
            kwargs["previous_dir"] = self.f.write("previous", "old.json", previous)
        return gate.check(current_dir, "0.8.8", **kwargs)

    def expected(self, current, mutate=None):
        manifest = expected_manifest_for(current)
        if mutate:
            mutate(manifest)
        return str(Path(self.f.write("expected", "corpus_manifest.json", manifest))
                   / "corpus_manifest.json")

    def test_exact_manifest_passes(self):
        data = artifact(scenarios=3)
        report = self.check(data, artifact(scenarios=3), expected_manifest=self.expected(data))
        self.assertEqual(report.code, 0, "\n".join(report.lines))

    def test_equal_count_wrong_id_fails(self):
        data = artifact(scenarios=3)
        data["scenarios"][0]["id"] = "tools/substituted"
        report = self.check(data, artifact(scenarios=3), expected_manifest=self.expected(data))
        self.assertEqual(report.code, 1)
        self.assertIn("identity", "\n".join(report.lines).lower())

    def test_missing_and_extra_scenarios_fail(self):
        data = artifact(scenarios=3)
        missing = artifact(scenarios=3)
        missing["scenarios"].pop()
        missing["corpus"] = corpus_manifest([manifest_entry(i) for i in range(2)])
        report = self.check(missing, artifact(scenarios=3), expected_manifest=self.expected(data))
        self.assertEqual(report.code, 1)

        extra = artifact(scenarios=3)
        extra["scenarios"].append(dict(extra["scenarios"][0], id="tools/extra"))
        report = self.check(extra, artifact(scenarios=3), expected_manifest=self.expected(data))
        self.assertEqual(report.code, 1)

    def test_duplicate_row_identity_fails(self):
        data = artifact(scenarios=3)
        data["scenarios"][1]["id"] = data["scenarios"][0]["id"]
        report = self.check(data, artifact(scenarios=3), expected_manifest=self.expected(data))
        self.assertEqual(report.code, 1)
        self.assertIn("duplicate", "\n".join(report.lines).lower())

    def test_changed_input_digest_fails(self):
        data = artifact(scenarios=3)
        data["scenarios"][0]["inputs_sha256"] = "f" * 64
        report = self.check(data, artifact(scenarios=3), expected_manifest=self.expected(data))
        self.assertEqual(report.code, 1)
        self.assertIn("input", "\n".join(report.lines).lower())

    def test_missing_expected_manifest_fails(self):
        data = artifact(scenarios=3)
        report = self.check(data, artifact(scenarios=3))
        self.assertEqual(report.code, 1)
        self.assertIn("expected corpus manifest", "\n".join(report.lines).lower())

    def test_manifest_binary_digest_mismatch_fails(self):
        data = artifact(scenarios=3)
        expected = self.expected(data)
        data["build"]["binary_sha256"] = "9" * 64
        report = self.check(data, artifact(scenarios=3), expected_manifest=expected)
        self.assertEqual(report.code, 1)
        self.assertIn("binary", "\n".join(report.lines).lower())

    def test_dirty_or_unobserved_build_fails(self):
        for key, value in (("source_dirty", True), ("source_observed", False),
                           ("attestation", "none")):
            with self.subTest(key=key):
                data = artifact(scenarios=3)
                data["build"][key] = value
                report = self.check(data, artifact(scenarios=3),
                                    expected_manifest=self.expected(data))
                self.assertEqual(report.code, 1)

    def test_endpoint_with_credentials_or_query_fails(self):
        for base in ("https://user:pass@host/v1", "https://host/v1?api_key=secret",
                     "https://host/v1#token"):
            with self.subTest(api_base=base):
                data = artifact(scenarios=3)
                data["api_base"] = base
                report = self.check(data, expected_manifest=self.expected(data))
                self.assertEqual(report.code, 1)
                self.assertIn("api_base", "\n".join(report.lines))

    def test_public_endpoint_passes(self):
        data = artifact(scenarios=3)
        data["api_base"] = "https://gateway.example/v1"
        report = self.check(data, expected_manifest=self.expected(data),
                            initial_baseline=True)
        self.assertEqual(report.code, 0, "\n".join(report.lines))

    def test_initial_baseline_is_an_explicit_nonclaim(self):
        data = artifact(scenarios=3)
        without = self.check(data, expected_manifest=self.expected(data))
        self.assertEqual(without.code, 1)
        with_flag = self.check(data, expected_manifest=self.expected(data),
                               initial_baseline=True)
        text = "\n".join(with_flag.lines)
        self.assertEqual(with_flag.code, 0, text)
        self.assertIn("initial baseline", text.lower())
        self.assertIn("non-regression", text.lower())

    def test_comparator_matches_input_identity(self):
        previous = artifact(scenarios=3)
        current = artifact(scenarios=3)
        current["scenarios"][0]["inputs_sha256"] = "f" * 64
        current["corpus"] = corpus_manifest([
            manifest_entry(0, inputs_sha="f" * 64), manifest_entry(1), manifest_entry(2)
        ])
        report = self.check(current, previous, expected_manifest=self.expected(current))
        text = "\n".join(report.lines).lower()
        self.assertEqual(report.code, 0, text)
        self.assertIn("changed input", text)
        self.assertIn("excluded", text)

    def test_legacy_artifact_without_manifest_is_not_evidence(self):
        data = artifact(legacy=True, scenarios=3)
        report = self.check(data, artifact(legacy=True, scenarios=3))
        self.assertEqual(report.code, 1)
        self.assertIn("legacy", "\n".join(report.lines).lower())


class EffectiveConfigBinding(unittest.TestCase):
    """The artifact's effective non-secret config is bound to the expected manifest."""

    def setUp(self):
        self.f = Fixture(self.id().rsplit(".", 1)[-1])

    def tearDown(self):
        self.f.cleanup()

    def run_check(self, data, expected=None, **kwargs):
        current = self.f.write("current", "run.json", data)
        if expected is None:
            expected = expected_manifest_for(data)
        manifest = str(Path(self.f.write("expected", "corpus_manifest.json", expected))
                       / "corpus_manifest.json")
        kwargs.setdefault("min_scenarios", 2)
        kwargs.setdefault("comparable_floor", 2)
        kwargs.setdefault("initial_baseline", True)
        return gate.check(current, "0.8.8", expected_manifest=manifest, **kwargs)

    def test_missing_effective_config_is_rejected(self):
        data = artifact(scenarios=3)
        data.pop("effective_config")
        report = self.run_check(data)
        self.assertEqual(report.code, 1)
        self.assertIn("effective config", "\n".join(report.lines).lower())

    def test_effective_config_must_match_the_expected_manifest(self):
        mutations = {
            "provider": lambda c: c.__setitem__("provider", "cloud"),
            "model": lambda c: c.__setitem__("model", "other-model"),
            "profile": lambda c: c.__setitem__("profile", "other-profile"),
            "temperature": lambda c: c["parameters"].__setitem__("temperature", 0.9),
            "thinking": lambda c: c["parameters"].__setitem__("thinking", "off"),
            "thinking_budget": lambda c: c["parameters"].__setitem__("thinking_budget", 8192),
            "reasoning_effort": lambda c: c["parameters"].__setitem__("reasoning_effort", "high"),
            "task_policy": lambda c: c["parameters"].__setitem__("task_policy", "join 1ms"),
        }
        for name, mutate in mutations.items():
            with self.subTest(field=name):
                data = artifact(scenarios=3)
                mutate(data["effective_config"])
                expected = expected_manifest_for(artifact(scenarios=3))
                report = self.run_check(data, expected)
                text = "\n".join(report.lines).lower()
                self.assertEqual(report.code, 1, text)
                self.assertIn("effective config", text)

    def test_effective_config_shape_is_strict(self):
        mutations = [
            lambda c: c.pop("provider"),
            lambda c: c.__setitem__("provider", ""),
            lambda c: c.__setitem__("provider", 7),
            lambda c: c.__setitem__("model", ""),
            lambda c: c.__setitem__("profile", 3),
            lambda c: c.__setitem__("parameters", []),
            lambda c: c["parameters"].pop("thinking"),
            lambda c: c["parameters"].__setitem__("temperature", True),
            lambda c: c["parameters"].__setitem__("temperature", -1),
            lambda c: c["parameters"].__setitem__("thinking", "maybe"),
            lambda c: c["parameters"].__setitem__("thinking_budget", 0),
            lambda c: c["parameters"].__setitem__("thinking_budget", -1),
            lambda c: c["parameters"].__setitem__("thinking_budget", True),
            lambda c: c["parameters"].__setitem__("reasoning_effort", ""),
            lambda c: c["parameters"].__setitem__("task_policy", 4),
            lambda c: c["parameters"].__setitem__("extra", "x"),
            lambda c: c.__setitem__("extra", "x"),
        ]
        for index, mutate in enumerate(mutations):
            with self.subTest(index=index):
                data = artifact(scenarios=3)
                mutate(data["effective_config"])
                report = self.run_check(data, expected_manifest_for(data))
                text = "\n".join(report.lines).lower()
                self.assertEqual(report.code, 1, text)
                self.assertIn("effective config", text)

    def test_unset_thinking_budget_is_null_not_zero_and_matches(self):
        data = artifact(scenarios=3, config=effective_config(thinking_budget=None))
        report = self.run_check(data)
        self.assertEqual(report.code, 0, "\n".join(report.lines))

    def test_secret_bearing_fields_are_refused(self):
        data = artifact(scenarios=3)
        data["effective_config"]["api_key"] = "sk-secret"
        report = self.run_check(data, expected_manifest_for(artifact(scenarios=3)))
        self.assertEqual(report.code, 1)
        self.assertIn("secret", "\n".join(report.lines).lower())

        data = artifact(scenarios=3)
        data["effective_config"]["parameters"]["token"] = "sk-secret"
        report = self.run_check(data, expected_manifest_for(artifact(scenarios=3)))
        self.assertEqual(report.code, 1)
        self.assertIn("secret", "\n".join(report.lines).lower())

        data = artifact(scenarios=3)
        data["effective_config"]["api_base"] = "https://gateway.example/v1"
        report = self.run_check(data, expected_manifest_for(artifact(scenarios=3)))
        self.assertEqual(report.code, 1)

        data = artifact(scenarios=3)
        data["api_key"] = "sk-secret"
        report = self.run_check(data, expected_manifest_for(data))
        self.assertEqual(report.code, 1)
        self.assertIn("secret", "\n".join(report.lines).lower())

    def test_expected_manifest_secret_field_is_refused(self):
        data = artifact(scenarios=3)
        expected = expected_manifest_for(data)
        expected["effective_config"]["api_key"] = "sk-secret"
        report = self.run_check(data, expected)
        self.assertEqual(report.code, 1)
        self.assertIn("secret", "\n".join(report.lines).lower())

    def test_flat_identity_must_agree_with_effective_config(self):
        data = artifact(scenarios=3)
        data["model"] = "other-model"
        report = self.run_check(data, expected_manifest_for(artifact(scenarios=3)))
        self.assertEqual(report.code, 1)
        self.assertIn("effective config", "\n".join(report.lines).lower())


class ExpectedManifestProvenance(unittest.TestCase):
    """The expected manifest binds build identity, not just the corpus."""

    def setUp(self):
        self.f = Fixture(self.id().rsplit(".", 1)[-1])

    def tearDown(self):
        self.f.cleanup()

    def run_check(self, data, expected=None, **kwargs):
        current = self.f.write("current", "run.json", data)
        if expected is None:
            expected = expected_manifest_for(data)
        manifest = str(Path(self.f.write("expected", "corpus_manifest.json", expected))
                       / "corpus_manifest.json")
        kwargs.setdefault("min_scenarios", 2)
        kwargs.setdefault("comparable_floor", 2)
        kwargs.setdefault("initial_baseline", True)
        return gate.check(current, "0.8.8", expected_manifest=manifest, **kwargs)

    def test_stale_binary_built_from_another_revision_is_rejected(self):
        data = artifact(scenarios=3)
        data["build"]["compiled_revision"] = "f" * 40
        data["build"]["binary_matches_checkout"] = False
        report = self.run_check(data, expected_manifest_for(data))
        text = "\n".join(report.lines).lower()
        self.assertEqual(report.code, 1, text)
        self.assertIn("compiled", text)

    def test_binary_matches_checkout_must_be_true(self):
        data = artifact(scenarios=3)
        data["build"]["binary_matches_checkout"] = False
        report = self.run_check(data, expected_manifest_for(data))
        self.assertEqual(report.code, 1)
        self.assertIn("binary", "\n".join(report.lines).lower())

    def test_malformed_source_or_compiled_revision_is_rejected(self):
        for key, value in (("source_revision", ""), ("source_revision", "abc"),
                           ("source_revision", "e" * 39), ("compiled_revision", ""),
                           ("compiled_revision", "not-a-revision")):
            with self.subTest(key=key, value=value):
                data = artifact(scenarios=3)
                data["build"][key] = value
                report = self.run_check(data, expected_manifest_for(data))
                self.assertEqual(report.code, 1)

    def test_expected_revision_mismatch_is_rejected(self):
        data = artifact(scenarios=3)
        expected = expected_manifest_for(data)
        expected["expected_revision"] = "f" * 40
        expected["build"]["source_revision"] = "f" * 40
        expected["build"]["compiled_revision"] = "f" * 40
        report = self.run_check(data, expected)
        text = "\n".join(report.lines).lower()
        self.assertEqual(report.code, 1, text)
        self.assertIn("revision", text)

    def test_cli_expected_revision_mismatch_is_rejected(self):
        data = artifact(scenarios=3)
        report = self.run_check(data, expected_revision="f" * 40)
        text = "\n".join(report.lines).lower()
        self.assertEqual(report.code, 1, text)
        self.assertIn("revision", text)

    def test_expected_manifest_requires_build_revision_and_effective_config(self):
        for key in ("build", "expected_revision", "effective_config"):
            with self.subTest(key=key):
                data = artifact(scenarios=3)
                expected = expected_manifest_for(data)
                expected.pop(key)
                report = self.run_check(data, expected)
                self.assertEqual(report.code, 1)

    def test_expected_manifest_build_must_be_clean_and_match(self):
        mutations = [
            lambda b: b.__setitem__("source_dirty", True),
            lambda b: b.__setitem__("source_observed", False),
            lambda b: b.__setitem__("attestation", "none"),
            lambda b: b.__setitem__("compiled_revision", "f" * 40),
            lambda b: b.__setitem__("binary_matches_checkout", False),
            lambda b: b.__setitem__("binary_sha256", "f" * 64),
            lambda b: b.__setitem__("engine_version", "0.8.7"),
        ]
        for index, mutate in enumerate(mutations):
            with self.subTest(index=index):
                data = artifact(scenarios=3)
                expected = expected_manifest_for(data)
                mutate(expected["build"])
                report = self.run_check(data, expected)
                self.assertEqual(report.code, 1, "\n".join(report.lines))


class ReleaseWorkflowEnforcement(unittest.TestCase):
    """The policy is enforced by the checked-in workflow and Makefile, not only CLI."""

    def test_makefile_forwards_initial_baseline_to_the_gate_not_the_generator(self):
        path = Path(REPO_ROOT) / "Makefile.in"
        lines = path.read_text(encoding="utf-8").splitlines()

        def recipe(target):
            out = []
            inside = False
            for line in lines:
                if line.startswith(target + ":"):
                    inside = True
                    continue
                if inside:
                    if line.startswith("\t"):
                        out.append(line)
                    elif line.strip() == "" or line.startswith("#"):
                        continue
                    else:
                        break
            return "\n".join(out)

        release_recipe = recipe("bench-release-check")
        self.assertIn("bench_release_check.py", release_recipe)
        self.assertIn("--initial-baseline", release_recipe)
        self.assertIn("$(if $(BENCH_INITIAL_BASELINE)", release_recipe)
        manifest_recipe = recipe("bench-expected-manifest")
        self.assertIn("bench_expected_manifest.py", manifest_recipe)
        self.assertNotIn("--initial-baseline", manifest_recipe)

    def test_release_workflow_invokes_the_fail_closed_gate(self):
        text = (Path(REPO_ROOT) / ".github" / "workflows" / "release.yml").read_text(
            encoding="utf-8"
        )
        self.assertIn("make bench-release-check", text)
        self.assertIn("CHANGED_PATHS=/tmp/release-changed.txt", text)
        self.assertIn('args+=("BENCH_INITIAL_BASELINE=1")', text)
        self.assertIn('if [[ "${{ inputs.initial_baseline }}" == "true" ]]', text)
        self.assertRegex(text, r"initial_baseline:\n(?:.*\n){0,4}\s+default: false")

    def test_gate_main_defaults_the_expected_manifest_beside_the_artifact(self):
        import contextlib
        import io

        root = self.f.root
        (root / "version.txt").write_text("0.8.8\n", encoding="utf-8")
        release_dir = root / "bench" / "results" / "releases" / "0.8.8"
        release_dir.mkdir(parents=True)
        data = artifact(scenarios=3)
        (release_dir / "run.json").write_text(json.dumps(data), encoding="utf-8")
        manifest = release_dir / "corpus_manifest.json"
        manifest.write_text(json.dumps(expected_manifest_for(data)), encoding="utf-8")
        argv = ["--root", str(root), "--min-scenarios", "2", "--comparable-floor", "0",
                "--initial-baseline"]
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = gate.main(argv)
        self.assertEqual(code, 0, out.getvalue())

        manifest.unlink()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = gate.main(argv)
        self.assertEqual(code, 1, out.getvalue())
        self.assertIn("expected corpus manifest", out.getvalue().lower())

    def setUp(self):
        self.f = Fixture(self.id().rsplit(".", 1)[-1])

    def tearDown(self):
        self.f.cleanup()


if __name__ == "__main__":
    unittest.main()
