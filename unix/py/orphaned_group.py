#!/usr/bin/env python3
"""A process group with a stopped member loses its last connection to the
rest of its session.  Does the group get SIGHUP and SIGCONT?  No terminal.

"ordinary": L leads a new session; T, L's child, leads group G; M, T's child,
    is in G.  The parent stops M, then T exits (L reaps it).  G's only link to
    its session was T's parent L.
"xsess-A-exits": L leads a new session; A, L's child, leads group G; P, A's
    child, is in G and forks M (in G); then P calls setsid(), so M's parent is
    in another session from before the stop.  The parent stops M, then A exits.
"xsess-P-then-A": as above, but first P (M's parent, in the other session)
    exits; 1 s later A exits.

M catches SIGHUP and SIGCONT and logs them.  Every process this probe starts is
ended by its exact pid at the end if alive.
"""
import errno
import os
import select
import signal
import subprocess
import sys
import time

T0 = time.monotonic()


def stamp(fd, who, what):
    try:
        os.write(fd, ("%10.6f %-6s %s\n" % (time.monotonic() - T0, who, what)).encode())
    except OSError:
        pass


def ps_stat(pid):
    r = subprocess.run(["/bin/ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True)
    return r.stdout.strip() or "gone"


def idle_reaping(cmd_fd):
    """Wait for one byte on cmd_fd, reaping children meanwhile; then exit."""
    while True:
        r, _, _ = select.select([cmd_fd], [], [], 0.02)
        try:
            while os.waitpid(-1, os.WNOHANG)[0] > 0:
                pass
        except ChildProcessError:
            pass
        if r:
            os.read(cmd_fd, 1)
            os._exit(0)


def member_m(log):
    signal.signal(signal.SIGHUP, lambda s, f: stamp(log, "M", "got SIGHUP"))
    signal.signal(signal.SIGCONT, lambda s, f: stamp(log, "M", "got SIGCONT"))
    stamp(log, "M", "ready: pgrp %d, sid %d, parent %d" % (os.getpgrp(), os.getsid(0), os.getppid()))
    while True:
        time.sleep(0.01)


def run(scenario):
    global T0
    T0 = time.monotonic()
    log_r, log_w = os.pipe()
    pid_r, pid_w = os.pipe()
    cmds = {k: os.pipe() for k in ("L", "X", "P")}  # X is T or A
    ready_r, ready_w = os.pipe()
    l = os.fork()
    if l == 0:
        os.setsid()
        x = os.fork()
        if x == 0:
            os.setpgid(0, 0)
            if scenario == "ordinary":
                m = os.fork()
                if m == 0:
                    member_m(log_w)
                os.write(pid_w, b"M %d\n" % m)
            else:
                p = os.fork()
                if p == 0:
                    m = os.fork()
                    if m == 0:
                        member_m(log_w)
                    os.write(pid_w, b"M %d\n" % m)
                    time.sleep(0.1)
                    os.setsid()
                    try:                                   # some systems refuse this for a process of another session
                        where = "M is in pgrp %d" % os.getpgid(m)
                    except OSError as e:
                        where = "getpgid(M) fails with %s" % errno.errorcode.get(e.errno, str(e.errno))
                    stamp(log_w, "P", "setsid done: sid %d; %s" % (os.getsid(0), where))
                    os.write(ready_w, b"p")
                    idle_reaping(cmds["P"][0])
                os.write(pid_w, b"P %d\n" % p)
            idle_reaping(cmds["X"][0])
        os.setpgid(x, x)
        os.write(pid_w, b"X %d\n" % x)
        idle_reaping(cmds["L"][0])
    pids = {"L": l}
    want = {"X", "M"} | ({"P"} if scenario != "ordinary" else set())
    buf = b""
    while not want.issubset(pids):
        buf += os.read(pid_r, 100)
        *lines, buf = buf.split(b"\n")
        for line in lines:
            k, v = line.decode().split()
            pids[k] = int(v)
    if scenario != "ordinary":
        os.read(ready_r, 1)
    time.sleep(0.4)
    m = pids["M"]
    os.kill(m, signal.SIGSTOP)
    time.sleep(0.2)
    stamp(log_w, "parent", "stopped M %d: ps %s" % (m, ps_stat(m)))
    xname = "T" if scenario == "ordinary" else "A"
    if scenario == "xsess-P-then-A":
        stamp(log_w, "parent", "tells P (M's parent, other session) to exit")
        os.write(cmds["P"][1], b"x")
        time.sleep(1.0)
        stamp(log_w, "parent", "1 s later M: ps %s" % ps_stat(m))
    stamp(log_w, "parent", "tells %s to exit" % xname)
    os.write(cmds["X"][1], b"x")
    time.sleep(1.0)
    stamp(log_w, "parent", "1 s later M: ps %s" % ps_stat(m))
    # clean up: M by SIGKILL, the rest by their own exit or SIGKILL
    for k in ("M",):
        if ps_stat(pids[k]) != "gone":
            os.kill(pids[k], signal.SIGKILL)
    if scenario != "ordinary":
        try:
            os.write(cmds["P"][1], b"x")
        except OSError:
            pass
    os.write(cmds["L"][1], b"x")
    os.waitpid(l, 0)
    time.sleep(0.3)
    for k in sorted(pids):
        if ps_stat(pids[k]) != "gone":
            stamp(log_w, "parent", "%s %d still there: SIGKILL" % (k, pids[k]))
            try:
                os.kill(pids[k], signal.SIGKILL)
            except OSError:
                pass
    os.close(log_w)
    out = b""
    while True:
        ready, _, _ = select.select([log_r], [], [], 1.0)
        if not ready:
            break
        chunk = os.read(log_r, 65536)
        if not chunk:
            break
        out += chunk
    for fd in [log_r, pid_r, pid_w, ready_r, ready_w] + [f for p in cmds.values() for f in p]:
        try:
            os.close(fd)
        except OSError:
            pass
    return sorted(out.decode().splitlines())


def kernel():
    u = os.uname()
    tags = [p[5:].split("/")[0] for p in u.version.replace(";", " ").split() if p.startswith("root:xnu")]
    return " ".join([u.sysname, u.release, u.machine] + tags)


def main():
    runs = int(sys.argv[1]) if len(sys.argv) > 1 else 3
    scenarios = sys.argv[2:] or ["ordinary", "xsess-A-exits", "xsess-P-then-A"]
    print("== orphaned_group", kernel())
    for sc in scenarios:
        for i in range(runs):
            print("--- scenario %s run %d" % (sc, i + 1))
            print("\n".join(run(sc)), flush=True)


main()
