#!/bin/sh
# Boots one mainline kernel build in QEMU with the Linux probes in its initramfs and writes what they print.
#
#   sh unix/qemu.sh VERSION RUNS OUTDIR [WHAT]    VERSION as in https://kernel.ubuntu.com/mainline/ (v6.1, v7.4-rc7),
#                                                 or debian-11 to debian-14, or fedora-N: that release's newest kernel
#                                                 package (deb.debian.org's pool; Fedora's updates, else its release)
#
# The guest has this machine's architecture: x86_64, or aarch64 on an arm64 runner (QEMU's virt machine; the results
# then go to a virtio console). QEMU_LIMIT: the seconds a boot may take (3300).
# WHAT: "sessid": only c/sessid.c runs in the guest. "python": only the Python probes of the first batch.
# "python-user": the same, each run as nobody (uid 65534) through py/asuser.py. "fourth": the kernel is booted twice:
# first with the second batch's Linux probes, py/tiocsig_more.py, linux/pidfdstate.c and c/ptyfacts.c, each run as
# nobody but py/refuse.py, which runs as root as before (output in OUTDIR); then with the same but refuse.py, run as
# root (output in OUTDIR/as-root, with a kernel.txt of its own). "ending": booted twice too: py/master_end.py as nobody
# and py/refuse.py as root; then py/master_end.py as root (OUTDIR/as-root).
# "fifth": booted twice as "fourth" is: py/master_modes.py, py/proc_state_any.py, c/threads.c, c/spawn.c and
# linux/linuxmore.c as nobody, then as root.
# "facts-uapi": as "facts", but c/ptyfacts.c is built against the build's own linux-headers packages' uapi
# directories, ahead of the runner's (mainline builds only).
# "rootfirst": as "fourth", but the boot as root comes first. "user2": as fourth's first boot, each probe run as
# probeuser (uid 4242, in the guest's /etc/passwd) where fourth runs it as nobody; refuse.py is given that user.
# "seventh": booted twice as "fourth" is: py/master_modes.py, py/tiocsig_more.py, py/master_end.py, py/killpg.py,
# py/exit_waits_reader.py, c/threads.c, c/spawn.c, c/ptyfacts.c and linux/linuxmore.c as nobody, and py/refuse.py as
# root; then the same but refuse.py, as root. "seventh-rootfirst" and "seventh-user2" are to "seventh" what
# "rootfirst" and "user2" are to "fourth", without refuse.py.
# "eighth": booted twice as "ending" is: py/leader_ends.py as nobody, then as root (OUTDIR/as-root).
# "second": only the second batch's probes that run on Linux (py/refuse.py, py/tty_master.py, py/master_end.py, linux/pidfdtrace.c). "pidfdstate": only linux/pidfdstate.c. "facts": only c/ptyfacts.c. "facts-user": only c/ptyfacts.c, as nobody. "thirteenth": only linux/eio_again.c, linux/empty_group.c and linux/exit_after_eio.c. "fourteenth": only linux/write_after_eio.c. "tiocsig": only py/tiocsig_more.py. Any other word,
# or none: sessid, the C probes of unix/linux, the Python probes of the first batch, and pidreuse.
#
# Needs gcc with a static libc, cpio, dpkg-deb, curl, ldd, python3, ps and qemu-system-x86_64. The kernel image is
# taken from the amd64 "generic" package of that build; nothing of it is installed. The Python probes run under
# this machine's own python3 and ps, copied into the initramfs with the libraries they load, so the guest's
# programs and C library are this machine's and its kernel is the build named. The C probes are built here, static,
# with this machine's C library and kernel headers (kernel.txt names them). The probes run as root in the guest,
# which has no disk and no network, but where WHAT says otherwise.
set -eu
V=$1
RUNS=$2
OUT=$3
ONLY=${4:-all}
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=$(mktemp -d)
mkdir -p "$OUT" "$WORK/root/probes" "$WORK/k"

