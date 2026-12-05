#!/usr/bin/env python3
"""The per-file coverage table from an lcov tracefile.

    python3 coverage.py coverage.info [OUT.md]

Lists the files the reorganisation moves (airplay.c, raop.c, outputs.c,
player.c, the airplay_*.c files, rtp_common.c), the total over the code it
owns (the vendored and upstream-shaped trees left out) and the total over
everything owntone-mini built.
"""
import os
import re
import sys

VENDORED = ("/pair_ap/", "/evrtsp/", "/libairptp/", "/inputs/", "/parsers/")
FOCUS = re.compile(r"/src/(outputs/airplay(_\w+)?\.c|outputs/raop\.c|outputs\.c|player\.c|"
                   r"outputs/rtp_common\.c)$")


def parse(path):
    """{source path: [lines found, lines hit, functions found, functions hit]}"""
    files, current = {}, None
    with open(path) as f:
        for line in f:
            line = line.strip()
            if line.startswith("SF:"):
                current = files.setdefault(line[3:], [0, 0, 0, 0])
            elif current is not None:
                for i, key in enumerate(("LF:", "LH:", "FNF:", "FNH:")):
                    if line.startswith(key):
                        current[i] += int(line[len(key):])
    return files


def pct(hit, found):
    return "%.1f%%" % (100.0 * hit / found) if found else "-"


def row(name, c):
    return "| %s | %d/%d | %s | %d/%d | %s |" % (name, c[1], c[0], pct(c[1], c[0]), c[3], c[2], pct(c[3], c[2]))


def table(files):
    def order(path):
        base = os.path.basename(path)
        rank = {"airplay.c": 0, "raop.c": 1, "outputs.c": 2, "player.c": 3, "rtp_common.c": 5}
        return (rank.get(base, 4), base)

    focus = sorted((p for p in files if FOCUS.search(p)), key=order)
    owned = [p for p in files if not any(v in p for v in VENDORED)]
    lines = ["| File | Lines hit | Lines | Functions hit | Functions |", "|---|---|---|---|---|"]
    for p in focus:
        lines.append(row(os.path.relpath(p, "/src"), files[p]))
    for label, paths in (("Total, code owntone-mini owns", owned), ("Total, everything built", files)):
        total = [sum(files[p][i] for p in paths) for i in range(4)]
        lines.append(row("**%s**" % label, total))
    return "\n".join(lines) + "\n"


def main():
    md = table(parse(sys.argv[1]))
    if len(sys.argv) > 2:
        with open(sys.argv[2], "w") as f:
            f.write(md)
    print(md)


if __name__ == "__main__":
    main()
