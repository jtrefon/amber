"""Fresh CLI processes share only an isolated project and its durable state."""
import fcntl
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def call(verb, *args, code=0):
    command = [binary, "--research", verb, "--research-id", study_id, *args, "--json-out", "-"]
    result = subprocess.run(command, cwd=root, env=env, capture_output=True, text=True, timeout=20)
    assert result.returncode == code, (command, result.returncode, result.stdout, result.stderr)
    doc = json.loads(result.stdout)
    assert doc["exit_code"] == code and doc["ok"] == (code == 0), doc
    return doc


def approve(doc):
    args = ["--revision", str(doc["charter_revision"]), "--digest", doc["charter_digest"]]
    call("approve", *args, "--digest", "bad", code=2)
    call("approve", "--revision", "1junk", "--digest", doc["charter_digest"], code=2)
    call("approve", "--revision", "1", "--digest", "stale", code=4)
    call("approve", *args)
    (root / "other.json").write_text(json.dumps({"strategy": "empirical", "thresholds": [10, 11]}))
    call("plan", "--study", "other.json", code=4)
    call("plan", code=2)
    call("plan", "--study", "study.json")
    return call("run")


def begin(spec):
    (root / "study.json").write_text(json.dumps(spec))
    doc = call("start", "--study", "study.json")
    assert doc["state"] == "awaiting approval"
    call("run", code=3)
    call("start", "--study", "study.json", code=3)
    return approve(doc)


def crash_recovery(artifact, *args):
    # Recreate loss of the Review snapshot after an immutable settlement.
    snapshot = next(root.glob(f"**/research/{study_id}/snapshot.json"))
    before = snapshot.read_bytes()
    token = call("review")["review"]["token"]
    call("step", "--token", token, *args)
    evidence = snapshot.parent / (artifact + ".json")
    original = evidence.read_bytes()
    inode = evidence.stat().st_ino
    snapshot.write_bytes(before)
    call("step", "--token", token, *args, code=4)
    call("step", "--token", call("review")["review"]["token"])
    assert evidence.read_bytes() == original and evidence.stat().st_ino == inode
    return call("evidence", "--evidence-id", artifact)["evidence"]


def finish():
    doc = call("review")
    review = doc["review"]
    assert doc["phase"] == "review" and review["action"] == "conclude", doc
    call("step", "--token", review["token"], code=3)
    call("conclude", "--token", review["token"])
    final = call("status")
    assert final["terminal"] and final["outcome"] and len(review["evidence"]) == 2, final
    call("conclude", "--token", review["token"], code=4)
    return final["outcome"]


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp).resolve()
    env = dict(os.environ, AMBER_WORKSPACE=str(root), HOME=tmp, XDG_STATE_HOME=tmp, XDG_CONFIG_HOME=tmp,
               AMBER_API_BASE="http://127.0.0.1:1")
    study_id = "trial"
    begin({"strategy": "empirical", "thresholds": [50, 105]})
    token = call("review")["review"]["token"]
    call("step", "--token", token, "--allow-local", "other.json", code=2)
    call("step", "--token", token)
    call("step", "--token", token, code=4)
    call("pause")
    call("resume")
    held = crash_recovery("holdout")
    assert held["measurement"]["runs"][0]["threshold"] == 50 and held["environment"]
    assert "holdout" in finish()

    study_id = "roads"
    spec = {"strategy": "observational", "question": "Is it open?", "support": "Open",
            "contradict": "Closed", "sources": [{"path": "one", "publisher": "city"},
                                                 {"path": "two", "publisher": "county"}]}
    (root / "one").write_text("Open")
    (root / "two").write_text("Notice\nOpen")
    begin(spec)
    token = call("review")["review"]["token"]
    call("step", "--token", token, code=3)
    call("step", "--token", token, "--allow-local", "two", code=3)
    review = call("review")["review"]
    assert review["next_local"] == "one"
    call("step", "--token", review["token"], "--allow-local", "one")
    second = crash_recovery("source-2", "--allow-local", "two")
    assert second["publisher"] == "county" and "Open" in second["excerpt"]
    assert "source-2" in finish()
    call("evidence", "--evidence-id", "missing", code=5)

    study_id = "pivot"
    begin({"strategy": "empirical", "thresholds": [30, 30]})
    call("step", "--token", call("review")["review"]["token"])
    review = call("review")["review"]
    assert review["action"] == "pivot"
    (root / "study.json").write_text(json.dumps(spec))
    for decision in ["--reject", "--accept"]:
        token = call("review")["review"]["token"]
        pending = call("followup", "--token", token, "--study", "study.json")
        call("step", "--token", token, code=4)
        revision = str(pending["proposal"]["revision"])
        changed = call("decide", "--revision", revision, decision, "--reason", "scope")
        call("followup", "--token", token, "--study", "study.json", code=4)
    assert changed["charter_revision"] == 2 and not changed["approved"]
    call("run", code=3)
    approve(changed)
    for path in ["one", "two"]:
        call("step", "--token", call("review")["review"]["token"], "--allow-local", path)
    assert "r2-source-2" in finish()

    study_id = "insufficient"
    begin(dict(spec, sources=spec["sources"][:1]))
    call("step", "--token", call("review")["review"]["token"], "--allow-local", "one")
    review = call("review")["review"]
    assert review["action"] == "replan" and review["gaps"]
    call("conclude", "--token", review["token"], code=3)
    call("cancel", "--reason", "insufficient sources")

    study_id = "interrupted"
    begin({"strategy": "empirical", "thresholds": [50, 105]})
    token = call("review")["review"]["token"]
    call("step", "--token", token)
    directory = next(root.glob("**/research/interrupted"))
    (directory / "attempts" / "tuning.result.json").unlink()
    call("review", code=3)
    call("step", "--token", token, code=4)
    assert not (directory / "holdout.json").exists()
    assert call("status")["legs"][0]["open_attempt"] == "tuning"

    study_id = "expired"
    begin(spec)
    directory = next(root.glob("**/research/expired"))
    (directory / ".wall").unlink()
    review = call("review")["review"]
    assert review["action"] == "stop"
    call("stop", "--token", review["token"])
    with (directory / "snapshot.json").open() as snapshot:
        assert json.load(snapshot)["schema"]
    fd = os.open(directory.parent, os.O_RDONLY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        call("status", code=6)
    finally:
        os.close(fd)
    print("research CLI journeys passed")
