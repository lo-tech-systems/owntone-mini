#!/usr/bin/env python3
"""Prints one run's record as a readable timeline: host marks and actions,
output_state events and owntone log lines, with seconds from the start.

    python3 show.py RUN.jsonl [--all] [--grep REGEX]

By default only the log lines the whitelist keeps are shown; --all shows
every log line, --grep those matching REGEX as well.
"""
import argparse
import json
import os
import re

import normalise
from steps import is_output_event, event_device, log_message

GOLDEN_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "golden")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("run")
    parser.add_argument("--all", action="store_true")
    parser.add_argument("--grep", default="")
    args = parser.parse_args()
    whitelist = normalise.Whitelist(os.path.join(GOLDEN_DIR, "whitelist.json"))
    grep = re.compile(args.grep) if args.grep else None

    with open(args.run) as f:
        records = [json.loads(line) for line in f]
    t0 = records[0]["t"] if records else 0
    for r in records:
        t = "%8.3f" % (r["t"] - t0)
        src = r.get("src")
        if is_output_event(r):
            print(t, "EVENT", event_device(r), normalise.event_text(r["msg"]))
        elif src == "log":
            parts = log_message(r)
            if not parts:
                continue
            hit = whitelist.match(parts[0], parts[2])
            if args.all or hit or (grep and grep.search(parts[2])):
                print(t, "LOG  ", ("[%s] " % hit[1]) if hit else "", parts[2][:200])
        elif src in ("mark", "api", "fault", "receiver", "feed_cmd", "feed", "outcome", "check", "note"):
            fields = {k: v for k, v in r.items() if k not in ("t", "src")}
            print(t, src.upper().ljust(5), json.dumps(fields)[:200])
        elif src == "snapshot":
            print(t, "SNAP ", r["label"])
        elif src == "proxy":
            for line in r.get("lines") or []:
                print(t, "PROXY", r["name"], json.dumps(line))


if __name__ == "__main__":
    main()
