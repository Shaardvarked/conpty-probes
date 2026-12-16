#!/bin/sh
# Boots one mainline kernel build in QEMU with the Linux probes in its initramfs and writes what they print.
#
#   sh unix/qemu.sh VERSION RUNS OUTDIR [WHAT]    VERSION as in https://kernel.ubuntu.com/mainline/ (v6.1, v7.4-rc7)
#
# WHAT: "sessid": only c/sessid.c runs in the guest. "python": only the Python probes of the first batch.
# "second": only the second batch's probes that run on Linux (py/refuse.py, py/tty_master.py, py/master_end.py, linux/pidfdtrace.c). "pidfdstate": only linux/pidfdstate.c. "facts": only c/ptyfacts.c. "tiocsig": only py/tiocsig_more.py.Any other word,
# or none: sessid, the C probes of unix/linux, the Python probes of the first batch, and pidreuse.
#
# Needs gcc with a static libc, cpio, dpkg-deb, curl, ldd, python3, ps and qemu-system-x86_64. The kernel image is
# taken from the amd64 "generic" package of that build; nothing of it is installed. The Python probes run under
# this machine's own python3 and ps, copied into the initramfs with the libraries they load, so the guest's
# programs and C library are this machine's and its kernel is the build named. The probes run as root in the
# guest, which has no disk and no network.
set -eu
V=$1
RUNS=$2
OUT=$3
ONLY=${4:-all}
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=$(mktemp -d)
mkdir -p "$OUT" "$WORK/root/probes" "$WORK/k"

BASE=https://kernel.ubuntu.com/mainline/$V
deb=$(curl -fsSL --retry 5 --retry-delay 5 "$BASE/" | grep -o '"[^"]*linux-image-unsigned-[^"]*-generic_[^"]*_amd64\.deb"' | head -1 | tr -d '"')
[ -n "$deb" ] || { echo "no amd64 generic image listed at $BASE/" > "$OUT/notes.txt"; exit 1; }
curl -fsSL --retry 5 --retry-delay 5 -o "$WORK/kernel.deb" "$BASE/$deb"
echo "$BASE/$deb" > "$OUT/kernel.txt"
sha256sum "$WORK/kernel.deb" | cut -d' ' -f1 >> "$OUT/kernel.txt"
dpkg-deb --fsys-tarfile "$WORK/kernel.deb" | tar -x -C "$WORK/k" --wildcards './boot/vmlinuz-*'
KERNEL=$(ls "$WORK"/k/boot/vmlinuz-*)

gcc -static -O2 -o "$WORK/root/init" "$HERE/linux/init.c"
for p in hup oldpgrp lastslave leader pidfdgrp leaderexit pidfdstate pidfdtrace; do
    gcc -static -O2 -o "$WORK/root/probes/$p" "$HERE/linux/$p.c"
