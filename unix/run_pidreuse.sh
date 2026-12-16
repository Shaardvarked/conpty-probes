#!/bin/sh
# For a machine without Python: builds c/sessid.c and c/pidreuse.c, runs them, and writes OUTDIR/system.txt,
# OUTDIR/sessid.txt and OUTDIR/pidreuse.txt in the layout unix/run_native.py uses.
#   sh unix/run_pidreuse.sh OUTDIR [all|pidreuse|sessid|facts [RUNS]]
# "pidreuse" or "sessid" as the second word runs that probe alone; RUNS is for sessid (3 when not given). "facts"
# builds and runs c/ptyfacts.c alone, RUNS times, and writes OUTDIR/ptyfacts.txt.
set -u
here=$(cd "$(dirname "$0")" && pwd)
out=$1
only=${2:-all}
runs=${3:-3}
mkdir -p "$out"
{
  echo "uname: $(uname -s) $(uname -r) $(uname -v) $(uname -m)"
  echo "python: none"
  echo "runs as root: $([ "$(id -u)" = 0 ] && echo yes || echo no)"
  echo "cc: $(cc --version 2>/dev/null | head -1)"
} > "$out/system.txt"
: > "$out/notes.txt"
if [ "$only" = all ] || [ "$only" = sessid ]; then
  if cc -O2 -DHAVE_WAITID -o "$out/sessid.bin" "$here/c/sessid.c" 2> "$out/build.err" || cc -O2 -o "$out/sessid.bin" "$here/c/sessid.c" 2> "$out/build.err"; then
    { echo "##### sessid $runs"; "$out/sessid.bin" "$runs" 2>&1; echo "##### exit $?"; } > "$out/sessid.txt"
  else
    echo "build of sessid failed: $(head -c 400 "$out/build.err")" >> "$out/notes.txt"
  fi
fi
if [ "$only" = all ] || [ "$only" = pidreuse ]; then
  if cc -O2 -o "$out/pidreuse.bin" "$here/c/pidreuse.c" 2> "$out/build.err"; then
    { echo "##### pidreuse 1"; "$out/pidreuse.bin" 1 2>&1; echo "##### exit $?"; } > "$out/pidreuse.txt"
  else
    echo "build of pidreuse failed: $(head -c 400 "$out/build.err")" >> "$out/notes.txt"
  fi
fi
if [ "$only" = facts ]; then
  if cc -O2 -o "$out/ptyfacts.bin" "$here/c/ptyfacts.c" 2> "$out/build.err"; then
    { echo "##### ptyfacts $runs"; "$out/ptyfacts.bin" "$runs" 2>&1; echo "##### exit $?"; } > "$out/ptyfacts.txt"
  else
    echo "build of ptyfacts failed: $(head -c 400 "$out/build.err")" >> "$out/notes.txt"
  fi
fi
rm -f "$out/sessid.bin" "$out/pidreuse.bin" "$out/ptyfacts.bin" "$out/build.err"
