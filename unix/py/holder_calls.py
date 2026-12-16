#!/usr/bin/env python3
"""What calls give on slave descriptors once the session leader has exited, or the master is closed, or both.

  python3 -I holder_calls.py RUNS [case ...]

The top process holds the master of a pty. L leads a new session with the slave as its controlling terminal; C is
L's child, in L's group, which is the terminal's foreground group. L and C count SIGHUP and SIGCONT. Before anything
happens C opens the slave by name three times, without making it a controlling terminal: "first" (blocking),
"second" (opened with O_NONBLOCK) and "third" (blocking), and closes the descriptor it inherited.

leader-exited                 L exits (by _exit) with the master open and is reaped; 0.3 s later C makes its calls.
master-closed                 the top process closes the master; 0.3 s later C makes its calls; L lives until then.
master-closed-clocal          the same, but L set CLOCAL on the terminal first (and read it back).
master-closed-leader-exited   the top process closes the master; 0.3 s later L exits and is reaped; 0.3 s after
                              that C makes its calls.

C's calls, in this order. On the first descriptor: fstat, isatty, ioctl(TIOCGPGRP), tcgetpgrp, tcgetattr,
ioctl(TIOCGWINSZ), F_GETFL, select and poll with a zero timeout, a 1-byte write, and a read if select said the
descriptor is readable. On the second: a read and a 1-byte write. On the third: F_GETFL, F_SETFL adding O_NONBLOCK,
F_GETFL again, and a read if the descriptor is then non-blocking. Then open("/dev/tty") with O_NONBLOCK; a blocking
open("/dev/tty") and a blocking open of the slave by name, each made by a helper process (C's child) that is killed
if the open has not returned after 2 s; and a new non-blocking open of the slave by name, with tcgetattr and poll on
it (and, in leader-exited only, a 1-byte write). Every open here is made with O_NOCTTY. F_GETFL and F_SETFL are
libc's fcntl called directly, with errno set to 0 before the call; isatty and tcgetpgrp are libc's functions, and
the two ioctl calls are made directly. A group number is given as whose it is.
"Handlers that ran" are counted for each process between the points the items name.
"""
import fcntl
import os
import select
import signal
import struct
import sys
import termios
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

CASES = ["leader-exited", "master-closed", "master-closed-clocal", "master-closed-leader-exited"]


def open_close(path, flags):
    try:
        os.close(os.open(path, flags))
    except OSError as e:
        return kit.en(e.errno)
    return "opens"


def helper(f):
    """f() in a child of C that counts no signals; a call that has not returned after 2 s is given up and the child killed."""
    def body():
        kit.unwatched()
        return f()
    return kit.in_a_child(body, 2.0) or "has not returned after 2 s (the helper was then killed)"


