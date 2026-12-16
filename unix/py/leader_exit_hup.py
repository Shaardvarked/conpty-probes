#!/usr/bin/env python3
"""Does a session leader's exit send SIGHUP to the terminal's foreground group
on this kernel, after the master has been closed?

Layout: a "leader" leads the session and holds the
slave as its controlling terminal; a "target" has its own group, which the
leader makes the foreground group; the target leaves one child ("fg") in that
group and exits, and the leader reaps it.  A second child ("bg") runs in a
group of its own, in the background.  Both children hold the slave and catch
SIGHUP.

Variant "close-first": the parent closes the master, and a second later tells
the leader to exit.  Variant "exit-first": the other order.

Each line of output: seconds since the start, who, what.
"""
import fcntl
import os
import select
import signal
import sys
import termios
import time

T0 = time.monotonic()


def stamp(fd, who, what):
    os.write(fd, ("%7.3f %-7s %s\n" % (time.monotonic() - T0, who, what)).encode())


def holder(name, log, slave, seconds):
    signal.signal(signal.SIGHUP, lambda s, f: stamp(log, name, "got SIGHUP"))
    signal.signal(signal.SIGCONT, lambda s, f: stamp(log, name, "got SIGCONT"))
    stamp(log, name, "ready, pgrp %d" % os.getpgrp())
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        time.sleep(0.05)
    try:
        os.write(slave, b"x")
        stamp(log, name, "write to the terminal: ok")
    except OSError as e:
        stamp(log, name, "write to the terminal: errno %d" % e.errno)
    os._exit(0)


def leader(log, slave, cmd_r):
    os.setsid()
    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)
    signal.signal(signal.SIGHUP, lambda s, f: stamp(log, "leader", "got SIGHUP"))
    signal.signal(signal.SIGTTOU, signal.SIG_IGN)
    go_r, go_w = os.pipe()

    bg = os.fork()
    if bg == 0:
        os.setpgid(0, 0)
        os.close(cmd_r)
        holder("bg", log, slave, 4.0)
    os.setpgid(bg, bg)

    target = os.fork()
    if target == 0:
        os.setpgid(0, 0)
        os.close(cmd_r)
        os.read(go_r, 1)
        if os.fork() == 0:
            holder("fg", log, slave, 4.0)
        os._exit(0)
    os.setpgid(target, target)
    os.tcsetpgrp(slave, target)
    os.write(go_w, b"g")
    os.waitpid(target, 0)
    stamp(log, "leader", "target reaped; foreground group is %d" % os.tcgetpgrp(slave))
    os.read(cmd_r, 1)
    stamp(log, "leader", "exits now")
    os._exit(0)


def kernel():
    u = os.uname()
    tags = [p[5:].split("/")[0] for p in u.version.replace(";", " ").split() if p.startswith("root:xnu")]
    return " ".join([u.sysname, u.release, u.machine] + tags)


def main():
    variant = sys.argv[1]
    master, slave = os.openpty()
    log_r, log_w = os.pipe()
    cmd_r, cmd_w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(master)
        os.close(cmd_w)
        os.close(log_r)
        leader(log_w, slave, cmd_r)
    os.close(slave)
    os.close(cmd_r)
    time.sleep(0.8)
    if variant == "close-first":
        stamp(log_w, "parent", "closes the master")
        os.close(master)
        time.sleep(1.0)
        stamp(log_w, "parent", "tells the leader to exit")
        os.write(cmd_w, b"x")
    else:
        stamp(log_w, "parent", "tells the leader to exit")
        os.write(cmd_w, b"x")
        time.sleep(1.0)
        stamp(log_w, "parent", "closes the master")
        os.close(master)
    os.waitpid(pid, 0)
    stamp(log_w, "parent", "leader reaped")
    os.close(log_w)
    out = b""
    while True:
        ready, _, _ = select.select([log_r], [], [], 8.0)
        if not ready:
            break
        chunk = os.read(log_r, 65536)
        if not chunk:
            break
        out += chunk
    lines = sorted(out.decode().splitlines())
    print("== leader_exit_hup %s, %s" % (variant, kernel()))
    print("\n".join(lines))


main()
