"""Tests for the CI watchdog policy and its issue bookkeeping.

The watchdog's only dangerous operations are cancel/rerun and issue writes, so
the decisions are pure and the client is faked here. Nothing in this module
touches the network.
"""

import contextlib
import io
import os
import re
import unittest
from datetime import datetime, timedelta, timezone

from harness import REPO_ROOT, load

wd = load("ci_watchdog")

NOW = datetime(2026, 11, 12, 12, 0, tzinfo=timezone.utc)
QUEUED = timedelta(minutes=20)
PROGRESS = timedelta(minutes=90)
WORKFLOW = os.path.join(REPO_ROOT, ".github", "workflows", "ci-watchdog.yml")
CI_WORKFLOW = os.path.join(REPO_ROOT, ".github", "workflows", "ci.yml")


def make_run(
    *,
    status="in_progress",
    conclusion=None,
    name="CI",
    attempt=1,
    branch="feature/x",
    sha="deadbeef",
    created_min=0,
    updated_min=0,
    prs=(),
    run_id=1,
):
    return wd.Run(
        id=run_id,
        name=name,
        status=status,
        conclusion=conclusion,
        created_at=NOW - timedelta(minutes=created_min),
        updated_at=NOW - timedelta(minutes=updated_min),
        head_sha=sha,
        run_attempt=attempt,
        html_url=f"https://example.test/runs/{run_id}",
        event="pull_request",
        head_branch=branch,
        pull_requests=tuple(prs),
    )


def make_job(
    status="in_progress",
    name="lint",
    started_min=1,
    *,
    conclusion=None,
    job_id=1,
    runner_id=100,
    steps=("step",),
):
    started = None if status == "queued" else NOW - timedelta(minutes=started_min)
    return wd.Job(
        id=job_id,
        name=name,
        status=status,
        conclusion=conclusion,
        started_at=started,
        runner_id=runner_id,
        steps=tuple(steps),
    )


def cancelled_macos(job_id=3):
    return make_job(
        "completed",
        "build-and-test-macos",
        conclusion="cancelled",
        job_id=job_id,
        runner_id=0,
        steps=(),
    )


def success_job(name, job_id=1):
    return make_job("completed", name, conclusion="success", job_id=job_id)


def failed_gate(job_id=4):
    return make_job("completed", "ci-gate", conclusion="failure", job_id=job_id)


class FakeClient:
    def __init__(self, runs, jobs=None, issues=None, after_cancel=None):
        self._runs = list(runs)
        self._jobs = jobs or {}
        self.issues = list(issues or [])
        self.after_cancel = after_cancel
        self.calls = []
        self.comments = []
        self.updates = []

    def runs(self, per_page=50):
        return list(self._runs)

    def run(self, run_id):
        if self.after_cancel is not None and ("cancel", run_id) in self.calls:
            return self.after_cancel
        return next(run for run in self._runs if run.id == run_id)

    def jobs(self, run_id):
        return list(self._jobs.get(run_id, []))

    def cancel(self, run_id):
        self.calls.append(("cancel", run_id))

    def rerun(self, run_id):
        self.calls.append(("rerun", run_id))

    def rerun_failed_jobs(self, run_id):
        self.calls.append(("rerun-failed-jobs", run_id))

    def rerun_job(self, job_id):
        self.calls.append(("rerun-job", job_id))

    def open_issues(self, label):
        return [issue for issue in self.issues if label in issue.labels]

    def create_issue(self, title, body, labels):
        issue = wd.Issue(len(self.issues) + 1, title, body, labels=tuple(labels))
        self.issues.append(issue)
        self.calls.append(("create", title))
        return issue

    def comment(self, issue, body):
        self.calls.append(("comment", issue))
        self.comments.append((issue, body))

    def update_issue(self, issue, body, title=None):
        self.calls.append(("update", issue))
        self.updates.append((issue, body, title))
        for item in self.issues:
            if item.number == issue:
                item.body = body
                if title is not None:
                    item.title = title

    def close(self, issue):
        self.calls.append(("close", issue))

    def ensure_label(self, name, color, description):
        self.calls.append(("label", name))


class Silent(unittest.TestCase):
    """The watchdog logs decisions; tests assert, so keep the output clean."""

    def setUp(self):
        self._redirect = contextlib.redirect_stdout(io.StringIO())
        self._redirect.__enter__()

    def tearDown(self):
        self._redirect.__exit__(None, None, None)