ARCH=$(uname -m)                    # the guest is this machine's architecture: x86_64, or aarch64 on an arm64 runner
case $ARCH in
    x86_64) DEB=amd64; QEMU=qemu-system-x86_64; MACHINE="accel=kvm:tcg"; CONSOLE=ttyS0; KARGS=""; CPU=max ;;
    aarch64) DEB=arm64; QEMU=qemu-system-aarch64; MACHINE="virt,gic-version=3,accel=kvm:tcg"; CONSOLE=ttyAMA0; KARGS=" loglevel=1"; CPU=cortex-a72 ;;   # 5.4 hung with max
    *) echo "no guest for $ARCH" > "$OUT/notes.txt"; exit 1 ;;
esac
LIMIT=${QEMU_LIMIT:-3300}           # seconds a boot may take
SCALE=${PROBE_TIME_SCALE:-1}        # each probe's time limit is multiplied by this (an emulated guest is slower)
case $V in
debian-*)               # a Debian release's newest kernel package, signed or unsigned, from deb.debian.org
    case $V in
        debian-11) pat="5\.10\.0-[0-9]+-$DEB" ;;
        debian-12) pat="6\.1\.0-[0-9]+-$DEB" ;;
        debian-13) pat="6\.12\.[0-9]+\+deb13-$DEB" ;;
        debian-14) pat="[0-9]+\.[0-9]+\.[0-9]+\+deb14-$DEB" ;;
        *) echo "no such Debian name: $V" > "$OUT/notes.txt"; exit 1 ;;
    esac
    for pool in linux linux-signed-$DEB; do       # since Debian 14 the kernel is in linux-binary-*, linux-image-* being empty
        curl -fsSL --retry 5 --retry-delay 5 "http://deb.debian.org/debian/pool/main/l/$pool/" \
            | grep -oE "linux-(image|binary)-${pat}(-unsigned)?_[^\"]*_${DEB}\.deb" | sed "s|^|$pool/|"
    done | sort -u > "$WORK/debs.txt"
    newest=$(cut -d_ -f2 "$WORK/debs.txt" | sort -uV | tail -1)
    deb=$(grep "_${newest}_" "$WORK/debs.txt" | grep "/linux-binary-" | head -1)
    [ -n "$deb" ] || deb=$(grep "_${newest}_" "$WORK/debs.txt" | grep -- "-unsigned_" | head -1)
    [ -n "$deb" ] || deb=$(grep "_${newest}_" "$WORK/debs.txt" | head -1)
    [ -n "$deb" ] || { echo "no $DEB kernel package for $V in deb.debian.org's pool" > "$OUT/notes.txt"; exit 1; }
    URL="http://deb.debian.org/debian/pool/main/l/$deb"
    curl -fsSL --retry 5 --retry-delay 5 -o "$WORK/kernel.deb" "$URL"
    echo "$URL" > "$OUT/kernel.txt"
    sha256sum "$WORK/kernel.deb" | cut -d' ' -f1 >> "$OUT/kernel.txt"
    dpkg-deb --fsys-tarfile "$WORK/kernel.deb" | tar -x -C "$WORK/k" --wildcards --no-anchored 'vmlinuz*'
    ;;
fedora-*)               # a Fedora release's newest kernel-core package, from its updates, else its release tree
    n=${V#fedora-}
    URL=""
    for tree in "updates/$n/Everything/$ARCH/Packages/k" "releases/$n/Everything/$ARCH/os/Packages/k"; do
        rpm=$(curl -fsSL --retry 5 --retry-delay 5 "https://dl.fedoraproject.org/pub/fedora/linux/$tree/" 2>/dev/null \
            | grep -oE "kernel-core-[0-9][^\"]*\.$ARCH\.rpm" | sort -uV | tail -1)
        if [ -n "$rpm" ]; then URL="https://dl.fedoraproject.org/pub/fedora/linux/$tree/$rpm"; break; fi
    done
    [ -n "$URL" ] || { echo "no $ARCH kernel-core package for $V" > "$OUT/notes.txt"; exit 1; }
    curl -fsSL --retry 5 --retry-delay 5 -o "$WORK/kernel.rpm" "$URL"
    echo "$URL" > "$OUT/kernel.txt"
    sha256sum "$WORK/kernel.rpm" | cut -d' ' -f1 >> "$OUT/kernel.txt"
    (cd "$WORK/k" && rpm2cpio "$WORK/kernel.rpm" | cpio -idm --quiet '*/modules/*/vmlinuz')
    ;;
*)
    BASE=https://kernel.ubuntu.com/mainline/$V
    # the image package: linux-image-unsigned-* from 5.x on, linux-image-* for the 4.x builds
    deb=$(curl -fsSL --retry 5 --retry-delay 5 "$BASE/" | grep -oE "\"[^\"]*linux-image-(unsigned-)?[0-9][^\"]*-generic_[^\"]*_${DEB}\.deb\"" | head -1 | tr -d '"')
    [ -n "$deb" ] || { echo "no $DEB generic image listed at $BASE/" > "$OUT/notes.txt"; exit 1; }
    curl -fsSL --retry 5 --retry-delay 5 -o "$WORK/kernel.deb" "$BASE/$deb"
    echo "$BASE/$deb" > "$OUT/kernel.txt"
    sha256sum "$WORK/kernel.deb" | cut -d' ' -f1 >> "$OUT/kernel.txt"
    dpkg-deb --fsys-tarfile "$WORK/kernel.deb" | tar -x -C "$WORK/k" --wildcards --no-anchored 'vmlinuz*'
    ;;
