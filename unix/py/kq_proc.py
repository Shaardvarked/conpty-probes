#!/usr/bin/env python3
"""kqueue watches on a process (EVFILT_PROC), on Darwin and the BSDs.

  python3 -I kq_proc.py RUNS [case ...]

exit-order   a parent watches its child for NOTE_EXIT; when the note comes, can the child be reaped at once?
             2,000 children a run. "watch and note" is what the first of them gave.
at-note      O holds a pipe's only write end and has a child of its own; the top process, O's parent, watches O.
             When O's note comes: is the pipe at its end, can O be reaped (asked at once), and then who is the
             parent of O's child (asked over a pipe)? 200 a run
status       what the note's data holds for a child that exits 3 and one killed by SIGKILL
not-parent   a watch on a grandchild (the watcher is not its parent)
pid1         a watch on process 1
zombie       a watch registered on a child that has exited and is not reaped
after-reap   the child is reaped before the kqueue is read: is the note still delivered?
exec         the watched child execs /usr/bin/grep, which waits for its input; when the exec's note has come the
             top process closes that input and grep exits 1: which notes come
fork         is a kqueue descriptor there in a forked child; what F_GETFD gives for it
gone         a watch on a process number that no process has
user         Darwin: EVFILT_USER with NOTE_TRIGGER
"""
import ctypes
import fcntl
import os
import select
import signal
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

DARWIN = os.uname().sysname == "Darwin"
NOTE_EXITSTATUS = 0x04000000 if DARWIN else 0            # Darwin alone has it; the BSDs give the status with NOTE_EXIT
EXIT, EXEC = select.KQ_NOTE_EXIT, select.KQ_NOTE_EXEC
ITER = 2000


def watch(kq, pid, fflags, flags=select.KQ_EV_ADD):
    """Registers; "ok" or the errno's name."""
    try:
        kq.control([select.kevent(pid, select.KQ_FILTER_PROC, flags, fflags)], 0, 0)
        return "ok"
    except OSError as e:
        return kit.en(e.errno)


def notes(ff):
    names = [n for bit, n in ((EXIT, "NOTE_EXIT"), (EXEC, "NOTE_EXEC"), (NOTE_EXITSTATUS, "NOTE_EXITSTATUS"), (select.KQ_NOTE_FORK, "NOTE_FORK")) if bit and ff & bit]
    rest = ff & ~(EXIT | EXEC | NOTE_EXITSTATUS | select.KQ_NOTE_FORK)
    return "+".join(names + ([f"{rest:#x}"] if rest else [])) or "0"


def event(kq, timeout):
    """One event in words, or "no event"."""
    ev = kq.control(None, 1, timeout)
    if not ev:
        return None, "no event"
    e = ev[0]
    if NOTE_EXITSTATUS and e.fflags & NOTE_EXITSTATUS:
        data = "a wait status, " + kit.status(e.data)
    elif not DARWIN and e.fflags & EXIT:
        data = kit.status(e.data)                    # the BSDs give the wait status with NOTE_EXIT itself: 0 is "exited 0"
    else:
        data = "0" if e.data == 0 else kit.status(e.data)
    return e, f"{notes(e.fflags)}, data {data}"


def child(code=3, sig=None):
    """A child that waits for its gate, then exits with code (or is killed by its own sig). Returns (pid, gate)."""
    g = kit.Gate()
    pid = os.fork()
    if pid == 0:
        g.wait()
        if sig:
            os.kill(os.getpid(), sig)
            time.sleep(5)
        os._exit(code)
    return pid, g


def exit_order():
    at_once, later, worst, first = 0, 0, 0.0, None
    kq = select.kqueue()
    for _ in range(ITER):
        pid, g = child(3)
        r = watch(kq, pid, EXIT | NOTE_EXITSTATUS)
        g.open()
        e, text = event(kq, 5.0)
        first = first or f"{r}, then {text}"
        t0 = time.monotonic()
        p, st = os.waitpid(pid, os.WNOHANG)
        if p:
            at_once += 1
        else:
            later += 1
            os.waitpid(pid, 0)
            worst = max(worst, time.monotonic() - t0)
        g.close()
    kq.close()
    out = [f"watch and note: {first}", f"the child could be reaped at the note: {at_once} of {ITER}"]
    if later:
        out.append(f"when it could not, a blocking wait took at most: {worst:.3f} s")
    return out


