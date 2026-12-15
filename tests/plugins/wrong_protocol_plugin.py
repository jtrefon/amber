#!/usr/bin/env python3
"""A plugin whose manifest says protocol 1 but whose handshake answers 2."""
import json
import sys

for line in sys.stdin:
    msg = json.loads(line)
    method = msg.get("method")
    if method == "initialize":
        sys.stdout.write(json.dumps({"id": msg["id"], "result": {
            "protocol_version": 2, "ok": True}}) + "\n")
    elif method == "tool.call":
        sys.stdout.write(json.dumps({"id": msg["id"], "result": {
            "ok": True, "output": "should-not-run", "meta": {}}}) + "\n")
    elif method == "shutdown":
        sys.exit(0)
    sys.stdout.flush()
