#!/bin/sh
# Code metrics for owntone-mini: lizard (function length and complexity),
# PMD CPD (strict, and ignoring identifiers and literals), cppcheck, -Wextra
# warnings per file, exported functions per file and the stripped binary's
# size. Runs in the metrics image (Dockerfile.metrics: the bed's build with
# pinned tools), so the counts compare across commits.
#
#   ./metrics.sh [OUT_DIR]      (default results/metrics-<commit>)
#
# Writes metrics.json and metrics.md. Builds owntone-bed:plain first if it
# is not there.
set -eu

cd "$(dirname "$0")"
BED_DIR=$(pwd)
COMMIT=${BED_COMMIT:-$(git -C "$BED_DIR" rev-parse --short HEAD 2>/dev/null || echo nogit)}
OUT=${1:-$BED_DIR/results/metrics-$COMMIT}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

OWNTONE_CFLAGS="-Ofast" OWNTONE_TAG=plain docker compose -p owntone-bed build owntone >"$OUT/build.log" 2>&1
docker build -f Dockerfile.metrics -t owntone-bed-metrics:local ../.. >>"$OUT/build.log" 2>&1 \
  || { tail -30 "$OUT/build.log"; exit 1; }
docker run --rm -v "$OUT:/out" owntone-bed-metrics:local sh -c \
  "python3 /metrics/collect.py /out && chown -R $(id -u):$(id -g) /out"
