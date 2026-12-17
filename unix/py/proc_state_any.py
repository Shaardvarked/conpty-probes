#!/usr/bin/env python3
"""What a system answers about a process in each of its states (py/proc_state.py asks Darwin's libproc; this asks
every system the questions it has): the system's record of the process, the null signal, waitid with WNOWAIT, and
an exit watch.

  python3 -I proc_state_any.py RUNS [case ...]

The top process asks about its own child C, which is in a group of its own. The record is, on Linux, the state
letter and the name /proc/PID/status gives, and whether /proc/PID exists; elsewhere the state and flags ps gives
("ps -o state= -o flags="). The exit watch is a pidfd polled for POLLIN on Linux (pidfd_open) and a kqueue's
EVFILT_PROC with NOTE_EXIT elsewhere, made at the moment of the questions and asked with a zero timeout. waitid is
asked with WNOHANG and WNOWAIT and each of WEXITED, WSTOPPED and WCONTINUED, where the interpreter has waitid.

running          C runs
stopped          C was stopped by SIGSTOP
zombie           C has exited 3 and is not reaped; then it is reaped and the questions are asked again
killed           C was killed by SIGKILL and is not reaped
in-exit          C leads a session whose terminal holds 10 bytes that nobody reads. H, a child of C in a group of its
                 own that is not the terminal's foreground group, holds the slave too and lives on. C has called
                 _exit 0.4 s ago. 1.5 s after the questions the top process looks at C again, and then reads the
                 master.
pid1             process 1
sigchld-ignored  the top process ignores SIGCHLD; C exits; 0.3 s later the questions, and a wait for C
"""
import os
import select
import signal
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

LINUX = sys.platform.startswith("linux")


def record(pid):
    if LINUX:
        try:
            with open(f"/proc/{pid}/status") as f:
                for line in f:
                    if line.startswith("State:"):
                        return "/proc: " + line.split(":", 1)[1].strip()
            return "/proc: no State line"
        except FileNotFoundError:
            return "/proc: no such entry"
        except OSError as e:
            return f"/proc: {kit.en(e.errno)}"
    r = subprocess.run(["/bin/ps", "-o", "state=", "-o", "flags=", "-p", str(pid)], capture_output=True, text=True)
    return "ps: " + (" ".join(r.stdout.split()) or "nothing")


def watch(pid):
    if LINUX:
        try:
            fd = os.pidfd_open(pid)
        except OSError as e:
            return f"pidfd_open: {kit.en(e.errno)}"
        p = select.poll()
        p.register(fd, select.POLLIN)
        got = p.poll(0)
        os.close(fd)
        return "pidfd poll: " + ("|".join(n for n, v in kit.POLL_BITS if got and got[0][1] & v) or "nothing")
    kq = select.kqueue()
    try:
        ev = kq.control([select.kevent(pid, select.KQ_FILTER_PROC, select.KQ_EV_ADD, select.KQ_NOTE_EXIT)], 1, 0)
        if ev and ev[0].flags & select.KQ_EV_ERROR:          # a registration error comes back as an event when there is room for one
            return f"kqueue: {kit.en(ev[0].data) if ev[0].data else 'EV_ERROR with data 0'}"
        return "kqueue: " + ("NOTE_EXIT at once" if ev and ev[0].fflags & select.KQ_NOTE_EXIT else "registered, nothing yet")
    except OSError as e:
        return f"kqueue: {kit.en(e.errno)}"
    finally:
        kq.close()


def waitid(pid, option):
    if not hasattr(os, "waitid"):
        return "no waitid in this interpreter"
    try:
        r = os.waitid(os.P_PID, pid, option | os.WNOHANG | os.WNOWAIT)
    except OSError as e:
        return kit.en(e.errno)
    if r is None:
        return "nothing to report"
    code = {getattr(os, n): n for n in ("CLD_EXITED", "CLD_KILLED", "CLD_DUMPED", "CLD_STOPPED", "CLD_TRAPPED", "CLD_CONTINUED") if hasattr(os, n)}
    return f"{code.get(r.si_code, r.si_code)}, status {r.si_status}"