class StuckPolicy(unittest.TestCase):
    def test_queued_run_becomes_stuck_after_the_limit(self):
        run = make_run(status="queued", created_min=21)
        stuck = wd.stuck_run(run, [], NOW, QUEUED, PROGRESS)
        self.assertIsNotNone(stuck)
        self.assertIn("queued for 21m", stuck.reason)

    def test_queued_run_is_left_alone_before_the_limit(self):
        self.assertIsNone(wd.stuck_run(make_run(status="queued", created_min=19), [], NOW, QUEUED, PROGRESS))

    def test_jobs_queued_behind_a_finished_run_are_stuck(self):
        # The real incident: every job done except ci-gate, which queued and
        # never got a runner while the run stayed in_progress.
        run = make_run(status="in_progress", updated_min=21)
        jobs = [make_job("completed", "build"), make_job("queued", "ci-gate")]
        stuck = wd.stuck_run(run, jobs, NOW, QUEUED, PROGRESS)
        self.assertIsNotNone(stuck)
        self.assertIn("ci-gate", stuck.reason)

    def test_a_queued_job_beside_a_running_job_is_not_stuck_yet(self):
        run = make_run(status="in_progress", updated_min=21)
        jobs = [make_job("in_progress", "lint"), make_job("queued", "ci-gate")]
        self.assertIsNone(wd.stuck_run(run, jobs, NOW, QUEUED, PROGRESS))

    def test_a_long_running_job_is_not_stuck_under_the_progress_limit(self):
        run = make_run(status="in_progress", updated_min=50)
        self.assertIsNone(wd.stuck_run(run, [make_job("in_progress", "lint")], NOW, QUEUED, PROGRESS))

    def test_a_run_without_progress_past_the_limit_is_stuck(self):
        run = make_run(status="in_progress", updated_min=91)
        stuck = wd.stuck_run(run, [make_job("in_progress", "lint")], NOW, QUEUED, PROGRESS)
        self.assertIsNotNone(stuck)
        self.assertIn("no run progress", stuck.reason)

    def test_completed_runs_and_other_workflows_are_ignored(self):
        completed = make_run(status="completed", conclusion="success")
        self.assertIsNone(wd.stuck_run(completed, [], NOW, QUEUED, PROGRESS))
        other = make_run(name="Merge train", status="queued", created_min=99)
        self.assertIsNone(wd.stuck_run(other, [], NOW, QUEUED, PROGRESS))


