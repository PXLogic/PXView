#!/usr/bin/env python3
"""P0 baseline scenario for the PXView thread-model refactor.

Purpose
-------
Phase 0 of ``doc/thread-model-refactor-plan.md`` is measurement only: run a
representative workload on the headless daemon (``pxviewd``) with the P0
runtime instrumentation enabled and record a baseline JSON that later phases
can be compared against.

The workload mirrors the #23 report and the plan's Phase 0 exit criteria:

  * 25 logic channels on the built-in demo device (32 logic channels available,
    so no hardware is needed and the run is reproducible in CI),
  * rename every channel via MCP (each write triggers
    ``apply_device_options() -> SigSession::reload()``),
  * timed captures with concurrent API polling from several client threads
    (get_capture_status / get_channels / get_session_status),
  * save + load of the captured session,
  * dump the P0 metrics collected in the daemon:
      data_mutex hold times (feed / refresh / other), check_update lock-skip
      counts, reload latency, capture start/stop latency, main-thread UI lag.

No race is fixed here; the script only measures and records.

Usage
-----
    python tools/p0_baseline.py --exe install.dir/bin/pxviewd.exe \
        --out p0_baseline.json

    # against an already-running daemon started with PXVIEW_METRICS=1:
    python tools/p0_baseline.py --no-launch --url http://127.0.0.1:10110/mcp

Env:
    PXVIEW_METRICS=1 is set for the launched daemon automatically.
    ASAN_OPTIONS / TSAN_OPTIONS are inherited unchanged so the same script
    runs under the sanitizer CI jobs.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import tempfile
import threading
import time
import traceback
from pathlib import Path
from typing import Any, Dict, List, Optional


def _ensure_pxview_automation() -> None:
    try:
        import pxview_automation  # noqa: F401
        return
    except ImportError:
        pass
    repo_src = Path(__file__).resolve().parent.parent / "pxview-automation" / "src"
    if repo_src.is_dir() and str(repo_src) not in sys.path:
        sys.path.insert(0, str(repo_src))


_ensure_pxview_automation()

from pxview_automation import McpClient, PXViewProcess  # noqa: E402


def log(msg: str) -> None:
    print(f"[p0-baseline] {msg}", flush=True)


def _find_default_exe() -> str:
    repo = Path(__file__).resolve().parent.parent
    if sys.platform.startswith("win"):
        cands = [
            repo / "install.dir" / "bin" / "pxviewd.exe",
            repo / "install.dir" / "bin" / "PXView.exe",
        ]
    else:
        cands = [
            repo / "install.dir" / "usr" / "bin" / "pxviewd",
            repo / "install.dir" / "usr" / "bin" / "PXView",
        ]
    for c in cands:
        if c.is_file():
            return str(c)
    return ""


def run_concurrent_pollers(
    url: str,
    stop_event: threading.Event,
    errors: List[str],
    counters: Dict[str, int],
    workers: int = 4,
) -> List[threading.Thread]:
    """Poll read-only MCP tools from several threads during capture."""

    def poller(idx: int) -> None:
        try:
            client = McpClient(url=url, timeout=60.0, max_retries=2, retry_delay=0.5)
            client.connect()
        except Exception as exc:  # noqa: BLE001
            errors.append(f"poller{idx} connect: {exc}")
            return
        try:
            calls = 0
            while not stop_event.is_set():
                try:
                    if idx % 3 == 0:
                        client.get_capture_status(timeout=30.0)
                    elif idx % 3 == 1:
                        client.get_channels(timeout=30.0)
                    else:
                        client.get_session_status(timeout=30.0)
                    calls += 1
                except Exception as exc:  # noqa: BLE001
                    errors.append(f"poller{idx}: {type(exc).__name__}: {exc}")
                    break
                time.sleep(0.1)
            counters[f"poller{idx}_calls"] = calls
        finally:
            try:
                client.disconnect()
            except Exception:  # noqa: BLE001
                pass

    threads = [
        threading.Thread(target=poller, args=(i,), name=f"p0-poller-{i}", daemon=True)
        for i in range(workers)
    ]
    for t in threads:
        t.start()
    return threads


def timed_capture(
    client: McpClient,
    device_id: str,
    channels: List[int],
    sample_rate: int,
    duration_s: float,
    url: str,
    poll_workers: int,
) -> Dict[str, Any]:
    """Start a timed capture, poll concurrently while it runs, wait for end."""
    log(f"capture: {len(channels)} ch, {sample_rate} Hz, {duration_s}s, "
        f"{poll_workers} concurrent pollers")
    client.start_capture(
        device_id,
        {"digitalChannels": channels, "digitalSampleRate": sample_rate},
        {"timedCaptureMode": {"durationSeconds": duration_s}},
        timeout=120.0,
    )

    stop_event = threading.Event()
    errors: List[str] = []
    counters: Dict[str, int] = {}
    pollers = run_concurrent_pollers(url, stop_event, errors, counters, poll_workers)

    wait_timeout = max(duration_s * 10.0, 60.0)
    try:
        client.wait_capture(timeout_seconds=wait_timeout, timeout=wait_timeout + 30.0)
    finally:
        stop_event.set()
        for t in pollers:
            t.join(timeout=30.0)

    time.sleep(0.5)
    try:
        status = client.get_capture_status(timeout=30.0)
    except Exception as exc:  # noqa: BLE001
        status = {"error": str(exc)}
    return {
        "status": status,
        "poller_calls": counters,
        "poller_errors": errors[:20],
    }


def rename_all_channels(client: McpClient, count: int, suffix: str = "") -> List[int]:
    """Rename channels 0..count-1; each write triggers a reload in the daemon.

    Returns the indices whose rename call raised.
    """
    failed: List[int] = []
    for i in range(count):
        name = f"P0_SIG_{i:02d}{suffix}"
        try:
            client.configure_channel(i, name=name, timeout=60.0)
        except Exception as exc:  # noqa: BLE001
            log(f"rename ch{i} failed: {exc}")
            failed.append(i)
    return failed


def main() -> int:
    ap = argparse.ArgumentParser(description="PXView P0 baseline scenario")
    ap.add_argument("--exe", default=os.environ.get("PXVIEW_EXE_PATH", ""),
                    help="pxviewd / PXView executable to launch (default: auto)")
    ap.add_argument("--url", default=os.environ.get("PXVIEW_MCP_URL",
                                                    "http://127.0.0.1:10110/mcp"))
    ap.add_argument("--port", type=int, default=10110)
    ap.add_argument("--ws-port", type=int, default=10430)
    ap.add_argument("--no-launch", action="store_true",
                    help="connect to an already running daemon")
    ap.add_argument("--startup-timeout", type=float, default=240.0)
    ap.add_argument("--channels", type=int, default=25)
    ap.add_argument("--sample-rate", type=int, default=1_000_000)
    ap.add_argument("--duration", type=float, default=3.0)
    ap.add_argument("--rounds", type=int, default=2,
                    help="number of capture rounds")
    ap.add_argument("--pollers", type=int, default=4,
                    help="concurrent MCP poller threads during capture")
    ap.add_argument("--skip-save-load", action="store_true")
    ap.add_argument("--stop-test", action=argparse.BooleanOptionalAction,
                    default=True,
                    help="start a long capture and stop it early (stop latency)")
    ap.add_argument("--out", default="", help="write baseline JSON here")
    ap.add_argument("--log", default="", help="daemon stdout/stderr log path")
    args = ap.parse_args()

    # Metrics are only collected when the daemon sees PXVIEW_METRICS != 0.
    os.environ["PXVIEW_METRICS"] = "1"

    report: Dict[str, Any] = {
        "schema": "pxview-p0-baseline/1",
        "started_at": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "params": {
            "channels": args.channels,
            "sample_rate": args.sample_rate,
            "duration_s": args.duration,
            "rounds": args.rounds,
            "pollers": args.pollers,
        },
        "platform": sys.platform,
        "errors": [],
    }

    proc: Optional[PXViewProcess] = None
    client: Optional[McpClient] = None
    exit_code = 0

    try:
        if not args.no_launch:
            exe = args.exe or _find_default_exe()
            if not exe or not os.path.isfile(exe):
                raise RuntimeError(f"pxviewd executable not found: {exe!r}")
            report["exe"] = exe
            log(f"launching {exe}")
            proc = PXViewProcess(
                exe_path=exe,
                port=args.port,
                ws_port=args.ws_port,
                startup_timeout=args.startup_timeout,
                log_file=args.log or None,
            )
            proc.start()

        client = McpClient(url=args.url, timeout=120.0, max_retries=3, retry_delay=1.0)
        if not client.wait_for_server(timeout=args.startup_timeout, interval=1.0):
            raise RuntimeError(f"daemon not reachable at {args.url}")
        client.connect()
        log("connected to MCP")

        devices = client.get_devices(include_simulation_devices=True)
        demo = next((d for d in devices if d.get("is_demo")), None)
        if demo is None:
            raise RuntimeError("demo device not found")
        device_id = demo["id"]
        report["device_id"] = device_id
        try:
            client.connect_device(device_id, timeout=60.0)
        except Exception as exc:  # noqa: BLE001
            log(f"connect_device note: {exc}")

        channels = list(range(min(args.channels, 32)))
        report["params"]["channels"] = len(channels)

        # ---------------- Phase A: rename all channels (each -> reload) ----
        t0 = time.time()
        rename_failed = rename_all_channels(client, len(channels))
        report["rename_phase"] = {
            "elapsed_s": round(time.time() - t0, 3),
            "failed_channels": rename_failed,
        }
        log(f"renamed {len(channels)} channels in {report['rename_phase']['elapsed_s']}s "
            f"(failed={len(rename_failed)})")

        # Verify names survived the reload-triggering writes.
        mismatches: List[Dict[str, Any]] = []
        try:
            chans = client.get_channels(timeout=60.0)
            by_idx = {int(c.get("index", -1)): c for c in chans if isinstance(c, dict)}
            for i in channels:
                got = (by_idx.get(i) or {}).get("name", "")
                want = f"P0_SIG_{i:02d}"
                if got != want:
                    mismatches.append({"index": i, "want": want, "got": got})
        except Exception as exc:  # noqa: BLE001
            report["errors"].append(f"get_channels verify: {exc}")
        report["name_mismatches"] = mismatches
        if mismatches:
            log(f"WARNING: {len(mismatches)} channel name mismatches after rename/reload")

        # ---------------- Phase B: capture rounds -------------------------
        rounds: List[Dict[str, Any]] = []
        for r in range(args.rounds):
            try:
                res = timed_capture(client, device_id, channels, args.sample_rate,
                                    args.duration, args.url, args.pollers)
                res["round"] = r
                rounds.append(res)
                state = (res.get("status") or {}).get("state")
                log(f"round {r}: state={state} pollers={res['poller_calls']} "
                    f"errors={len(res['poller_errors'])}")
            except Exception as exc:  # noqa: BLE001
                msg = f"round {r}: {type(exc).__name__}: {exc}"
                report["errors"].append(msg)
                log(msg)
                exit_code = 1

            # Between rounds: rename again (reload while idle, post-capture).
            if r + 1 < args.rounds:
                suffix = f"_r{r}"
                rename_all_channels(client, len(channels), suffix=suffix)

        # Re-verify names after the capture rounds + inter-round renames.
        try:
            chans = client.get_channels(timeout=60.0)
            by_idx = {int(c.get("index", -1)): c for c in chans if isinstance(c, dict)}
            expected_suffix = f"_r{args.rounds - 2}" if args.rounds >= 2 else ""
            post_mismatches = []
            for i in channels:
                got = (by_idx.get(i) or {}).get("name", "")
                want = f"P0_SIG_{i:02d}{expected_suffix}"
                if got != want:
                    post_mismatches.append({"index": i, "want": want, "got": got})
            report["post_capture_name_mismatches"] = post_mismatches
        except Exception as exc:  # noqa: BLE001
            report["errors"].append(f"post get_channels: {exc}")

        # ---------------- Phase C: save + load ----------------------------
        if not args.skip_save_load:
            tmpdir = tempfile.mkdtemp(prefix="pxview_p0_")
            pxc = os.path.join(tmpdir, "p0_baseline.pxc")
            t0 = time.time()
            try:
                client.save_capture(pxc, timeout=180.0)
                save_s = round(time.time() - t0, 3)
                t1 = time.time()
                client.load_capture(pxc, timeout=180.0)
                load_s = round(time.time() - t1, 3)
                report["save_load"] = {"save_s": save_s, "load_s": load_s,
                                       "file_bytes": os.path.getsize(pxc) if os.path.exists(pxc) else 0}
                log(f"save={save_s}s load={load_s}s")
            except Exception as exc:  # noqa: BLE001
                report.setdefault("save_load", {})["error"] = f"{type(exc).__name__}: {exc}"
                report["errors"].append(f"save/load: {exc}")
                log(f"save/load failed: {exc}")

        # ---------------- Phase D: early stop (stop latency) --------------
        if args.stop_test:
            log("early-stop test")
            t0 = time.time()
            try:
                client.start_capture(
                    device_id,
                    {"digitalChannels": channels,
                     "digitalSampleRate": args.sample_rate},
                    {"timedCaptureMode": {"durationSeconds": 30}},
                    timeout=120.0,
                )
                time.sleep(1.0)
                t1 = time.time()
                client.stop_capture(timeout=60.0)
                stop_call_s = round(time.time() - t1, 3)
                state = None
                settle_s = None
                for _ in range(300):
                    st = client.get_capture_status(timeout=30.0)
                    state = (st or {}).get("state")
                    if state not in ("capturing", "starting", "paused"):
                        settle_s = round(time.time() - t1, 3)
                        break
                    time.sleep(0.1)
                report["early_stop"] = {
                    "stop_call_s": stop_call_s,
                    "settle_s": settle_s,
                    "state": state,
                    "total_s": round(time.time() - t0, 3),
                }
                log(f"early stop: call={stop_call_s}s settle={settle_s}s state={state}")
            except Exception as exc:  # noqa: BLE001
                report["errors"].append(f"early stop: {type(exc).__name__}: {exc}")
                log(f"early stop failed: {exc}")

        # ---------------- Metrics ------------------------------------------
        try:
            status = client.get_session_status(timeout=60.0, include="metrics")
            report["runtime_metrics"] = status.get("runtimeMetrics", {})
            if not report["runtime_metrics"]:
                report["errors"].append(
                    "runtimeMetrics empty — daemon built without P0 metrics or "
                    "PXVIEW_METRICS not set")
        except Exception as exc:  # noqa: BLE001
            report["errors"].append(f"get_session_status(metrics): {exc}")

        report["rounds"] = rounds

    except Exception as exc:  # noqa: BLE001
        report["errors"].append(f"fatal: {type(exc).__name__}: {exc}")
        traceback.print_exc()
        exit_code = 1
    finally:
        if client is not None:
            for fn in ("stop_capture", "close_capture"):
                try:
                    getattr(client, fn)(timeout=15.0)
                except Exception:  # noqa: BLE001
                    pass
            try:
                client.disconnect()
            except Exception:  # noqa: BLE001
                pass
        if proc is not None:
            try:
                proc.stop()
            except Exception:  # noqa: BLE001
                pass

    report["finished_at"] = time.strftime("%Y-%m-%dT%H:%M:%S%z")

    if args.out:
        out_path = Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2, ensure_ascii=False),
                            encoding="utf-8")
        log(f"wrote {out_path}")

    print(json.dumps(report, indent=2, ensure_ascii=False))
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
