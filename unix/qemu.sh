#!/bin/sh
# Boots one mainline kernel build in QEMU with the Linux probes in its initramfs and writes what they print.
#
#   sh unix/qemu.sh VERSION RUNS OUTDIR [sessid]    VERSION as in https://kernel.ubuntu.com/mainline/ (v6.1, v7.4-rc7)
#
# With "sessid" as the fourth word only c/sessid.c runs in the guest; with any other word, or none, every probe.
#
# Needs gcc with a static libc, cpio, dpkg-deb, curl and qemu-system-x86_64. The kernel image is taken from the
# amd64 "generic" package of that build; nothing of it is installed. The probes run as root in the guest, which
# has no disk and no network.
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
for p in hup oldpgrp lastslave leader pidfdgrp leaderexit; do
    gcc -static -O2 -o "$WORK/root/probes/$p" "$HERE/linux/$p.c"
done
gcc -static -O2 -o "$WORK/root/probes/pidreuse" "$HERE/c/pidreuse.c"
gcc -static -O2 -o "$WORK/root/probes/sessid" "$HERE/c/sessid.c"
if [ "$ONLY" = sessid ]; then
    echo "/probes/sessid $RUNS" > "$WORK/root/run.list"
else
{
    echo "/probes/sessid $RUNS"
    i=0
    while [ "$i" -lt "$RUNS" ]; do
        for a in "0 0" "1 0" "0 1" "1 1"; do echo "/probes/hup $a"; done
        for m in a a2 b b2; do echo "/probes/oldpgrp $m"; done
        echo "/probes/lastslave"
        echo "/probes/leader"
        echo "/probes/pidfdgrp"
        echo "/probes/leaderexit run"
        echo "/probes/leaderexit stop"
        i=$((i + 1))
    done
    echo "/probes/pidreuse"
} > "$WORK/root/run.list"
fi
(cd "$WORK/root" && find . | cpio -o -H newc --quiet | gzip -1) > "$WORK/initrd.gz"

if [ -w /dev/kvm ]; then echo "accel: kvm" >> "$OUT/kernel.txt"; else echo "accel: tcg" >> "$OUT/kernel.txt"; fi
qemu-system-x86_64 --version | head -1 >> "$OUT/kernel.txt"
rc=0
timeout 1200 qemu-system-x86_64 -machine accel=kvm:tcg -cpu max -smp 2 -m 1024 -display none -no-reboot \
    -kernel "$KERNEL" -initrd "$WORK/initrd.gz" -append "console=ttyS0 quiet panic=-1" \
    -serial "file:$OUT/console.txt" -serial "file:$OUT/results.txt" || rc=$?
echo "qemu exit: $rc" >> "$OUT/kernel.txt"
rm -rf "$WORK"
grep -q "^== end of list" "$OUT/results.txt"
