#!/usr/bin/env python3
"""Does a session leader's exit wait for output that the master's side has not read?

  python3 -I exit_waits_output.py RUNS [case ...]

The top process holds the master of a pty and does not read it unless a case says so. A child S leads a new session
with the slave as its controlling terminal and ignores SIGHUP. In every case but "no-output" S fills the slave's
output: it sets O_NONBLOCK on its slave descriptor, writes 256 bytes at a time until a write would block, and then
clears O_NONBLOCK again (in the two "nonblocking" cases it leaves it set). The terminal keeps the settings it was
opened with; its output speed is printed as tcgetattr gives it (bits a second on Darwin and the BSDs; on Linux the
constant of the speed, 15 for 38400). S then exits, by _exit, when the top process says so, and the top process looks every 2 ms for the
moment S can be reaped. S's descriptor and the top process's are separate opens of the slave.

"held" cases: the top process holds the slave too, through two opens of its own (one of them non-blocking) made
before S exits, so S's close is not the slave's last close. "last" cases: S's descriptor is the only open of the
slave.

no-output                 held; S writes nothing.
close-first               held; the top process closes the master 0.2 s before S exits.
unread-held               held. If the exit is not done after 1.5 s the top process looks at S (ps, kill with signal
                          0 at S and at its group, kill with SIGCONT at the group, and on Darwin the kill system call
                          with its third argument 0), then reads the master until it is empty and times the rest.
unread-held-nonblocking   the same, S's descriptor left non-blocking.
unread-held-8s            as unread-held, but the top process waits 8 s before it reads.
unread-held-then-close    as unread-held, but instead of reading the top process closes the master.
unread-last               as unread-held, S's descriptor the only open of the slave.
unread-last-nonblocking   the same, S's descriptor left non-blocking.
unread-last-devtty        as unread-last; S opened /dev/tty once and closed it again before writing.
unread-last-slow-reader   as unread-last, but from the exit on the top process reads 64 bytes of the master every
                          0.25 s, for 6 s at most, then reads the rest.
unread-last-then-close    as unread-last, but instead of reading the top process closes the master.
unread-held-30s           as unread-held, but the top process waits 30 s before it reads.
unread-last-30s           as unread-last, but the top process waits 30 s before it reads.
unread-last-slower-reader as unread-last-slow-reader, but 16 bytes every 1 s, for 20 s at most.

After the exit, in the held cases, the top process tries its own slave descriptors: a 1-byte write through the
non-blocking one, and tcgetattr, F_GETFL, F_SETFL adding O_NONBLOCK and F_GETFL again on the other. It does that
with the master still open, except in close-first; a case that had to close the master to end the exit skips it.
A run that cannot end S's exit says so, sends S SIGKILL and goes on.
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

CASES = ["no-output", "close-first", "unread-held", "unread-held-nonblocking", "unread-held-8s", "unread-held-then-close", "unread-last",
         "unread-last-nonblocking", "unread-last-devtty", "unread-last-slow-reader", "unread-last-then-close", "unread-held-30s", "unread-last-30s",
         "unread-last-slower-reader"]


def leader(case, master, slave, rep_w, go):
    os.close(master)
    kit.unwatched()
    signal.signal(signal.SIGHUP, signal.SIG_IGN)
    kit.take_terminal(slave)
    if case.endswith("devtty"):
        os.close(os.open("/dev/tty", os.O_RDWR))
    n = 0
    if case != "no-output":
        fl = fcntl.fcntl(slave, fcntl.F_GETFL)
        fcntl.fcntl(slave, fcntl.F_SETFL, fl | os.O_NONBLOCK)
        while True:
            try:
                n += os.write(slave, b"x" * 256)
            except BlockingIOError:
                break
        if not case.endswith("nonblocking"):
            fcntl.fcntl(slave, fcntl.F_SETFL, fl)
    os.write(rep_w, f"{n}\t{kit.flags_text(kit.raw_fcntl(slave, fcntl.F_GETFL))}\t{termios.tcgetattr(slave)[5]}".encode())
    go.wait(120)
    os._exit(0)


def read_dry(master):
    os.set_blocking(master, False)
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


def slow_reader(master, pid, limit, size=64, every=0.25):
    """Reads size bytes of the master every so many seconds until S can be reaped or limit seconds passed: (seconds or None, wait status,
    bytes read)."""
    os.set_blocking(master, False)
    t0 = time.monotonic()
    nread, due = 0, t0 + every
    while True:
        got, st = os.waitpid(pid, os.WNOHANG)
        now = time.monotonic()
        if got == pid:
            return now - t0, st, nread
        if now - t0 >= limit:
            return None, None, nread
        if now >= due:
            try:
                nread += len(os.read(master, size))
            except OSError:
                pass
            due += every
        time.sleep(0.002)


def run(case):
    held = not case.startswith("unread-last")
    master, slave = os.openpty()
    name = os.ttyname(slave)
    rep_r, rep_w = os.pipe()
    go = kit.Gate()
    pid = os.fork()
    if pid == 0:
        os.close(rep_r)
        try:
            leader(case, master, slave, rep_w, go)
        finally:
            os._exit(1)
    os.close(rep_w)
    own = own_nb = None
    if held:
        own = os.open(name, os.O_RDWR | os.O_NOCTTY)
        own_nb = os.open(name, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    os.close(slave)
    text = os.read(rep_r, 200).decode() if select.select([rep_r], [], [], 30)[0] else ""
    os.close(rep_r)
    items = []
    if "\t" not in text:
        kit.end_all([pid])
        kit.reap(pid, 2.0)
        for fd in (master, own, own_nb):
            if fd is not None:
                os.close(fd)
        return ["S did not get ready"]
    queued, state, ospeed = text.split("\t")
    queued = int(queued)
    items.append(f"the terminal's output speed, as tcgetattr gives it to S: {ospeed}")
    if case != "no-output":
        items.append(f"bytes the slave took in 256-byte writes before one would block: {queued}")
    items.append(f"S's slave descriptor as S exits: {state}")
    if case == "close-first":
        os.close(master)
        master = None
        time.sleep(0.2)
    go.open()
    skip_own = False
    if case.endswith("slow-reader") or case.endswith("slower-reader"):
        size, every, limit = (64, 0.25, 6.0) if case.endswith("slow-reader") else (16, 1.0, 20.0)
        took, st, nread = slow_reader(master, pid, limit, size, every)
        if took is not None:
            items.append(f"S's exit, the master read {size} bytes every {every:g} s: done in {took:.3f} s")
            items.append(f"bytes read from the master by the end of that wait, of those the slave took: {nread} of {queued}")
            done = (took, st)
        else:
            items.append(f"S's exit, the master read {size} bytes every {every:g} s: not done after {limit:g} s")
            items.append(f"bytes read from the master by the end of that wait, of those the slave took: {nread} of {queued}")
            t1 = time.monotonic()
            read_dry(master)
            done = kit.wait_end(pid, 2.0)
            items.append("S's exit after the rest was read: " + (f"the exit is done {time.monotonic() - t1:.3f} s later" if done else "the exit is not done after 2 s"))
    else:
        limit = 8.0 if case.endswith("-8s") else 30.0 if case.endswith("-30s") else 1.5
        done = kit.wait_end(pid, limit)
        if done:
            items.append(f"S's exit: done in {done[0]:.3f} s")
        else:
            items.append(f"S's exit: not done after {limit:g} s")
            items.append(f"ps for S while its exit is not done: {kit.ps_state(pid)}")
            items.append(f"kill(S's group, 0) while S's exit is not done: {kit.kill_text(-pid, 0)}")
            items.append(f"kill(S, 0) while S's exit is not done: {kit.kill_text(pid, 0)}")
            if sys.platform == "darwin":
                items.append(f"the kill system call with its third argument 0, at S's group with signal 0, while S's exit is not done: {kit.raw_kill(-pid, 0, 0)}")
                items.append(f"the kill system call with its third argument 0, at S with signal 0, while S's exit is not done: {kit.raw_kill(pid, 0, 0)}")
            items.append(f"kill(S's group, SIGCONT) while S's exit is not done: {kit.kill_text(-pid, signal.SIGCONT)}")
            t1 = time.monotonic()
            if case.endswith("then-close"):
                os.close(master)
                master = None
                done = kit.wait_end(pid, 3.0)
                items.append("S's exit after the master's close, nothing read: " + (f"the exit is done {time.monotonic() - t1:.3f} s later" if done else "the exit is not done after 3 s"))
            else:
                n = read_dry(master)
                done = kit.wait_end(pid, 2.0)
                items.append(f"bytes then read from the master, of those the slave took: {n} of {queued}")
                items.append("S's exit after the master was read dry: " + (f"the exit is done {time.monotonic() - t1:.3f} s later" if done else "the exit is not done after 2 s"))
    if not done and master is not None:
        t1 = time.monotonic()
        os.close(master)
        master = None
        skip_own = True
        done = kit.wait_end(pid, 3.0)
        items.append("S's exit after the master's close: " + (f"the exit is done {time.monotonic() - t1:.3f} s later" if done else "the exit is not done after 3 s"))
    if done:
        items.append(f"S's wait status: {kit.status(done[1])}")
    else:
        items.append(f"S at the end: {kit.reap(pid, 0.5)}")
    if held and not skip_own and (master is not None or case == "close-first"):
        where = "the master closed" if master is None else "the master open"
        items.append(f"after S's exit, {where}, a 1-byte write on the top process's own non-blocking slave descriptor: {kit.write_text(own_nb)}")
        items.append(f"after S's exit, {where}, tcgetattr on the top process's own blocking slave descriptor: {kit.ok(termios.tcgetattr, own)}")
        before = kit.raw_fcntl(own, fcntl.F_GETFL)
        items.append(f"after S's exit, {where}, F_GETFL on that blocking descriptor: {kit.flags_text(before)}")
        if before[0] >= 0:
            items.append(f"after S's exit, {where}, F_SETFL adding O_NONBLOCK on that descriptor: {kit.call_text(kit.raw_fcntl(own, fcntl.F_SETFL, before[0] | os.O_NONBLOCK))}")
            items.append(f"after S's exit, {where}, F_GETFL on that descriptor after that F_SETFL: {kit.flags_text(kit.raw_fcntl(own, fcntl.F_GETFL))}")
    for fd in (master, own, own_nb):
        if fd is not None:
            os.close(fd)
    return items


if __name__ == "__main__":
    kit.main("exit_waits_output", [(c, lambda c=c: run(c)) for c in CASES])
