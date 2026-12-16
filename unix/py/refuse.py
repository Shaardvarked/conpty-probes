#!/usr/bin/env python3
"""What a process may do to a process that has other user ids. Darwin, the BSDs and Linux.

  sudo -n python3 -I refuse.py RUNS UID

The top process is root. A, its child, in a group of its own, is stopped by the top process's SIGSTOP before each
SIGCONT. B, another child, takes the user ids of UID (real, effective and saved) and then, one call at a time:
the null signal to A and to A's group, SIGCONT to A, SIGCONT to A's group, SIGHUP to A, an exit watch on A (a kqueue's
EVFILT_PROC with NOTE_EXIT) without and with NOTE_EXITSTATUS, and (Darwin) libproc's short and full record of A.
After each SIGCONT the top process looks whether A still is stopped. Linux has no kqueue: there B opens a pidfd for
A (pidfd_open) and sends the null signal through it (pidfd_send_signal).

root-same-session   A keeps root's ids; A and B are in the top process's session
root-other-session  A keeps root's ids and leads a session of its own
same-user           A takes UID's ids too (the control); the one case that runs when the top process is not root
"""
import ctypes
import os
import select
import signal
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

DARWIN = os.uname().sysname == "Darwin"
LINUX = os.uname().sysname == "Linux"
NOTE_EXITSTATUS = 0x04000000 if DARWIN else 0
ROOT = os.geteuid() == 0
UID = int(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[2].isdigit() else os.getuid()


def call(f, *a):
    try:
        f(*a)
        return "ok"
    except OSError as e:
        return kit.en(e.errno)


def watch(pid, fflags):
    kq = select.kqueue()
    try:
        kq.control([select.kevent(pid, select.KQ_FILTER_PROC, select.KQ_EV_ADD, fflags)], 0, 0)
        return "ok"
    except OSError as e:
        return kit.en(e.errno)
    finally:
        kq.close()


def pidfd(pid, send):
    """Linux: pidfd_open for the process; with send, the null signal through the pidfd instead."""
    try:
        fd = os.pidfd_open(pid)
    except OSError as e:
        return kit.en(e.errno) if not send else f"not asked, pidfd_open gave {kit.en(e.errno)}"
    try:
        return "ok" if not send else call(signal.pidfd_send_signal, fd, 0)
    finally:
        os.close(fd)


def record(pid, flavor, size):
    libc = ctypes.CDLL(None, use_errno=True)
    buf = ctypes.create_string_buffer(size)
    ctypes.set_errno(0)
    return "given" if libc.proc_pidinfo(pid, flavor, ctypes.c_uint64(0), buf, size) > 0 else kit.en(ctypes.get_errno())


def stopped(pid):
    state = subprocess.run(["ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True).stdout.strip()
    return "A is still stopped" if state.startswith("T") else ("A runs" if state else "A is gone")


def serve(a, ask, answer):
    """B: one call for each letter."""
    calls = {"n": lambda: call(os.kill, a, 0), "N": lambda: call(os.kill, -a, 0), "c": lambda: call(os.kill, a, signal.SIGCONT),
             "C": lambda: call(os.kill, -a, signal.SIGCONT), "h": lambda: call(os.kill, a, signal.SIGHUP), "w": lambda: watch(a, select.KQ_NOTE_EXIT),
             "W": lambda: watch(a, select.KQ_NOTE_EXIT | NOTE_EXITSTATUS), "s": lambda: record(a, 13, 64), "f": lambda: record(a, 3, 136),
             "p": lambda: pidfd(a, False), "P": lambda: pidfd(a, True)}
    while True:
        c = os.read(ask, 1)
        if not c:
            os._exit(0)
        os.write(answer, (calls[c.decode()]() + "\n").encode())


def case(a_root, own_session):
    def f():
        if a_root and not ROOT:
            return ["not run here: the top process is not root"]
        if ROOT and UID == 0:
            return ["not run here: the top process is root and was given no other user id for B"]
        ready = kit.Gate()
        a = os.fork()
        if a == 0:
            signal.signal(signal.SIGHUP, signal.SIG_IGN)
            if own_session:
                os.setsid()
            else:
                os.setpgid(0, 0)
            if not a_root and ROOT:
                os.setuid(UID)
            ready.open()
            while True:
                time.sleep(1)
        ready.wait()
        ask_r, ask_w = os.pipe()
        ans_r, ans_w = os.pipe()
        b = os.fork()
        if b == 0:
            os.close(ask_w)
            if ROOT:
                os.setuid(UID)
            serve(a, ask_r, ans_w)
        os.close(ask_r), os.close(ans_w)

        def ask(c):
            os.write(ask_w, c.encode())
            return os.read(ans_r, 64).decode().strip() if select.select([ans_r], [], [], 3)[0] else "not returned 3 s later"

        def stop():
            """Stops A; the words say whether A was then seen stopped (asked for up to a second)."""
            os.kill(a, signal.SIGSTOP)
            end = time.monotonic() + 1
            while stopped(a) != "A is still stopped" and time.monotonic() < end:
                time.sleep(0.02)
            return "A is stopped" if stopped(a) == "A is still stopped" else "A was not seen stopped within 1 s"

        try:
            out = [f"the top process is root: {'yes' if ROOT else 'no'}", f"the null signal to A: {ask('n')}", f"the null signal to A's group: {ask('N')}"]
            out.append(f"the top process sends SIGSTOP to A: {stop()}")
            out.append(f"SIGCONT to A: {ask('c')}")
            kit.pause(0.2)
            out.append(f"0.2 s after that SIGCONT: {stopped(a)}")
            out.append(f"the top process sends SIGSTOP to A again: {stop()}")
            out.append(f"SIGCONT to A's group: {ask('C')}")
            kit.pause(0.2)
            out.append(f"0.2 s after the SIGCONT to the group: {stopped(a)}")
            os.kill(a, signal.SIGCONT)                # from the top process: A runs for the questions that follow, in every case
            out.append(f"SIGHUP to A: {ask('h')}")
            if LINUX:
                out += [f"pidfd_open for A: {ask('p')}", f"the null signal to A through a pidfd: {ask('P')}"]
            else:
                out.append(f"an exit watch on A: {ask('w')}")
            if DARWIN:
                out += [f"an exit watch on A with NOTE_EXITSTATUS: {ask('W')}", f"libproc's short record of A: {ask('s')}", f"libproc's full record of A: {ask('f')}"]
            return out
        finally:
            kit.end_all([a, b])
            kit._wait(a, 2.0), kit._wait(b, 2.0)
            os.close(ask_w), os.close(ans_r)
            ready.close()
    return f


runs = sys.argv[1] if len(sys.argv) > 1 else "1"
sys.argv = [sys.argv[0], runs] + sys.argv[3:]         # the second argument is the user id; case names may follow it
kit.main("refuse", [("root-same-session", case(True, False)), ("root-other-session", case(True, True)), ("same-user", case(False, False))])