class CancelledRecoveryPolicy(unittest.TestCase):
    def test_a_cancelled_gating_job_with_stale_ci_gate_is_recoverable(self):
        run = make_run(status="completed", conclusion="failure", prs=(7,))
        jobs = [
            success_job("changes", 1),
            success_job("build-and-test (g++)", 2),
            cancelled_macos(),
            failed_gate(),
        ]
        recovery = wd.cancelled_recovery(run, jobs)
        self.assertIsNotNone(recovery)
        self.assertEqual([job.name for job in recovery.cancelled], ["build-and-test-macos"])
        self.assertEqual(recovery.stale_gate.name, "ci-gate")
        # A job rerun endpoint re-runs the cancelled job and its dependent jobs,
        # so ci-gate (which needs macOS) is re-run instead of left stale.
        self.assertEqual(wd.recovery_action(recovery), ("rerun-job", 3))

    def test_real_test_failures_are_never_auto_rerun(self):
        run = make_run(status="completed", conclusion="failure")
        failed = make_job("completed", "build-and-test (g++)", conclusion="failure", job_id=2)
        jobs = [success_job("changes", 1), failed, cancelled_macos(), failed_gate()]
        self.assertIsNone(wd.cancelled_recovery(run, jobs))

    def test_timed_out_jobs_are_not_cancelled_recovery(self):
        run = make_run(status="completed", conclusion="failure")
        timed_out = make_job("completed", "tsan", conclusion="timed_out", job_id=2)
        jobs = [success_job("changes", 1), timed_out, cancelled_macos(), failed_gate()]
        self.assertIsNone(wd.cancelled_recovery(run, jobs))

    def test_a_stale_gate_without_a_cancelled_gating_job_is_a_real_failure(self):
        run = make_run(status="completed", conclusion="failure")
        jobs = [success_job("changes", 1), failed_gate()]
        self.assertIsNone(wd.cancelled_recovery(run, jobs))

    def test_an_overall_cancelled_run_is_not_auto_rerun(self):
        run = make_run(status="completed", conclusion="cancelled")
        jobs = [success_job("changes", 1), cancelled_macos(), failed_gate()]
        self.assertIsNone(wd.cancelled_recovery(run, jobs))

    def test_in_progress_and_other_workflows_are_ignored(self):
        jobs = [success_job("changes", 1), cancelled_macos(), failed_gate()]
        running = make_run(status="in_progress")
        self.assertIsNone(wd.cancelled_recovery(running, jobs))
        other = make_run(status="completed", conclusion="failure", name="CodeQL")
        self.assertIsNone(wd.cancelled_recovery(other, jobs))

    def test_multiple_cancelled_jobs_rerun_failed_jobs_and_their_dependents(self):
        run = make_run(status="completed", conclusion="failure")
        jobs = [
            success_job("changes", 1),
            make_job("completed", "build-and-test (g++)", conclusion="cancelled", job_id=2),
            cancelled_macos(),
            failed_gate(),
        ]
        recovery = wd.cancelled_recovery(run, jobs)
        self.assertIsNotNone(recovery)
        self.assertEqual(wd.recovery_action(recovery), ("rerun-failed-jobs", None))

    def test_a_cancelled_delivery_job_on_failed_run_is_recoverable(self):
        run = make_run(status="completed", conclusion="failure")
        cancelled = make_job("completed", "cd-macos", conclusion="cancelled", job_id=5, runner_id=0, steps=())
        jobs = [success_job("changes", 1), success_job("ci-gate", 4), cancelled]
        recovery = wd.cancelled_recovery(run, jobs)
        self.assertIsNotNone(recovery)
        self.assertIsNone(recovery.stale_gate)
        self.assertEqual(wd.recovery_action(recovery), ("rerun-failed-jobs", None))

    def test_job_parser_keeps_runner_and_steps_for_abandoned_detection(self):
        job = wd.GitHub._job(
            {
                "id": 1,
                "name": "build-and-test-macos",
                "status": "completed",
                "conclusion": "cancelled",
                "started_at": "2026-12-14T20:26:51Z",
                "runner_id": 0,
                "steps": [],
            }
        )
        self.assertEqual(job.runner_id, 0)
        self.assertEqual(job.steps, ())


class Recover(Silent):
    def test_first_stuck_attempt_is_cancelled_and_rerun(self):
        run = make_run(status="queued", created_min=30, attempt=1, prs=(7,))
        done = make_run(status="completed", conclusion="cancelled", attempt=1)
        client = FakeClient([run], after_cancel=done)
        wd.recover(
            client,
            wd.Stuck(run, "queued for 30m", ()),
            max_attempts=2,
            dry_run=False,
            pause=lambda _: None,
        )
        self.assertIn(("cancel", 1), client.calls)
        self.assertIn(("rerun", 1), client.calls)
        self.assertIn(("comment", 7), client.calls)

    def test_exhausted_attempt_opens_one_stuck_issue(self):
        run = make_run(status="queued", created_min=30, attempt=2, prs=(7,))
        client = FakeClient([run])
        stuck = wd.Stuck(run, "queued for 30m", ())
        wd.recover(client, stuck, max_attempts=2, dry_run=False, pause=lambda _: None)
        wd.recover(client, stuck, max_attempts=2, dry_run=False, pause=lambda _: None)
        self.assertEqual(sum(1 for call in client.calls if call[0] == "create"), 1)
        self.assertEqual(len(client.issues), 1)
        self.assertIn("ci-stuck", client.issues[0].labels)

    def test_a_new_attempt_gets_its_own_issue(self):
        first = make_run(status="queued", created_min=30, attempt=2)
        second = make_run(status="queued", created_min=30, attempt=3)
        client = FakeClient([first])
        wd.recover(client, wd.Stuck(first, "stuck", ()), 2, False, lambda _: None)
        wd.recover(client, wd.Stuck(second, "stuck", ()), 2, False, lambda _: None)
        self.assertEqual(len(client.issues), 2)

    def test_dry_run_never_mutates(self):
        run = make_run(status="queued", created_min=30, attempt=1, prs=(7,))
        client = FakeClient([run])
        wd.recover(client, wd.Stuck(run, "stuck", ()), 2, True, lambda _: None)
        self.assertEqual(client.calls, [])


