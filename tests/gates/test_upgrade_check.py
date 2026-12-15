"""Hermetic contract tests for tools/upgrade_check.py.

The release check drives a downloaded 0.8.9 TUI and the candidate on a pty;
CI does not check out the previous artifact. These tests drive the same
orchestration with scripted fake old/new executables, a scratch XDG tree and a
loopback endpoint, pinning the upgrade, rollback, fallback, cleanup and
failure-diagnostic paths without a download or a real binary.
"""

import io
import json
import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

from harness import REPO_ROOT, load

upgrade = load("upgrade_check")
TOOL = os.path.join(REPO_ROOT, "tools", "upgrade_check.py")
FIXTURE = os.path.join(REPO_ROOT, "tests", "fixtures", "fake_upgrade_tui.py")


def write_script(path, body):
    path.write_text("#!/bin/sh\n" + body, encoding="utf-8")
    path.chmod(0o755)
    return path


class CheckContract(unittest.TestCase):
    def test_text_of_strips_ansi_and_carriage_returns(self):
        raw = "\x1b[31m❯\x1b[0m\r\nhello\r\n".encode("utf-8")
        self.assertEqual(upgrade.text_of(raw), "❯\nhello\n")

    def test_check_records_failures_and_prints_detail(self):
        check = upgrade.Check()
        out = io.StringIO()
        with redirect_stdout(out):
            check.ok("good", True)
            check.ok("bad", False, "why")
        self.assertEqual(check.failures, ["bad"])
        self.assertIn("ok  good", out.getvalue())
        self.assertIn("FAIL  bad: why", out.getvalue())

    def test_fail_records_an_abort_without_a_condition(self):
        check = upgrade.Check()
        out = io.StringIO()
        with redirect_stdout(out):
            check.fail("aborted")
        self.assertEqual(check.failures, ["aborted"])
        self.assertIn("FAIL  aborted", out.getvalue())


class EndpointContract(unittest.TestCase):
    def answer(self, messages):
        request = json.dumps({"messages": messages})
        reply = upgrade.Endpoint.answer(request)
        return reply["choices"][0]["message"]

    def test_a_prompt_after_history_gets_its_own_tool_call(self):
        message = self.answer([
            {"role": "user", "content": "Change note.txt from one to two. UPGRADE-OLD"},
            {"role": "assistant", "content": "UPGRADE-OLD-DONE"},
            {"role": "user", "content": "Could not edit. UPGRADE-CHECKPOINT"},
            {"role": "user", "content": "Change note.txt from three to four. UPGRADE-ROLLBACK"},
        ])
        self.assertEqual(message["tool_calls"][0]["function"]["name"], "write")
        args = json.loads(message["tool_calls"][0]["function"]["arguments"])
        self.assertEqual(args["edits"], [{"old": "three", "new": "four"}])

    def test_a_tool_result_after_history_gets_the_latest_done_marker(self):
        message = self.answer([
            {"role": "user", "content": "Change note.txt from two to three. UPGRADE-CHECKPOINT"},
            {"role": "assistant", "content": None},
            {"role": "user", "content": "Change note.txt from three to four. UPGRADE-ROLLBACK"},
            {"role": "assistant", "content": None},
            {"role": "tool", "content": "ok"},
        ])
        self.assertEqual(message["content"], "UPGRADE-ROLLBACK-DONE")

    def test_the_new_prompt_carries_the_old_context_marker(self):
        message = self.answer([
            {"role": "user", "content": "Change note.txt from one to two. UPGRADE-OLD"},
            {"role": "user", "content": "What did I change? UPGRADE-NEW"},
        ])
        self.assertEqual(message["content"], "UPGRADE-CONTEXT-CARRIED")


