"""Fresh CLI processes share only an isolated project and its durable state."""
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
    call("plan", "--study", "study.json")
    return call("run")


def begin(spec):
    (root / "study.json").write_text(json.dumps(spec))
    doc = call("start", "--study", "study.json")
    assert doc["state"] == "awaiting approval"
    call("run", code=3)
    call("start", "--study", "study.json", code=3)
    return approve(doc)


def finish():
    doc = call("review")
    review = doc["review"]
    assert doc["phase"] == "review" and review["action"] == "conclude", doc
    call("step", "--token", review["token"], code=3)
    call("conclude", "--token", review["token"])
    final = call("status")
    assert final["terminal"] and final["outcome"] and final["evidence_count"] == 2, final
    call("conclude", "--token", review["token"], code=4)
    return final["outcome"]


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp).resolve()
    env = dict(os.environ, HOME=tmp, XDG_STATE_HOME=tmp, XDG_CONFIG_HOME=tmp,
               AMBER_API_BASE="http://127.0.0.1:1")
    study_id = "trial"
    begin({"strategy": "empirical", "thresholds": [50, 105]})
    token = call("review")["review"]["token"]
    call("step", "--token", token)
    call("step", "--token", token, code=4)
    call("pause")
    call("resume")
    call("step", "--token", call("review")["review"]["token"])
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
    for path in ["one", "two"]:
        review = call("review")["review"]
        assert review["next_local"] == path
        call("step", "--token", review["token"], "--allow-local", path)
    assert "source-2" in finish()
    print("research CLI journeys passed")
