#!/bin/sh
# Merge-train refresh helper: approve the PR-attached CI run for a refreshed head,
# falling back to workflow_dispatch (with a warning annotation) only when no
# pull_request run appears or approval is refused.
#
# Usage:
#   merge_train_refresh.sh refresh PR_NUMBER
#   merge_train_refresh.sh rearm PR_NUMBER
#
# GITHUB_REPOSITORY and GH_TOKEN come from the workflow environment.
# MERGE_TRAIN_POLL_ATTEMPTS and MERGE_TRAIN_POLL_DELAY bound the run-creation wait.

set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO=${GITHUB_REPOSITORY:-}
if [ -z "$REPO" ]; then
    echo "merge_train_refresh: GITHUB_REPOSITORY is not set" >&2
    exit 2
fi
PYTHON=${PYTHON:-python3}
POLL_ATTEMPTS=${MERGE_TRAIN_POLL_ATTEMPTS:-5}
POLL_DELAY=${MERGE_TRAIN_POLL_DELAY:-2}
RUNS_FILE=$(mktemp "${TMPDIR:-/tmp}/merge-train-runs.XXXXXX")
trap 'rm -f "$RUNS_FILE"' EXIT INT TERM

warn() {
    echo "::warning title=merge-train::$*"
}

runs_for() {
    gh api "repos/$REPO/actions/workflows/ci.yml/runs?head_sha=$1&event=pull_request&per_page=20" \
        > "$RUNS_FILE" 2>/dev/null
}

decide() {
    # Prints "<action> <run_id>"; a tool or JSON failure becomes "error -".
    "$PYTHON" "$SCRIPT_DIR/merge_train.py" --refresh-action "$1" "$2" "$REPO" \
        < "$RUNS_FILE" 2>/dev/null || echo "error -"
}

resolve_head() {
    gh pr view "$1" --repo "$REPO" --json headRefOid,headRefName \
        --jq '[.headRefOid, .headRefName] | @tsv' 2>/dev/null || true
}

read_info() {
    info=$1
    HEAD_SHA=""
    HEAD_BRANCH=""
    if [ -n "$info" ]; then
        IFS=$(printf '\t')
        read -r HEAD_SHA HEAD_BRANCH <<EOF || true
$info
EOF
        IFS=' '
    fi
}

run_state() {
    gh api "repos/$REPO/actions/runs/$1" \
        --jq 'if .status == "completed" and .conclusion == "action_required" then "action_required" else "advanced" end' \
        2>/dev/null || true
}

approve_run() {
    # 0 when approved or already moved past action_required; 1 otherwise.
    pr=$1
    run_id=$2
    if gh api -X POST "repos/$REPO/actions/runs/$run_id/approve" >/dev/null 2>&1; then
        echo "merge-train: PR #$pr: approved pull_request CI run $run_id"
        return 0
    fi
    if [ "$(run_state "$run_id")" = "advanced" ]; then
        echo "merge-train: PR #$pr: run $run_id already left action_required"
        return 0
    fi
    return 1
}

dispatch_ci() {
    pr=$1
    branch=$2
    if gh workflow run ci.yml --repo "$REPO" --ref "$branch" >/dev/null 2>&1; then
        echo "merge-train: PR #$pr: dispatched fallback workflow_dispatch CI on $branch"
    else
        warn "PR #$pr: workflow_dispatch fallback on $branch failed"
    fi
}

refresh_one() {
    pr=$1
    gh api -X PUT "repos/$REPO/pulls/$pr/update-branch" >/dev/null 2>&1 || true
    read_info "$(resolve_head "$pr")"
    if [ -z "$HEAD_SHA" ] || [ -z "$HEAD_BRANCH" ]; then
        warn "PR #$pr: could not resolve head ref; skipping refresh"
        return 0
    fi
    action=dispatch
    run_id=-
    attempt=1
    while [ "$attempt" -le "$POLL_ATTEMPTS" ]; do
        if runs_for "$HEAD_SHA"; then
            decision=$(decide "$HEAD_SHA" "$HEAD_BRANCH")
            read -r action run_id <<EOF
$decision
EOF
            if [ "$action" != "dispatch" ]; then
                break
            fi
        fi
        if [ "$attempt" -lt "$POLL_ATTEMPTS" ]; then
            sleep "$POLL_DELAY"
        fi
        attempt=$((attempt + 1))
    done
    case "$action" in
        approve)
            if approve_run "$pr" "$run_id"; then
                :
            else
                warn "PR #$pr: approving pull_request CI run $run_id for $HEAD_SHA failed; falling back to workflow_dispatch (PR checks may stay BLOCKED)"
                dispatch_ci "$pr" "$HEAD_BRANCH"
            fi
            ;;
        none)
            echo "merge-train: PR #$pr: head $HEAD_SHA already has pull_request CI run $run_id"
            ;;
        dispatch)
            warn "PR #$pr: no pull_request CI run appeared for $HEAD_SHA; falling back to workflow_dispatch (PR checks may stay BLOCKED)"
            dispatch_ci "$pr" "$HEAD_BRANCH"
            ;;
        *)
            warn "PR #$pr: could not evaluate CI runs for $HEAD_SHA; falling back to workflow_dispatch"
            dispatch_ci "$pr" "$HEAD_BRANCH"
            ;;
    esac
}

rearm_one() {
    pr=$1
    read_info "$(resolve_head "$pr")"
    if [ -z "$HEAD_SHA" ] || [ -z "$HEAD_BRANCH" ]; then
        warn "PR #$pr: could not resolve head ref; skipping re-arm"
        return 0
    fi
    action=error
    run_id=-
    if runs_for "$HEAD_SHA"; then
        decision=$(decide "$HEAD_SHA" "$HEAD_BRANCH")
        read -r action run_id <<EOF
$decision
EOF
    fi
    case "$action" in
        approve)
            if approve_run "$pr" "$run_id"; then
                :
            else
                warn "PR #$pr: approving pull_request CI run $run_id for $HEAD_SHA failed; leaving it for the next run"
            fi
            ;;
        none)
            :
            ;;
        dispatch)
            count=$(gh api "repos/$REPO/commits/$HEAD_SHA/check-runs" \
                --jq .total_count 2>/dev/null || true)
            if [ "$count" = "0" ]; then
                warn "PR #$pr: head $HEAD_SHA has no pull_request CI run and no check runs; dispatching workflow_dispatch fallback"
                dispatch_ci "$pr" "$HEAD_BRANCH"
            fi
            ;;
        *)
            warn "PR #$pr: could not evaluate CI runs for $HEAD_SHA; skipping re-arm"
            ;;
    esac
}

command=${1:-}
case "$command" in
    refresh|rearm)
        if [ "$#" -lt 2 ]; then
            echo "merge_train_refresh: $command needs a PR number" >&2
            exit 2
        fi
        shift
        for pr in "$@"; do
            if [ "$command" = "refresh" ]; then
                refresh_one "$pr"
            else
                rearm_one "$pr"
            fi
        done
        ;;
    *)
        echo "usage: merge_train_refresh.sh refresh|rearm PR_NUMBER..." >&2
        exit 2
        ;;
esac
