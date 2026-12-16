#!/usr/bin/env python3
"""What a session leader's exit sends to a
foreground group that has a stopped member, and what holders of the revoked
terminal then get from read, write, ioctl, select and fcntl.

Layout as in leader_exit_hup.py: the parent holds the master; the "leader"
leads the session and holds the slave as its controlling terminal; "target" (T)
leads its own group, which the leader makes the foreground group.  All other
processes hold the slave too.  Every process logs the signals it catches.

scenario "A"         : T is alive and stopped (SIGSTOP from the parent), with
                       HUP and CONT handlers; R, T's child in T's group, runs,
                       blocked in a read of the slave; B, the leader's child in
                       a background group of its own, runs.  The leader exits,
                       the master open.
scenario "A-closed"  : as A, but the parent closes the master 0.5 s before the
                       leader exits.
scenario "C"         : as A, but T has no HUP handler (HUP at its default).
scenario "Bst"       : T leaves F (its child, T's group) and exits; the leader
                       reaps T; then the parent stops F; then the leader exits.
                       After 1.5 s the parent sends F a SIGCONT.

1.2 s after the leader's exit each holder still running reports read, write,
tcgetpgrp, select and fcntl(F_SETFL, O_NONBLOCK) on its slave descriptor.
Every process this probe starts is ended by its exact pid at the end if alive.
"""
import errno
import fcntl
import os
import select
import signal
import subprocess
import sys
import termios
import time

T0 = time.monotonic()


def en(e):
    return errno.errorcode.get(e, str(e))


def stamp(fd, who, what):
    try:
        os.write(fd, ("%10.6f %-6s %s\n" % (time.monotonic() - T0, who, what)).encode())
    except OSError:
        pass