def at_note():
    n, closed, launchd, still, reaped = 200, 0, 0, 0, 0
    kq = select.kqueue()
    for _ in range(n):
        held_r, held_w = os.pipe()
        ask_r, ask_w = os.pipe()
        ans_r, ans_w = os.pipe()
        ready, go = kit.Gate(), kit.Gate()
        o = os.fork()
        if o == 0:
            if os.fork() == 0:                       # O's child: holds none of O's pipe, answers with its parent
                os.close(held_w), os.close(ask_w)
                ready.open()
                while select.select([ask_r], [], [], 20)[0] and os.read(ask_r, 1):
                    os.write(ans_w, b"%d\n" % os.getppid())
                os._exit(0)
            os.close(ask_w)
            go.wait(30)
            os._exit(0)
        os.close(held_w), os.close(ask_r), os.close(ans_w)
        ready.wait()
        watch(kq, o, EXIT)
        go.open()
        kq.control(None, 1, 5.0)
        closed += bool(select.select([held_r], [], [], 0)[0])
        p, _ = os.waitpid(o, os.WNOHANG)
        reaped += bool(p)
        os.write(ask_w, b"?")
        parent = int(os.read(ans_r, 32))
        launchd += parent == 1
        still += parent == o
        if not p:
            os.waitpid(o, 0)
        for fd in (held_r, ask_w, ans_r):
            os.close(fd)
        ready.close(), go.close()
    kq.close()
    return [f"O's pipe was at its end at the note: {closed} of {n}", f"O could be reaped at the note: {reaped} of {n}",
            f"O's child, asked after that, had process 1 for its parent: {launchd} of {n}", f"O's child still had O for its parent: {still} of {n}"]


def status_case():
    out = []
    for label, code, sig in (("exits 3", 3, None), ("is killed by SIGKILL", 0, signal.SIGKILL)):
        for ff, name in ((EXIT, "NOTE_EXIT alone"),) + (((EXIT | NOTE_EXITSTATUS, "NOTE_EXIT with NOTE_EXITSTATUS"),) if DARWIN else ()):
            kq = select.kqueue()
            pid, g = child(code, sig)
            watch(kq, pid, ff)
            g.open()
            e, text = event(kq, 5.0)
            out.append(f"the child {label}, watched for {name}: {text}")
            os.waitpid(pid, 0)
            kq.close()
    return out


def not_parent():
    out = []
    for ff, name in ((EXIT, "NOTE_EXIT alone"),) + (((EXIT | NOTE_EXITSTATUS, "NOTE_EXIT with NOTE_EXITSTATUS"),) if DARWIN else ()):
        r, w = os.pipe()
        g = kit.Gate()
        c = os.fork()
        if c == 0:                                   # C: makes the grandchild, reaps it, and ends
            gpid = os.fork()
            if gpid == 0:
                g.wait()
                os._exit(5)
            os.write(w, b"%d\n" % gpid)
            os.waitpid(gpid, 0)
            os._exit(0)
        gpid = int(os.read(r, 32))
        kq = select.kqueue()
        reg = watch(kq, gpid, ff)
        g.open()
        text = event(kq, 3.0)[1] if reg == "ok" else "-"
        out.append(f"a grandchild watched for {name}: {reg}, at its exit {text}")
        os.waitpid(c, 0)
        kq.close()
        os.close(r), os.close(w)
        g.close()
    return out


def pid1():
    out = [f"the watcher is root: {'yes' if os.geteuid() == 0 else 'no'}"]
    for ff, name in ((EXIT, "NOTE_EXIT alone"),) + (((EXIT | NOTE_EXITSTATUS, "NOTE_EXIT with NOTE_EXITSTATUS"),) if DARWIN else ()):
        kq = select.kqueue()
        out.append(f"process 1 watched for {name}: {watch(kq, 1, ff)}")
        kq.close()
    return out


def zombie():
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(r)
        os._exit(4)                                  # closing w at exit tells the parent
    os.close(w)
    os.read(r, 1)
    time.sleep(0.3)                                  # exited and not reaped
    kq = select.kqueue()
    reg = watch(kq, pid, EXIT | NOTE_EXITSTATUS)
    text = event(kq, 0.5)[1] if reg == "ok" else "-"
    out = [f"watch on the unreaped child: {reg}", f"the kqueue then gives: {text}", f"the child is then reaped: {kit.reap(pid)}"]
    kq.close()
    os.close(r)
    return out


