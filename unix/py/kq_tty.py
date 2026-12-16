#!/usr/bin/env python3
"""kqueue and poll on terminal descriptors, on Darwin and the BSDs.

  python3 -I kq_tty.py RUNS [case ...]

The top process holds the master. A child leads a session with the slave as its controlling terminal.

master-last-close   the child writes 2 bytes, which the top process does not read, and exits; it held the only slave
                    descriptor. What a read watch on the master gives, what poll gives, and what reads give.
slave-leader-exit   the top process also holds a slave descriptor and watches it (a read watch, and a vnode watch for
                    NOTE_REVOKE and the like); the child exits with the master open.
slave-master-close  the same watches; the child ignores SIGHUP and lives; the top process closes the master.
"""
import fcntl
import os
import select
import signal
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

VNODE = [(getattr(select, "KQ_NOTE_" + n), "NOTE_" + n) for n in ("DELETE", "WRITE", "EXTEND", "ATTRIB", "LINK", "RENAME", "REVOKE") if hasattr(select, "KQ_NOTE_" + n)]
POLL = [(select.POLLIN, "POLLIN"), (select.POLLPRI, "POLLPRI"), (select.POLLOUT, "POLLOUT"), (select.POLLERR, "POLLERR"), (select.POLLHUP, "POLLHUP"),
        (select.POLLNVAL, "POLLNVAL")]


def names(value, table):
    out = [n for bit, n in table if value & bit]
    rest = value & ~sum(bit for bit, _ in table)
    return "+".join(out + ([f"{rest:#x}"] if rest else [])) or "0"


def add(kq, fd, filt, fflags=0):
    try:
        kq.control([select.kevent(fd, filt, select.KQ_EV_ADD | select.KQ_EV_CLEAR, fflags)], 0, 0)
        return "ok"
    except OSError as e:
        return kit.en(e.errno)


def events(kq, timeout):
    """Every event that comes within the time, in words."""
    out, end = [], time.monotonic() + timeout
    while True:
        left = end - time.monotonic()
        if left <= 0:
            break
        for e in kq.control(None, 8, left):
            kind = "read" if e.filter == select.KQ_FILTER_READ else "vnode"
            flags = "+".join(n for bit, n in ((select.KQ_EV_EOF, "EV_EOF"), (select.KQ_EV_ERROR, "EV_ERROR")) if e.flags & bit)
            detail = f"{flags or 'no flag'}, {e.data} byte(s)" if kind == "read" else names(e.fflags, VNODE)
            out.append(f"{kind} watch: {detail}")
    return " | ".join(out) or "no event"


def poll(fd):
    p = select.poll()
    p.register(fd, select.POLLIN | select.POLLPRI | select.POLLOUT)
    got = p.poll(0)
    return names(got[0][1], POLL) if got else "nothing"


def reads(fd, n=3):
    """n reads of a descriptor that was made non-blocking before the case began."""
    out = []
    for _ in range(n):
        try:
            b = os.read(fd, 64)
            out.append(f"{len(b)} byte(s)" if b else "end of file")
        except OSError as e:
            out.append(kit.en(e.errno))
    return ", ".join(out)


def leader(slave, master, go, ignore_hup=False, write=b""):
    """The session leader: takes the terminal, tells the parent, waits for go, exits."""
    ready = kit.Gate()
    pid = os.fork()
    if pid == 0:
        os.close(master)
        if ignore_hup:
            signal.signal(signal.SIGHUP, signal.SIG_IGN)
        kit.take_terminal(slave)
        if write:
            os.write(slave, write)
        ready.open()
        go.wait(20)
        os._exit(0)
    ready.wait()
    return pid


def master_last_close():
    master, slave = os.openpty()
    go = kit.Gate()
    pid = leader(slave, master, go, write=b"hi")
    os.close(slave)
    kit.nonblocking(master)
    kq = select.kqueue()
    out = [f"read watch on the master: {add(kq, master, select.KQ_FILTER_READ)}", f"the watch before the exit: {events(kq, 0.3)}"]
    go.open()
    how, took = kit.timed_reap(pid)
    out += [f"the child: {how}", f"its exit took: {took}", f"the watch after the exit: {events(kq, 0.5)}", f"poll on the master: {poll(master)}",
            f"reads of the master: {reads(master)}"]
    kq.close()
    os.close(master)
    return out


def slave_case(close_master):
    master, slave = os.openpty()
    go = kit.Gate()
    pid = leader(slave, master, go, ignore_hup=close_master)
    kit.nonblocking(slave)
    kq = select.kqueue()
    out = [f"read watch on the slave: {add(kq, slave, select.KQ_FILTER_READ)}",
           f"vnode watch on the slave: {add(kq, slave, select.KQ_FILTER_VNODE, sum(bit for bit, _ in VNODE))}", f"the watches before anything is done: {events(kq, 0.3)}"]
    if close_master:
        os.close(master)
        out.append(f"the watches after the master's close: {events(kq, 0.6)}")
    else:
        go.open()
        out += [f"the leader: {kit.reap(pid)}", f"the watches after the leader's exit: {events(kq, 0.6)}"]
    out += [f"poll on the slave: {poll(slave)}", f"reads of the slave: {reads(slave, 2)}"]
    if close_master:
        go.open()
        out.append(f"the leader, told to exit: {kit.reap(pid)}")
    else:
        os.close(master)
    kq.close()
    os.close(slave)
    return out


kit.main("kq_tty", [("master-last-close", master_last_close), ("slave-leader-exit", lambda: slave_case(False)), ("slave-master-close", lambda: slave_case(True))])
