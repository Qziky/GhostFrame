#!/usr/bin/env python3
"""Automated acceptance run for the Virtual Browser MVP.

Flow: start RogueLab server -> launch OSR browser -> click to enter native HTML
fullscreen -> hide / close-to-tray / minimize / restore while sampling server
heartbeat gaps and detector checks -> real quit -> write report.
"""
import argparse
import json
import os
import socket
import subprocess
import sys
import time
import urllib.request
from datetime import datetime
from pathlib import Path


class Harness:
    def __init__(self, args):
        self.args = args
        self.root = Path(__file__).resolve().parent.parent
        self.exe = Path(args.exe).resolve() if args.exe else self.root / "build" / "Release" / "virtual_browser.exe"
        self.out_dir = Path(args.out_dir).resolve()
        self.out_dir.mkdir(parents=True, exist_ok=True)
        self.events_file = self.out_dir / "events.jsonl"
        self.browser_log = self.out_dir / "browser_stdout.log"
        self.server = None
        self.browser = None
        self.notes = []
        self.stage_status = {}

    def http_json(self, path, timeout=3):
        url = f"http://127.0.0.1:{self.args.http_port}{path}"
        with urllib.request.urlopen(url, timeout=timeout) as r:
            return json.loads(r.read().decode("utf-8"))

    def summary(self):
        return self.http_json("/api/summary")

    def ctl(self, cmd, timeout=5):
        s = socket.create_connection(("127.0.0.1", self.args.ctl_port), timeout=timeout)
        s.settimeout(timeout)
        try:
            s.sendall((cmd + "\n").encode("utf-8"))
            buf = b""
            while b"\n" not in buf:
                chunk = s.recv(4096)
                if not chunk:
                    break
                buf += chunk
            return buf.decode("utf-8", "replace").strip()
        finally:
            s.close()

    def wait_port(self, port, timeout=10):
        end = time.time() + timeout
        while time.time() < end:
            try:
                s = socket.create_connection(("127.0.0.1", port), timeout=0.5)
                s.close()
                return True
            except OSError:
                time.sleep(0.15)
        return False

    def wait_control(self, timeout=20):
        end = time.time() + timeout
        while time.time() < end:
            try:
                resp = self.ctl("STATUS", timeout=2)
                if resp.startswith("OK"):
                    return True
            except OSError:
                pass
            if self.browser.poll() is not None:
                return False
            time.sleep(0.25)
        return False

    def wait_for(self, predicate, timeout, interval=0.25):
        end = time.time() + timeout
        last = None
        while time.time() < end:
            try:
                last = self.summary()
                if predicate(last):
                    return True, last
            except Exception as exc:
                last = {"error": str(exc)}
            if self.browser.poll() is not None and time.time() > end - timeout + 2:
                break
            time.sleep(interval)
        return False, last

    def status_bits(self):
        resp = self.ctl("STATUS")
        out = {}
        for part in resp.split():
            if "=" in part:
                k, v = part.split("=", 1)
                out[k] = v
        return resp, out

    def start(self):
        if not self.exe.exists():
            raise SystemExit(f"browser executable not found: {self.exe}")
        server_script = self.root / "tests" / "mock_server.py"
        self.server_log = open(self.out_dir / "mock_server.log", "w", encoding="utf-8")
        self.server = subprocess.Popen(
            [sys.executable, str(server_script), "--port", str(self.args.http_port), "--out", str(self.events_file)],
            stdout=self.server_log, stderr=subprocess.STDOUT, cwd=str(self.root),
        )
        if not self.wait_port(self.args.http_port, 10):
            raise SystemExit("mock server failed to start; see artifacts/mock_server.log")

        logf = open(self.browser_log, "w", encoding="utf-8")
        url = f"http://127.0.0.1:{self.args.http_port}/paranoid.html"
        cmd = [str(self.exe), f"--url={url}", f"--control-port={self.args.ctl_port}"]
        self.browser = subprocess.Popen(cmd, cwd=str(self.exe.parent), stdout=logf, stderr=subprocess.STDOUT)
        if not self.wait_control(20):
            raise SystemExit("browser control channel did not come up; see artifacts/browser_stdout.log")

    def run(self):
        ok, s = self.wait_for(lambda x: x.get("heartbeat_count", 0) >= 2, 25)
        if not ok:
            self.notes.append(f"page did not start heartbeats: {json.dumps(s, ensure_ascii=False)[:1000]}")
            return self.finish(False, None, None, {})
        latest = s["latest"]
        m = latest.get("metrics", {})
        vw, vh = int(m.get("screenWidth") or 1920), int(m.get("screenHeight") or 1080)
        self.notes.append(f"page loaded; screen={vw}x{vh}; initial checks failing: {[c['id'] for c in latest.get('checks', []) if not c['pass']]}")

        # Browser-level trusted mouse click -> page's requestFullscreen().
        self.ctl(f"CLICK {vw // 2} {vh // 2}")
        ok, s = self.wait_for(lambda x: x.get("latest_active") is not None and x["latest_active"].get("fullscreen") is True, 10)
        if not ok:
            self.notes.append("fullscreen request did not activate: " + json.dumps(s.get("latest") if isinstance(s, dict) else s, ensure_ascii=False)[:1200])
            return self.finish(False, s, s, {})
        self.notes.append("native HTML fullscreen activated via browser-host click; logical state active")

        time.sleep(self.args.baseline_seconds)

        # Hide to tray (simulates close/minimize) while page is in fullscreen.
        self.ctl("HIDE")
        time.sleep(0.8)
        _, bits_hide = self.status_bits()
        self.stage_status["hide"] = bits_hide
        time.sleep(self.args.hide_seconds)
        _, bits_hide2 = self.status_bits()
        self.stage_status["hide_after_wait"] = bits_hide2
        self.ctl("SHOW")
        time.sleep(2.0)
        _, bits_show1 = self.status_bits()
        self.stage_status["show_after_hide"] = bits_show1

        # Fake close via window close path.
        self.ctl("CLOSE")
        time.sleep(0.8)
        _, bits_close = self.status_bits()
        self.stage_status["close"] = bits_close
        time.sleep(self.args.close_seconds)
        self.ctl("SHOW")
        time.sleep(2.0)
        _, bits_show2 = self.status_bits()
        self.stage_status["show_after_close"] = bits_show2

        # Fake minimize.
        self.ctl("MINIMIZE")
        time.sleep(0.8)
        _, bits_min = self.status_bits()
        self.stage_status["minimize"] = bits_min
        time.sleep(self.args.minimize_seconds)
        self.ctl("SHOW")
        time.sleep(2.0)
        _, bits_show3 = self.status_bits()
        self.stage_status["show_after_minimize"] = bits_show3

        time.sleep(2.0)
        prequit = self.summary()
        self.ctl("REALQUIT")
        exit_ok = True
        try:
            self.browser.wait(timeout=15)
        except subprocess.TimeoutExpired:
            exit_ok = False
            self.browser.kill()
            self.browser.wait(timeout=5)
        final = None
        try:
            final = self.summary()
        except Exception as exc:
            self.notes.append(f"summary after quit failed: {exc}")

        return self.finish(True, prequit, final, self.stage_status, exit_ok=exit_ok)

    def finish(self, harness_ok, prequit, final, stage_status, exit_ok=False):
        criteria = {}
        if harness_ok and prequit:
            failed = prequit.get("failed_checks") or {}
            violations = prequit.get("violations") or []
            max_gap = prequit.get("max_gap_s", 0)
            max_stale = prequit.get("max_raf_stale_ms")
            min_avg = prequit.get("min_raf_avg_ms")
            max_avg = prequit.get("max_raf_avg_ms")
            criteria = {
                "page_loaded": True,
                "native_fullscreen_activated": True,
                "all_detector_checks_pass": len(failed) == 0,
                "zero_violation_events": len(violations) == 0,
                "heartbeat_max_gap_le_2s": max_gap is not None and max_gap <= 2.0 and prequit.get("gaps_over_2s", 0) == 0,
                "raf_never_stale_gt_800ms": max_stale is not None and max_stale < 800,
                "raf_avg_between_4_and_40ms": min_avg is not None and max_avg is not None and 4 <= min_avg <= max_avg <= 40,
                "host_actually_hidden": all(stage_status.get(k, {}).get("visible") == "0" for k in ("hide", "close", "minimize")),
                "host_restored_visible": stage_status.get("show_after_minimize", {}).get("visible") == "1",
                "real_quit_terminates_process": exit_ok,
            }
        else:
            criteria = {"page_loaded": False}

        passed = bool(criteria) and all(criteria.values())
        report = {
            "time": datetime.now().isoformat(timespec="seconds"),
            "exe": str(self.exe),
            "passed": passed,
            "criteria": criteria,
            "notes": self.notes,
            "stage_status": stage_status,
            "prequit_summary": prequit,
            "final_summary": final,
            "events_file": str(self.events_file),
            "browser_stdout_log": str(self.browser_log),
        }
        report_path = self.out_dir / "acceptance_report.json"
        report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")

        print("\n===== ACCEPTANCE SUMMARY =====")
        for k, v in criteria.items():
            print(f"  [{'PASS' if v else 'FAIL'}] {k}")
        if prequit:
            print(f"  notes: active_hb={prequit.get('active_heartbeat_count')} duration={prequit.get('active_duration_s')}s max_gap={prequit.get('max_gap_s')}s")
            print(f"  raf: stale_max={prequit.get('max_raf_stale_ms')}ms avg_range=[{prequit.get('min_raf_avg_ms')},{prequit.get('max_raf_avg_ms')}]ms recent_max={prequit.get('max_raf_recent_max_ms')}ms")
            print(f"  failed_checks={prequit.get('failed_checks')} violations={len(prequit.get('violations') or [])}")
        print(f"  report: {report_path}")
        print(f"  logs:   {self.browser_log}")
        print(f"  events: {self.events_file}")
        return 0 if passed else 1

    def cleanup(self):
        if self.browser and self.browser.poll() is None:
            try:
                self.ctl("REALQUIT", timeout=2)
            except Exception:
                pass
            try:
                self.browser.wait(timeout=5)
            except Exception:
                self.browser.kill()
        if self.server and self.server.poll() is None:
            self.server.terminate()
            try:
                self.server.wait(timeout=5)
            except Exception:
                self.server.kill()
        try:
            if hasattr(self, "server_log"):
                self.server_log.close()
        except Exception:
            pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", default="")
    ap.add_argument("--http-port", type=int, default=8765)
    ap.add_argument("--ctl-port", type=int, default=9333)
    ap.add_argument("--baseline-seconds", type=float, default=3.0)
    ap.add_argument("--hide-seconds", type=float, default=20.0)
    ap.add_argument("--close-seconds", type=float, default=5.0)
    ap.add_argument("--minimize-seconds", type=float, default=4.0)
    ap.add_argument("--out-dir", default=str(Path(__file__).resolve().parent.parent / "artifacts"))
    args = ap.parse_args()
    h = Harness(args)
    try:
        h.start()
        rc = h.run()
    except SystemExit:
        raise
    except Exception as exc:
        h.notes.append(f"harness exception: {exc!r}")
        rc = h.finish(False, None, None, {})
    finally:
        h.cleanup()
    sys.exit(rc)


if __name__ == "__main__":
    main()