def after_reap():
    kq = select.kqueue()
    pid, g = child(3)
    reg = watch(kq, pid, EXIT | NOTE_EXITSTATUS)
    g.open()
    _, st = os.waitpid(pid, 0)
    text = event(kq, 0.5)[1]
    kq.close()
    return [f"watch: {reg}", f"reaped first: {kit.status(st)}", f"then the kqueue gives: {text}"]


def exec_case():
    kq = select.kqueue()
    g = kit.Gate()
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(w)
        os.dup2(r, 0)
        g.wait()
        os.execv("/usr/bin/grep", ["grep", "x"])     # one exec (a Python or a shell can be a stub that execs again)
    os.close(r)
    reg = watch(kq, pid, EXIT | EXEC | NOTE_EXITSTATUS, select.KQ_EV_ADD | select.KQ_EV_CLEAR)
    g.open()
    seen, end = [], time.monotonic() + 5
    e, text = event(kq, 3.0)
    if e is not None:
        seen.append(text)
    os.close(w)                                      # grep reads the end of its input and exits 1
    while time.monotonic() < end and not (seen and "NOTE_EXIT" in seen[-1]):
        e, text = event(kq, 0.5)
        if e is not None:
            seen.append(text)
    last = kit.reap(pid)
    kq.close()
    return [f"watch for NOTE_EXEC and NOTE_EXIT: {reg}", "notes in order: " + (" | ".join(seen) or "none"), f"the child's end: {last}"]


def fork_case():
    libc = ctypes.CDLL(None, use_errno=True)
    fd = libc.kqueue()                               # the system's own descriptor, not Python's (which Python marks)
    if fd < 0:
        return [f"kqueue: {kit.en(ctypes.get_errno())}"]
    flags = fcntl.fcntl(fd, fcntl.F_GETFD)
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.write(w, kit.attempt(fcntl.fcntl, fd, fcntl.F_GETFD).encode())
        os._exit(0)
    os.waitpid(pid, 0)
    in_child = os.read(r, 64).decode()
    for x in (fd, r, w):
        os.close(x)
    return [f"F_GETFD on a new kqueue gives the number: {flags}", f"FD_CLOEXEC on a new kqueue: {'set' if flags & fcntl.FD_CLOEXEC else 'clear'}",
            f"fcntl(F_GETFD) on it in a forked child: {'the descriptor is there' if in_child.isdigit() else in_child}"]


def gone():
    pid = os.fork()
    if pid == 0:
        os._exit(0)
    os.waitpid(pid, 0)
    kq = select.kqueue()
    out = [f"watch on a reaped child's number: {watch(kq, pid, EXIT)}"]
    kq.close()
    return out


def user():
    if not DARWIN:
        return ["not asked on this system"]
    EVFILT_USER, NOTE_TRIGGER = -10, 0x01000000
    kq = select.kqueue()
    try:
        kq.control([select.kevent(1, EVFILT_USER, select.KQ_EV_ADD | select.KQ_EV_CLEAR)], 0, 0)
        out = ["EVFILT_USER added: ok"]
    except OSError as e:
        return [f"EVFILT_USER added: {kit.en(e.errno)}"]
    out.append(f"before a trigger: {len(kq.control(None, 4, 0.1))} events")
    kq.control([select.kevent(1, EVFILT_USER, 0, NOTE_TRIGGER)], 0, 0)
    out.append(f"after one trigger: {len(kq.control(None, 4, 0.5))} events")
    out.append(f"read again: {len(kq.control(None, 4, 0.1))} events")
    kq.control([select.kevent(1, EVFILT_USER, 0, NOTE_TRIGGER)], 0, 0)
    kq.control([select.kevent(1, EVFILT_USER, 0, NOTE_TRIGGER)], 0, 0)
    out.append(f"after two triggers: {len(kq.control(None, 4, 0.5))} events")
    kq.close()
    return out


kit.main("kq_proc", [("exit-order", exit_order), ("at-note", at_note), ("status", status_case), ("not-parent", not_parent), ("pid1", pid1), ("zombie", zombie),
                     ("after-reap", after_reap), ("exec", exec_case), ("fork", fork_case), ("gone", gone), ("user", user)])
