#!/usr/bin/env python3
"""kqueue watches on a signal (EVFILT_SIGNAL), on Darwin and the BSDs. The watcher watches its own signals.

  python3 -I kq_signal.py RUNS [case ...]

blocked   SIGUSR1 is blocked, then sent once, then three times more: what the watch records; then it is unblocked
ignored   SIGUSR1 is ignored and sent twice
handled   SIGUSR1 has a handler and is sent once
sigchld   SIGCHLD is at its default (which discards it) and a child exits
exec      a child makes a kqueue with the system's own call, clears its close-on-exec flag, adds a watch on SIGUSR1
          (ignored) and execs a new Python, which looks at the descriptor, sends itself SIGUSR1 and reads the queue,
          then adds a watch of its own and does the same
"""
import os
import select
import signal
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402


def new(sig):
    kq = select.kqueue()
    kq.control([select.kevent(sig, select.KQ_FILTER_SIGNAL, select.KQ_EV_ADD | select.KQ_EV_CLEAR)], 0, 0)
    return kq


def read(kq, timeout=0.3):
    ev = kq.control(None, 4, timeout)
    return "no event" if not ev else ", ".join(f"event with count {e.data}" for e in ev)


def send(sig, n=1):
    for _ in range(n):
        os.kill(os.getpid(), sig)


def blocked():
    hits = []
    kq = None
    signal.signal(signal.SIGUSR1, lambda s, f: hits.append(1))
    signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGUSR1})
    try:
        kq = new(signal.SIGUSR1)
        send(signal.SIGUSR1)
        out = [f"blocked, sent once: {read(kq)}"]
        send(signal.SIGUSR1, 3)
        out.append(f"blocked, sent three times more: {read(kq)}")
        signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGUSR1})
        time.sleep(0.05)
        out += [f"unblocked, the handler then ran: {len(hits)} time(s)", f"the watch after that: {read(kq, 0.1)}"]
        return out
    finally:
        if kq is not None:
            kq.close()
        signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGUSR1})
        signal.signal(signal.SIGUSR1, signal.SIG_DFL)


def ignored():
    kq = None
    signal.signal(signal.SIGUSR1, signal.SIG_IGN)
    try:
        kq = new(signal.SIGUSR1)
        send(signal.SIGUSR1, 2)
        return [f"ignored, sent twice: {read(kq)}"]
    finally:
        if kq is not None:
            kq.close()
        signal.signal(signal.SIGUSR1, signal.SIG_DFL)


def handled():
    hits = []
    kq = None
    signal.signal(signal.SIGUSR1, lambda s, f: hits.append(1))
    try:
        kq = new(signal.SIGUSR1)
        send(signal.SIGUSR1)
        time.sleep(0.05)
        return [f"handler ran: {len(hits)} time(s)", f"the watch: {read(kq)}"]
    finally:
        if kq is not None:
            kq.close()
        signal.signal(signal.SIGUSR1, signal.SIG_DFL)


def sigchld():
    signal.signal(signal.SIGCHLD, signal.SIG_DFL)
    kq = new(signal.SIGCHLD)
    pid = os.fork()
    if pid == 0:
        os._exit(0)
    text = read(kq, 1.0)
    os.waitpid(pid, 0)
    kq.close()
    return [f"SIGCHLD at its default, a child exits: {text}"]


AFTER = """
import fcntl, os, select, signal, sys
fd, out = int(sys.argv[1]), int(sys.argv[2])
items = ["its close-on-exec flag before the exec, after it was cleared: " + sys.argv[3]]
try:
    fcntl.fcntl(fd, fcntl.F_GETFD)
    items.append("the kqueue after the exec: open")
    kq = select.kqueue.fromfd(fd)
    signal.signal(signal.SIGUSR1, signal.SIG_IGN)
    os.kill(os.getpid(), signal.SIGUSR1)
    try:
        items.append("SIGUSR1 sent, the watch made before the exec: " + ("an event" if kq.control(None, 1, 0.3) else "no event"))
        kq.control([select.kevent(signal.SIGUSR1, select.KQ_FILTER_SIGNAL, select.KQ_EV_ADD | select.KQ_EV_CLEAR)], 0, 0)
        os.kill(os.getpid(), signal.SIGUSR1)
        items.append("a watch added after the exec, SIGUSR1 sent again: " + ("an event" if kq.control(None, 1, 0.3) else "no event"))
    except OSError as e:
        items.append("the queue's use after the exec: errno %d" % e.errno)
except OSError:
    items.append("the kqueue after the exec: closed")
os.write(out, "; ".join(items).encode())
"""


def exec_case():
    import ctypes
    import fcntl
    r, w = os.pipe()
    os.set_inheritable(w, True)
    pid = os.fork()
    if pid == 0:
        libc = ctypes.CDLL(None, use_errno=True)
        fd = libc.kqueue()
        fcntl.fcntl(fd, fcntl.F_SETFD, 0)
        signal.signal(signal.SIGUSR1, signal.SIG_IGN)
        kq = select.kqueue.fromfd(fd)                # kept until the exec: Python closes the descriptor with the object
        kq.control([select.kevent(signal.SIGUSR1, select.KQ_FILTER_SIGNAL, select.KQ_EV_ADD | select.KQ_EV_CLEAR)], 0, 0)
        flag = "set" if fcntl.fcntl(fd, fcntl.F_GETFD) & fcntl.FD_CLOEXEC else "clear"
        os.execv(sys.executable, [sys.executable, "-I", "-c", AFTER, str(fd), str(w), flag])
    os.close(w)
    try:
        if not select.select([r], [], [], 10)[0]:
            return ["the new program's report: not returned 10 s later"]
        text = os.read(r, 1024).decode()
        return text.split("; ") if text else ["the new program's report: it ended without one"]
    finally:
        kit.end_all([pid])
        kit._wait(pid, 2.0)
        os.close(r)


kit.main("kq_signal", [("blocked", blocked), ("ignored", ignored), ("handled", handled), ("sigchld", sigchld), ("exec", exec_case)])