def calls(case, name, first, second, third, groups):
    it = []
    it.append(f"first descriptor, fstat: {kit.fstat_text(first)}")
    it.append(f"first descriptor, isatty: {'true' if os.isatty(first) else 'false'}")
    it.append("first descriptor, ioctl(TIOCGPGRP): " + kit.group_text(lambda: struct.unpack("i", fcntl.ioctl(first, termios.TIOCGPGRP, b"\0\0\0\0"))[0], groups))
    it.append("first descriptor, tcgetpgrp: " + kit.group_text(lambda: os.tcgetpgrp(first), groups))
    it.append(f"first descriptor, tcgetattr: {kit.ok(termios.tcgetattr, first)}")
    it.append(f"first descriptor, ioctl(TIOCGWINSZ): {kit.ok(fcntl.ioctl, first, termios.TIOCGWINSZ, bytes(8))}")
    it.append(f"first descriptor, F_GETFL: {kit.flags_text(kit.raw_fcntl(first, fcntl.F_GETFL))}")
    ready = kit.ready_text(first)
    it.append(f"first descriptor, select with a zero timeout: {ready}")
    it.append(f"first descriptor, poll for POLLIN and POLLOUT with a zero timeout: {kit.poll_text(first)}")
    it.append(f"first descriptor, a 1-byte write: {kit.write_text(first)}")
    it.append("first descriptor, a read: " + (kit.read_text(first) if "readable" in ready else "not made, select did not say readable"))
    it.append(f"second descriptor (opened non-blocking), a read: {kit.read_text(second)}")
    it.append(f"second descriptor (opened non-blocking), a 1-byte write: {kit.write_text(second)}")
    before = kit.raw_fcntl(third, fcntl.F_GETFL)
    it.append(f"third descriptor, F_GETFL: {kit.flags_text(before)}")
    it.append("third descriptor, F_SETFL adding O_NONBLOCK: " + kit.call_text(kit.raw_fcntl(third, fcntl.F_SETFL, (before[0] if before[0] >= 0 else os.O_RDWR) | os.O_NONBLOCK)))
    after = kit.raw_fcntl(third, fcntl.F_GETFL)
    it.append(f"third descriptor, F_GETFL after that F_SETFL: {kit.flags_text(after)}")
    it.append("third descriptor, a read after that F_SETFL: " + (kit.read_text(third) if after[0] >= 0 and after[0] & os.O_NONBLOCK else "not made, the descriptor is not non-blocking"))
    it.append("open(\"/dev/tty\") with O_NONBLOCK: " + open_close("/dev/tty", os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK))
    it.append("open(\"/dev/tty\"), blocking, made by a helper: " + helper(lambda: open_close("/dev/tty", os.O_RDWR | os.O_NOCTTY)))
    it.append("a new blocking open of the slave by name, made by a helper: " + helper(lambda: open_close(name, os.O_RDWR | os.O_NOCTTY)))
    try:
        fresh = os.open(name, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    except OSError as e:
        it.append(f"a new non-blocking open of the slave by name: {kit.en(e.errno)}")
    else:
        it.append("a new non-blocking open of the slave by name: opens")
        it.append(f"tcgetattr on the descriptor of that new non-blocking open: {kit.ok(termios.tcgetattr, fresh)}")
        it.append(f"poll for POLLIN and POLLOUT with a zero timeout on the descriptor of that new non-blocking open: {kit.poll_text(fresh)}")
        if case == "leader-exited":
            it.append(f"a 1-byte write on the descriptor of that new non-blocking open: {kit.write_text(fresh)}")
        os.close(fresh)
    return it


def run(case):
    master, slave = os.openpty()
    name = os.ttyname(slave)
    sig_l, sig_c = kit.Signals(), kit.Signals()
    ready, go, leave = kit.Gate(), kit.Gate(), kit.Gate()
    rep_r, rep_w = os.pipe()
    set_r, set_w = os.pipe()
    lpid = os.fork()
    if lpid == 0:
        try:
            os.close(master)
            kit.take_terminal(slave)
            sig_l.watch(signal.SIGHUP, signal.SIGCONT)
            if case.endswith("clocal"):
                a = termios.tcgetattr(slave)
                a[2] |= termios.CLOCAL
                termios.tcsetattr(slave, termios.TCSANOW, a)
            os.write(set_w, b"set" if termios.tcgetattr(slave)[2] & termios.CLOCAL else b"clear")
            me = os.getpid()
            if os.fork() == 0:
                try:
                    sig_c.watch(signal.SIGHUP, signal.SIGCONT)
                    first = os.open(name, os.O_RDWR | os.O_NOCTTY)
                    second = os.open(name, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
                    third = os.open(name, os.O_RDWR | os.O_NOCTTY)
                    os.close(slave)
                    ready.open()
                    if go.wait(60):
                        kit.pause(0.3)
                        os.write(rep_w, "; ".join(calls(case, name, first, second, third, {me: "L's group", os.getpid(): "C's own number"})).encode())
                finally:
                    os._exit(0)
            leave.wait(120)
        finally:
            os._exit(0)
    os.close(slave)
    os.close(rep_w)
    os.close(set_w)
    items = []
    clocal = os.read(set_r, 10).decode() if select.select([set_r], [], [], 20)[0] else "not reported"
    os.close(set_r)
    if not ready.wait(20):
        kit.end_all([lpid])
        kit.reap(lpid, 2.0)
        os.close(master)
        os.close(rep_r)
        return ["C did not get ready"]
    items.append(f"CLOCAL on the terminal, as L read it back: {clocal}")
    if case.startswith("master-closed"):
        os.close(master)
        master = None
        kit.pause(0.3)
        items.append(f"handlers that ran in L from the master's close to 0.3 s after it: {sig_l.take()}")
        items.append(f"handlers that ran in C from the master's close to 0.3 s after it: {sig_c.take()}")
    if case.endswith("leader-exited"):
        leave.open()
        items.append(f"L's wait status: {kit.reap(lpid, 5.0)}")
        items.append("handlers that ran in L " + ("from 0.3 s after the master's close until it exited" if case.startswith("master-closed") else "before it exited") + f": {sig_l.take()}")
    go.open()
    text = os.read(rep_r, 65536).decode() if select.select([rep_r], [], [], 20)[0] else ""
    os.close(rep_r)
    if case.endswith("leader-exited"):
        items.append(f"handlers that ran in C from L's exit until its calls were made: {sig_c.take()}")
    items += text.split("; ") if text else ["C made no report"]
    if not case.endswith("leader-exited"):
        items.append(f"handlers that ran in L while C made its calls: {sig_l.take()}")
        items.append(f"handlers that ran in C while it made its calls: {sig_c.take()}")
        leave.open()
        items.append(f"L's wait status at the end: {kit.reap(lpid, 5.0)}")
    if master is not None:
        os.close(master)
    sig_l.close()
    sig_c.close()
    return items


if __name__ == "__main__":
    kit.main("holder_calls", [(c, lambda c=c: run(c)) for c in CASES])
