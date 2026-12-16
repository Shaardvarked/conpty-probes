#!/usr/bin/env python3
"""Who is signalled when a session leader exits and when the master is closed, in either order.

  python3 -I leader_exit_hup.py RUNS [case ...]

The top process holds the master of a pty. A leader leads a new session with the slave as its controlling terminal.
A "target" process leads a group of its own, which the leader makes the terminal's foreground group; the target
leaves one child, fg, in that group and exits, and the leader reaps it, so fg's group has no member whose parent is
in the session. A second child of the leader, bg, runs in a background group of its own. fg and bg hold the slave.
The leader, fg and bg count SIGHUP and SIGCONT; none of them is stopped.

exit-first           the leader exits (by _exit) and is reaped; a second later the top process closes the master.
close-first          the top process closes the master; a second later the leader exits.
close-first-clocal   as close-first, but the leader set CLOCAL on the terminal first (and read it back).
"""
import os
import signal
import sys
import termios

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

CASES = ["exit-first", "close-first", "close-first-clocal"]
BOTH = (signal.SIGHUP, signal.SIGCONT)


def leader(case, master, slave, sig, ready, leave, done, info_w):
    os.close(master)
    kit.take_terminal(slave)
    sig["leader"].watch(*BOTH)
    signal.signal(signal.SIGTTOU, signal.SIG_IGN)
    if case.endswith("clocal"):
        a = termios.tcgetattr(slave)
        a[2] |= termios.CLOCAL
        termios.tcsetattr(slave, termios.TCSANOW, a)
    go = kit.Gate()
    bg = os.fork()
    if bg == 0:
        os.setpgid(0, 0)
        sig["bg"].watch(*BOTH)
        ready.open()
        done.wait(120)
        os._exit(0)
    os.setpgid(bg, bg)
    target = os.fork()
    if target == 0:
        os.setpgid(0, 0)
        go.wait(30)
        if os.fork() == 0:
            sig["fg"].watch(*BOTH)
            ready.open()
            done.wait(120)
        os._exit(0)
    os.setpgid(target, target)
    os.tcsetpgrp(slave, target)
    go.open()
    os.waitpid(target, 0)
    fgrp = "the group fg is in" if os.tcgetpgrp(slave) == target else "another group"
    clocal = "set" if termios.tcgetattr(slave)[2] & termios.CLOCAL else "clear"
    os.write(info_w, f"{fgrp}\t{clocal}".encode())
    leave.wait(120)
    os._exit(0)


def run(case):
    master, slave = os.openpty()
    sig = {k: kit.Signals() for k in ("leader", "fg", "bg")}
    ready, leave, done = kit.Gate(), kit.Gate(), kit.Gate()
    info_r, info_w = os.pipe()
    lpid = os.fork()
    if lpid == 0:
        try:
            os.close(info_r)
            leader(case, master, slave, sig, ready, leave, done, info_w)
        finally:
            os._exit(1)
    os.close(slave)
    os.close(info_w)
    up = ready.wait(20) and ready.wait(20)
    info = os.read(info_r, 200).decode() if up and kit.select.select([info_r], [], [], 20)[0] else ""
    os.close(info_r)
    if "\t" not in info:
        done.open(4)
        kit.end_all([lpid])
        kit.reap(lpid, 2.0)
        os.close(master)
        return ["the processes did not get ready"]
    fgrp, clocal = info.split("\t")
    items = [f"the terminal's foreground group once the target is reaped: {fgrp}", f"CLOCAL on the terminal, as the leader read it back: {clocal}",
             f"handlers that ran before anything was done, in the leader: {sig['leader'].take()}", f"in fg before anything was done: {sig['fg'].take()}",
             f"in bg before anything was done: {sig['bg'].take()}"]

    def close_master():
        os.close(master)
        kit.pause(1.0)
        items.append(f"handlers that ran from the master's close to 1 s after it, in the leader: {sig['leader'].take()}")
        items.append(f"in fg: {sig['fg'].take()}")
        items.append(f"in bg: {sig['bg'].take()}")

    def end_leader():
        leave.open()
        items.append(f"the leader's wait status: {kit.reap(lpid, 5.0)}")
        kit.pause(1.0)
        sig["leader"].take()
        items.append(f"handlers that ran from the leader's exit to 1 s after it, in fg: {sig['fg'].take()}")
        items.append(f"in bg: {sig['bg'].take()}")

    for step in ((end_leader, close_master) if case == "exit-first" else (close_master, end_leader)):
        step()
    done.open(4)
    for s in sig.values():
        s.close()
    return items


if __name__ == "__main__":
    kit.main("leader_exit_hup", [(c, lambda c=c: run(c)) for c in CASES])