def asked(pid):
    items = [f"record: {record(pid)}", f"the null signal: {kit.attempt(os.kill, pid, 0)}", f"exit watch: {watch(pid)}"]
    for name in ("WEXITED", "WSTOPPED", "WCONTINUED"):
        if hasattr(os, name):
            items.append(f"waitid {name}: {waitid(pid, getattr(os, name))}")
    return items


def child(code=None):
    gate = kit.Gate()
    pid = os.fork()
    if pid == 0:
        os.setpgid(0, 0)
        if code is not None:
            os._exit(code)
        gate.wait(60)
        os._exit(0)
    try:
        os.setpgid(pid, pid)
    except OSError:
        pass
    return pid, gate


def finish(pid):
    kit.end_all([pid])
    kit.reap(pid, 2.0)


def running():
    pid, _ = child()
    kit.pause(0.1)
    items = asked(pid)
    finish(pid)
    return items


def stopped():
    pid, _ = child()
    os.kill(pid, signal.SIGSTOP)
    for _ in range(100):
        if kit.ps_state(pid).startswith("T"):
            break
        kit.pause(0.02)
    items = asked(pid)
    finish(pid)
    return items


def ended(sig):
    def f():
        pid, _ = child(None if sig else 3)
        if sig:
            kit.pause(0.1)
            os.kill(pid, sig)
        kit.pause(0.3)
        items = asked(pid)
        if sig is None:
            items.append(f"the reap: {kit.reap(pid, 2.0)}")
            items += [f"after the reap, {x}" for x in asked(pid)]
        else:
            items.append(f"the reap: {kit.reap(pid, 2.0)}")
        return items
    return f


def in_exit():
    master, slave = os.openpty()
    rep_r, rep_w = os.pipe()
    pid = os.fork()
    if pid == 0:
        try:
            os.close(master), os.close(rep_r)
            kit.take_terminal(slave)
            h = os.fork()
            if h == 0:
                os.setpgid(0, 0)
                time.sleep(30)
                os._exit(0)
            os.setpgid(h, h)
            os.write(slave, b"0123456789")
            os.write(rep_w, f"{h}".encode())
            time.sleep(0.05)
        finally:
            os._exit(0)
    os.close(slave), os.close(rep_w)
    h = int(os.read(rep_r, 32).decode() or 0) if select.select([rep_r], [], [], 5)[0] else 0
    os.close(rep_r)
    kit.pause(0.4)
    items = asked(pid)
    kit.pause(1.5)
    items.append(f"1.5 s later, record: {record(pid)}")
    kit.nonblocking(master)
    items.append(f"then the master's read: {kit.read_text(master, 64)}")
    items.append(f"C's wait status then: {kit.reap(pid, 3.0)}")
    if h:
        kit.end_all([h])
    os.close(master)
    return items


def pid1():
    return asked(1)


def sigchld_ignored():
    old = signal.signal(signal.SIGCHLD, signal.SIG_IGN)
    try:
        pid, _ = child(3)
        kit.pause(0.3)
        items = asked(pid)
        try:
            p, st = os.waitpid(pid, os.WNOHANG)
            items.append(f"waitpid(C, WNOHANG): {'nothing to report' if p == 0 else kit.status(st)}")
        except ChildProcessError:
            items.append("waitpid(C, WNOHANG): ECHILD")
        return items
    finally:
        signal.signal(signal.SIGCHLD, old)


if __name__ == "__main__":
    kit.main("proc_state_any", [("running", running), ("stopped", stopped), ("zombie", ended(None)), ("killed", ended(signal.SIGKILL)),
                                ("in-exit", in_exit), ("pid1", pid1), ("sigchld-ignored", sigchld_ignored)])