done
gcc -static -O2 -o "$WORK/root/probes/pidreuse" "$HERE/c/pidreuse.c"
gcc -static -O2 -DHAVE_WAITID -o "$WORK/root/probes/sessid" "$HERE/c/sessid.c"
gcc -static -O2 -o "$WORK/root/probes/ptyfacts" "$HERE/c/ptyfacts.c"
FIRST="leader_exit_hup leader_exit_stopped last_close holder_calls exit_waits_output stopped_signal orphaned_group killpg"
SECOND="refuse tty_master master_end"
python_lines() {      # one line of run.list for each probe named, each with the time run_native.py allows it
    limit=$1; shift
    for p in "$@"; do
        case $p in refuse) echo "@$limit $p $RUNS -- /usr/bin/python3 -I /probes/py/$p.py $RUNS 65534" ;;      # the other user: nobody
                   *) echo "@$limit $p $RUNS -- /usr/bin/python3 -I /probes/py/$p.py $RUNS" ;; esac
    done
}
pidfdtrace_lines() {
    i=1
    while [ "$i" -le "$RUNS" ]; do
        for c in traceme attached tracer-ends; do echo "/probes/pidfdtrace $c $i"; done
        i=$((i + 1))
    done
}
if [ "$ONLY" != sessid ] && [ "$ONLY" != facts ]; then      # this machine's python3 and ps, with what they load
    PYBIN=$(readlink -f "$(command -v python3)")
    PYLIB=$(python3 -I -c 'import sysconfig; print(sysconfig.get_path("stdlib"))')
    mkdir -p "$WORK/root/usr/bin" "$WORK/root/bin" "$WORK/root/etc" "$WORK/root/probes/py" "$WORK/root$(dirname "$PYLIB")"
    cp "$PYBIN" "$WORK/root/usr/bin/python3"
    cp "$(readlink -f "$(command -v ps)")" "$WORK/root/bin/ps"
    tar -C "$(dirname "$PYLIB")" -c -h --exclude=__pycache__ --exclude=test --exclude=tests --exclude=idlelib --exclude=tkinter \
        --exclude=ensurepip --exclude=lib2to3 --exclude=pydoc_data --exclude=turtledemo "$(basename "$PYLIB")" 2>/dev/null \
        | tar -C "$WORK/root$(dirname "$PYLIB")" -x
    for f in "$PYBIN" "$(readlink -f "$(command -v ps)")" "$PYLIB"/lib-dynload/*.so; do ldd "$f" 2>/dev/null || true; done \
        | awk '$2 == "=>" && $3 ~ /^\// { print $3 } $1 ~ /^\// { print $1 }' | sort -u | while read -r lib; do
            mkdir -p "$WORK/root$(dirname "$lib")"
            cp -L "$lib" "$WORK/root$lib"
        done
    printf 'root:x:0:0:root:/:/bin/false\nnobody:x:65534:65534:nobody:/:/bin/false\n' > "$WORK/root/etc/passwd"
    printf 'root:x:0:\nnogroup:x:65534:\n' > "$WORK/root/etc/group"
    cp "$HERE"/py/*.py "$WORK/root/probes/py/"
    echo "python: $(python3 -I -c 'import platform; print(platform.python_version())') and $(ps --version | head -1), this machine's, copied into the initramfs" >> "$OUT/kernel.txt"
fi
if [ "$ONLY" = sessid ]; then
    echo "/probes/sessid $RUNS" > "$WORK/root/run.list"
elif [ "$ONLY" = python ]; then
    python_lines 1500 $FIRST > "$WORK/root/run.list"
elif [ "$ONLY" = second ]; then
    { python_lines 1800 $SECOND; pidfdtrace_lines; } > "$WORK/root/run.list"
elif [ "$ONLY" = tiocsig ]; then
    python_lines 600 tiocsig_more > "$WORK/root/run.list"
elif [ "$ONLY" = facts ]; then
    echo "/probes/ptyfacts $RUNS" > "$WORK/root/run.list"
elif [ "$ONLY" = pidfdstate ]; then
    i=1
    while [ "$i" -le "$RUNS" ]; do
        for c in life exec other; do echo "/probes/pidfdstate $c $i"; done
        i=$((i + 1))
    done > "$WORK/root/run.list"
else
{
    echo "/probes/sessid $RUNS"
    i=1
    while [ "$i" -le "$RUNS" ]; do
        for c in plain clocal second-holder clocal-second-holder; do echo "/probes/hup $c $i"; done
        for c in a a2 b b2; do echo "/probes/oldpgrp $c $i"; done
        for c in devtty bare; do echo "/probes/lastslave $c $i"; done
        echo "/probes/leader $i"
        echo "/probes/pidfdgrp $i"
        for c in run stop orphaned-stop orphaned-stop-default; do echo "/probes/leaderexit $c $i"; done
        for c in life exec other; do echo "/probes/pidfdstate $c $i"; done
        i=$((i + 1))
    done
    python_lines 1500 $FIRST
    echo "/probes/pidreuse 1"
} > "$WORK/root/run.list"
fi
(cd "$WORK/root" && find . | cpio -o -H newc --quiet | gzip -1) > "$WORK/initrd.gz"

if [ -w /dev/kvm ]; then echo "accel: kvm" >> "$OUT/kernel.txt"; else echo "accel: tcg" >> "$OUT/kernel.txt"; fi
echo "runs as root: yes" >> "$OUT/kernel.txt"
qemu-system-x86_64 --version | head -1 >> "$OUT/kernel.txt"
rc=0
timeout 3300 qemu-system-x86_64 -machine accel=kvm:tcg -cpu max -smp 2 -m 2048 -display none -no-reboot \
    -kernel "$KERNEL" -initrd "$WORK/initrd.gz" -append "console=ttyS0 quiet panic=-1" \
    -serial "file:$OUT/console.txt" -serial "file:$OUT/results.txt" || rc=$?
echo "qemu exit: $rc" >> "$OUT/kernel.txt"
rm -rf "$WORK"
grep -q "^== end of list" "$OUT/results.txt"