class Preflight(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.good_old = write_script(self.root / "old", 'echo "amber 0.8.9"\n')
        self.good_new = write_script(self.root / "new", 'echo "amber 0.9.0"\n')

    def test_good_binaries_pass_preflight(self):
        self.assertEqual(upgrade.preflight_problem(str(self.good_old),
                                                   str(self.good_new)), "")

    def test_a_missing_binary_is_named(self):
        problem = upgrade.preflight_problem(str(self.root / "absent"),
                                            str(self.good_new))
        self.assertIn("not a file", problem)

    def test_a_non_executable_binary_is_refused(self):
        plain = self.root / "plain"
        plain.write_text("#!/bin/sh\n", encoding="utf-8")
        problem = upgrade.preflight_problem(str(plain), str(self.good_new))
        self.assertIn("not executable", problem)

    def test_wrong_versions_are_refused(self):
        wrong_old = write_script(self.root / "old-082", 'echo "amber 0.8.2"\n')
        wrong_new = write_script(self.root / "new-090rc", 'echo "amber 0.9.0-rc.1"\n')
        problem = upgrade.preflight_problem(str(wrong_old), str(self.good_new))
        self.assertIn("0.8.9", problem)
        self.assertIn("0.8.2", problem)
        self.assertEqual(upgrade.preflight_problem(str(self.good_old),
                                                   str(wrong_new)), "")


class FakeBinaries(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.tmpdir = self.root / "tmp"
        self.tmpdir.mkdir()
        self.old = self.wrapper("old-amber", "old")
        self.new = self.wrapper("new-amber", "new")

    def wrapper(self, name, role):
        path = self.root / name
        command = (f"exec {shlex.quote(sys.executable)} {shlex.quote(FIXTURE)} "
                   f"{role} \"$@\"\n")
        return write_script(path, command)

    def run_cli(self, *extra, fault=None, old=None, new=None, timeout=120):
        env = os.environ.copy()
        env["TMPDIR"] = str(self.tmpdir)
        env.pop("AMBER_UPGRADE_FAKE_FAULT", None)
        if fault:
            env["AMBER_UPGRADE_FAKE_FAULT"] = fault
        return subprocess.run(
            [sys.executable, TOOL, "--old", str(old or self.old),
             "--new", str(new or self.new), *extra],
            capture_output=True, text=True, env=env, timeout=timeout,
        )

    def test_full_upgrade_and_rollback_pass_and_clean_up(self):
        result = self.run_cli()
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertIn("upgrade-check: passed", result.stdout)
        for line in (
            "the 0.8.9 turn completed",
            "the 0.8.9 plugin state was written",
            "the 0.8.9 session was saved",
            "the old session carried its context",
            "the connection migrated to profiles/default.json",
            "the migrated key is masked in the transcript",
            "the profile file is private",
            "the profiles directory is private",
            "the project profile pin applied",
            "the checkpoint ref exists",
            "the checkpoint survives a restart",
            "the old plugin state survives",
            "the 0.8.9 rollback turn completed",
            "the rollback turn changed the workspace",
            "profiles/default.json survived the rollback",
            "the profiles directory stayed private",
            "the project profile pin survived the rollback",
            "the old plugin state survived the rollback",
            "the checkpoint ref survived the rollback",
            "the user HEAD did not move during rollback",
            "the 0.9.0 candidate restarted after rollback",
            "the profile pin still applies after rollback",
            "the checkpoint is still listed after rollback",
            "the old plugin state is still off after rollback",
            "a missing config falls back with a warning",
            "the fallback config was written",
            "a legacy value warns and falls back",
        ):
            self.assertIn(f"  ok  {line}", result.stdout)
        self.assertNotIn("scratch kept at", result.stdout)
        self.assertEqual(list(self.tmpdir.iterdir()), [])

    def test_rollback_state_loss_fails_and_keeps_the_scratch(self):
        result = self.run_cli(fault="rollback-drops-profile")
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 1, output)
        self.assertIn("FAIL  profiles/default.json survived the rollback", result.stdout)
        self.assertIn("upgrade-check: FAILED", result.stdout)
        self.assertIn("scratch kept at", result.stdout)

    def test_an_aborted_tui_is_a_clean_failure_with_the_output(self):
        result = self.run_cli(fault="old-crash", timeout=30)
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 1, output)
        self.assertIn("fake old binary crashed before startup", output)
        self.assertIn("FAIL  the upgrade check aborted", result.stdout)
        self.assertIn("upgrade-check: FAILED", result.stdout)
        self.assertNotIn("Traceback", result.stderr)
        self.assertIn("scratch kept at", result.stdout)

    def test_missing_and_non_executable_binaries_exit_two(self):
        missing = self.root / "absent"
        result = self.run_cli(old=missing)
        self.assertEqual(result.returncode, 2)
        self.assertIn("not a file", result.stderr)
        plain = self.root / "not-executable"
        plain.write_text("#!/bin/sh\n", encoding="utf-8")
        result = self.run_cli(new=plain)
        self.assertEqual(result.returncode, 2)
        self.assertIn("not executable", result.stderr)

    def test_version_mismatch_exits_two_before_scratch_work(self):
        wrong = self.root / "old-wrong-version"
        write_script(wrong, 'echo "amber 0.8.2"\n')
        result = self.run_cli(old=wrong, timeout=15)
        self.assertEqual(result.returncode, 2)
        self.assertIn("expected 0.8.9", result.stderr)
        self.assertEqual(list(self.tmpdir.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