def ps_stat(pid):
    r = subprocess.run(["/bin/ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True)
    return r.stdout.strip() or "gone"


def ops(log, who, slave):
    """Report what the (revoked) slave descriptor gives."""
    res = []
    try:
        os.write(slave, b"w")
        res.append("write ok")
    except OSError as e:
        res.append("write %s" % en(e.errno))
    try:
        r, w, x = select.select([slave], [slave], [slave], 0)
        res.append("select r%d w%d x%d" % (len(r), len(w), len(x)))
    except OSError as e:
        res.append("select %s" % en(e.errno))
    try:
        res.append("tcgetpgrp %d" % os.tcgetpgrp(slave))
    except OSError as e:
        res.append("tcgetpgrp %s" % en(e.errno))
    try:
        fl = fcntl.fcntl(slave, fcntl.F_GETFL)
        fcntl.fcntl(slave, fcntl.F_SETFL, fl | os.O_NONBLOCK)
        res.append("fcntl(O_NONBLOCK) ok")
    except OSError as e:
        res.append("fcntl(O_NONBLOCK) %s" % en(e.errno))
    try:
        d = os.read(slave, 10)
        res.append("read %r" % d)
    except OSError as e:
        res.append("read %s" % en(e.errno))
    stamp(log, who, "ops: " + ", ".join(res))


def handlers(log, who, hup=True):
    if hup:
        signal.signal(signal.SIGHUP, lambda s, f: stamp(log, who, "got SIGHUP"))
    else:
        signal.signal(signal.SIGHUP, signal.SIG_DFL)  # not the leader's inherited handler
    signal.signal(signal.SIGCONT, lambda s, f: stamp(log, who, "got SIGCONT"))
    signal.signal(signal.SIGTTOU, signal.SIG_IGN)
    signal.signal(signal.SIGTTIN, signal.SIG_IGN)


def idle_then_ops(log, who, slave, until_r):
    """Run until the parent says the leader has exited, then wait, report, exit."""
    os.read(until_r, 1)
    time.sleep(1.2)
    ops(log, who, slave)
    os._exit(0)


def reader(log, who, slave, until_r):
    """Block in a read of the slave; report what the read returns."""
    stamp(log, who, "reading")
    try:
        d = os.read(slave, 10)
        stamp(log, who, "blocked read returned %r" % d)
    except OSError as e:
        stamp(log, who, "blocked read failed %s" % en(e.errno))
    idle_then_ops(log, who, slave, until_r)


def leader(log, slave, cmd_r, pid_w, until_r, scenario):
    os.setsid()
    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)
    signal.signal(signal.SIGHUP, lambda s, f: stamp(log, "leader", "got SIGHUP"))
    signal.signal(signal.SIGTTOU, signal.SIG_IGN)
    go_r, go_w = os.pipe()

    if scenario != "Bst":
        b = os.fork()
        if b == 0:
            os.setpgid(0, 0)
            handlers(log, "B")
            stamp(log, "B", "ready, pgrp %d" % os.getpgrp())
            idle_then_ops(log, "B", slave, until_r)
        os.setpgid(b, b)
        os.write(pid_w, b"B %d\n" % b)

    t = os.fork()
    if t == 0:
        os.setpgid(0, 0)
        handlers(log, "T", hup=(scenario != "C"))
        os.read(go_r, 1)
        if scenario == "Bst":
            f = os.fork()
            if f == 0:
                handlers(log, "F")
                stamp(log, "F", "ready, pgrp %d" % os.getpgrp())
                idle_then_ops(log, "F", slave, until_r)
            os.write(pid_w, b"F %d\n" % f)
            time.sleep(0.2)
            os._exit(0)
        r = os.fork()
        if r == 0:
            handlers(log, "R")
            reader(log, "R", slave, until_r)
        os.write(pid_w, b"R %d\n" % r)
        stamp(log, "T", "ready, pgrp %d" % os.getpgrp())
        idle_then_ops(log, "T", slave, until_r)
    os.setpgid(t, t)
    os.tcsetpgrp(slave, t)
    os.write(pid_w, b"T %d\n" % t)
    os.write(go_w, b"g")
    if scenario == "Bst":
        os.waitpid(t, 0)
        stamp(log, "leader", "target reaped; foreground group still %d" % os.tcgetpgrp(slave))
    os.read(cmd_r, 1)
    stamp(log, "leader", "exits now")
    os._exit(0)


def run(scenario):
    global T0
    T0 = time.monotonic()
    master, slave = os.openpty()
    log_r, log_w = os.pipe()
    cmd_r, cmd_w = os.pipe()
    pid_r, pid_w = os.pipe()
    until_r, until_w = os.pipe()
    a = os.fork()
    if a == 0:
        for fd in (master, log_r, cmd_w, pid_r, until_w):
            os.close(fd)
        leader(log_w, slave, cmd_r, pid_w, until_r, scenario)
    for fd in (slave, cmd_r, pid_w, until_r):
        os.close(fd)
    pids = {"leader": a}
    want = {"T", "R", "B"} if scenario != "Bst" else {"T", "F"}
    buf = b""
    while not want.issubset(pids):
        buf += os.read(pid_r, 100)
        *lines, buf = buf.split(b"\n")
        for line in lines:
            k, v = line.decode().split()
            pids[k] = int(v)
    time.sleep(0.6)
    victim = pids["T"] if scenario != "Bst" else pids["F"]
    os.kill(victim, signal.SIGSTOP)
    time.sleep(0.2)
    stamp(log_w, "parent", "stopped %s %d: ps %s" % ("T" if scenario != "Bst" else "F", victim, ps_stat(victim)))
    if scenario == "A-closed":
        stamp(log_w, "parent", "closes the master")
        os.close(master)
        master = None
        time.sleep(0.5)
    stamp(log_w, "parent", "tells the leader to exit")
    os.write(cmd_w, b"x")
    t1 = time.monotonic()
    os.waitpid(a, 0)
    stamp(log_w, "parent", "leader reaped after %.3fs" % (time.monotonic() - t1))
    os.write(until_w, b"g" * 8)
    time.sleep(0.4)
    for k in sorted(pids):
        if k != "leader":
            stamp(log_w, "parent", "%s %d: ps %s" % (k, pids[k], ps_stat(pids[k])))
    if scenario == "Bst":
        time.sleep(1.1)
        stamp(log_w, "parent", "F after 1.5 s: ps %s; sends F SIGCONT" % ps_stat(victim))
        try:
            os.kill(victim, signal.SIGCONT)
        except OSError as e:
            stamp(log_w, "parent", "SIGCONT: %s" % en(e.errno))
    time.sleep(2.0)
    for k in sorted(pids):
        if k != "leader" and ps_stat(pids[k]) != "gone":
            stamp(log_w, "parent", "%s %d still there (ps %s): SIGKILL" % (k, pids[k], ps_stat(pids[k])))
            try:
                os.kill(pids[k], signal.SIGKILL)
            except OSError:
                pass
    if master is not None:
        os.close(master)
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
    for fd in (log_r, cmd_w, pid_r, until_w):
        os.close(fd)
    return sorted(out.decode().splitlines())


def kernel():
    u = os.uname()
    tags = [p[5:].split("/")[0] for p in u.version.replace(";", " ").split() if p.startswith("root:xnu")]
    return " ".join([u.sysname, u.release, u.machine] + tags)


def main():
    runs = int(sys.argv[1]) if len(sys.argv) > 1 else 3
    scenarios = sys.argv[2:] or ["A", "A-closed", "C", "Bst"]
    print("== leader_exit_stopped", kernel())
    for sc in scenarios:
        for i in range(runs):
            print("--- scenario %s run %d" % (sc, i + 1))
            print("\n".join(run(sc)), flush=True)


main()
