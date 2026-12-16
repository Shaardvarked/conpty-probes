#!/usr/bin/env python3
"""kill(-pgid, sig) at a group none of whose members can be signalled.

(b) zombie: the group's only member is an unreaped child that has exited.
(a) refusing: a group of another user's processes (root's, chosen from ps, the
    group's id above 1 and every member's real, effective and saved uid 0),
    with signal 0 only, which checks permission and delivers nothing.
Each through libc's kill() and, on Darwin (where libc passes posix=1), through
the raw syscall with posix=0 and posix=1.  Never touches group 1 or pid 1.
"""
import ctypes
import errno
import os
import subprocess
import sys
import time

if sys.platform == "darwin":
    LIBC = ctypes.CDLL(None, use_errno=True)
    LIBC.syscall.argtypes = [ctypes.c_int]   # the rest are variadic
    LIBC.syscall.restype = ctypes.c_int
SYS_KILL = 37


def name(e):
    return errno.errorcode.get(e, str(e))


def raw_kill(pid, sig, posix):
    assert pid not in (1, -1, 0)
    if sys.platform != "darwin":
        return "n/a"
    ctypes.set_errno(0)
    rc = LIBC.syscall(SYS_KILL, ctypes.c_int(pid), ctypes.c_int(sig), ctypes.c_int(posix))
    return "0" if rc == 0 else name(ctypes.get_errno())


def libc_kill(pid, sig):
    assert pid not in (1, -1, 0)
    try:
        os.kill(pid, sig)
        return "0"
    except OSError as e:
        return name(e.errno)


def ps_stat(pid):
    r = subprocess.run(["/bin/ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True)
    return r.stdout.strip() or "-"


def sanity():
    # a group id that does not exist: both posix values should say ESRCH
    pg = 99991
    while True:
        r = subprocess.run(["/bin/ps", "-A", "-o", "pgid="], capture_output=True, text=True)
        if str(pg) not in r.stdout.split():
            break
        pg -= 7
    return "absent group %d: libc %s, raw posix=0 %s, raw posix=1 %s" % (
        pg, libc_kill(-pg, 0), raw_kill(-pg, 0, 0), raw_kill(-pg, 0, 1))


def zombie_case():
    pid = os.fork()
    if pid == 0:
        os.setpgid(0, 0)
        os._exit(3)
    try:
        os.setpgid(pid, pid)
    except OSError:
        pass
    for _ in range(500):
        if ps_stat(pid).startswith("Z"):
            break
        time.sleep(0.01)
    out = ["ps %s" % ps_stat(pid)]
    for sig in (0, 15, 19):
        out.append("sig %d: libc kill(-pgid) %s, raw posix=0 %s, raw posix=1 %s, kill(pid) %s"
                   % (sig, libc_kill(-pid, sig), raw_kill(-pid, sig, 0), raw_kill(-pid, sig, 1),
                      libc_kill(pid, sig)))
    os.waitpid(pid, 0)
    out.append("after reap: libc kill(-pgid,0) %s, raw posix=0 %s" % (libc_kill(-pid, 0), raw_kill(-pid, 0, 0)))
    return "; ".join(out)


def root_group():
    me = os.getpgrp()
    r = subprocess.run(["/bin/ps", "-A", "-o", "pid=,pgid=,uid=,ruid=,svuid="],
                       capture_output=True, text=True)
    groups = {}
    for line in r.stdout.splitlines():
        f = line.split()
        if len(f) != 5:
            continue
        pid, pgid, uid, ruid, svuid = map(int, f)
        groups.setdefault(pgid, []).append((pid, uid, ruid, svuid))
    for pgid in sorted(groups):
        mem = groups[pgid]
        if pgid <= 1 or pgid == me:
            continue
        if any(pid == pgid for pid, *_ in mem) and all(u == 0 and ru == 0 and su == 0 for _, u, ru, su in mem):
            return pgid, len(mem)
    return None, 0


def refusing_case():
    pgid, n = root_group()
    if pgid is None:
        return "no all-root group found; not run"
    return "root group %d (%d member(s)), signal 0: libc %s, raw posix=0 %s, raw posix=1 %s" % (
        pgid, n, libc_kill(-pgid, 0), raw_kill(-pgid, 0, 0), raw_kill(-pgid, 0, 1))


def kernel():
    u = os.uname()
    tags = [p[5:].split("/")[0] for p in u.version.replace(";", " ").split() if p.startswith("root:xnu")]
    return " ".join([u.sysname, u.release, u.machine] + tags)


def main():
    runs = int(sys.argv[1]) if len(sys.argv) > 1 else 3
    print("== killpg", kernel())
    print("sanity:", sanity())
    for i in range(runs):
        print("zombie run %d: %s" % (i + 1, zombie_case()), flush=True)
    for i in range(runs):
        print("refusing run %d: %s" % (i + 1, refusing_case()), flush=True)


main()
