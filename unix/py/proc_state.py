#!/usr/bin/env python3
"""What Darwin answers about a process in each of its states: libproc's records, the null signal, waitid with
WNOWAIT, and an exit watch. Darwin only.

  python3 -I proc_state.py RUNS [case ...]

The top process asks about its own child C, which is in a group of its own. The runner starts this probe in a
session that has no controlling terminal; started from a terminal, C's records also carry CTTY and CONTROLT.

The two records are libproc's proc_pidinfo with PROC_PIDT_SHORTBSDINFO (the short record) and PROC_PIDTBSDINFO (the
full record), each asked without and with the argument that asks for zombies too. Of a record's flags the probe
names seven: TRACED, INEXIT, SLEADER, CTTY, CONTROLT, PSUGID, EXEC. "none of them" means that none of the seven is
set.

running          C runs
stopped          C was stopped by SIGSTOP. waitid is asked with each set of options: WEXITED, WSTOPPED, WCONTINUED,
                 and none of the three, each with WNOHANG and WNOWAIT.
stopped-taken    C was stopped by SIGSTOP. waitid for an exit is asked with WNOHANG and without WNOWAIT, twice; then
                 with WNOWAIT; then C is continued and stopped again, and waitid is asked with WNOWAIT.
zombie           C has exited 3 and is not reaped; then it is reaped and nine of the questions are asked again
killed           C was killed by SIGKILL and is not reaped
in-exit          C leads a session whose terminal holds 10 bytes that nobody reads. H, a child of C in a group of its
                 own that is not the terminal's foreground group, holds the slave too and lives on. C has called
                 _exit 0.4 s ago. 1.5 s after the questions the top process looks at C and H again, and then reads
                 the master.
pid1             process 1, which another user owns
sigchld-ignored  the top process ignores SIGCHLD; C exits
"""
import ctypes
import fcntl
import os
import select
import signal
import sys
import termios
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

u32 = ctypes.c_uint32
LIBC = ctypes.CDLL(None, use_errno=True)


class Short(ctypes.Structure):
    _fields_ = [(n, u32) for n in ("pid", "ppid", "pgid", "status")] + [("comm", ctypes.c_char * 16)] + \
               [(n, u32) for n in ("flags", "uid", "gid", "ruid", "rgid", "svuid", "svgid", "rfu")]


class Full(ctypes.Structure):
    _fields_ = [(n, u32) for n in ("flags", "status", "xstatus", "pid", "ppid", "uid", "gid", "ruid", "rgid", "svuid", "svgid", "rfu")] + \
               [("comm", ctypes.c_char * 16), ("name", ctypes.c_char * 32)] + [(n, u32) for n in ("nfiles", "pgid", "pjobc", "e_tdev", "e_tpgid")] + \
               [("nice", ctypes.c_int32), ("start_sec", ctypes.c_uint64), ("start_usec", ctypes.c_uint64)]


class Siginfo(ctypes.Structure):
    _fields_ = [("si_signo", ctypes.c_int), ("si_errno", ctypes.c_int), ("si_code", ctypes.c_int), ("si_pid", ctypes.c_int), ("si_uid", u32),
                ("si_status", ctypes.c_int), ("si_addr", ctypes.c_void_p), ("si_value", ctypes.c_void_p), ("si_band", ctypes.c_long), ("pad", ctypes.c_ulong * 7)]


STATUS = {1: "SIDL", 2: "SRUN", 3: "SSLEEP", 4: "SSTOP", 5: "SZOMB"}
FLAGS = [(2, "TRACED"), (4, "INEXIT"), (0x20, "SLEADER"), (0x40, "CTTY"), (0x80, "CONTROLT"), (0x2000, "PSUGID"), (0x4000, "EXEC")]
CODES = {1: "CLD_EXITED", 2: "CLD_KILLED", 3: "CLD_DUMPED", 4: "CLD_TRAPPED", 5: "CLD_STOPPED", 6: "CLD_CONTINUED"}
PROC_PIDTBSDINFO, PROC_PIDT_SHORTBSDINFO = 3, 13
PROC_ALL_PIDS, PROC_PGRP_ONLY, PROC_PPID_ONLY = 1, 2, 6
P_PID, WNOHANG, WEXITED, WSTOPPED, WCONTINUED, WNOWAIT = 1, 1, 4, 8, 0x10, 0x20
NOTE_EXITSTATUS = 0x04000000


