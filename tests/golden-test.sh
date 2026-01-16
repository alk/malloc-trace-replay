#!/bin/sh
# Runs events_tally, postprocess and replay on the golden trace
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

{
  echo "# events_tally"
  grep -E '^(mallocs|frees|sized_frees|reallocs|memaligns|misc|left allocated) = ' "$tmp/tally.txt"
  echo "# postprocess"
  grep -E '_decoded = |^left allocated:' "$tmp/postprocess.txt"
  echo "# replay"
  grep -E '^allocated still|^in use still' "$tmp/replay.txt" | sed 's/ (max.*//'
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