class RecoverCancelled(Silent):
    def recovery(self, *, attempt=1, prs=(7,), jobs=None):
        run = make_run(
            status="completed", conclusion="failure", attempt=attempt, prs=prs
        )
        jobs = jobs or [
            success_job("changes", 1),
            success_job("build-and-test (g++)", 2),
            cancelled_macos(),
            failed_gate(),
        ]
        client = FakeClient([run], {1: jobs})
        return run, jobs, client, wd.cancelled_recovery(run, jobs)

    def test_reruns_cancelled_gating_job_and_its_dependent_gate(self):
        _, _, client, recovery = self.recovery()
        wd.recover_cancelled(client, recovery, max_attempts=2, dry_run=False)
        self.assertIn(("rerun-job", 3), client.calls)
        self.assertNotIn(("rerun", 1), client.calls)
        self.assertNotIn(("cancel", 1), client.calls)
        self.assertIn(("comment", 7), client.calls)

    def test_multiple_cancelled_jobs_use_rerun_failed_jobs(self):
        run = make_run(status="completed", conclusion="failure")
        jobs = [
            success_job("changes", 1),
            make_job("completed", "build-and-test (g++)", conclusion="cancelled", job_id=2),
            cancelled_macos(),
            failed_gate(),
        ]
        client = FakeClient([run], {1: jobs})
        recovery = wd.cancelled_recovery(run, jobs)
        wd.recover_cancelled(client, recovery, max_attempts=2, dry_run=False)
        self.assertIn(("rerun-failed-jobs", 1), client.calls)
        self.assertNotIn(("rerun-job", 2), client.calls)

    def test_exhausted_attempts_open_one_ci_stuck_issue_without_rerun(self):
        _, _, client, recovery = self.recovery(attempt=2)
        wd.recover_cancelled(client, recovery, max_attempts=2, dry_run=False)
        wd.recover_cancelled(client, recovery, max_attempts=2, dry_run=False)
        self.assertEqual(len(client.issues), 1)
        self.assertIn("ci-stuck", client.issues[0].labels)
        self.assertIn("attempt:2", client.issues[0].body)
        self.assertFalse(any(call[0].startswith("rerun") for call in client.calls))

    def test_dry_run_never_mutates_cancelled_recovery(self):
        _, _, client, recovery = self.recovery()
        wd.recover_cancelled(client, recovery, max_attempts=2, dry_run=True)
        self.assertEqual(client.calls, [])


