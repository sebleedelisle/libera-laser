#!/usr/bin/env python3
"""Run only isolated simulated receivers. Never discover physical controllers."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import time

DRIVERS = ("helios", "lasercube-usb", "lasercube-net", "etherdream", "idn", "libera",
           "libera-raw", "avb", "plugin", "plugin-frame")
if (Path(__file__).resolve().parents[3] / "src/ndi/NdiController.cpp").is_file():
    DRIVERS += ("ndi",)
FAULTS = {
    "corrupt": DRIVERS,
    "duplicate": ("helios", "lasercube-usb"),
    "blanking": ("helios", "lasercube-usb"),
    "jitter": ("helios", "lasercube-usb", "lasercube-net", "etherdream", "idn"),
    "disconnect": ("helios", "lasercube-usb"),
    "timeout": ("helios", "lasercube-usb"),
    "stall": ("helios", "lasercube-usb", "avb", "idn", "plugin", "plugin-frame"),
    "delay": ("etherdream", "lasercube-net"),
    "bad_buffer": ("lasercube-net",),
    "lost_ack": ("lasercube-net",),
    "loss": ("idn",),
    "reorder": ("idn",),
    "drift": ("lasercube-usb", "etherdream", "lasercube-net"),
}
METRICS = ("generated checked packets errors arrival_pps max_gap_ms starved_ms peak_buffer "
           "empty_intervals overflows injected post_fault_packets callback_ms elapsed_s").split()
DEFAULT = Path("build/laser-qa")


def duration(value):
    match = re.fullmatch(r"(\d+(?:\.\d+)?)(ms|s|m|h)?", value)
    if not match:
        raise argparse.ArgumentTypeError("Use a duration such as 2s, 10m or 8h")
    n = float(match[1]) * {None: 1, "ms": .001, "s": 1, "m": 60, "h": 3600}[match[2]]
    if not .25 <= n <= 86400:
        raise argparse.ArgumentTypeError("Duration must be 250ms to 24h")
    return n


def worker_path(build):
    binary = "laser-test-worker" + (".exe" if os.name == "nt" else "")
    for subdir in ("Release", ""):
        path = (build / subdir / binary).resolve()
        if path.is_file():
            return path
    raise FileNotFoundError(f"Build {binary} in {build} first")


def parse(text, code, fault, driver=None):
    diagnostics, trace, metrics = {}, [], {}
    for line in text.splitlines():
        fields = line.split()
        if fields[:1] == ["summary"] and len(fields) == len(METRICS) + 1:
            metrics = dict(zip(METRICS, map(float, fields[1:])))
        elif fields[:1] == ["metric"] and len(fields) == 3:
            metrics[fields[1]] = float(fields[2])
        elif fields[:1] == ["event"] and len(fields) == 6:
            trace.append([int(fields[1]), fields[2], *map(int, fields[3:])])
        elif fields[:1] == ["diagnostic"] and len(fields) == 3:
            diagnostics[fields[1]] = int(fields[2])
    trace.sort(key=lambda row: row[0])
    if not set(METRICS).issubset(metrics) or not all(map(math.isfinite, metrics.values())) or not trace:
        return False, {}, diagnostics, trace
    kinds = {event[1] for event in trace}
    live = metrics["checked"] > 0 and metrics["packets"] >= 2
    ok = code == 0 and metrics["errors"] == 0
    if fault != "clean":
        live &= metrics["injected"] == 1 and metrics["post_fault_packets"] > 1
    # Expected failures count only if the intended defect was observed.
    if fault in ("corrupt", "loss", "reorder", "duplicate", "blanking"):
        expected = {"x", "y", "r", "channel", "pixel"} if fault == "corrupt" else {"sequence"}
        if fault == "blanking":
            expected = {"r"}
        if fault == "duplicate":
            expected = {"x"}
        ok = code == 1 and bool(kinds & expected) and metrics["errors"] > 0
        observed = {key[6:] for key in metrics if key.startswith("error_")}
        allowed = expected
        if fault == "duplicate":
            allowed = {"x", "y", "r", "g", "b", "i"}
        elif fault == "reorder":
            allowed = {"sequence", "timestamp", "x", "y", "channel"}
        ok &= observed.issubset(allowed) and metrics.get("packets_since_error", 0) > 1
        if fault in ("corrupt", "blanking", "loss"):
            ok &= metrics["errors"] == 1
        ok &= not kinds.intersection({"missing_data", "no_recovery", "header", "packet_format"})
    if fault == "drift":
        ok &= metrics.get("drift_ppm") == 20000
    if fault == "jitter":
        ok &= metrics.get("jitter_events", 0) > 2
    if fault == "bad_buffer":
        ok &= "network.buffer_overrun" in diagnostics
    if fault == "disconnect":
        ok &= "usb.connection_lost" in diagnostics
    if fault == "timeout" and driver != "lasercube-usb":
        ok &= "usb.timeout" in diagnostics
    return bool(live and ok), metrics, diagnostics, trace


PROGRESS_FIELDS = ("elapsed_ms", "packets", "checked", "errors", "empty_us", "max_empty_us", "max_gap_us")


def progress(directory):
    """Read the last complete heartbeat from each active or completed case."""
    directory = Path(directory)
    snapshots = []
    for path in sorted(directory.glob("*.progress")):
        with path.open("rb") as stream:
            stream.seek(max(0, path.stat().st_size - 1024))
            data = stream.read()
        # Writers may be in the middle of a line. A trailing newline commits it.
        for line in reversed(data.split(b"\n")[:-1]):
            fields = line.split()
            if len(fields) != len(PROGRESS_FIELDS) or not all(f.isdigit() for f in fields):
                continue
            entry = dict(zip(PROGRESS_FIELDS, map(int, fields)))
            entry.update(name=path.stem, age_s=round(max(0, time.time() - path.stat().st_mtime), 1))
            snapshots.append(entry)
            break
    return snapshots


def live(args):
    cases = progress(args.directory)
    print(json.dumps({"checkpoints": cases}, indent=2))
    return 0 if cases else 1


def capture(exe, directory, driver, rate, ms, seed, fault, index=0):
    name = f"{driver}-{rate}-{fault}-{index}"
    cmd = [str(exe), driver, str(rate), str(ms), str(seed), fault]
    start = time.monotonic()
    result = dict(name=name, driver=driver, rate=rate, duration_ms=ms, seed=seed, fault=fault,
                  command=cmd, passed=False, metrics={}, diagnostics={}, started_ns=time.time_ns())
    try:
        # Keep replay commands independent of evidence paths. Use a relative
        # ASCII name for the Windows worker even in a Unicode workspace.
        extra = [name + ".progress"] if ms >= 10000 else []
        proc = subprocess.run(cmd + extra, cwd=directory, capture_output=True, text=True,
                              errors="replace", timeout=ms / 1000 + 15)
        passed, metrics, diagnostics, trace = parse(proc.stdout, proc.returncode, fault, driver)
        if driver == 'ndi' and 'arrival_pps' in metrics:
            metrics['arrival_fps'] = metrics.pop('arrival_pps')
        result.update(passed=passed, metrics=metrics, diagnostics=diagnostics, exit=proc.returncode)
        if not passed:
            result["error"] = ", ".join(key[6:] for key in metrics if key.startswith("error_")) or (
                proc.stderr[-256:].strip() or "Missing data or unmet scenario checks")
        (directory / (name + ".json")).write_text(json.dumps(
            dict(events=trace, stderr=proc.stderr, fields=["us", "kind", "position", "value", "detail"],
                 result=result), allow_nan=False), encoding="utf8")
    except (subprocess.TimeoutExpired, OSError, ValueError) as e:
        result["error"] = str(e)
        if isinstance(e, subprocess.TimeoutExpired):
            raw = (e.stdout or b"") + (e.stderr or b"")
            (directory / (name + ".timeout.log")).write_bytes(raw)
    result["seconds"] = round(time.monotonic() - start, 4)
    return result


def jobs(args):
    selected = args.driver or DRIVERS
    for driver in selected:
        if args.scenario != "clean" and driver not in FAULTS[args.scenario]:
            if args.driver:
                raise ValueError(f"{args.scenario} not supported for {driver}")
            continue
        rates = [args.pps or (48000 if driver == "avb" else 30000)]
        scenarios = [args.scenario]
        if args.suite == "comprehensive":
            if not args.pps and driver != "ndi":
                rates = [44100, 48000] if driver == "avb" else [10000, 20000, 30000, 40000, 60000]
            scenarios += [f for f, drivers in FAULTS.items() if driver in drivers]
        for fault in scenarios:
            for rate in rates if fault == "clean" else [rates[len(rates) // 2]]:
                seconds = args.duration or {"quick": 2, "comprehensive": 15, "endurance": 28800}[args.suite]
                if fault != "clean":
                    seconds = args.duration or 3
                for index in range(args.devices):
                    yield driver, rate, round(seconds * 1000), (args.seed + index) % (2**32), fault, index


def save(directory, report):
    tmp = directory / "summary.tmp"
    tmp.write_text(json.dumps(report, indent=2, allow_nan=False), encoding="utf8")
    tmp.replace(directory / "summary.json")
    lines = ["# Simulated controller results", "", f"Status - {report['status']}", "",
             "| Case | Result | Points or NDI frames | Arrival/s | Longest gap (ms) | Empty (max ms) | Empty (%) | Errors detected |",
             "|---|---|---:|---:|---:|---:|---:|---:|"]
    for item in report["results"]:
        m = item["metrics"]
        status = "PASS" if item["passed"] else "FAIL " + str(item.get("error", "")).replace("|","/").replace("\n"," ")[:90]
        lines.append(f"| {item['name']} | {status} | {m.get('checked', 0):.0f} | "
                     f"{m.get('arrival_pps',m.get('arrival_fps','-'))} | {m.get('max_gap_ms', '-')} | "
                     f"{m.get('starved_ms', '-')} | {m.get('empty_percent','-')} | {m.get('errors', '-')} |")
    (directory / "report.md").write_text("\n".join(lines) + "\n", encoding="utf8")


def run(args):
    exe = worker_path(args.build)
    if args.suite == "comprehensive" and args.scenario != "clean":
        raise ValueError("Select a single scenario or the comprehensive matrix")
    if not 0 <= args.seed <= 4294967295 or (args.pps is not None and not 10000 <= args.pps <= 60000):
        raise ValueError("Use an unsigned 32-bit seed and 10000-60000 PPS")
    cases = list(jobs(args))
    threads = args.parallel or (len(cases) if args.suite == "endurance" else max(args.devices, 2))
    if not 1 <= threads <= 32 or not cases:
        raise ValueError("Choose 1-32 parallel workers and at least one case")
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ") + "-" + str(os.getpid())
    directory = (args.out / stamp).resolve()
    directory.mkdir(parents=True)
    report = dict(version=1, platform=platform.platform(), time=stamp,
                  worker_sha256=hashlib.sha256(exe.read_bytes()).hexdigest(),
                  suite=args.suite, expected=len(cases), results=[], status="running")
    save(directory, report)
    print(directory, flush=True)
    with ThreadPoolExecutor(max_workers=threads) as pool:
        futures = [pool.submit(capture, exe, directory, *case) for case in cases]
        for future in as_completed(futures):
            result = future.result()
            report["results"].append(result)
            print("PASS" if result["passed"] else "FAIL", result["name"],
                  result.get("error", result["metrics"].get("checked", 0)), flush=True)
            save(directory, report)
    ok = all(item["passed"] for item in report["results"])
    report["status"] = "passed" if ok else "failed"
    save(directory, report)
    return int(not ok)


def differences(args):
    def load(path):
        doc = json.loads((path / "summary.json" if path.is_dir() else path).read_text(encoding="utf8"))
        if doc.get("version") != 1 or doc.get("status") not in ("passed", "failed"):
            raise ValueError("Incomplete or incompatible run")
        rows = {row["name"]: row for row in doc["results"]}
        if len(rows) != doc["expected"] or not rows:
            raise ValueError("Missing or duplicate cases")
        return rows
    previous, current = load(args.baseline), load(args.current)
    regressions = []
    for name, old in previous.items():
        new = current.get(name)
        if not new or (new["duration_ms"], new["seed"]) != (old["duration_ms"], old["seed"]):
            regressions.append([name, "missing or incompatible"])
            continue
        if old["fault"] == "clean":
            for field, floor in (("starved_ms", 1), ("empty_percent", .25), ("max_gap_ms", 2), ("callback_ms", .5)):
                before = old["metrics"].get(field)
                after = new["metrics"].get(field)
                if before is not None and (after is None or after > before + max(floor, before * .2)):
                    regressions.append([name, field, before, after])
    regressions += [[name, "failed"] for name, row in current.items() if not row["passed"]]
    return {"regressions": regressions, "added": sorted(current.keys() - previous.keys())}


def compare(args):
    diff = differences(args)
    print(json.dumps(diff, indent=2))
    return int(bool(diff["regressions"]))


def main():
    parser = argparse.ArgumentParser()
    commands = parser.add_subparsers(required=True)
    test = commands.add_parser("run")
    test.add_argument("--build", type=Path, default=DEFAULT)
    test.add_argument("--out", type=Path, default=DEFAULT / "runs")
    test.add_argument("--driver", action="append", choices=DRIVERS, help="Repeat to select multiple, defaults to all")
    test.add_argument("--devices", type=int, choices=range(1, 17), default=1)
    test.add_argument("--parallel", type=int)
    test.add_argument("--suite", choices=("quick", "comprehensive", "endurance"), default="quick")
    test.add_argument("--scenario", choices=["clean", *FAULTS], default="clean")
    test.add_argument("--seed", type=int, default=123)
    test.add_argument("--duration", type=duration)
    test.add_argument("--pps", type=int)
    test.set_defaults(func=run)
    status = commands.add_parser("progress")
    status.add_argument("directory", type=Path)
    status.set_defaults(func=live)
    diff = commands.add_parser("compare")
    diff.add_argument("--baseline", type=Path, required=True)
    diff.add_argument("--current", type=Path, required=True)
    diff.set_defaults(func=compare)
    args = parser.parse_args()
    if getattr(args, "driver", None) and len(set(args.driver)) != len(args.driver):
        parser.error("Use --devices to repeat the same driver")
    try:
        return args.func(args)
    except (ValueError, OSError) as e:
        parser.error(str(e))


if __name__ == "__main__":
    sys.exit(main())
