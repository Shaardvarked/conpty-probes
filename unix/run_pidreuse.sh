#!/bin/sh
# For a machine without Python: builds c/pidreuse.c, runs it once, and writes OUTDIR/system.txt and
# OUTDIR/pidreuse.txt in the layout unix/run_native.py uses.
#   sh unix/run_pidreuse.sh OUTDIR
set -u
here=$(cd "$(dirname "$0")" && pwd)
out=$1
mkdir -p "$out"
{
  echo "uname: $(uname -s) $(uname -r) $(uname -v) $(uname -m)"
  echo "python: none"
  echo "cc: $(cc --version 2>/dev/null | head -1)"
} > "$out/system.txt"
: > "$out/notes.txt"
if cc -O2 -o "$out/pidreuse.bin" "$here/c/pidreuse.c" 2> "$out/build.err"; then
  { echo "##### pidreuse"; "$out/pidreuse.bin" 2>&1; echo "##### exit $?"; } > "$out/pidreuse.txt"
else
  echo "build of pidreuse failed: $(head -c 400 "$out/build.err")" >> "$out/notes.txt"
fi
rm -f "$out/pidreuse.bin" "$out/build.err"
