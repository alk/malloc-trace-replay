#!/bin/sh
# Regenerates golden trace (trace.bin) by running workload.cc with
# tracing-enabled tcmalloc. Usage:
#
#   tests/golden/regenerate.sh <gperftools-prefix>
#
# where gperftools in <gperftools-prefix> is configured with
# --enable-tracing. Run from replayer's source directory, after
# building it, so that expected.txt can be regenerated too. Review
# the resulting changes (including expected.txt) before committing.

set -e

prefix="$1"
if [ -z "$prefix" ]; then
  echo "usage: $0 <gperftools-prefix>" >&2
  exit 1
fi

dir=$(dirname "$0")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

${CXX:-g++} -O2 -std=c++17 -pthread -o "$tmp/workload" "$dir/workload.cc"

LD_PRELOAD="$prefix/lib/libtcmalloc_minimal.so" \
  TCMALLOC_TRACE_UNCOMPRESSED=1 \
  TCMALLOC_TRACE_OUTPUT="$tmp/trace.bin" \
  "$tmp/workload"

cp "$tmp/trace.bin" "$dir/trace.bin"
"$dir/../golden-test.sh" --print-stats >"$dir/expected.txt"
echo "regenerated $dir/trace.bin ($(wc -c <"$dir/trace.bin") bytes) and $dir/expected.txt"
