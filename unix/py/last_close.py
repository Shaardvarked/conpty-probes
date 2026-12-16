#!/usr/bin/env python3
"""Is the foreground group signalled at a session leader's exit when the leader's descriptor is the slave's last open?

  python3 -I last_close.py RUNS [case ...]

The top process holds the master of a pty and keeps it open; it does not hold the slave. The leader leads a new
session with the slave as its controlling terminal, ignores SIGHUP, and makes T's group the foreground group. T is
the leader's child and leads that group; it counts SIGHUP and SIGCONT. The leader exits (by _exit) and is reaped.

T-holds    T keeps its slave descriptor.
T-none     T closes its slave descriptor before the leader exits, so the leader's is the slave's only open.
T-devtty   T opens /dev/tty once and closes it again, then closes its slave descriptor.

The top process looks at T (ps) and at what ran in T one second after the leader's exit, then tells T to exit.
"""
import os
import signal
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

CASES = ["T-holds", "T-none", "T-devtty"]


def run(case):
    master, slave = os.openpty()
    sig_t = kit.Signals()
    ready, leave, done = kit.Gate(), kit.Gate(), kit.Gate()
    pid_r, pid_w = os.pipe()
    lpid = os.fork()
    if lpid == 0:
        try:
            os.close(master)
            os.close(pid_r)
            kit.take_terminal(slave)
            kit.unwatched()
            signal.signal(signal.SIGHUP, signal.SIG_IGN)
            signal.signal(signal.SIGTTOU, signal.SIG_IGN)
            go = kit.Gate()
            t = os.fork()
            if t == 0:
                os.setpgid(0, 0)
                sig_t.watch(signal.SIGHUP, signal.SIGCONT)
                go.wait(30)
                if case == "T-devtty":
                    os.close(os.open("/dev/tty", os.O_RDWR))
                if case != "T-holds":
                    os.close(slave)
                ready.open()
                done.wait(120)
                os._exit(0)
            os.setpgid(t, t)
            os.tcsetpgrp(slave, t)
            os.write(pid_w, f"{t}".encode())
            go.open()
            leave.wait(120)
        finally:
            os._exit(0)
    os.close(slave)
    os.close(pid_w)
    text = os.read(pid_r, 30).decode() if kit.select.select([pid_r], [], [], 20)[0] else ""
    os.close(pid_r)
    if not text or not ready.wait(20):
        done.open(2)
        kit.end_all([lpid])
        kit.reap(lpid, 2.0)
        os.close(master)
        return ["the processes did not get ready"]
    t = int(text)
    items = [f"ps for T before the leader's exit: {kit.ps_state(t)}", f"handlers that ran in T before the leader's exit: {sig_t.take()}"]
    leave.open()
    items.append(f"the leader's wait status: {kit.reap(lpid, 5.0)}")
    kit.pause(1.0)
    items.append(f"handlers that ran in T from the leader's exit to 1 s after it: {sig_t.take()}")
    items.append(f"ps for T 1 s after the leader's exit: {kit.ps_state(t)}")
    done.open(2)
    kit.pause(0.3)
    if kit.ps_state(t) != "gone":
        items.append("T at the end: still there, sent SIGKILL")
        kit.end_all([t])
    os.close(master)
    sig_t.close()
    return items


if __name__ == "__main__":
    kit.main("last_close", [(c, lambda c=c: run(c)) for c in CASES])