class RedMain(Silent):
    PAST_SHA = "a" * 40
    NEW_SHA = "b" * 40

    def test_failed_main_opens_one_issue(self):
        run = make_run(status="completed", conclusion="failure", branch="main", sha="abc12345")
        jobs = [make_job("completed", "lint"), wd.Job(2, "tsan", "completed", "failure", NOW, "url")]
        client = FakeClient([run], {1: jobs})
        wd.sync_red_issue(client, run, jobs, dry_run=False)
        wd.sync_red_issue(client, run, jobs, dry_run=False)
        self.assertEqual(len(client.issues), 1)
        self.assertIn("ci-red", client.issues[0].labels)
        self.assertIn("abc12345"[:8], client.issues[0].title)
        self.assertIn("tsan", client.issues[0].body)

    def test_a_new_red_sha_updates_title_body_and_comment(self):
        first = make_run(status="completed", conclusion="failure", branch="main", sha=self.PAST_SHA)
        second = make_run(status="completed", conclusion="failure", branch="main", sha=self.NEW_SHA)
        client = FakeClient([first])
        client.issues.append(wd.Issue(9, "old", f"failed on {self.PAST_SHA[:12]}", labels=("ci-red",)))
        wd.sync_red_issue(client, second, [], dry_run=False)
        self.assertEqual(len(client.issues), 1)
        self.assertIn(("comment", 9), client.calls)
        self.assertIn(("update", 9), client.calls)
        issue = client.issues[0]
        self.assertEqual(issue.title, f"ci: main is red on {self.NEW_SHA[:8]}")
        self.assertIn(self.NEW_SHA[:12], issue.body)
        self.assertTrue(any(title == f"ci: main is red on {self.NEW_SHA[:8]}"
                            for _, _, title in client.updates))

    def test_the_same_red_sha_is_not_updated_on_every_tick(self):
        run = make_run(status="completed", conclusion="failure", branch="main", sha=self.PAST_SHA)
        client = FakeClient([run])
        wd.sync_red_issue(client, run, [], dry_run=False)
        client.calls.clear()
        client.comments.clear()
        client.updates.clear()
        wd.sync_red_issue(client, run, [], dry_run=False)
        self.assertEqual(client.calls, [])

    def test_an_existing_issue_tracking_the_same_short_sha_is_not_duplicated(self):
        run = make_run(status="completed", conclusion="failure", branch="main", sha=self.PAST_SHA)
        client = FakeClient([run])
        client.issues.append(
            wd.Issue(9, "old", f"failed on {self.PAST_SHA[:12]}", labels=("ci-red",))
        )
        wd.sync_red_issue(client, run, [], dry_run=False)
        self.assertNotIn(("comment", 9), client.calls)
        self.assertNotIn(("update", 9), client.calls)

    def test_a_timed_out_main_is_red(self):
        run = make_run(
            status="completed", conclusion="timed_out", branch="main", sha="abc12345"
        )
        client = FakeClient([run], {1: []})
        wd.sync_red_issue(client, run, [], dry_run=False)
        self.assertEqual(len(client.issues), 1)

    def test_an_overall_cancelled_main_run_is_red(self):
        run = make_run(
            status="completed", conclusion="cancelled", branch="main", sha=self.NEW_SHA
        )
        jobs = [success_job("changes", 1), cancelled_macos()]
        client = FakeClient([run], {1: jobs})
        wd.sync_red_issue(client, run, jobs, dry_run=False)
        self.assertEqual(len(client.issues), 1)
        self.assertIn("ci-red", client.issues[0].labels)
        self.assertIn(self.NEW_SHA[:8], client.issues[0].title)
        self.assertIn("build-and-test-macos", client.issues[0].body)

    def test_green_main_closes_the_open_issue(self):
        run = make_run(status="completed", conclusion="success", branch="main", sha="abc12345")
        client = FakeClient([run])
        client.issues.append(wd.Issue(9, "red", "failed", labels=("ci-red",)))
        wd.sync_red_issue(client, run, [], dry_run=False)
        self.assertIn(("comment", 9), client.calls)
        self.assertIn(("close", 9), client.calls)

    def test_an_in_progress_run_does_not_close_the_issue(self):
        done = make_run(status="completed", conclusion="failure", branch="main", sha="abc12345")
        pending = make_run(status="in_progress", branch="main", sha="def67890")
        self.assertEqual(wd.latest_ci_run([pending, done]), done)
        self.assertIsNone(wd.latest_ci_run([pending]))