def record(pid, kind, zombies):
    """libproc's record of a process in words: its status and the flags this probe names, or the errno."""
    buf = (Short if kind == "short" else Full)()
    ctypes.set_errno(0)
    n = LIBC.proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO if kind == "short" else PROC_PIDTBSDINFO, ctypes.c_uint64(1 if zombies else 0), ctypes.byref(buf), ctypes.sizeof(buf))
    if n <= 0:
        return kit.en(ctypes.get_errno())
    flags = "+".join(name for bit, name in FLAGS if buf.flags & bit) or "none of them"
    return f"status {STATUS.get(buf.status, buf.status)}, flags {flags}"


def path(pid):
    buf = ctypes.create_string_buffer(4096)
    ctypes.set_errno(0)
    return "a path" if LIBC.proc_pidpath(pid, buf, 4096) > 0 else kit.en(ctypes.get_errno())


def listed(kind, info, pid):
    buf = (ctypes.c_int * 8192)()
    ctypes.set_errno(0)
    n = LIBC.proc_listpids(kind, info, buf, ctypes.sizeof(buf))
    if n < 0 or (n == 0 and ctypes.get_errno()):
        return kit.en(ctypes.get_errno())
    return "lists it" if pid in buf[:n // 4] else ("does not list it" if n else "gives an empty list")


def waitid(pid, options):
    info = Siginfo()
    ctypes.set_errno(0)
    if LIBC.waitid(P_PID, pid, ctypes.byref(info), options) != 0:
        return kit.en(ctypes.get_errno())
    if info.si_pid == 0:
        return "nothing to report"
    return f"{CODES.get(info.si_code, info.si_code)}, si_status {info.si_status}"


def call(f, *a):
    try:
        f(*a)
        return "ok"
    except OSError as e:
        return kit.en(e.errno)


def number(f, pid, names):
    try:
        v = f(pid)
    except OSError as e:
        return kit.en(e.errno)
    return names.get(v, "another number")


def watch(pid):
    kq = select.kqueue()
    try:
        kq.control([select.kevent(pid, select.KQ_FILTER_PROC, select.KQ_EV_ADD, select.KQ_NOTE_EXIT | NOTE_EXITSTATUS)], 0, 0)
        ev = kq.control(None, 1, 0.2)
        return "registered, " + ("its note is there at once" if ev else "no note within 0.2 s")
    except OSError as e:
        return kit.en(e.errno)
    finally:
        kq.close()


def asked(pid, mine=True, sid=None):
    """Every question about one process."""
    me = os.getpid()
    out = [f"the short record: {record(pid, 'short', False)}", f"the short record, zombies asked for: {record(pid, 'short', True)}",
           f"the full record: {record(pid, 'full', False)}", f"the full record, zombies asked for: {record(pid, 'full', True)}", f"proc_pidpath: {path(pid)}",
           f"the null signal to it: {call(os.kill, pid, 0)}"]
    if mine:
        names = {pid: "its own number", me: "the top process's", os.getpgid(0): "the top process's group", os.getsid(0): "the top process's session"}
        if sid:
            names[sid] = "its own number"
        out += [f"the null signal to its group: {call(os.kill, -pid, 0)}", f"getpgid: {number(os.getpgid, pid, names)}", f"getsid: {number(os.getsid, pid, names)}",
                f"the list of the top process's children: {listed(PROC_PPID_ONLY, me, pid)}", f"the list of its group: {listed(PROC_PGRP_ONLY, pid, pid)}",
                f"the list of all processes: {listed(PROC_ALL_PIDS, 0, pid)}", f"an exit watch on it: {watch(pid)}",
                f"waitid for an exit, WNOHANG and WNOWAIT: {waitid(pid, WEXITED | WNOHANG | WNOWAIT)}",
                f"waitid for an exit, WNOHANG and WNOWAIT, asked again: {waitid(pid, WEXITED | WNOHANG | WNOWAIT)}",
                f"waitid for a stop, WNOHANG and WNOWAIT: {waitid(pid, WSTOPPED | WNOHANG | WNOWAIT)}",
                f"waitid for a continue (WCONTINUED), WNOHANG and WNOWAIT: {waitid(pid, WCONTINUED | WNOHANG | WNOWAIT)}",
                f"waitid with WNOHANG and WNOWAIT and none of WEXITED, WSTOPPED, WCONTINUED: {waitid(pid, WNOHANG | WNOWAIT)}"]
    return out


def after_reap(pid):
    """The questions that are asked again once C was reaped."""
    return [f"after the reap, the short record, zombies asked for: {record(pid, 'short', True)}", f"after the reap, proc_pidpath: {path(pid)}",
            f"after the reap, the null signal to it: {call(os.kill, pid, 0)}", f"after the reap, the null signal to its group: {call(os.kill, -pid, 0)}",
            f"after the reap, getpgid: {number(os.getpgid, pid, {})}", f"after the reap, getsid: {number(os.getsid, pid, {})}",
            f"after the reap, the list of all processes: {listed(PROC_ALL_PIDS, 0, pid)}", f"after the reap, an exit watch on it: {watch(pid)}",
            f"after the reap, waitid for an exit, WNOHANG and WNOWAIT: {waitid(pid, WEXITED | WNOHANG | WNOWAIT)}"]


def child(code=None):
    """C in a group of its own: waits for its gate, then exits with the code (or sleeps on when None)."""
    ready, go = kit.Gate(), kit.Gate()
    pid = os.fork()
    if pid == 0:
        os.setpgid(0, 0)
        ready.open()
        go.wait(30)
        if code is None:
            time.sleep(30)
        os._exit(code)
    ready.wait()
    return pid, go


def finish(pid):
    kit.end_all([pid])
    return kit.reap(pid, 2.0)


def running():
    pid, _ = child()
    try:
        return asked(pid)
    finally:
        finish(pid)


def stopped():
    pid, _ = child()
    try:
        os.kill(pid, signal.SIGSTOP)
        kit.pause(0.2)
        return asked(pid)
    finally:
        finish(pid)


def stopped_taken():
    pid, _ = child()
    try:
        os.kill(pid, signal.SIGSTOP)
        kit.pause(0.2)
        out = [f"waitid for an exit, WNOHANG, without WNOWAIT: {waitid(pid, WEXITED | WNOHANG)}", f"that waitid a second time: {waitid(pid, WEXITED | WNOHANG)}",
               f"waitid for an exit, WNOHANG and WNOWAIT, after those: {waitid(pid, WEXITED | WNOHANG | WNOWAIT)}",
               f"waitid for a stop, WNOHANG and WNOWAIT, after those: {waitid(pid, WSTOPPED | WNOHANG | WNOWAIT)}",
               f"the full record then: {record(pid, 'full', False)}"]
        os.kill(pid, signal.SIGCONT)
        kit.pause(0.2)
        out.append(f"C is continued, waitid for an exit, WNOHANG and WNOWAIT: {waitid(pid, WEXITED | WNOHANG | WNOWAIT)}")
        os.kill(pid, signal.SIGSTOP)
        kit.pause(0.2)
        out.append(f"C is stopped again, waitid for an exit, WNOHANG and WNOWAIT: {waitid(pid, WEXITED | WNOHANG | WNOWAIT)}")
        return out
    finally:
        finish(pid)


def ended(sig):
    def f():
        pid, go = child(3)
        if sig:
            os.kill(pid, sig)
        else:
            go.open()
        kit.pause(0.3)
        out = asked(pid)
        _, st = os.waitpid(pid, 0)
        out.append(f"waitpid then: {kit.status(st)}")
        if not sig:
            out += after_reap(pid)
        return out
    return f


def in_exit():
    master, slave = os.openpty()
    ready, go = kit.Gate(), kit.Gate()
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(master)
        kit.take_terminal(slave)
        there = kit.Gate()
        holder = os.fork()
        if holder == 0:
            os.setpgid(0, 0)                         # not the foreground group: C's exit sends it no SIGHUP
            there.open()
            time.sleep(30)
            os._exit(0)
        there.wait()
        os.write(w, b"%d\n" % holder)
        os.write(slave, b"0123456789")
        ready.open()
        go.wait(30)
        os._exit(0)
    os.close(slave)
    ready.wait()
    holder = int(os.read(r, 32))
    fcntl.fcntl(master, fcntl.F_SETFL, os.O_NONBLOCK)
    try:
        go.open()
        kit.pause(0.4)
        out = asked(pid, sid=pid)
        out.append(f"tcgetpgrp on the master: {number(os.tcgetpgrp, master, {pid: 'its own number'})}")
        out.append(f"H's full record then: {record(holder, 'full', False)}")
        kit.pause(1.5)
        out += [f"1.5 s later, C's full record, zombies asked for: {record(pid, 'full', True)}", f"1.5 s later, H's full record: {record(holder, 'full', False)}",
                f"1.5 s later, waitid for C's exit, WNOHANG and WNOWAIT: {waitid(pid, WEXITED | WNOHANG | WNOWAIT)}"]
        t = time.monotonic()
        out.append(f"the master then reads: {len(os.read(master, 64))} byte(s)")
        end = kit._wait(pid, 2.0)
        out.append(f"C after the read: {end}, {time.monotonic() - t:.3f} s later" if end else "C after the read: cannot be reaped 2 s later")
        out.append(f"H's full record after that: {record(holder, 'full', False)}")
        return out
    finally:
        os.close(master)
        kit.end_all([holder])
        kit._wait(pid, 2.0)
        os.close(r), os.close(w)


def pid1():
    return [f"the top process is root: {'yes' if os.geteuid() == 0 else 'no'}"] + asked(1, mine=False) + [f"waitid for an exit, WNOHANG and WNOWAIT: {waitid(1, WEXITED | WNOHANG | WNOWAIT)}"]


def sigchld_ignored():
    old = signal.signal(signal.SIGCHLD, signal.SIG_IGN)
    try:
        pid, go = child(3)
        before = waitid(pid, WEXITED | WNOHANG | WNOWAIT)
        go.open()
        kit.pause(0.3)
        out = [f"waitid for an exit, WNOHANG and WNOWAIT, while C runs: {before}", f"the same waitid 0.3 s after C's exit: {waitid(pid, WEXITED | WNOHANG | WNOWAIT)}",
               f"the null signal to it: {call(os.kill, pid, 0)}", f"the short record, zombies asked for: {record(pid, 'short', True)}"]
        try:
            os.waitpid(pid, os.WNOHANG)
        except ChildProcessError:
            pass
        return out
    finally:
        signal.signal(signal.SIGCHLD, old)


if os.uname().sysname != "Darwin":
    kit.header("proc_state")
    print("not asked on this system")
    sys.exit(0)
kit.main("proc_state", [("running", running), ("stopped", stopped), ("stopped-taken", stopped_taken), ("zombie", ended(None)), ("killed", ended(signal.SIGKILL)), ("in-exit", in_exit), ("pid1", pid1),
                        ("sigchld-ignored", sigchld_ignored)])