esac
echo "built on: $(. /etc/os-release && echo "$PRETTY_NAME"); $(ldd --version | head -1); linux-libc-dev $(dpkg-query -W -f='${Version}' linux-libc-dev 2>/dev/null || echo unknown)" >> "$OUT/kernel.txt"
echo "devpts in the guest: mode=620,ptmxmode=666, as unix/linux/init.c mounts it" >> "$OUT/kernel.txt"
echo "guest architecture: $ARCH" >> "$OUT/kernel.txt"
KERNEL=$(find "$WORK/k" -type f -name 'vmlinuz*' | head -1)       # boot/vmlinuz-* (Ubuntu, Debian to 13), modules/*/vmlinuz (Fedora, Debian 14)
[ -n "$KERNEL" ] || { echo "no vmlinuz in the kernel package" > "$OUT/notes.txt"; exit 1; }
echo "kernel file in the package: ${KERNEL#"$WORK/k/"}" >> "$OUT/kernel.txt"
if [ "$ARCH" = aarch64 ]; then         # QEMU 8.2 loads no EFI zboot image (arm64 builds of 7.x): its payload unpacked
    form=$(python3 -I - "$KERNEL" "$WORK/Image" <<'PY'
import gzip, struct, subprocess, sys
d = open(sys.argv[1], "rb").read()
if d[4:8] == b"zimg":
    off, size = struct.unpack_from("<II", d, 8)
    comp = d[24:32].rstrip(b"\0").decode()
    payload = d[off:off + size]
    img = gzip.decompress(payload) if comp == "gzip" else subprocess.run(["zstd", "-dc"], input=payload, capture_output=True, check=True).stdout
    print(f"EFI zboot, {comp}")
elif d[:2] == b"\x1f\x8b":
    img = gzip.decompress(d)
    print("gzip")
else:
    img = d
    print("uncompressed")
open(sys.argv[2], "wb").write(img)
PY
)
    echo "kernel image: $form; given to QEMU uncompressed" >> "$OUT/kernel.txt"
    KERNEL=$WORK/Image
fi

gcc -static -O2 -o "$WORK/root/init" "$HERE/linux/init.c"
if [ "$ARCH" = aarch64 ]; then echo /dev/hvc0 > "$WORK/root/results.dev"; fi      # see init.c
for p in hup oldpgrp lastslave leader pidfdgrp leaderexit pidfdstate pidfdtrace eio_again empty_group exit_after_eio write_after_eio; do
    gcc -static -O2 -o "$WORK/root/probes/$p" "$HERE/linux/$p.c"
