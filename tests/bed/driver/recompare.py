#!/usr/bin/env python3
"""Judges a results directory again from its raw records, with the current
normaliser, whitelist and golden files: after a whitelist change, or to
check that a change to the normaliser keeps old runs passing.

    python3 recompare.py RESULTS_DIR [--golden DIR] [--record]

Prints, per scenario, how many runs match the golden file and whether the
runs agree with each other. --record writes each scenario's first run as
its golden file.
"""
import argparse
import glob
import json
import os
import sys

import normalise
import scenarios  # noqa: F401  (registers the scenarios)
from steps import SCENARIOS

GOLDEN_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "golden")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("results")
    parser.add_argument("--golden", default=GOLDEN_DIR)
    parser.add_argument("--record", action="store_true")
    args = parser.parse_args()
    whitelist = normalise.Whitelist(os.path.join(args.golden, "whitelist.json"))

    runs = {}
    for path in sorted(glob.glob(os.path.join(args.results, "runs", "*.jsonl"))):
        sid, rep = os.path.basename(path)[:-len(".jsonl")].rsplit("-", 1)
        if sid not in SCENARIOS:
            continue
        with open(path) as f:
            records = [json.loads(line) for line in f]
        runs.setdefault(sid, []).append((int(rep), normalise.fingerprint(records, SCENARIOS[sid], whitelist)))

    failed = False
    for sid in SCENARIOS:
        if sid not in runs:
            continue
        reps = sorted(runs[sid])
        golden_path = os.path.join(args.golden, "%s.json" % sid)
        if args.record:
            with open(golden_path, "w") as f:
                json.dump(reps[0][1], f, indent=1)
                f.write("\n")
        golden = json.load(open(golden_path)) if os.path.exists(golden_path) else None
        passed = sum(1 for _, fp in reps if golden is not None and not normalise.diff(golden, fp))
        stable = all(fp == reps[0][1] for _, fp in reps)
        print("%s %d/%d %s%s" % (sid, passed, len(reps), "stable" if stable else "NOT stable",
                                 " (flaky: %s)" % SCENARIOS[sid].flaky if SCENARIOS[sid].flaky else ""))
        for rep, fp in reps:
            d = normalise.diff(golden, fp) if golden is not None else ["no golden file"]
            if d:
                print("  run %d:" % rep)
                print("\n".join("    " + line for line in d[:30]))
        failed = failed or passed < len(reps)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
