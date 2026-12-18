#!/usr/bin/env python3
"""Does a session leader's exit wait for unread output while the master's side reads it slowly, at intervals clearly
shorter and clearly longer than one second?

  python3 -I exit_waits_reader.py RUNS [case ...]

The set-up is exit_waits_output.py's "last" one: the top process holds the master of a pty and no slave descriptor; a
child S leads a new session with the slave as its controlling terminal (its descriptor the slave's only open), ignores
SIGHUP, sets O_NONBLOCK on its slave descriptor, writes 256 bytes at a time until a write would block, clears
O_NONBLOCK again, and exits by _exit when the top process says so. From that moment the top process reads 16 bytes of
the master at a fixed interval, each read the interval after the one before it ended, and looks every 2 ms whether S
can be reaped, for 20 s at most; then it reads the rest of the master and gives the time until S can be reaped after
that (2 s at most). exit_waits_output.py's unread-last-slower-reader reads at an interval of 1 s, which is where FreeBSD's
close gives up a drain that has made no progress in a second; these cases keep away from that edge.

steady-reader   16 bytes every 0.5 s.
late-reader     16 bytes every 1.5 s.
"""
import fcntl
import os
import select
import signal
import sys
import termios
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

CASES = [("steady-reader", 0.5), ("late-reader", 1.5)]
SIZE, LIMIT = 16, 20.0


def leader(master, slave, rep_w, go):
    os.close(master)
    kit.unwatched()
    signal.signal(signal.SIGHUP, signal.SIG_IGN)
    kit.take_terminal(slave)
    n = 0
    fl = fcntl.fcntl(slave, fcntl.F_GETFL)
    fcntl.fcntl(slave, fcntl.F_SETFL, fl | os.O_NONBLOCK)
    while True:
        try:
            n += os.write(slave, b"x" * 256)
        except BlockingIOError:
            break
    fcntl.fcntl(slave, fcntl.F_SETFL, fl)
    os.write(rep_w, f"{n}\t{termios.tcgetattr(slave)[5]}".encode())
    go.wait(120)
    os._exit(0)


def read_dry(master):
    total = 0
    while True:
        try:
            chunk = os.read(master, 65536)
        except OSError:
            break
        if not chunk:
            break
        total += len(chunk)
    return total


def run(every):
    master, slave = os.openpty()
    rep_r, rep_w = os.pipe()
    go = kit.Gate()
    pid = os.fork()
    if pid == 0:
        os.close(rep_r)
        try:
            leader(master, slave, rep_w, go)
        finally:
            os._exit(1)
    os.close(rep_w)
    os.close(slave)
    text = os.read(rep_r, 200).decode() if select.select([rep_r], [], [], 30)[0] else ""
    os.close(rep_r)
    if "\t" not in text:
        kit.end_all([pid])
        kit.reap(pid, 2.0)
        os.close(master)
        return ["S did not get ready"]
    queued, ospeed = text.split("\t")
    queued = int(queued)
    items = [f"the terminal's output speed, as tcgetattr gives it to S: {ospeed}",
             f"bytes the slave took in 256-byte writes before one would block: {queued}"]
    os.set_blocking(master, False)
    go.open()
    t0 = time.monotonic()
    nread, reads, due, took = 0, 0, t0 + every, None
    while True:
        got, st = os.waitpid(pid, os.WNOHANG)
        now = time.monotonic()
        if got == pid:
            took = now - t0
            break
        if now - t0 >= LIMIT:
            break
        if now >= due:
            try:
                nread += len(os.read(master, SIZE))
            except OSError:
                pass
            reads += 1
            due = time.monotonic() + every
        time.sleep(0.002)
    if took is not None:
        items.append(f"S's exit, the master reading {SIZE} bytes every {every:g} s: done in {took:.3f} s")
    else:
        items.append(f"S's exit, the master reading {SIZE} bytes every {every:g} s: not done after {LIMIT:g} s")
    items.append(f"reads of the master by then, and the bytes they took of those the slave took: {reads} reads, {nread} of {queued}")
    if took is None:
        t1 = time.monotonic()
        rest = read_dry(master)
        done = kit.wait_end(pid, 2.0)
        items.append(f"bytes then read from the master: {rest}")
        items.append("S's exit after the master was read dry: " + (f"the exit is done {time.monotonic() - t1:.3f} s later" if done else "the exit is not done after 2 s"))
        if done:
            st = done[1]
        else:
            items.append(f"S at the end: {kit.reap(pid, 0.5)}")
            st = None
    if st is not None:
        items.append(f"S's wait status: {kit.status(st)}")
    os.close(master)
    return items


if __name__ == "__main__":
    kit.main("exit_waits_reader", [(name, lambda every=every: run(every)) for name, every in CASES])
