"""The merge train's refresh path: approve the PR-attached CI run, don't duplicate it.

A branch update made with GITHUB_TOKEN creates a `pull_request` CI run that
GitHub holds at `action_required`; approving it attaches the real check runs to
the PR. A `workflow_dispatch` run finishes green but does not satisfy PR branch
protection. These tests pin both the pure run selection and the shell flow with
a fake `gh`.
"""

import contextlib
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from harness import REPO_ROOT, load

merge_train = load("merge_train")
SCRIPT = Path(REPO_ROOT) / "tools" / "merge_train_refresh.sh"
REPO = "jtrefon/amber"
SHA = "abc123def456"


def make_run(
    run_id=42,
    *,
    sha=SHA,
    event="pull_request",
    status="completed",
    conclusion="action_required",
    branch="feat/x",
    repository=REPO,
    head_repository=None,
):
    return {
        "id": run_id,
        "head_sha": sha,
        "event": event,
        "status": status,
        "conclusion": conclusion,
        "head_branch": branch,
        "repository": {"full_name": repository},
        "head_repository": {
            "full_name": repository if head_repository is None else head_repository
        },
    }


def payload(*runs):
    return {"total_count": len(runs), "workflow_runs": list(runs)}


class Selection(unittest.TestCase):
    def select(self, runs, sha=SHA, branch="feat/x", repository=REPO):
        return merge_train.select_refresh_action(runs, sha, branch, repository)

    def test_an_action_required_pull_request_run_is_approved(self):
        self.assertEqual(self.select(payload(make_run(42))), ("approve", 42))

    def test_a_queued_pull_request_run_needs_no_action(self):
        run = make_run(42, status="queued", conclusion=None)
        self.assertEqual(self.select(payload(run)), ("none", 42))

    def test_a_completed_pull_request_run_needs_no_action(self):
        run = make_run(42, conclusion="success")
        self.assertEqual(self.select(payload(run)), ("none", 42))

    def test_no_matching_run_falls_back_to_dispatch(self):
        self.assertEqual(self.select(payload()), ("dispatch", None))

    def test_a_run_for_another_head_is_ignored(self):
        run = make_run(42, sha="other")
        self.assertEqual(self.select(payload(run)), ("dispatch", None))

    def test_a_workflow_dispatch_run_is_not_approved(self):
        run = make_run(42, event="workflow_dispatch")
        self.assertEqual(self.select(payload(run)), ("dispatch", None))

    def test_a_run_for_another_branch_is_ignored(self):
        run = make_run(42, branch="other")
        self.assertEqual(self.select(payload(run)), ("dispatch", None))

    def test_a_fork_head_repository_is_not_approved(self):
        run = make_run(42, head_repository="fork/amber")
        self.assertEqual(self.select(payload(run)), ("dispatch", None))

    def test_a_run_from_another_repository_is_ignored(self):
        run = make_run(42, repository="other/amber")
        self.assertEqual(self.select(payload(run)), ("dispatch", None))

    def test_a_queued_run_wins_over_a_stale_action_required_run(self):
        runs = payload(
            make_run(41, status="queued", conclusion=None),
            make_run(42, status="completed", conclusion="action_required"),
        )
        self.assertEqual(self.select(runs), ("none", 41))

    def test_a_cancelled_dispatch_does_not_hide_the_action_required_run(self):
        runs = payload(
            make_run(41, event="workflow_dispatch", conclusion="cancelled"),
            make_run(42, status="completed", conclusion="action_required"),
        )
        self.assertEqual(self.select(runs), ("approve", 42))

    def test_a_plain_list_is_accepted_as_well_as_the_rest_shape(self):
        self.assertEqual(self.select([make_run(42)]), ("approve", 42))

    def test_minimal_run_dicts_without_repository_fields_are_accepted(self):
        run = {"id": 7, "head_sha": SHA, "event": "pull_request",
               "status": "completed", "conclusion": "action_required",
               "head_branch": "feat/x"}
        self.assertEqual(self.select([run]), ("approve", 7))

    def test_a_malformed_payload_fails_closed(self):
        with self.assertRaises(ValueError):
            self.select({"message": "not a runs payload"})

    def test_the_cli_prints_the_decision(self):
        out = io.StringIO()
        err = io.StringIO()
        stdin = sys.stdin
        try:
            sys.stdin = io.StringIO(json.dumps(payload(make_run(42))))
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = merge_train.main(
                    ["--refresh-action", SHA, "feat/x", REPO]
                )
        finally:
            sys.stdin = stdin
        self.assertEqual(code, 0, err.getvalue())
        self.assertEqual(out.getvalue().strip(), "approve 42")

    def test_the_cli_fails_closed_on_bad_json(self):
        out = io.StringIO()
        err = io.StringIO()
        stdin = sys.stdin
        try:
            sys.stdin = io.StringIO("not json")
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = merge_train.main(
                    ["--refresh-action", SHA, "feat/x", REPO]
                )
        finally:
            sys.stdin = stdin
        self.assertEqual(code, 2)
        self.assertIn("FAILED CLOSED", err.getvalue())


