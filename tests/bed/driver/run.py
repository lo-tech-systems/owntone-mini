#!/usr/bin/env python3
"""Runs the bed's scenarios against a bed that is up, compares each run with
its golden fingerprint, and writes the results.

    python3 run.py --out DIR [--reps 3] [--only S01,S10a] [--record]
                   [--no-timing] [--golden DIR]

Each scenario runs --reps times; every run's raw record, fingerprint and
timing marks go to DIR/runs/. A run passes when its fingerprint equals the
golden one; the timing ledger is judged on the median of the runs. With
--record the first run's fingerprint is written as the golden file (the
other runs are still compared with it, so a flaky scenario shows at once).
DIR/summary.md and DIR/summary.json hold the results. The exit status is 1
on any mismatch, error or timing out of range, 0 otherwise.
"""
import argparse
import json
import os
import statistics
import sys
import time
import traceback

import normalise
import scenarios  # noqa: F401  (registers the scenarios)
from bed import Bed, BedError, Capture, Stream, RECEIVERS
from steps import SCENARIOS, Ctx, ScenarioError

DRIVER_DIR = os.path.dirname(os.path.abspath(__file__))
GOLDEN_DIR = os.path.join(os.path.dirname(DRIVER_DIR), "golden")


def run_one(bed, rows, scenario, whitelist, out_dir, rep):
    """One run of one scenario: (fingerprint, ledger, error text, classic
    receivers restarted before it)."""
    bed.reset()
    restarted = bed.cool_down(scenario.devices)
    bed.truncate_log()
    stream = Stream()
    capture = Capture(stream)
    capture.start(log_offset=0)
    started = time.time()
    stream.host("begin", scenario=scenario.sid, rep=rep, restarted=restarted)
    ctx = Ctx(bed, stream, capture, rows)
    error = None
    try:
        scenario.func(ctx)
    except ScenarioError as exc:
        error = str(exc)
    except BedError as exc:
        error = "bed: %s" % exc
    except Exception:  # a driver bug must not stop the other scenarios
        error = "driver: %s" % traceback.format_exc().strip().splitlines()[-1]
        stream.host("note", text=traceback.format_exc())
    stream.host("outcome", text="ok" if error is None else "error: %s" % error)

    # The proxy traces before the faults are cleared, then a moment for the
    # last log lines and events to arrive
    for rx in RECEIVERS:
        if rx.sidecar and rx.name in scenario.devices:
            lines = [json.loads(x) for x in bed.fault(rx.name, "trace").splitlines() if x.strip()]
            stream.host("proxy", name=rx.name, lines=lines)
    capture.send("feed stop")
    bed.clear_faults()
    time.sleep(1.0)
    capture.stop()
    bed.used(scenario.devices)
    receiver_logs = bed.receiver_logs(started - 1)

    fp = normalise.fingerprint(stream.records, scenario, whitelist)
    timing = normalise.ledger(stream.records, scenario)
    base = os.path.join(out_dir, "runs", "%s-%d" % (scenario.sid, rep))
    with open(base + ".jsonl", "w") as f:
        for record in stream.records:
            f.write(json.dumps(record, separators=(",", ":")) + "\n")
    with open(base + ".receivers.json", "w") as f:
        json.dump(receiver_logs, f, indent=1)
    with open(base + ".fingerprint.json", "w") as f:
        json.dump({"fingerprint": fp, "timing": timing}, f, indent=1)
    return fp, timing, error, restarted


def warm_up(bed, rows, out_dir):
    """One session to every AirPlay 2 receiver before the scenarios. The
    first session owntone makes to an AirPlay 2 receiver it has just found
    streams realtime even when the receiver offers buffered audio; later
    ones stream buffered. Without this the first scenario to use each
    receiver would differ from its repetitions. What the warm-up saw is kept
    in warmup.json."""
    stream = Stream()
    capture = Capture(stream)
    capture.start()
    ctx = Ctx(bed, stream, capture, rows)
    names = [rx.name for rx in RECEIVERS if rx.backend == "airplay"]
    seen = {}
    try:
        ctx.play()
        for name in names:
            since = stream.cursor()
            try:
                ctx.start(name)
                ctx.sleep(1)
                ctx.stop(name)
            except ScenarioError as exc:
                seen[name] = ["warm-up failed: %s" % exc]
            modes = [r["line"].split("]: ", 1)[-1] for r in stream.records[since:]
                     if r.get("src") == "log" and "Stream mode for" in r.get("line", "")]
            seen.setdefault(name, []).extend(modes)
        ctx.end()
    finally:
        capture.stop()
    bed.used(names)
    with open(os.path.join(out_dir, "warmup.json"), "w") as f:
        json.dump(seen, f, indent=1)
    return seen


def judge_timing(scenario, ledgers):
    """Per mark: the median of the runs, the spread, and whether the median
    is in range."""
    out = {}
    for mark in scenario.timing:
        values = [t[mark.name] for t in ledgers if t.get(mark.name) is not None]
        if not values:
            out[mark.name] = {"median": None, "spread": None, "lo": mark.lo, "hi": mark.hi,
                              "ok": False, "values": []}
            continue
        median = statistics.median(values)
        out[mark.name] = {"median": round(median, 3), "spread": round(max(values) - min(values), 3),
                          "lo": mark.lo, "hi": mark.hi, "ok": mark.lo <= median <= mark.hi,
                          "values": values}
    return out


