#!/usr/bin/env python3
"""Local RogueLab server: serves the paranoid detector and records heartbeats.

Heartbeat continuity is measured on server arrival time, which is what a real
server-side enforcement system would observe.
"""
import argparse
import json
import os
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse

STATE_LOCK = threading.Lock()
HEARTBEATS = []
EVENTS = []
VIOLATIONS = []
OUT_FILE = None
LAB_DIR = None


def append_jsonl(record):
    if not OUT_FILE:
        return
    try:
        with open(OUT_FILE, "a", encoding="utf-8") as f:
            f.write(json.dumps(record, ensure_ascii=False) + "\n")
    except OSError:
        pass


def record_payload(payload):
    now = time.time()
    ptype = payload.get("type")
    rec = {"server_t": now, "payload": payload}
    with STATE_LOCK:
        if ptype == "heartbeat":
            HEARTBEATS.append(rec)
        elif ptype == "violation":
            VIOLATIONS.append(rec)
        else:
            EVENTS.append(rec)
    append_jsonl(rec)


def build_summary():
    now = time.time()
    with STATE_LOCK:
        hbs = list(HEARTBEATS)
        events = list(EVENTS)
        violations = list(VIOLATIONS)
    active = [h for h in hbs if h["payload"].get("activated")]
    gaps = []
    for i in range(1, len(active)):
        gaps.append(active[i]["server_t"] - active[i - 1]["server_t"])

    latest = hbs[-1] if hbs else None
    latest_active = active[-1] if active else None
    failed = {}
    for h in active:
        for c in h["payload"].get("checks", []):
            if not c.get("pass"):
                failed[c.get("id", "?")] = failed.get(c.get("id", "?"), 0) + 1

    raf_stale = [h["payload"].get("raf", {}).get("stale", 0) for h in active]
    raf_avg = [h["payload"].get("raf", {}).get("avg", 0) for h in active]
    raf_recent_max = [h["payload"].get("raf", {}).get("recentMax", 0) for h in active]

    return {
        "server_t": now,
        "heartbeat_count": len(hbs),
        "active_heartbeat_count": len(active),
        "first_heartbeat_t": hbs[0]["server_t"] if hbs else None,
        "last_heartbeat_t": hbs[-1]["server_t"] if hbs else None,
        "active_first_t": active[0]["server_t"] if active else None,
        "active_last_t": active[-1]["server_t"] if active else None,
        "active_duration_s": round(active[-1]["server_t"] - active[0]["server_t"], 3) if len(active) > 1 else 0,
        "max_gap_s": round(max(gaps), 4) if gaps else 0,
        "top_gaps_s": [round(g, 4) for g in sorted(gaps, reverse=True)[:8]],
        "gaps_over_2s": sum(1 for g in gaps if g > 2.0),
        "failed_checks": failed,
        "max_raf_stale_ms": round(max(raf_stale), 2) if raf_stale else None,
        "min_raf_avg_ms": round(min(raf_avg), 2) if raf_avg else None,
        "max_raf_avg_ms": round(max(raf_avg), 2) if raf_avg else None,
        "max_raf_recent_max_ms": round(max(raf_recent_max), 2) if raf_recent_max else None,
        "violations": [v["payload"] for v in violations[-30:]],
        "events": [e["payload"] for e in events[-60:]],
        "latest": latest["payload"] if latest else None,
        "latest_active": latest_active["payload"] if latest_active else None,
    }


class Handler(BaseHTTPRequestHandler):
    server_version = "RogueLab/1.0"

    def log_message(self, fmt, *args):
        pass

    def _send_json(self, obj, code=200):
        data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def _send_file(self, path):
        if not os.path.isfile(path):
            self.send_error(404)
            return
        with open(path, "rb") as f:
            data = f.read()
        ctype = "text/html; charset=utf-8" if path.endswith(".html") else "application/octet-stream"
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        path = urlparse(self.path).path
        if path == "/api/summary":
            self._send_json(build_summary())
            return
        if path == "/api/health":
            self._send_json({"ok": True, "t": time.time()})
            return
        if path in ("/", "/paranoid.html", "/index.html"):
            self._send_file(os.path.join(LAB_DIR, "paranoid.html"))
            return
        rel = os.path.normpath(path.lstrip("/"))
        if rel.startswith("..") or os.path.isabs(rel):
            self.send_error(403)
            return
        self._send_file(os.path.join(LAB_DIR, rel))

    def do_POST(self):
        path = urlparse(self.path).path
        if path != "/api/event":
            self.send_error(404)
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(length) if length > 0 else b"{}"
            payload = json.loads(raw.decode("utf-8"))
            if not isinstance(payload, dict):
                raise ValueError("not an object")
        except Exception as exc:
            self._send_json({"ok": False, "error": str(exc)}, code=400)
            return
        record_payload(payload)
        self._send_json({"ok": True, "server_t": time.time()})


def main():
    global OUT_FILE, LAB_DIR
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--out", default=os.path.join(os.path.dirname(__file__), "..", "..", "artifacts", "events.jsonl"))
    ap.add_argument("--lab", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "rogue-lab"))
    args = ap.parse_args()
    LAB_DIR = os.path.abspath(args.lab)
    OUT_FILE = os.path.abspath(args.out)
    os.makedirs(os.path.dirname(OUT_FILE), exist_ok=True)
    with open(OUT_FILE, "w", encoding="utf-8") as f:
        f.write(json.dumps({"server_t": time.time(), "payload": {"type": "server-started", "lab": LAB_DIR}}) + "\n")

    httpd = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    print(f"RogueLab server listening on http://127.0.0.1:{args.port} out={OUT_FILE}", flush=True)
    httpd.serve_forever()


if __name__ == "__main__":
    main()