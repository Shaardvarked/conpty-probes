#!/usr/bin/env python3
"""Does the session leader's exit still hang up the foreground group
when the leader's own descriptor is the slave's last open?

The parent holds the master.  The leader leads the session, holds the slave as
its controlling terminal, and makes T's group the foreground group.  T catches
SIGHUP and logs it.  Variants:
  "T-holds"      T keeps its slave descriptor (control).
  "T-none"       T closes its slave descriptor; nothing else in the session has
                 the slave open, so the leader's exit closes the last one.
  "T-devtty"     T opens /dev/tty once and closes it, then closes its slave
                 descriptor (cttyopen keeps an open and a reference on the slave).
Each run: the leader exits with the master open; 0.5 s later T reports and exits.
"""
import errno
import os
import select
import signal
import subprocess
import sys
import termios
import fcntl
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


def run(variant):
    global T0
    T0 = time.monotonic()
    master, slave = os.openpty()
    log_r, log_w = os.pipe()
    cmd_r, cmd_w = os.pipe()
    pid_r, pid_w = os.pipe()
    a = os.fork()
    if a == 0:
        os.close(master)
        os.setsid()
        fcntl.ioctl(slave, termios.TIOCSCTTY, 0)
        signal.signal(signal.SIGHUP, signal.SIG_IGN)
        signal.signal(signal.SIGTTOU, signal.SIG_IGN)
        go_r, go_w = os.pipe()
        t = os.fork()
        if t == 0:
            os.setpgid(0, 0)
            signal.signal(signal.SIGHUP, lambda s, f: stamp(log_w, "T", "got SIGHUP"))
            os.read(go_r, 1)
            if variant == "T-devtty":
                fd = os.open("/dev/tty", os.O_RDWR)
                os.close(fd)
                stamp(log_w, "T", "opened and closed /dev/tty")
            if variant != "T-holds":
                os.close(slave)
                stamp(log_w, "T", "closed its slave descriptor")
            os.write(pid_w, b"%d\n" % os.getpid())
            time.sleep(1.5)
            stamp(log_w, "T", "done")
            os._exit(0)
        os.setpgid(t, t)
        os.tcsetpgrp(slave, t)
        os.write(go_w, b"g")
        os.read(cmd_r, 1)
        stamp(log_w, "leader", "exits now")
        os._exit(0)
    os.close(slave)
    t = int(os.read(pid_r, 32).decode().strip())
    time.sleep(0.2)
    os.write(cmd_w, b"x")
    os.waitpid(a, 0)
    stamp(log_w, "parent", "leader reaped")
    time.sleep(1.6)
    if ps_stat(t) != "gone":
        stamp(log_w, "parent", "T %d still there: SIGKILL" % t)
        os.kill(t, signal.SIGKILL)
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
    for fd in (log_r, cmd_r, cmd_w, pid_r, pid_w):
        os.close(fd)
    return sorted(out.decode().splitlines())


def kernel():
    u = os.uname()
    tags = [p[5:].split("/")[0] for p in u.version.replace(";", " ").split() if p.startswith("root:xnu")]
    return " ".join([u.sysname, u.release, u.machine] + tags)


def main():
    runs = int(sys.argv[1]) if len(sys.argv) > 1 else 3
    print("== last_close", kernel())
    for variant in ("T-holds", "T-none", "T-devtty"):
        for i in range(runs):
            print("--- %s run %d" % (variant, i + 1))
            print("\n".join(run(variant)), flush=True)


main()