done
gcc -static -O2 -o "$WORK/root/probes/pidreuse" "$HERE/c/pidreuse.c"
gcc -static -O2 -DHAVE_WAITID -o "$WORK/root/probes/sessid" "$HERE/c/sessid.c"
gcc -static -O2 -o "$WORK/root/probes/ptyfacts" "$HERE/c/ptyfacts.c"
if [ "$ONLY" = facts-uapi ]; then      # ptyfacts again, built against this build's own uapi headers ahead of the runner's
    case $V in debian-*|fedora-*) echo "facts-uapi takes mainline builds only" > "$OUT/notes.txt"; exit 1 ;; esac
    H=$WORK/h
    mkdir -p "$H"
    for hd in $(curl -fsSL --retry 5 --retry-delay 5 "$BASE/" | grep -oE "\"[^\"]*linux-headers-[0-9][^\"]*(_all|-generic_[^\"]*_${DEB})\.deb\"" | tr -d '"' | sort -u); do
        curl -fsSL --retry 5 --retry-delay 5 -o "$WORK/h.deb" "$BASE/$hd"
        dpkg-deb -x "$WORK/h.deb" "$H"
        echo "headers: $BASE/$hd $(sha256sum "$WORK/h.deb" | cut -d' ' -f1)" >> "$OUT/kernel.txt"
    done
    KH=$(ls -d "$H"/usr/src/linux-headers-* | grep -v -- '-generic$' | head -1)
    GH=$(ls -d "$H"/usr/src/linux-headers-*-generic | head -1)
    case $ARCH in x86_64) KA=x86 ;; aarch64) KA=arm64 ;; esac
    # The source tree's uapi headers are as the kernel keeps them, not as its headers_install leaves them: some include
    # <linux/compiler_types.h> (a header of the kernel's own) and use its markers. headers_install takes those lines and
    # markers out; an empty compiler_types.h, after every other directory, that defines the markers as nothing does the same.
    mkdir -p "$WORK/stub/linux"
    printf '#define __user\n#define __force\n#define __iomem\n#define __attribute_const__\n' > "$WORK/stub/linux/compiler_types.h"
    gcc -static -O2 -isystem "$KH/include/uapi" -isystem "$KH/arch/$KA/include/uapi" -isystem "$GH/arch/$KA/include/generated/uapi" \
        -isystem "$GH/include/generated/uapi" -idirafter "$WORK/stub" -o "$WORK/root/probes/ptyfacts" "$HERE/c/ptyfacts.c"
    echo "ptyfacts built against this build's own uapi headers ($(basename "$KH")), ahead of the runner's; linux/compiler_types.h, which the source tree's uapi headers include and headers_install leaves out, given as an empty stub" >> "$OUT/kernel.txt"
fi
gcc -static -O2 -o "$WORK/root/probes/winch" "$HERE/c/winch.c"          # py/refuse.py's *-winch cases exec a copy of it
gcc -static -O2 -pthread -o "$WORK/root/probes/threads" "$HERE/c/threads.c"
gcc -static -O2 -o "$WORK/root/probes/spawn_any" "$HERE/c/spawn.c"
gcc -static -O2 -pthread -o "$WORK/root/probes/linuxmore" "$HERE/linux/linuxmore.c"
if [ "$ONLY" = threadcheck ]; then      # c/threadcheck.c built as the probes are (static) and dynamic, against the C library
                                        # that the initramfs holds for python3; the static build's symbols for a fault's address
    gcc -static -O2 -pthread -o "$WORK/root/probes/threadcheck" "$HERE/c/threadcheck.c"
    gcc -O2 -pthread -o "$WORK/root/probes/threadcheck-dynamic" "$HERE/c/threadcheck.c"
    nm -n "$WORK/root/probes/threadcheck" > "$OUT/threadcheck.nm"
fi
FIRST="leader_exit_hup leader_exit_stopped last_close holder_calls exit_waits_output stopped_signal orphaned_group killpg leader_calls"
SECOND="refuse tty_master master_end"
AS="/usr/bin/python3 -I /probes/py/asuser.py 65534 65534 --"      # nobody, in the guest's /etc/passwd
OTHER_UID=65534                                                   # the other user refuse.py is given
if [ "$ONLY" = user2 ] || [ "$ONLY" = seventh-user2 ]; then      # a user made for this run, in the guest's /etc/passwd
    AS="/usr/bin/python3 -I /probes/py/asuser.py 4242 4242 --"
    OTHER_UID=4242
