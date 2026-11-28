#!/usr/bin/env python3
"""TickWarden host dashboard (Windows/macOS/Linux, Python 3.8+, stdlib only).

Connects to `twbridge` running on the QNX 8.0 target, keeps a short history
of every supervised task, and serves a live web dashboard.

    python3 host/dashboard.py --target 127.0.0.1:7777 --port 8080
    open http://127.0.0.1:8080

Copyright (c) 2026 QuietStack Labs. MIT License.
"""
import argparse
import collections
import json
import os
import socket
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
HISTORY = 600  # samples per task kept for the timeline

state = {
    "hello": None,
    "snapshot": None,
    "connected": False,
    "error": "",
    "history": collections.defaultdict(lambda: collections.deque(maxlen=HISTORY)),
    "events": collections.deque(maxlen=50),
}
lock = threading.Lock()
cond = threading.Condition(lock)
last_state = {}


def note_transitions(snap):
    for t in snap.get("tasks", []):
        key = (t["slot"], t["pid"])
        prev = last_state.get(key)
        if prev != t["state"]:
            if prev is not None or t["state"] != "OK":
                state["events"].appendleft({
                    "t": time.strftime("%H:%M:%S"),
                    "task": t["name"],
                    "pid": t["pid"],
                    "from": prev or "-",
                    "to": t["state"],
                })
            last_state[key] = t["state"]


def reader(target):
    host, port = target.rsplit(":", 1)
    while True:
        try:
            with socket.create_connection((host, int(port)), timeout=5) as s:
                s.settimeout(5)
                f = s.makefile("r", encoding="utf-8")
                with cond:
                    state["connected"], state["error"] = True, ""
                for line in f:
                    line = line.strip()
                    if not line:
                        continue
                    msg = json.loads(line)
                    with cond:
                        if "hello" in msg:
                            state["hello"] = msg
                            continue
                        state["snapshot"] = msg
                        note_transitions(msg)
                        for t in msg.get("tasks", []):
                            h = state["history"][f'{t["name"]}#{t["pid"]}']
                            h.append([t["jitter_last_ns"], t["resp_last_ns"]])
                        cond.notify_all()
        except Exception as e:  # reconnect forever; the target may reboot
            with cond:
                state["connected"], state["error"] = False, str(e)
                cond.notify_all()
            time.sleep(1)


def payload():
    snap = state["snapshot"] or {"tasks": []}
    return json.dumps({
        "hello": state["hello"],
        "connected": state["connected"],
        "error": state["error"],
        "snapshot": snap,
        "history": {k: list(v) for k, v in state["history"].items()},
        "events": list(state["events"]),
    })


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        if self.path in ("/", "/index.html"):
            with open(os.path.join(HERE, "dashboard.html"), "rb") as fh:
                body = fh.read()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == "/events":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            try:
                while True:
                    with cond:
                        cond.wait(timeout=1.0)
                        data = payload()
                    self.wfile.write(f"data: {data}\n\n".encode())
                    self.wfile.flush()
                    time.sleep(0.2)
            except (BrokenPipeError, ConnectionResetError):
                return
        else:
            self.send_error(404)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--target", default="127.0.0.1:7777", help="twbridge host:port")
    ap.add_argument("--port", type=int, default=8080, help="local web port")
    args = ap.parse_args()
    threading.Thread(target=reader, args=(args.target,), daemon=True).start()
    srv = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    print(f"TickWarden dashboard on http://127.0.0.1:{args.port}  (target {args.target})")
    srv.serve_forever()


if __name__ == "__main__":
    main()