FAKE_GH = r'''#!/usr/bin/env python3
import json
import os
import sys

args = sys.argv[1:]
with open(os.environ["FAKE_GH_LOG"], "a", encoding="utf-8") as log:
    log.write(json.dumps(args) + "\n")


def flag_value(flag, default=""):
    if flag in args:
        return args[args.index(flag) + 1]
    return default


if args[:2] == ["pr", "view"]:
    code = int(os.environ.get("FAKE_PR_VIEW_EXIT", "0"))
    if code == 0:
        print(os.environ.get("FAKE_PR_INFO", ""))
    sys.exit(code)

if args[:2] == ["workflow", "run"]:
    sys.exit(int(os.environ.get("FAKE_WORKFLOW_RUN_EXIT", "0")))

if args and args[0] == "api":
    method = flag_value("-X", "GET")
    url = ""
    skip = False
    for item in args[1:]:
        if skip:
            skip = False
            continue
        if item in ("-X", "--jq"):
            skip = True
            continue
        if item.startswith("-"):
            continue
        url = item
        break
    jq = flag_value("--jq")
    if "/actions/workflows/ci.yml/runs" in url:
        seq = os.environ.get("FAKE_RUNS_SEQ", "")
        if seq:
            state_file = os.environ["FAKE_GH_STATE"]
            try:
                index = int(open(state_file, encoding="utf-8").read())
            except (OSError, ValueError):
                index = 0
            paths = seq.split(":")
            path = paths[min(index, len(paths) - 1)]
            with open(state_file, "w", encoding="utf-8") as handle:
                handle.write(str(index + 1))
            with open(path, encoding="utf-8") as handle:
                sys.stdout.write(handle.read())
        else:
            sys.stdout.write(os.environ.get("FAKE_RUNS_JSON", '{"workflow_runs": []}'))
        sys.exit(int(os.environ.get("FAKE_RUNS_EXIT", "0")))
    if "/approve" in url and method == "POST":
        sys.exit(int(os.environ.get("FAKE_APPROVE_EXIT", "0")))
    if "/actions/runs/" in url and method == "GET":
        if jq:
            print(os.environ.get("FAKE_RUN_STATE", "action_required"))
        else:
            print(os.environ.get(
                "FAKE_RUN_STATUS_JSON",
                '{"status":"completed","conclusion":"action_required"}',
            ))
        sys.exit(0)
    if "/check-runs" in url:
        if jq:
            print(os.environ.get("FAKE_CHECK_RUNS_COUNT", "0"))
        else:
            print('{"total_count": %s}' % os.environ.get("FAKE_CHECK_RUNS_COUNT", "0"))
        sys.exit(int(os.environ.get("FAKE_CHECK_RUNS_EXIT", "0")))
    if "/pulls/" in url and "update-branch" in url and method == "PUT":
        sys.exit(int(os.environ.get("FAKE_UPDATE_EXIT", "0")))
    sys.exit(0)

sys.exit(0)
'''