class Watchdog(Silent):
    def test_dry_run_reports_without_writing(self):
        run = make_run(status="queued", created_min=30, prs=(7,))
        client = FakeClient([run], {1: []})
        args = wd.parse_args(["--repo", "o/r", "--dry-run"])
        self.assertEqual(wd.run_watchdog(args, client, NOW, lambda _: None), 0)
        self.assertEqual(client.calls, [])

    def test_a_stuck_pr_run_is_recovered(self):
        run = make_run(status="queued", created_min=30, prs=(7,))
        done = make_run(status="completed", conclusion="cancelled", attempt=1)
        client = FakeClient([run], {1: []}, after_cancel=done)
        args = wd.parse_args(["--repo", "o/r"])
        wd.run_watchdog(args, client, NOW, lambda _: None)
        self.assertIn(("cancel", 1), client.calls)
        self.assertIn(("rerun", 1), client.calls)

    def test_a_completed_cancelled_pr_run_is_recovered(self):
        run = make_run(status="completed", conclusion="failure", prs=(7,))
        jobs = [success_job("changes", 1), cancelled_macos(), failed_gate()]
        client = FakeClient([run], {1: jobs})
        args = wd.parse_args(["--repo", "o/r"])
        self.assertEqual(wd.run_watchdog(args, client, NOW, lambda _: None), 0)
        self.assertIn(("rerun-job", 3), client.calls)
        self.assertIn(("comment", 7), client.calls)

    def test_a_real_failed_pr_run_is_not_rerun(self):
        run = make_run(status="completed", conclusion="failure", prs=(7,))
        jobs = [
            success_job("changes", 1),
            make_job("completed", "build-and-test (g++)", conclusion="failure", job_id=2),
            failed_gate(),
        ]
        client = FakeClient([run], {1: jobs})
        args = wd.parse_args(["--repo", "o/r"])
        self.assertEqual(wd.run_watchdog(args, client, NOW, lambda _: None), 0)
        self.assertFalse(any(call[0].startswith("rerun") for call in client.calls))

    def test_an_old_completed_cancelled_run_is_not_recovered(self):
        run = make_run(
            status="completed", conclusion="failure", prs=(7,), created_min=400, updated_min=400
        )
        jobs = [success_job("changes", 1), cancelled_macos(), failed_gate()]
        client = FakeClient([run], {1: jobs})
        args = wd.parse_args(["--repo", "o/r", "--recover-window-min", "60"])
        self.assertEqual(wd.run_watchdog(args, client, NOW, lambda _: None), 0)
        self.assertFalse(any(call[0].startswith("rerun") for call in client.calls))

    def test_a_superseded_failed_run_is_not_recovered(self):
        old = make_run(
            status="completed",
            conclusion="failure",
            prs=(7,),
            run_id=1,
            created_min=30,
            updated_min=15,
        )
        new = make_run(
            status="completed",
            conclusion="success",
            prs=(7,),
            run_id=2,
            created_min=10,
            updated_min=5,
        )
        jobs = [success_job("changes", 1), cancelled_macos(), failed_gate()]
        client = FakeClient([new, old], {1: jobs, 2: [success_job("changes", 1)]})
        args = wd.parse_args(["--repo", "o/r"])
        self.assertEqual(wd.run_watchdog(args, client, NOW, lambda _: None), 0)
        self.assertFalse(any(call[0].startswith("rerun") for call in client.calls))

    def test_completed_cancelled_main_run_is_recovered_and_tracked_red(self):
        run = make_run(
            status="completed",
            conclusion="failure",
            branch="main",
            sha="c" * 40,
            prs=(),
        )
        jobs = [success_job("changes", 1), cancelled_macos(), failed_gate()]
        client = FakeClient([run], {1: jobs})
        args = wd.parse_args(["--repo", "o/r"])
        self.assertEqual(wd.run_watchdog(args, client, NOW, lambda _: None), 0)
        self.assertIn(("rerun-job", 3), client.calls)
        self.assertEqual(len(client.issues), 1)
        self.assertIn("ci-red", client.issues[0].labels)


class WorkflowTriggers(unittest.TestCase):
    def read(self, path):
        with open(path, encoding="utf-8") as handle:
            return handle.read()

    def on_block(self, text):
        match = re.search(r"(?ms)^on:\n(.*?)^permissions:", text)
        self.assertIsNotNone(match)
        return match.group(1)

    def test_watchdog_runs_promptly_when_ci_completes(self):
        on = self.on_block(self.read(WORKFLOW))
        self.assertIn("workflow_run:", on)
        block = re.search(r"(?ms)^  workflow_run:\n(.*?)(?=^  \S|\Z)", on)
        self.assertIsNotNone(block)
        text = block.group(1)
        self.assertRegex(text, r"workflows:\s*\[CI\]|workflows:\s*\n\s*- CI\s*(?:\n|$)")
        self.assertNotIn("CI watchdog", text)
        self.assertRegex(text, r"types:\s*\[completed\]")

    def test_schedule_and_dispatch_backstop_remain(self):
        on = self.on_block(self.read(WORKFLOW))
        self.assertIn("schedule:", on)
        self.assertIn("workflow_dispatch:", on)
        self.assertRegex(on, r"dry_run:\s*\n(?:.*\n)*?\s+default:\s*true")

    def test_no_recursive_workflow_trigger(self):
        watchdog = self.on_block(self.read(WORKFLOW))
        ci = self.on_block(self.read(CI_WORKFLOW))
        self.assertIn("workflow_run:", watchdog)
        self.assertNotIn("workflow_run:", ci)
        self.assertNotIn("CI watchdog", watchdog)
        # The watchdog only replays the existing CI run via the API; it must not
        # dispatch CI or itself.
        self.assertNotIn("gh workflow run", self.read(WORKFLOW))

    def test_dry_run_guarded_to_dispatch_and_permissions_allow_recovery(self):
        text = self.read(WORKFLOW)
        self.assertIn("github.event_name == 'workflow_dispatch'", text)
        self.assertIn("inputs.dry_run", text)
        self.assertIn("actions: write", text)
        self.assertIn("issues: write", text)
        self.assertIn("pull-requests: write", text)
        self.assertIn("contents: read", text)


if __name__ == "__main__":
    unittest.main()
