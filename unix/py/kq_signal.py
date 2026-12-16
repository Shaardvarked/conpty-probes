#!/usr/bin/env python3
"""kqueue watches on a signal (EVFILT_SIGNAL), on Darwin and the BSDs. The watcher watches its own signals.

  python3 -I kq_signal.py RUNS [case ...]

blocked   SIGUSR1 is blocked, then sent once, then three times more: what the watch records; then it is unblocked
ignored   SIGUSR1 is ignored and sent twice
handled   SIGUSR1 has a handler and is sent once
sigchld   SIGCHLD is at its default (which discards it) and a child exits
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
    signal.signal(signal.SIGUSR1, lambda s, f: hits.append(1))
    signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGUSR1})
    kq = new(signal.SIGUSR1)
    send(signal.SIGUSR1)
    out = [f"blocked, sent once: {read(kq)}"]
    send(signal.SIGUSR1, 3)
    out.append(f"blocked, sent three times more: {read(kq)}")
    signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGUSR1})
    time.sleep(0.05)
    out += [f"unblocked, the handler then ran: {len(hits)} time(s)", f"the watch after that: {read(kq, 0.1)}"]
    kq.close()
    signal.signal(signal.SIGUSR1, signal.SIG_DFL)
    return out


def ignored():
    signal.signal(signal.SIGUSR1, signal.SIG_IGN)
    kq = new(signal.SIGUSR1)
    send(signal.SIGUSR1, 2)
    out = [f"ignored, sent twice: {read(kq)}"]
    kq.close()
    signal.signal(signal.SIGUSR1, signal.SIG_DFL)
    return out


def handled():
    hits = []
    signal.signal(signal.SIGUSR1, lambda s, f: hits.append(1))
    kq = new(signal.SIGUSR1)
    send(signal.SIGUSR1)
    time.sleep(0.05)
    out = [f"handler ran: {len(hits)} time(s)", f"the watch: {read(kq)}"]
    kq.close()
    signal.signal(signal.SIGUSR1, signal.SIG_DFL)
    return out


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


kit.main("kq_signal", [("blocked", blocked), ("ignored", ignored), ("handled", handled), ("sigchld", sigchld)])