def write_summary(out_dir, results, args):
    with open(os.path.join(out_dir, "summary.json"), "w") as f:
        json.dump({"args": vars(args), "results": results}, f, indent=1)
    lines = ["# Bed results: %s" % os.path.basename(out_dir.rstrip("/")), "",
             "Runs per scenario: %d. Timing judged: %s." % (args.reps, "no" if args.no_timing else "yes"),
             "", "| Scenario | Fingerprint | Stable | Timing | Note |", "|---|---|---|---|---|"]
    for sid, r in results.items():
        timing = "-" if not r["timing"] or args.no_timing else (
            "ok" if all(m["ok"] for m in r["timing"].values()) else "OUT")
        note = r.get("flaky") or "; ".join(sorted(set(e for e in r["errors"] if e)))[:120]
        if r["receiver_restarts"]:
            note += " (classic receiver restarted first: %s)" % ", ".join(r["receiver_restarts"])
        lines.append("| %s | %d/%d | %s | %s | %s |" % (sid, r["passed"], r["runs"],
                                                         "yes" if r["stable"] else "NO", timing, note))
    lines += ["", "## Timing ledger (median of the runs, seconds)", "",
              "| Scenario | Mark | Median | Spread | Range | Values |", "|---|---|---|---|---|---|"]
    for sid, r in results.items():
        for name, m in (r["timing"] or {}).items():
            lines.append("| %s | %s | %s | %s | %.2f-%.2f%s | %s |" % (
                sid, name, m["median"], m["spread"], m["lo"], m["hi"], "" if m["ok"] else " OUT",
                ", ".join("%.2f" % v for v in m["values"])))
    for sid, r in results.items():
        if r["diffs"]:
            lines += ["", "## %s differences" % sid, "", "```"]
            for rep, d in r["diffs"]:
                lines += ["run %d:" % rep] + d[:80]
            lines += ["```"]
    with open(os.path.join(out_dir, "summary.md"), "w") as f:
        f.write("\n".join(lines) + "\n")
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description="Run the bed's scenarios.")
    parser.add_argument("--out", required=True)
    parser.add_argument("--reps", type=int, default=3)
    parser.add_argument("--only", default="")
    parser.add_argument("--record", action="store_true")
    parser.add_argument("--no-timing", action="store_true")
    parser.add_argument("--golden", default=GOLDEN_DIR)
    args = parser.parse_args()

    wanted = [s for s in args.only.split(",") if s] or list(SCENARIOS)
    unknown = [s for s in wanted if s not in SCENARIOS]
    if unknown:
        print("unknown scenarios: %s" % ", ".join(unknown), file=sys.stderr)
        return 2
    os.makedirs(os.path.join(args.out, "runs"), exist_ok=True)
    whitelist = normalise.Whitelist(os.path.join(args.golden, "whitelist.json"))

    bed = Bed()
    try:
        rows = bed.wait_listed(timeout=60)
    except BedError as exc:
        # A receiver whose first announcement owntone missed at bring-up
        # (seen once) is restarted, which announces it again
        listed = {r.get("name") for r in bed.api.outputs() or []}
        print("%s; restarting the missing receivers" % exc, flush=True)
        for rx in RECEIVERS:
            if rx.name not in listed:
                bed.receiver(rx.name, "restart")
        rows = bed.wait_listed(timeout=90)
    selftest = bed.fault("Bed AP2 F", "selftest")
    if "fault selftest ok" not in selftest:
        print("fault sidecar selftest failed:\n%s" % selftest, file=sys.stderr)
        return 2
    with open(os.path.join(args.out, "receivers.json"), "w") as f:
        json.dump(bed.versions(), f, indent=1)
    bed.reset()
    for name, modes in warm_up(bed, rows, args.out).items():
        print("warm-up %s: %s" % (name, "; ".join(modes)), flush=True)
    # What the warm-up taught owntone about the receivers is written to the
    # settings file a moment later. The file is saved after that as the one to
    # go back to, since owntone reads it only at start and a restart must not
    # lose what it has learned.
    time.sleep(3)
    bed.save_pristine_settings()

    results = {}
    runs = {sid: [] for sid in wanted}
    restarts = {sid: [] for sid in wanted}
    # Repetitions outermost, so a slow drift in the bed shows across all
    # scenarios rather than in one
    for rep in range(1, args.reps + 1):
        for sid in wanted:
            print("%s run %d" % (sid, rep), flush=True)
            fp, timing, error, restarted = run_one(bed, rows, SCENARIOS[sid], whitelist, args.out, rep)
            runs[sid].append((fp, timing, error))
            restarts[sid] += restarted
            if error:
                print("  %s" % error, flush=True)

    failed = False
    for sid in wanted:
        scenario = SCENARIOS[sid]
        golden_path = os.path.join(args.golden, "%s.json" % sid)
        if args.record:
            with open(golden_path, "w") as f:
                json.dump(runs[sid][0][0], f, indent=1)
                f.write("\n")
        golden = None
        if os.path.exists(golden_path):
            with open(golden_path) as f:
                golden = json.load(f)
        diffs, passed = [], 0
        for rep, (fp, _, _) in enumerate(runs[sid], 1):
            d = normalise.diff(golden, fp) if golden is not None else ["no golden file"]
            if d:
                diffs.append((rep, d))
            else:
                passed += 1
        first = runs[sid][0][0]
        stable = all(fp == first for fp, _, _ in runs[sid])
        timing = judge_timing(scenario, [t for _, t, _ in runs[sid]])
        results[sid] = {"runs": len(runs[sid]), "passed": passed, "stable": stable,
                        "errors": [e for _, _, e in runs[sid]], "timing": timing,
                        "diffs": diffs, "flaky": scenario.flaky,
                        "receiver_restarts": restarts[sid]}
        timing_bad = not args.no_timing and any(not m["ok"] for m in timing.values())
        if passed < len(runs[sid]) or timing_bad:
            failed = True

    print(write_summary(args.out, results, args))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
