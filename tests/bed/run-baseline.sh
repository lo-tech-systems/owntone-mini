#!/bin/sh
# Runs the owntone-mini test bed baseline: builds the images, brings the bed
# up, waits until every receiver is listed, runs the scenarios, compares them
# with the golden files, writes results/<label>/ and takes the bed down.
#
#   ./run-baseline.sh [--coverage] [--record] [--reps N] [--only S01,S10a]
#                     [--label NAME]
#
#   --coverage  build owntone-mini with gcov, run every scenario once (unless
#               --reps is given), check fingerprints only (an -O0 build
#               cannot keep the timings), then write coverage.info, the HTML
#               report and coverage.md to the results directory
#   --record    write the first run of each scenario as its golden file
#               (review the diff before committing it)
#   --reps N    runs per scenario (default 3)
#   --only      a comma-separated list of scenarios
#   --label     the results directory name (default: UTC time and commit)
#   --storm F   also run the autostream storm tool (F is its owntone_storm.py)
#               against the bed afterwards, inside bed-owntone: a separate
#               concurrency job judged by the tool itself, not fingerprinted
#
# Exits non-zero on any fingerprint mismatch, scenario error or timing mark
# out of range. Everything stays on the bed's own bridge network; images are
# kept, containers and the log volume are removed at the end.
set -eu

cd "$(dirname "$0")"
BED_DIR=$(pwd)
PROJECT=owntone-bed

COVERAGE=no
RECORD=
REPS=
ONLY=
LABEL=
STORM=
while [ $# -gt 0 ]; do
  case "$1" in
    --coverage) COVERAGE=yes ;;
    --record) RECORD=--record ;;
    --reps) REPS="$2"; shift ;;
    --only) ONLY="$2"; shift ;;
    --label) LABEL="$2"; shift ;;
    --storm) STORM="$2"; shift ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
  shift
done

COMMIT=${BED_COMMIT:-$(git -C "$BED_DIR" rev-parse --short HEAD 2>/dev/null || echo nogit)}
[ -n "$LABEL" ] || LABEL="$(date -u +%Y%m%dT%H%M)-$COMMIT"
OUT="$BED_DIR/results/$LABEL"
mkdir -p "$OUT"

RUN_ARGS="--out $OUT"
if [ "$COVERAGE" = yes ]; then
  export OWNTONE_CFLAGS="--coverage -O0 -fprofile-update=atomic"
  export OWNTONE_TAG=cov
  RUN_ARGS="$RUN_ARGS --no-timing --reps ${REPS:-1}"
else
  export OWNTONE_CFLAGS="-Ofast"
  export OWNTONE_TAG=plain
  RUN_ARGS="$RUN_ARGS --reps ${REPS:-3}"
fi
[ -n "$RECORD" ] && RUN_ARGS="$RUN_ARGS $RECORD"
[ -n "$ONLY" ] && RUN_ARGS="$RUN_ARGS --only $ONLY"

compose() { docker compose -p "$PROJECT" "$@"; }
down() { compose down -v --timeout 30 >/dev/null 2>&1 || true; }
trap down EXIT

echo "== building ($OWNTONE_TAG) and starting the bed"
compose build >"$OUT/build.log" 2>&1 || { tail -30 "$OUT/build.log"; exit 1; }
down
compose up -d >>"$OUT/build.log" 2>&1
{
  echo "commit: $COMMIT"
  echo "build: $OWNTONE_TAG ($OWNTONE_CFLAGS)"
  echo "owntone image: $(docker image inspect --format '{{.Id}}' "owntone-bed:$OWNTONE_TAG")"
} >"$OUT/bed.txt"

echo "== running the scenarios"
rc=0
python3 driver/run.py $RUN_ARGS || rc=$?

if [ -n "$STORM" ]; then
  echo "== storm job"
  docker cp "$STORM" bed-owntone:/tmp/owntone_storm.py
  : >"$OUT/storm.md"
  for s in S1 S3 S4 S9; do
    src=0
    docker exec bed-owntone python3 /tmp/owntone_storm.py "$s" \
      --base http://127.0.0.1:3689 --socket /run/owntone-mini/events.sock \
      --fifo /run/autostream-pipes/autostream.fifo --log /var/log/owntone/owntone.log \
      --speakers "Bed AP2 A,Bed AP2 B,Bed AP1" --repeat 3 --seed 1 \
      --report "/tmp/storm-$s.json" >"$OUT/storm-$s.txt" 2>&1 || src=$?
    docker cp "bed-owntone:/tmp/storm-$s.json" "$OUT/" 2>/dev/null || true
    # Judged by the storm tool and reported; it does not change the exit status
    echo "- storm $s: exit $src" >>"$OUT/storm.md"
  done
fi

if [ "$COVERAGE" = yes ]; then
  echo "== collecting coverage"
  # A SIGTERM stop: owntone-mini writes its counters on the way out
  compose stop --timeout 30 owntone
  docker commit bed-owntone owntone-bed:cov-result >/dev/null
  docker run --rm --entrypoint sh -v "$OUT:/out" owntone-bed:cov-result -c '
    lcov --capture --directory /src/src --base-directory /src/src --output-file /out/coverage.info \
         --ignore-errors mismatch,negative,inconsistent,unused,source,gcov \
         --rc geninfo_unexecuted_blocks=1 >/out/lcov.log 2>&1
    genhtml /out/coverage.info --output-directory /out/coverage-html \
         --ignore-errors mismatch,inconsistent,unused,source,category >/out/genhtml.log 2>&1
    chown -R '"$(id -u):$(id -g)"' /out'
  docker image rm owntone-bed:cov-result >/dev/null
  python3 driver/coverage.py "$OUT/coverage.info" "$OUT/coverage.md"
fi

echo "== results in $OUT"
exit $rc
