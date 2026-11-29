#!/bin/sh
# Runs events_tally, postprocess (plain, and with sampling, skipping
# and limits), trace_stats and replay on the golden trace
# (tests/golden/trace.bin, produced by real tracer, see
# tests/golden/regenerate.sh) and compares resulting stats with
# tests/golden/expected.txt.
#
# Note, we compare stats rather than exact instructions stream, since
# the latter legitimately changes with decoder changes (e.g. different
# placement of thread switches).
#
# With --print-stats, just prints the stats (used to regenerate
# expected.txt).

set -e

top_srcdir=${srcdir:-$(dirname "$0")/..}
golden="$top_srcdir/tests/golden"
bindir=${BUILDDIR:-.}

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

"$bindir/events_tally" <"$golden/trace.bin" >"$tmp/tally.txt" 2>&1
"$bindir/postprocess" "$golden/trace.bin" "$tmp/instructions.bin" >/dev/null 2>"$tmp/postprocess.txt"
"$bindir/replay" --touch=none "$tmp/instructions.bin" </dev/null >"$tmp/replay.txt" 2>&1
"$bindir/trace_stats" "$tmp/instructions.bin" >"$tmp/trace-stats.txt" 2>&1

# Sampled and limited postprocess. Sampling is deterministic given
# seed, so exact stats are stable.
"$bindir/postprocess" --sample=0.25 --sample-seed=1 --max-events=60000 --free-at-end \
  "$golden/trace.bin" "$tmp/sampled.bin" >/dev/null 2>"$tmp/postprocess-sampled.txt"
"$bindir/replay" --touch=none "$tmp/sampled.bin" </dev/null >"$tmp/replay-sampled.txt" 2>&1
"$bindir/postprocess" --sample-bytes=16384 --sample-seed=2 --skip-time=0.003 --max-time=0.001 \
  "$golden/trace.bin" "$tmp/window.bin" >/dev/null 2>"$tmp/postprocess-window.txt"
"$bindir/replay" --touch=none "$tmp/window.bin" </dev/null >"$tmp/replay-window.txt" 2>&1

{
  echo "# events_tally"
  grep -E '^(mallocs|frees|sized_frees|reallocs|memaligns|misc|left allocated) = ' "$tmp/tally.txt"
  echo "# postprocess"
  grep -E '_decoded = |^left allocated:' "$tmp/postprocess.txt"
  echo "# replay"
  grep -E '^allocated still|^in use still' "$tmp/replay.txt" | sed 's/ (max.*//'
  echo "# trace_stats"
  grep -E '^ +malloc |^threads:|^allocations:|^peak live:|^live at end:|^cross-thread|^reallocs:|percentiles' "$tmp/trace-stats.txt"
  echo "# postprocess --sample=0.25 --sample-seed=1 --max-events=60000 --free-at-end"
  grep -E '^stopped early|^sampled allocations|^(mallocs|frees|reallocs|memaligns) = |^left allocated:' "$tmp/postprocess-sampled.txt"
  echo "# replay sampled"
  grep -E '^allocated still|^in use still' "$tmp/replay-sampled.txt" | sed 's/ (max.*//'
  echo "# postprocess --sample-bytes=16384 --sample-seed=2 --skip-time=0.003 --max-time=0.001"
  grep -E '^skipped|^stopped early|^sampled allocation|^(mallocs|frees|reallocs|memaligns) = |^left allocated:' "$tmp/postprocess-window.txt"
  echo "# replay window"
  grep -E '^allocated still|^in use still' "$tmp/replay-window.txt" | sed 's/ (max.*//'
} >"$tmp/stats.txt"

if [ "$1" = "--print-stats" ]; then
  cat "$tmp/stats.txt"
  exit 0
fi

if ! diff -u "$golden/expected.txt" "$tmp/stats.txt"; then
  echo "golden trace stats mismatch" >&2
  exit 1
fi
echo "golden trace stats match"
