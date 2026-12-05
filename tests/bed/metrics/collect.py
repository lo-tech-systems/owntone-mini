"""Code metrics for owntone-mini, run inside the metrics image (see
Dockerfile.metrics) against the configured tree in /src. Writes
metrics.json and metrics.md to the directory given.

    python3 collect.py OUT_DIR

The vendored and upstream-shaped trees (pair_ap, evrtsp, libairptp,
inputs, parsers) and the unit tests are left out of every count, so the
totals move only with code the reorganisation owns.
"""
import collections
import csv
import glob
import io
import json
import os
import re
import subprocess
import sys
import xml.etree.ElementTree as ET

SRC = "/src"
EXCLUDED = ("src/pair_ap/", "src/evrtsp/", "src/libairptp/", "src/inputs/", "src/parsers/",
            "src/outputs/tests/")
FOCUS = ["src/outputs/airplay.c", "src/outputs/raop.c", "src/outputs.c", "src/player.c",
         "src/outputs/rtp_common.c"]
LONG_FUNCTION = 100
COMPLEX_FUNCTION = 15
CPD_TOKENS = 75


def run(cmd, cwd=SRC, check=False):
    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if check and proc.returncode != 0:
        raise RuntimeError("%s: %s" % (" ".join(cmd), proc.stderr[-2000:]))
    return proc


def sources():
    files = sorted(os.path.relpath(p, SRC) for p in glob.glob(SRC + "/src/**/*.c", recursive=True))
    return [f for f in files if not f.startswith(EXCLUDED)]


def focus_files(files):
    airplay_parts = sorted(f for f in files if re.match(r"src/outputs/airplay_\w+\.c$", f))
    return FOCUS[:4] + airplay_parts + FOCUS[4:]


def versions():
    pmd_sha = open("/opt/pmd.sha256").read().split()[0]
    return {
        "gcc": run(["gcc", "--version"]).stdout.splitlines()[0],
        "cppcheck": run(["cppcheck", "--version"]).stdout.strip(),
        "lizard": run(["/opt/lizard/bin/lizard", "--version"]).stdout.strip(),
        "pmd": "%s (zip sha256 %s)" % (os.environ.get("PMD_VERSION"), pmd_sha),
    }


# --- lizard ----------------------------------------------------------------------------

def lizard(files):
    proc = run(["/opt/lizard/bin/lizard", "--csv", "-l", "c", *files])
    per_file = collections.defaultdict(lambda: {"functions": 0, "nloc": 0, "over_100_lines": 0,
                                                "over_ccn_15": 0, "max_ccn": 0, "max_length": 0})
    for row in csv.reader(io.StringIO(proc.stdout)):
        if len(row) < 7 or not row[0].isdigit():
            continue
        nloc, ccn, length, path = int(row[0]), int(row[1]), int(row[4]), os.path.relpath(row[6], SRC)
        f = per_file[path]
        f["functions"] += 1
        f["nloc"] += nloc
        f["over_100_lines"] += length > LONG_FUNCTION
        f["over_ccn_15"] += ccn > COMPLEX_FUNCTION
        f["max_ccn"] = max(f["max_ccn"], ccn)
        f["max_length"] = max(f["max_length"], length)
    return dict(per_file)


# --- PMD CPD -----------------------------------------------------------------------------

def cpd(files, ignore):
    listing = "/tmp/cpd-files.txt"
    with open(listing, "w") as f:
        f.write("\n".join(os.path.join(SRC, x) for x in files) + "\n")
    cmd = ["/opt/pmd/bin/pmd", "cpd", "--language", "cpp", "--minimum-tokens", str(CPD_TOKENS),
           "--format", "xml", "--file-list", listing, "--no-fail-on-violation"]
    if ignore:
        cmd += ["--ignore-identifiers", "--ignore-literals"]
    proc = run(cmd)
    root = ET.fromstring(proc.stdout[proc.stdout.find("<?xml"):] if "<?xml" in proc.stdout else proc.stdout)
    blocks = lines = pair_blocks = pair_lines = 0
    for dup in root.iter():
        if not dup.tag.endswith("duplication"):
            continue
        n = int(dup.get("lines", 0))
        paths = [os.path.basename(e.get("path", "")) for e in dup if e.tag.endswith("file")]
        blocks += 1
        lines += n * len(paths)
        if "raop.c" in paths and "airplay.c" in paths:
            pair_blocks += 1
            pair_lines += n * len(paths)
    return {"blocks": blocks, "duplicated_lines": lines, "raop_airplay_blocks": pair_blocks,
            "raop_airplay_lines": pair_lines}


# --- cppcheck ------------------------------------------------------------------------------

def cppcheck(files):
    proc = run(["cppcheck", "--enable=warning,style", "--inline-suppr", "-j4", "-q",
                "-I", "src", "-I", "src/outputs", "-I", ".", "-D", "HAVE_CONFIG_H",
                "--suppress=missingIncludeSystem", "--template={file}:{line}:{severity}:{id}",
                *files])
    counts = collections.Counter()
    for line in proc.stderr.splitlines():
        m = re.match(r"^([^:]+\.c):\d+:(\w+):(\w+)$", line)
        if m:
            counts[os.path.normpath(m.group(1))] += 1
    return dict(counts)


