#!/usr/bin/env python3
"""Merge train: land one labelled PR per run, then keep the rest fresh.

GitHub's native merge queue is not available on this repository (the rulesets API
rejects a `merge_queue` rule, and there is no REST or GraphQL field that enables it),
so a green PR cannot merge once `main` has moved -- `strict` required checks make it
"out of date", and PRs pile up waiting for somebody to press "Update branch".

This is the queue without the queue. Opting in is the label `merge-train`: the train
never touches a PR nobody asked it to land. Each run:

  1. takes the lowest-numbered labelled PR whose `mergeStateStatus` is CLEAN and merges
     it (squash) -- exactly one, because a second merge would be validated against a
     `main` that no longer exists;
  2. updates the branch of every other labelled PR that is BEHIND, so its checks re-run
     against the new `main` and it is CLEAN on a later run. The update is a GITHUB_TOKEN
     push, which creates a `pull_request` CI run held at `action_required`; approving that
     run attaches real checks to the PR, where a `workflow_dispatch` run does not.

DIRTY (a real conflict), BLOCKED (checks still running, or a gate failed), DRAFT and
unlabelled PRs are left alone: a train cannot resolve a conflict, and silently merging
past a red gate is the failure the gates exist to prevent.

`--selftest` checks the selection rules on fixture PRs and never talks to GitHub.
`--refresh-action HEAD_SHA BRANCH [REPOSITORY]` reads workflow runs JSON on stdin and
prints `<action> <run_id>` for a refreshed head (`approve`, `none` or `dispatch`).
"""

import json
import sys

LABEL = "merge-train"

# The states where acting is safe. Anything else is left for a human: DIRTY needs a
# conflict resolved, BLOCKED means a gate has not passed, DRAFT is not offered.
MERGEABLE, NEEDS_UPDATE = "CLEAN", "BEHIND"


def plan(prs):
    """(number to merge or None, [numbers to update]) for one run.

    `prs` is a list of dicts with `number`, `isDraft`, `labels`, `mergeable`,
    `mergeStateStatus`, in the order they should be considered (oldest first).
    """
    eligible = [p for p in prs
                if not p.get("isDraft")
                and LABEL in {label.get("name") for label in p.get("labels", [])}]
    merge, update = None, []
    for pr in eligible:
        state = pr.get("mergeStateStatus")
        if state == MERGEABLE and merge is None:
            merge = pr["number"]
            continue
        # One merge per run: anything after it was validated against the old main.
        if state == NEEDS_UPDATE:
            update.append(pr["number"])
        elif state == MERGEABLE:
            update.append(pr["number"])
    return merge, update


def _is_action_required(run):
    return run.get("status") == "completed" and run.get("conclusion") == "action_required"


def _full_name(run, key):
    value = run.get(key)
    if isinstance(value, dict):
        return value.get("full_name")
    return None


def select_refresh_action(runs, head_sha, branch=None, repository=None):
    """(action, run_id) for a refreshed PR head's pull_request CI runs.

    `runs` is the JSON body from the workflow-run list endpoint (`workflow_runs`)
    or a plain list. Only runs for the exact head SHA, the `pull_request` event,
    the branch and this repository are considered:

      approve  a completed action_required run is waiting for approval
      none     a run is already queued, running or finished
      dispatch no pull_request run exists for this head
    """
    if isinstance(runs, dict):
        runs = runs.get("workflow_runs")
    if not isinstance(runs, list):
        raise ValueError("runs payload is not a list")
    matching = []
    for run in runs:
        if not isinstance(run, dict) or run.get("head_sha") != head_sha:
            continue
        if run.get("event") != "pull_request":
            continue
        if branch is not None and run.get("head_branch") != branch:
            continue
        if repository is not None:
            repo = _full_name(run, "repository")
            head_repo = _full_name(run, "head_repository")
            if (repo is not None and repo != repository) or (
                    head_repo is not None and head_repo != repository):
                continue
        matching.append(run)
    active = [run for run in matching if not _is_action_required(run)]
    if active:
        return "none", active[0].get("id")
    approvable = [run for run in matching
                  if _is_action_required(run) and run.get("id") is not None]
    if approvable:
        return "approve", approvable[0]["id"]
    return "dispatch", None