fi
python_lines() {      # LIMIT [user] PROBE...: one line of run.list for each probe, with the time run_native.py allows it;
                      # "user" runs each as nobody, but refuse.py, which is root's in every pass
    limit=$1; shift
    pre=""
    if [ "${1:-}" = user ]; then pre="$AS "; shift; fi
    for p in "$@"; do
        case $p in refuse) echo "@$limit $p $RUNS -- /usr/bin/python3 -I /probes/py/$p.py $RUNS $OTHER_UID" ;;      # the other user
                   *) echo "@$limit $p $RUNS -- $pre/usr/bin/python3 -I /probes/py/$p.py $RUNS" ;; esac
    done
}
c_lines() {           # [user] PROBE CASE...: RUNS runs of each case of a C probe, each within 120 s
    pre=""
    if [ "$1" = user ]; then pre="$AS "; shift; fi
    name=$1; shift
    i=1
    while [ "$i" -le "$RUNS" ]; do
        for c in "$@"; do echo "@120 $name $c $i -- $pre/probes/$name $c $i"; done
        i=$((i + 1))
    done
}
pidfdtrace_lines() {
    i=1
    while [ "$i" -le "$RUNS" ]; do
        for c in traceme attached tracer-ends; do echo "/probes/pidfdtrace $c $i"; done
        i=$((i + 1))
    done
}
if [ "$ONLY" != sessid ] && [ "$ONLY" != facts ] && [ "$ONLY" != facts-uapi ]; then      # this machine's python3 and ps, with what they load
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
    printf 'root:x:0:0:root:/:/bin/false\nnobody:x:65534:65534:nobody:/:/bin/false\nprobeuser:x:4242:4242:probeuser:/:/bin/false\n' > "$WORK/root/etc/passwd"
    printf 'root:x:0:\nnogroup:x:65534:\nprobeuser:x:4242:\n' > "$WORK/root/etc/group"
    cp "$HERE"/py/*.py "$WORK/root/probes/py/"
    echo "python: $(python3 -I -c 'import platform; print(platform.python_version())') and $(ps --version | head -1), this machine's, copied into the initramfs" >> "$OUT/kernel.txt"
fi
if [ "$ONLY" = sessid ]; then
    echo "/probes/sessid $RUNS" > "$WORK/root/run.list"
elif [ "$ONLY" = python ]; then
    python_lines 1500 $FIRST > "$WORK/root/run.list"
elif [ "$ONLY" = python-user ]; then
    python_lines 1500 user $FIRST > "$WORK/root/run.list"
elif [ "$ONLY" = fourth ] || [ "$ONLY" = rootfirst ] || [ "$ONLY" = user2 ]; then
    {
        python_lines 1800 user $SECOND
        c_lines user pidfdtrace traceme attached tracer-ends
        python_lines 600 user tiocsig_more
        c_lines user pidfdstate life exec other
        echo "@120 ptyfacts $RUNS -- $AS /probes/ptyfacts $RUNS"
    } > "$WORK/root/run.list"
    {
        python_lines 1800 tty_master master_end
        c_lines pidfdtrace traceme attached tracer-ends
        python_lines 600 tiocsig_more
        c_lines pidfdstate life exec other
        echo "@120 ptyfacts $RUNS -- /probes/ptyfacts $RUNS"
    } > "$WORK/root-pass.list"
elif [ "$ONLY" = ending ]; then
    { python_lines 900 user master_end; python_lines 300 refuse; } > "$WORK/root/run.list"
    python_lines 900 master_end > "$WORK/root-pass.list"
elif [ "$ONLY" = eighth ]; then
    python_lines 900 user leader_ends > "$WORK/root/run.list"
    python_lines 900 leader_ends > "$WORK/root-pass.list"
elif [ "$ONLY" = fifth ]; then
    {
        python_lines 600 user master_modes proc_state_any
        echo "@300 threads $RUNS -- $AS /probes/threads $RUNS"
        echo "@300 spawn_any $RUNS -- $AS /probes/spawn_any $RUNS"
        c_lines user linuxmore epoll-pidfd epoll-master epoll-slave connector pidfd-thread leader-thread-exits seize vhangup
    } > "$WORK/root/run.list"
    {
        python_lines 600 master_modes proc_state_any
        echo "@300 threads $RUNS -- /probes/threads $RUNS"
        echo "@300 spawn_any $RUNS -- /probes/spawn_any $RUNS"
        c_lines linuxmore epoll-pidfd epoll-master epoll-slave connector pidfd-thread leader-thread-exits seize vhangup
    } > "$WORK/root-pass.list"
elif [ "$ONLY" = seventh ] || [ "$ONLY" = seventh-rootfirst ] || [ "$ONLY" = seventh-user2 ]; then
    seventh_list() {      # [user]: one pass of the seventh batch
        u=${1:-}
        python_lines 600 $u master_modes tiocsig_more
        python_lines 900 $u master_end
        python_lines 600 $u killpg exit_waits_reader
        pre=""
        if [ "$u" = user ]; then pre="$AS "; fi
        echo "@300 threads $RUNS -- $pre/probes/threads $RUNS"
        echo "@300 spawn_any $RUNS -- $pre/probes/spawn_any $RUNS"
        echo "@120 ptyfacts $RUNS -- $pre/probes/ptyfacts $RUNS"
        c_lines $u linuxmore epoll-pidfd epoll-master epoll-slave connector pidfd-thread leader-thread-exits seize vhangup
    }
    {
        seventh_list user
        if [ "$ONLY" = seventh ]; then python_lines 300 refuse; fi
    } > "$WORK/root/run.list"
    seventh_list > "$WORK/root-pass.list"
elif [ "$ONLY" = threadcheck ]; then
    {
        echo "@60 threadcheck 1 -- /probes/threadcheck static"
        echo "@60 threadcheck-dynamic 1 -- /probes/threadcheck-dynamic dynamic"
        echo "@60 threadcheck-nobody 1 -- $AS /probes/threadcheck static-as-nobody"
    } > "$WORK/root/run.list"
elif [ "$ONLY" = second ]; then
    { python_lines 1800 $SECOND; pidfdtrace_lines; } > "$WORK/root/run.list"
elif [ "$ONLY" = tiocsig ]; then
    python_lines 600 tiocsig_more > "$WORK/root/run.list"
elif [ "$ONLY" = facts ] || [ "$ONLY" = facts-uapi ]; then
    echo "/probes/ptyfacts $RUNS" > "$WORK/root/run.list"
elif [ "$ONLY" = thirteenth ]; then
    i=1
    while [ "$i" -le "$RUNS" ]; do
        echo "@300 eio_again $i -- /probes/eio_again 1000"
        echo "@60 empty_group $i -- /probes/empty_group"
        echo "@120 exit_after_eio $i -- /probes/exit_after_eio 100"
        i=$((i + 1))
    done > "$WORK/root/run.list"
elif [ "$ONLY" = fourteenth ]; then
    i=1
    while [ "$i" -le "$RUNS" ]; do
        echo "@60 write_after_eio $i -- /probes/write_after_eio"
        i=$((i + 1))
    done > "$WORK/root/run.list"
elif [ "$ONLY" = facts-user ]; then
    echo "@120 ptyfacts $RUNS -- $AS /probes/ptyfacts $RUNS" > "$WORK/root/run.list"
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
        for c in a a2 b b2 a-clocal b-clocal; do echo "/probes/oldpgrp $c $i"; done
        for c in devtty bare devtty-clocal bare-clocal; do echo "/probes/lastslave $c $i"; done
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
boot() {              # DIR WHOM: the initramfs with the run.list it has now, booted once; the output in DIR
    cp "$WORK/root/run.list" "$WORK/run.list.as-made"
    if [ "$SCALE" != 1 ]; then           # each "@SECONDS" multiplied by SCALE, in the copy the guest gets
        awk -v s="$SCALE" '/^@[0-9]+ / { n = substr($1, 2) * s; $1 = "@" n } { print }' "$WORK/run.list.as-made" > "$WORK/root/run.list"
        echo "time limits: each probe's limit multiplied by $SCALE (PROBE_TIME_SCALE)" >> "$1/kernel.txt"
    fi
    (cd "$WORK/root" && find . | cpio -o -H newc --quiet | gzip -1) > "$WORK/initrd.gz"
    cp "$WORK/run.list.as-made" "$WORK/root/run.list"
    if [ -w /dev/kvm ]; then echo "accel: kvm" >> "$1/kernel.txt"; else echo "accel: tcg" >> "$1/kernel.txt"; fi
    echo "runs as root: yes" >> "$1/kernel.txt"
    echo "probes run as: $2" >> "$1/kernel.txt"
    "$QEMU" --version | head -1 >> "$1/kernel.txt"
    echo "machine: $MACHINE; cpu: $CPU" >> "$1/kernel.txt"
    rc=0
    if [ "$ARCH" = aarch64 ]; then         # one UART on the virt machine: the results go to a virtio console (/dev/hvc0)
        set -- "$1" "$2" -nic none -serial "file:$1/console.txt" -device virtio-serial-pci \
            -chardev "file,id=res,path=$1/results.txt" -device virtconsole,chardev=res      # no network: no NIC's option ROM
    else
        set -- "$1" "$2" -serial "file:$1/console.txt" -serial "file:$1/results.txt"
    fi
    dir=$1
    shift 2
    timeout "$LIMIT" "$QEMU" -machine "$MACHINE" -cpu "$CPU" -smp 2 -m 2048 -display none -no-reboot \
        -kernel "$KERNEL" -initrd "$WORK/initrd.gz" -append "console=$CONSOLE quiet panic=-1$KARGS" "$@" || rc=$?
    set -- "$dir"
    echo "qemu exit: $rc" >> "$dir/kernel.txt"
    if ! grep -q "^== end of list" "$dir/results.txt" 2>/dev/null && grep -q "^== end of list" "$dir/console.txt" 2>/dev/null; then
        grep -v '^\[ *[0-9]*\.[0-9]*\] ' "$dir/console.txt" > "$dir/results.txt"     # the kernel's own lines left out
        echo "results: read from the console, this kernel having no /dev/hvc0 (its virtio console is a module)" >> "$dir/kernel.txt"
    fi
}
case $ONLY in
    user2|seventh-user2) WHOM="probeuser, a user made for this run (uid 4242, gid 4242, no supplementary groups), but refuse.py, which runs as root" ;;
    fourth|python-user|ending|rootfirst|fifth|seventh|seventh-rootfirst) WHOM="nobody (uid 65534, gid 65534, no supplementary groups), but refuse.py, which runs as root" ;;
    eighth) WHOM="nobody (uid 65534, gid 65534, no supplementary groups)" ;;
    facts-user) WHOM="nobody (uid 65534, gid 65534, no supplementary groups)" ;;
    *) WHOM="root" ;;
esac
mkdir -p "$OUT/as-root"
cp "$OUT/kernel.txt" "$OUT/as-root/kernel.txt"            # the kernel and the builds are the same in both passes
ok=0
if [ "$ONLY" = rootfirst ] || [ "$ONLY" = seventh-rootfirst ]; then        # the pass as root first, then the pass as nobody
    cp "$WORK/root/run.list" "$WORK/user-pass.list"
    cp "$WORK/root-pass.list" "$WORK/root/run.list"
    echo "this boot ran first, before the boot of the pass as nobody" >> "$OUT/as-root/kernel.txt"
    boot "$OUT/as-root" root
    grep -q "^== end of list" "$OUT/as-root/results.txt" || ok=1
    cp "$WORK/user-pass.list" "$WORK/root/run.list"
    echo "this boot ran second, after the boot of the pass as root" >> "$OUT/kernel.txt"
fi
boot "$OUT" "$WHOM"
grep -q "^== end of list" "$OUT/results.txt" || ok=1
if [ "$ONLY" = rootfirst ] || [ "$ONLY" = seventh-rootfirst ]; then
    :
elif [ "$ONLY" = fourth ] || [ "$ONLY" = ending ] || [ "$ONLY" = fifth ] || [ "$ONLY" = seventh ] || [ "$ONLY" = eighth ]; then
    cp "$WORK/root-pass.list" "$WORK/root/run.list"
    boot "$OUT/as-root" root
    grep -q "^== end of list" "$OUT/as-root/results.txt" || ok=1
else
    rm -rf "$OUT/as-root"
fi
rm -rf "$WORK"
exit $ok