# --- -Wextra build, exported functions, size ---------------------------------------------

def wextra_build():
    """Builds a copy of the tree with -Wextra; the per-file warning counts
    and the build directory."""
    build = "/tmp/wx"
    run(["rm", "-rf", build])
    run(["cp", "-a", SRC, build], check=True)
    run(["make", "clean"], cwd=build)
    proc = run(["make", "-k", "-j4", "CFLAGS=-Ofast -Wextra"], cwd=build)
    seen = set()
    counts = collections.Counter()
    for line in (proc.stdout + proc.stderr).splitlines():
        m = re.match(r"^([^:\s]+\.[ch]):(\d+):(\d+): warning: .*\[(-W[\w=-]+)\]$", line)
        if not m:
            continue
        path = os.path.normpath(os.path.join("src", m.group(1))) if not m.group(1).startswith("src/") \
            else os.path.normpath(m.group(1))
        key = (path, m.group(2), m.group(3), m.group(4))
        if key in seen:
            continue
        seen.add(key)
        counts[path] += 1
    return dict(counts), build


def exported(build, files):
    """Non-static functions defined per source file, from its object file."""
    out = {}
    for f in files:
        base = os.path.splitext(os.path.basename(f))[0]
        objs = (glob.glob(os.path.join(build, os.path.dirname(f), "%s.o" % base))
                or glob.glob(os.path.join(build, os.path.dirname(f), "owntone-%s.o" % base)))
        if not objs:
            continue
        nm = run(["nm", "--defined-only", "-g", objs[0]])
        out[f] = sum(1 for line in nm.stdout.splitlines() if re.match(r"^\S+ T ", line))
    return out


def binary_size():
    run(["strip", "-o", "/tmp/owntone.stripped", "/usr/sbin/owntone"], check=True)
    line = run(["size", "/tmp/owntone.stripped"]).stdout.splitlines()[1].split()
    return {"text": int(line[0]), "data": int(line[1]), "bss": int(line[2])}


# --- report ------------------------------------------------------------------------------------

def table(result):
    lines = ["# owntone-mini code metrics", "",
             "Vendored and upstream-shaped trees left out: %s." % ", ".join(EXCLUDED), "",
             "| File | NLOC | Functions | >%d lines | CCN >%d | Max CCN | Exported | -Wextra | cppcheck |"
             % (LONG_FUNCTION, COMPLEX_FUNCTION), "|---|---|---|---|---|---|---|---|---|"]
    for f, row in list(result["files"].items()) + [("Total (all counted files)", result["total"])]:
        lines.append("| %s | %d | %d | %d | %d | %d | %s | %d | %d |" % (
            f, row["nloc"], row["functions"], row["over_100_lines"], row["over_ccn_15"],
            row["max_ccn"], row.get("exported", "-"), row["wextra"], row["cppcheck"]))
    lines += ["", "## Duplication (PMD CPD, minimum %d tokens)" % CPD_TOKENS, "",
              "| Run | Blocks | Duplicated lines | raop/airplay blocks | raop/airplay lines |",
              "|---|---|---|---|---|"]
    for name, c in result["cpd"].items():
        lines.append("| %s | %d | %d | %d | %d |" % (name, c["blocks"], c["duplicated_lines"],
                                                  c["raop_airplay_blocks"], c["raop_airplay_lines"]))
    s = result["binary"]
    lines += ["", "## Binary (stripped owntone, -Ofast)", "",
              "text %d, data %d, bss %d bytes." % (s["text"], s["data"], s["bss"]), "",
              "## Tool versions", ""] + ["- %s: %s" % kv for kv in result["versions"].items()]
    return "\n".join(lines) + "\n"


def main():
    out_dir = sys.argv[1]
    files = sources()
    focus = focus_files(files)
    liz = lizard(files)
    cpp = cppcheck(files)
    wx, build = wextra_build()
    exp = exported(build, files)

    def row(f):
        r = dict(liz.get(f, {"functions": 0, "nloc": 0, "over_100_lines": 0, "over_ccn_15": 0,
                             "max_ccn": 0, "max_length": 0}))
        r["exported"] = exp.get(f, 0)
        r["wextra"] = wx.get(f, 0)
        r["cppcheck"] = cpp.get(f, 0)
        return r

    total = {"nloc": 0, "functions": 0, "over_100_lines": 0, "over_ccn_15": 0, "max_ccn": 0,
             "exported": 0, "wextra": 0, "cppcheck": 0}
    for f in files:
        r = row(f)
        for k in total:
            total[k] = max(total[k], r[k]) if k == "max_ccn" else total[k] + r.get(k, 0)
    result = {
        "versions": versions(),
        "files": {f: row(f) for f in focus},
        "total": total,
        "counted_files": len(files),
        "cpd": {"strict": cpd(files, False), "ignoring identifiers and literals": cpd(files, True)},
        "binary": binary_size(),
    }
    with open(os.path.join(out_dir, "metrics.json"), "w") as f:
        json.dump(result, f, indent=1)
    md = table(result)
    with open(os.path.join(out_dir, "metrics.md"), "w") as f:
        f.write(md)
    print(md)


if __name__ == "__main__":
    main()