class ShellFlow(unittest.TestCase):
    def run_script(self, command, *args, runs=None, seq=None, **env_overrides):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fake_gh = root / "gh"
            fake_gh.write_text(FAKE_GH, encoding="utf-8")
            fake_gh.chmod(0o755)
            log = root / "gh.log"
            env = os.environ.copy()
            env.update({
                "PATH": f"{tmp}:{env.get('PATH', '')}",
                "GITHUB_REPOSITORY": REPO,
                "TMPDIR": tmp,
                "MERGE_TRAIN_POLL_ATTEMPTS": "1",
                "MERGE_TRAIN_POLL_DELAY": "0",
                "FAKE_GH_LOG": str(log),
                "FAKE_GH_STATE": str(root / "state"),
                "FAKE_PR_INFO": f"{SHA}\tfeat/x",
                "FAKE_RUNS_JSON": json.dumps(runs if runs is not None else payload()),
            })
            if seq is not None:
                paths = []
                for index, item in enumerate(seq):
                    path = root / f"runs-{index}.json"
                    path.write_text(json.dumps(item), encoding="utf-8")
                    paths.append(str(path))
                env["FAKE_RUNS_SEQ"] = ":".join(paths)
            env.update({key: str(value) for key, value in env_overrides.items()})
            proc = subprocess.run(
                ["sh", str(SCRIPT), command, *args],
                cwd=str(REPO_ROOT),
                env=env,
                text=True,
                capture_output=True,
            )
            calls = []
            if log.exists():
                calls = [json.loads(line) for line in log.read_text(encoding="utf-8").splitlines()]
            return proc, calls

    def api_calls(self, calls, method, needle):
        return [
            call for call in calls
            if call[:1] == ["api"]
            and "-X" in call and call[call.index("-X") + 1] == method
            and any(needle in item for item in call)
        ]

    def get_api_calls(self, calls, needle):
        return [
            call for call in calls
            if call[:1] == ["api"] and needle in " ".join(call)
        ]

    def dispatched(self, calls):
        return [call for call in calls if call[:2] == ["workflow", "run"]]

    def test_refresh_approves_action_required_and_skips_dispatch(self):
        proc, calls = self.run_script("refresh", "829", runs=payload(make_run(77)))
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(len(self.api_calls(calls, "PUT", "/pulls/829/update-branch")), 1)
        runs_calls = self.get_api_calls(calls, "/actions/workflows/ci.yml/runs")
        self.assertEqual(len(runs_calls), 1)
        joined = " ".join(runs_calls[0])
        self.assertIn(f"head_sha={SHA}", joined)
        self.assertIn("event=pull_request", joined)
        self.assertEqual(len(self.api_calls(calls, "POST", "/actions/runs/77/approve")), 1)
        self.assertEqual(self.dispatched(calls), [])
        self.assertIn("approved pull_request CI run 77", proc.stdout)

    def test_refresh_polls_until_the_run_appears(self):
        seq = [payload(), payload(make_run(77))]
        proc, calls = self.run_script(
            "refresh", "829", seq=seq, MERGE_TRAIN_POLL_ATTEMPTS=3
        )
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(
            len(self.get_api_calls(calls, "/actions/workflows/ci.yml/runs")), 2
        )
        self.assertEqual(len(self.api_calls(calls, "POST", "/actions/runs/77/approve")), 1)
        self.assertEqual(self.dispatched(calls), [])

    def test_refresh_falls_back_with_a_warning_when_no_run_appears(self):
        proc, calls = self.run_script("refresh", "829", runs=payload())
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(self.api_calls(calls, "POST", "/approve"), [])
        dispatched = self.dispatched(calls)
        self.assertEqual(len(dispatched), 1)
        self.assertEqual(dispatched[0][:2], ["workflow", "run"])
        self.assertIn("ci.yml", dispatched[0])
        self.assertIn("--ref", dispatched[0])
        self.assertIn("feat/x", dispatched[0])
        self.assertIn("::warning title=merge-train::", proc.stdout)

    def test_refresh_falls_back_when_approval_is_denied(self):
        proc, calls = self.run_script(
            "refresh", "829", runs=payload(make_run(77)), FAKE_APPROVE_EXIT="1"
        )
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(len(self.api_calls(calls, "POST", "/actions/runs/77/approve")), 1)
        self.assertEqual(len(self.dispatched(calls)), 1)
        self.assertIn("::warning title=merge-train::", proc.stdout)

    def test_refresh_does_not_fall_back_if_approval_raced(self):
        proc, calls = self.run_script(
            "refresh", "829",
            runs=payload(make_run(77)),
            FAKE_APPROVE_EXIT="1",
            FAKE_RUN_STATE="advanced",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(self.dispatched(calls), [])
        self.assertNotIn("::warning title=merge-train::", proc.stdout)

    def test_refresh_does_nothing_when_a_normal_pr_run_exists(self):
        run = make_run(77, status="queued", conclusion=None)
        proc, calls = self.run_script("refresh", "829", runs=payload(run))
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(self.api_calls(calls, "POST", "/approve"), [])
        self.assertEqual(self.dispatched(calls), [])
        self.assertIn("already has pull_request CI run 77", proc.stdout)

    def test_refresh_ignores_unrelated_runs(self):
        runs = payload(
            make_run(11, sha="other"),
            make_run(12, event="workflow_dispatch"),
            make_run(13, head_repository="fork/amber"),
        )
        proc, calls = self.run_script("refresh", "829", runs=runs)
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(self.api_calls(calls, "POST", "/approve"), [])
        self.assertEqual(len(self.dispatched(calls)), 1)

    def test_refresh_warns_when_the_head_cannot_be_resolved(self):
        proc, calls = self.run_script(
            "refresh", "829", runs=payload(make_run(77)), FAKE_PR_VIEW_EXIT="1"
        )
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(self.api_calls(calls, "POST", "/approve"), [])
        self.assertEqual(self.dispatched(calls), [])
        self.assertIn("::warning title=merge-train::", proc.stdout)

    def test_rearm_approves_without_updating_the_branch(self):
        proc, calls = self.run_script("rearm", "830", runs=payload(make_run(88)))
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(self.api_calls(calls, "PUT", "update-branch"), [])
        self.assertEqual(len(self.api_calls(calls, "POST", "/actions/runs/88/approve")), 1)
        self.assertEqual(self.dispatched(calls), [])

    def test_rearm_dispatches_only_when_no_run_and_no_checks_exist(self):
        proc, calls = self.run_script(
            "rearm", "830", runs=payload(), FAKE_CHECK_RUNS_COUNT="0"
        )
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(self.api_calls(calls, "POST", "/approve"), [])
        self.assertEqual(len(self.get_api_calls(calls, "/check-runs")), 1)
        self.assertEqual(len(self.dispatched(calls)), 1)
        self.assertIn("::warning title=merge-train::", proc.stdout)

    def test_rearm_leaves_a_branch_with_check_runs_alone(self):
        proc, calls = self.run_script(
            "rearm", "830", runs=payload(), FAKE_CHECK_RUNS_COUNT="12"
        )
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(self.api_calls(calls, "POST", "/approve"), [])
        self.assertEqual(self.dispatched(calls), [])

    def test_rearm_does_not_dispatch_if_approval_fails(self):
        proc, calls = self.run_script(
            "rearm", "830",
            runs=payload(make_run(88)),
            FAKE_APPROVE_EXIT="1",
            FAKE_RUN_STATE="action_required",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(self.dispatched(calls), [])
        self.assertIn("::warning title=merge-train::", proc.stdout)

    def test_rearm_does_nothing_for_a_queued_run(self):
        run = make_run(88, status="queued", conclusion=None)
        proc, calls = self.run_script("rearm", "830", runs=payload(run))
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(self.api_calls(calls, "POST", "/approve"), [])
        self.assertEqual(self.dispatched(calls), [])

    def test_the_script_rejects_a_missing_repository(self):
        proc, _ = self.run_script(
            "rearm", "830", runs=payload(), GITHUB_REPOSITORY=""
        )
        self.assertNotEqual(proc.returncode, 0)


if __name__ == "__main__":
    unittest.main()