def _selftest():
    def pr(number, state, label=True, draft=False):
        labels = [{"name": LABEL}] if label else []
        return {"number": number, "mergeStateStatus": state, "isDraft": draft, "labels": labels}

    cases = [
        ("nothing queued", [], (None, [])),
        ("one clean PR merges", [pr(10, "CLEAN")], (10, [])),
        ("an unlabelled PR is never touched", [pr(10, "CLEAN", label=False)], (None, [])),
        ("a draft is not offered", [pr(10, "CLEAN", draft=True)], (None, [])),
        ("BLOCKED is left alone", [pr(10, "BLOCKED")], (None, [])),
        ("DIRTY is left alone", [pr(10, "DIRTY")], (None, [])),
        ("only one merge per run, oldest first",
         [pr(12, "CLEAN"), pr(10, "CLEAN")], (12, [10])),
        ("a BEHIND PR is updated, not merged", [pr(10, "BEHIND")], (None, [10])),
        ("strictness does not update an unlabelled PR", [pr(10, "BEHIND", label=False)],
         (None, [])),
        ("merge and update together",
         [pr(10, "CLEAN"), pr(11, "BEHIND"), pr(12, "BLOCKED")], (10, [11])),
    ]
    failures = 0
    for desc, prs, want in cases:
        got = plan(prs)
        if got != want:
            failures += 1
            print(f"  FAIL {desc}: want {want}, got {got}", file=sys.stderr)
        else:
            print(f"  ok   {desc}")

    def run(number, **overrides):
        base = {
            "id": number,
            "head_sha": "sha1",
            "event": "pull_request",
            "status": "completed",
            "conclusion": "action_required",
            "head_branch": "feat",
            "repository": {"full_name": "o/r"},
            "head_repository": {"full_name": "o/r"},
        }
        base.update(overrides)
        return base

    refresh_cases = [
        ("an action_required PR run is approved", [run(7)], ("approve", 7)),
        ("a queued PR run needs no action",
         [run(7, status="queued", conclusion=None)], ("none", 7)),
        ("a finished PR run needs no action",
         [run(7, conclusion="success")], ("none", 7)),
        ("a run for another head is ignored", [run(7, head_sha="sha2")],
         ("dispatch", None)),
        ("a dispatch run is never approved",
         [run(7, event="workflow_dispatch")], ("dispatch", None)),
        ("a run for another branch is ignored", [run(7, head_branch="other")],
         ("dispatch", None)),
        ("a fork head is not approved",
         [run(7, head_repository={"full_name": "fork/r"})], ("dispatch", None)),
        ("a run from another repository is ignored",
         [run(7, repository={"full_name": "other/r"})], ("dispatch", None)),
        ("a queued run beats a stale action_required run",
         [run(6, status="queued", conclusion=None), run(7)], ("none", 6)),
        ("a cancelled dispatch does not hide the PR run",
         [run(6, event="workflow_dispatch", conclusion="cancelled"), run(7)],
         ("approve", 7)),
    ]
    for desc, runs, want in refresh_cases:
        got = select_refresh_action({"workflow_runs": runs}, "sha1", "feat", "o/r")
        if got != want:
            failures += 1
            print(f"  FAIL {desc}: want {want}, got {got}", file=sys.stderr)
        else:
            print(f"  ok   {desc}")
    plain = select_refresh_action([run(7)], "sha1", "feat", "o/r")
    if plain != ("approve", 7):
        failures += 1
        print(f"  FAIL a plain list is accepted: got {plain}", file=sys.stderr)
    else:
        print("  ok   a plain list is accepted")
    total = len(cases) + len(refresh_cases) + 1
    if failures:
        print(f"merge_train: {failures} self-test case(s) failed", file=sys.stderr)
        return 1
    print(f"merge_train: {total} self-test cases passed")
    return 0


def _refresh_action(argv):
    if len(argv) < 2:
        print("merge_train: FAILED CLOSED - --refresh-action needs "
              "HEAD_SHA BRANCH [REPOSITORY]", file=sys.stderr)
        return 2
    head_sha, branch = argv[0], argv[1]
    repository = argv[2] if len(argv) > 2 else None
    try:
        runs = json.load(sys.stdin)
    except ValueError as exc:
        print(f"merge_train: FAILED CLOSED - could not read workflow runs: {exc}",
              file=sys.stderr)
        return 2
    try:
        action, run_id = select_refresh_action(runs, head_sha, branch, repository)
    except ValueError as exc:
        print(f"merge_train: FAILED CLOSED - {exc}", file=sys.stderr)
        return 2
    print(f"{action} {'-' if run_id is None else run_id}")
    return 0


def main(argv):
    if "--selftest" in argv:
        return _selftest()
    if "--refresh-action" in argv:
        index = argv.index("--refresh-action")
        return _refresh_action(argv[index + 1:])
    try:
        prs = json.load(sys.stdin)
    except ValueError as exc:
        print(f"merge_train: FAILED CLOSED - could not read the PR list: {exc}", file=sys.stderr)
        return 2
    if not isinstance(prs, list):
        print("merge_train: FAILED CLOSED - the PR list is not a list", file=sys.stderr)
        return 2
    merge, update = plan(sorted(prs, key=lambda p: p.get("number", 0)))
    # GITHUB_OUTPUT is how the workflow consumes this; plain stdout keeps it usable by
    # hand, which is how the selection can be inspected without acting.
    lines = [f"merge={'' if merge is None else merge}",
             f"update={','.join(str(n) for n in update)}"]
    print("\n".join(lines))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
