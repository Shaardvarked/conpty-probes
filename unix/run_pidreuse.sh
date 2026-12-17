#!/bin/sh
# For a machine without Python: builds c/sessid.c and c/pidreuse.c, runs them, and writes OUTDIR/system.txt,
# OUTDIR/sessid.txt and OUTDIR/pidreuse.txt in the layout unix/run_native.py uses.
#   sh unix/run_pidreuse.sh OUTDIR [all|pidreuse|sessid|facts [RUNS]]
# "pidreuse" or "sessid" as the second word runs that probe alone; RUNS is for sessid (3 when not given). "facts"
# builds and runs c/ptyfacts.c alone, RUNS times, and writes OUTDIR/ptyfacts.txt. "fourth" does what "facts" does,
# but runs ptyfacts as nobody (through su, from a directory of its own that nobody may read) where this script runs
# as root, and then again as root into OUTDIR/as-root, as unix/run_native.py does with that word.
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
if [ "$only" = fourth ]; then
  place=$(mktemp -d /tmp/probes-XXXXXX)
  chmod 755 "$place"
  if cc -O2 -o "$place/ptyfacts" "$here/c/ptyfacts.c" 2> "$out/build.err"; then
    chmod 755 "$place/ptyfacts"
    if [ "$(id -u)" = 0 ]; then
      echo "probes run as: nobody, through su -m" >> "$out/system.txt"
      { echo "##### ptyfacts $runs"; su -m nobody -c "$place/ptyfacts $runs" 2>&1; echo "##### exit $?"; } > "$out/ptyfacts.txt"
      mkdir -p "$out/as-root"
      sed '/^probes run as:/d' "$out/system.txt" > "$out/as-root/system.txt"
      echo "probes run as: root" >> "$out/as-root/system.txt"
      : > "$out/as-root/notes.txt"
      { echo "##### ptyfacts $runs"; "$place/ptyfacts" "$runs" 2>&1; echo "##### exit $?"; } > "$out/as-root/ptyfacts.txt"
    else
      echo "probes run as: this machine's user (uid $(id -u)), which is not root" >> "$out/system.txt"
      { echo "##### ptyfacts $runs"; "$place/ptyfacts" "$runs" 2>&1; echo "##### exit $?"; } > "$out/ptyfacts.txt"
    fi
  else
    echo "build of ptyfacts failed: $(head -c 400 "$out/build.err")" >> "$out/notes.txt"
  fi
  rm -rf "$place"
fi
rm -f "$out/sessid.bin" "$out/pidreuse.bin" "$out/ptyfacts.bin" "$out/build.err"
