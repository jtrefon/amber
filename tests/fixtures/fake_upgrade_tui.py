#!/usr/bin/env python3
"""Scripted stand-in for the 0.8.9 and 0.9.0 TUIs used by upgrade-check tests.

It reads and writes the same scratch XDG/project files `tools/upgrade_check.py`
asserts, so the tool's orchestration, migration assertions, rollback phase,
fallback diagnostics and failure paths can be tested without the released
0.8.9 artifact. Test-only fixture: never shipped.
"""
import json
import os
import subprocess
import sys
import tty
from pathlib import Path

OLD = "0.8.9"
NEW = "0.9.0"


def say(text):
    os.write(1, (text + "\n").encode("utf-8"))


def prompt():
    os.write(1, "❯ ".encode("utf-8"))


def config_dir():
    return Path(os.environ["XDG_CONFIG_HOME"]) / "amber"


def workspace():
    return Path(os.environ.get("AMBER_WORKSPACE") or os.getcwd())


def read_kv(path):
    values = {}
    if not path.exists():
        return values
    for line in path.read_text(encoding="utf-8").splitlines():
        if "=" in line and not line.lstrip().startswith("#"):
            key, value = line.split("=", 1)
            values[key.strip()] = value.strip()
    return values


def mask_key(key):
    return "****" if len(key) <= 8 else key[:3] + "..." + key[-4:]


def write_secret(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.parent.chmod(0o700)
    path.write_text(text, encoding="utf-8")
    path.chmod(0o600)


def save_session(text):
    sessions = Path(os.environ["XDG_STATE_HOME"]) / "amber/projects/fake-project/sessions"
    sessions.mkdir(parents=True, exist_ok=True)
    path = sessions / "fake-session.json"
    data = {"id": "fake-session", "messages": [{"role": "user", "content": text}]}
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    path.chmod(0o600)


def new_startup(fault):
    cfg = config_dir()
    global_config = cfg / "config"
    if not global_config.exists():
        write_secret(global_config, "provider=custom\napi_key=\n")
        say(f"info: wrote default config to {global_config}")
    amber_conf = workspace() / "amber.conf"
    if amber_conf.exists() and "compression_target_pct=bogus" in amber_conf.read_text(
        encoding="utf-8"
    ):
        say('config: compression_target_pct="bogus" is not a number; using default')
    profiles = cfg / "profiles"
    if not profiles.exists() and fault != "no-profile":
        values = read_kv(amber_conf)
        profile = {
            "version": 1,
            "name": "default",
            "provider": "custom",
            "flavor": "openai",
            "api_base": values.get("api_base", ""),
            "api_key": values.get("api_key", ""),
            "model": values.get("model", ""),
        }
        write_secret(profiles / "default.json", json.dumps(profile, indent=2) + "\n")


def plugin_path(pid):
    return config_dir() / "plugins" / pid / "plugin.conf"


def handle_slash(command, fault):
    parts = command.split()
    if command.strip() == "/quit":
        say("[amber] exit-ready")
        return False
    if command.startswith("/set plugin off "):
        pid = parts[-1]
        write_secret(plugin_path(pid), f"# amber plugin state: {pid}\nenabled=0\n")
        say(f"plugin {pid} off")
    elif command.startswith("/profile list"):
        profiles = config_dir() / "profiles"
        names = sorted(p.stem for p in profiles.glob("*.json")) if profiles.is_dir() else []
        for name in names:
            data = json.loads((profiles / f"{name}.json").read_text(encoding="utf-8"))
            key = data.get("api_key", "")
            shown = key if fault == "leak-key" else mask_key(key)
            say(f"{name} {data.get('model', '')} {shown}")
        if not names:
            say("no profiles")
    elif command.startswith("/get model"):
        pin = workspace() / ".amber/profile"
        name = pin.read_text(encoding="utf-8").strip() if pin.exists() else "default"
        profile = config_dir() / "profiles" / f"{name}.json"
        model = ""
        if profile.exists():
            model = json.loads(profile.read_text(encoding="utf-8")).get("model", "")
        say(f"model: {model}")
    elif command.startswith("/session history"):
        refs = subprocess.run(
            ["git", "-C", str(workspace()), "for-each-ref", "--format=%(refname)",
             "refs/amber/checkpoints"],
            capture_output=True, text=True,
        ).stdout
        say("checkpoints (newest first)")
        if refs.strip():
            say("turn 1")
    elif command.startswith("/get plugin info"):
        pid = parts[-1]
        path = plugin_path(pid)
        enabled = path.exists() and "enabled=1" in path.read_text(encoding="utf-8")
        say(pid)
        say("state: on" if enabled else "state: off")
    return True


def write_note(old, new):
    note = workspace() / "note.txt"
    if note.exists() and note.read_text(encoding="utf-8") == old + "\n":
        note.write_text(new + "\n", encoding="utf-8")


def handle_prompt(text, role):
    if "UPGRADE-OLD" in text:
        write_note("one", "two")
        save_session(text)
        say("UPGRADE-OLD-DONE")
    elif "UPGRADE-ROLLBACK" in text and role == "old":
        write_note("three", "four")
        save_session(text)
        say("UPGRADE-ROLLBACK-DONE")
    elif "UPGRADE-NEW" in text:
        say("context: UPGRADE-OLD-DONE")
        say("UPGRADE-CONTEXT-CARRIED")
    elif "UPGRADE-CHECKPOINT" in text:
        write_note("two", "three")
        subprocess.run(
            ["git", "-C", str(workspace()), "update-ref",
             "refs/amber/checkpoints/fake-session", "HEAD"],
            check=True, capture_output=True, text=True,
        )
        save_session(text)
        say("UPGRADE-CHECKPOINT-DONE")
    else:
        say("UPGRADE-UNEXPECTED")


def main():
    role = sys.argv[1] if len(sys.argv) > 1 else "new"
    args = sys.argv[2:]
    if "--version" in args:
        say("amber " + (OLD if role == "old" else NEW))
        return 0
    fault = os.environ.get("AMBER_UPGRADE_FAKE_FAULT", "")
    if role == "old" and fault == "old-crash":
        say("fake old binary crashed before startup")
        return 3
    if role == "old" and fault == "rollback-drops-profile":
        default = config_dir() / "profiles" / "default.json"
        if default.exists():
            default.unlink()
    if role == "new":
        new_startup(fault)
    if sys.stdin.isatty():
        tty.setraw(0)
    prompt()
    buf = ""
    while True:
        chunk = os.read(0, 1)
        if not chunk:
            return 0
        char = chunk.decode("utf-8", "replace")
        if char == "\x07":
            command, buf = buf, ""
            if not handle_slash(command, fault):
                return 0
            prompt()
        elif char in ("\r", "\n"):
            text, buf = buf, ""
            handle_prompt(text, role)
            prompt()
        elif char == "\x03":
            say("[amber] exit-ready")
            return 0
        else:
            buf += char


if __name__ == "__main__":
    sys.exit(main())
