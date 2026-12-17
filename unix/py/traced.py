#!/usr/bin/env python3
"""A child that asked to be traced (ptrace PT_TRACE_ME), its exit, and a third process's kqueue watch on it. Darwin
and the BSDs.

  python3 -I traced.py RUNS [case ...]

P is the top process and T's parent. W is another child of P; it watches T for NOTE_EXIT (and NOTE_EXEC). P waits
for T only one second after T was let go, so the log shows whether W's note came before P's wait.

plain          T exits 7 without tracing (the control)
trace-me       T calls ptrace(PT_TRACE_ME) and exits 7
exec-detach    T calls PT_TRACE_ME and execs /bin/sleep; P collects the stop and calls PT_DETACH
exec-continue  the same, but P calls PT_CONTINUE, so T is still traced when it exits

In the next three T calls PT_TRACE_ME, has a handler for SIGUSR1, and P sends it SIGUSR1:

stop-detach-signal  P collects the stop (its wait asks for no stops) and calls PT_DETACH passing SIGUSR1
stop-detach-zero    the same, passing no signal
stop-kill           P sends SIGKILL to the stopped T, looks 0.3 s later, and then calls PT_DETACH passing SIGUSR1

attach         T does not trace itself. P has an exit watch on T from before D starts. D, another child of P, calls
               PT_ATTACH on T and later PT_CONTINUE; T then exits 7; P looks at its watch (for up to 0.5 s) and
               waits for T; then D waits for T and stays; P looks again; then D is told to end, and P looks again.
               D is darwin/attach.c, whose path the environment gives in PROBE_ATTACH; the case is not run without
               it.
"""
import ctypes
import os
import re
import select
import signal
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

SYS = os.uname().sysname
libc = ctypes.CDLL(None, use_errno=True)
libc.ptrace.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_void_p, ctypes.c_int]
libc.ptrace.restype = ctypes.c_int
PT_TRACE_ME, PT_CONTINUE = 0, 7
PT_DETACH = {"Darwin": 11, "FreeBSD": 11, "DragonFly": 11, "OpenBSD": 10, "NetBSD": 10}.get(SYS, 11)
PT_ATTACH = {"Darwin": 10, "FreeBSD": 10, "DragonFly": 10, "OpenBSD": 9, "NetBSD": 9}.get(SYS, 10)
PROC_PPID_ONLY = 6
NOTE_EXITSTATUS = 0x04000000 if SYS == "Darwin" else 0


def pt(request, pid=0, addr=0, data=0):
    ctypes.set_errno(0)
    r = libc.ptrace(request, pid, addr, data)
    return "ok" if r == 0 else kit.en(ctypes.get_errno())


def watcher(log, target):
    """W: watches the target and records each note."""
    kq = select.kqueue()
    try:
        kq.control([select.kevent(target, select.KQ_FILTER_PROC, select.KQ_EV_ADD | select.KQ_EV_CLEAR,
                                  select.KQ_NOTE_EXIT | select.KQ_NOTE_EXEC | NOTE_EXITSTATUS)], 0, 0)
        log.put("W", "watch ok")
    except OSError as e:
        log.put("W", f"watch {kit.en(e.errno)}")
        os._exit(0)
    end = time.monotonic() + 6
    while time.monotonic() < end:
        for e in kq.control(None, 4, 0.2):
            if e.fflags & select.KQ_NOTE_EXEC:
                log.put("W", "NOTE_EXEC")
            if e.fflags & select.KQ_NOTE_EXIT:
                log.put("W", "NOTE_EXIT")
                os._exit(0)
    os._exit(0)


def kill_ours(*pids):
    """SIGKILL to the processes named that are still in this process's group, and to no other: a number that was a
    process of the case may be another's by now (T, W and D never leave the group)."""
    for pid in pids:
        try:
            if os.getpgid(pid) == os.getpgrp():
                os.kill(pid, signal.SIGKILL)
        except OSError:
            pass


def wait_stop(pid, timeout=3.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        p, st = os.waitpid(pid, os.WNOHANG | os.WUNTRACED)
        if p:
            return kit.status(st), os.WIFSTOPPED(st)
        time.sleep(0.005)
    return "nothing within 3 s", False


def case(trace, do_exec=None):
    log, go = kit.Log(), kit.Gate()
    t = os.fork()
    if t == 0:
        go.wait()
        if trace:
            log.put("T", f"PT_TRACE_ME {pt(PT_TRACE_ME)}")
        if do_exec:
            os.execv("/bin/sleep", ["sleep", "0.3"])
        os._exit(7)
    w = os.fork()
    if w == 0:
        watcher(log, t)
    end, reg = time.monotonic() + 5, None
    while reg is None and time.monotonic() < end:
        reg = next((x for _, who, x in log.read(0.05) if who == "W" and x.startswith("watch")), None)
    go.open()
    out = [f"the watcher's registration: {reg}"]
    ended = False
    if do_exec:
        text, stopped = wait_stop(t)
        out.append(f"P's wait after the exec: {text}")
        if stopped:
            request = PT_DETACH if do_exec == "detach" else PT_CONTINUE
            out.append(f"P's {'PT_DETACH' if do_exec == 'detach' else 'PT_CONTINUE'}: {pt(request, t, 1, 0)}")
        else:
            ended = True
    kit.pause(1.0)
    waited = time.monotonic()
    if not ended:
        try:
            _, st = os.waitpid(t, 0)
            out.append(f"P's wait one second later: {kit.status(st)}")
        except ChildProcessError:
            out.append("P's wait one second later: ECHILD")
    kit.pause(0.4)
    try:
        p, st = os.waitpid(t, os.WNOHANG)
        out.append("a further wait: " + (f"{kit.status(st)} again" if p else "the child is there, with nothing to report"))
    except ChildProcessError:
        out.append("a further wait: ECHILD")
    records = log.read(0.3)
    did = next((x for _, who, x in records if who == "T"), None)
    if trace:
        out.insert(1, f"T's {did or 'PT_TRACE_ME: no record'}".replace("PT_TRACE_ME ", "PT_TRACE_ME: "))
    for note in ("NOTE_EXEC", "NOTE_EXIT") if do_exec else ("NOTE_EXIT",):
        at = next((ts for ts, who, x in records if who == "W" and x == note), None)
        when = "none" if at is None else ("before P's wait for the exit" if at < waited else "after P's wait for the exit")
        out.append(f"the watcher's {note}: {when}")
    kill_ours(t, w)
    for p in (t, w):
        try:
            os.waitpid(p, 0)
        except ChildProcessError:
            pass
    log.close()
    return out


def until(log, who, text, timeout=5.0):
    """Waits for one record; True when it came."""
    end = time.monotonic() + timeout
    while True:
        if any(w == who and x.startswith(text) for _, w, x in log.read(0.02)):
            return True
        if time.monotonic() >= end:
            return False


def said(log, who, text):
    """The rest of the record of `who` that starts with the text."""
    return next((x[len(text):].strip() for _, w, x in log.read(0) if w == who and x.startswith(text)), "no record")


def wait_now(pid):
    try:
        p, st = os.waitpid(pid, os.WNOHANG)
    except ChildProcessError:
        return "ECHILD"
    return kit.status(st) if p else "nothing to report"


def stop_case(passing, kill):
    def f():
        log = kit.Log()
        t = os.fork()
        if t == 0:
            log.catch("T", signal.SIGUSR1)
            log.put("T", f"PT_TRACE_ME {pt(PT_TRACE_ME)}")
            log.put("T", "ready")
            while True:
                time.sleep(1)
        try:
            until(log, "T", "ready")
            out = [f"T's PT_TRACE_ME: {said(log, 'T', 'PT_TRACE_ME')}"]
            os.kill(t, signal.SIGUSR1)
            end, seen = time.monotonic() + 2, "nothing to report"
            while seen == "nothing to report" and time.monotonic() < end:
                seen = wait_now(t)
                time.sleep(0.005)
            out += [f"P's wait after its SIGUSR1: {seen}", f"T's handler by then: {'has run' if until(log, 'T', 'got SIGUSR1', 0.2) else 'has not run'}"]
            if kill:
                os.kill(t, signal.SIGKILL)
                kit.pause(0.3)
                out.append(f"0.3 s after P's SIGKILL, P's wait: {wait_now(t)}")
            out.append(f"P's PT_DETACH passing {'SIGUSR1' if passing else 'no signal'}: {pt(PT_DETACH, t, 1, int(signal.SIGUSR1) if passing else 0)}")
            kit.pause(0.3)
            out += [f"T's handler 0.3 s later: {'has run' if until(log, 'T', 'got SIGUSR1', 0) else 'has not run'}", f"P's wait then: {wait_now(t)}"]
            if not kill:
                n = sum(1 for _, w, x in log.read(0) if w == "T" and x == "got SIGUSR1")
                os.kill(t, signal.SIGUSR1)
                kit.pause(0.3)
                m = sum(1 for _, w, x in log.read(0.05) if w == "T" and x == "got SIGUSR1")
                out.append(f"a second SIGUSR1: P's wait {wait_now(t)}, T's handler {'ran' if m > n else 'did not run'}")
            return out
        finally:
            kill_ours(t)
            kit._wait(t, 2.0)
            log.close()
    return f


def attach():
    helper = os.environ.get("PROBE_ATTACH")
    if not helper or not os.access(helper, os.X_OK):
        return ["not run here: no tracer was built"]
    t_go = kit.Gate()
    t = os.fork()
    if t == 0:
        t_go.wait(30)
        os._exit(7)
    kq = select.kqueue()
    kq.control([select.kevent(t, select.KQ_FILTER_PROC, select.KQ_EV_ADD, select.KQ_NOTE_EXIT | NOTE_EXITSTATUS)], 0, 0)
    d = subprocess.Popen([helper, str(t), "block"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
    held = [b""]

    def line(word, timeout=3.0):
        """D's next line, without its first word; signals by name. Read from the descriptor itself, a line at a time."""
        end = time.monotonic() + timeout
        while b"\n" not in held[0]:
            if not select.select([d.stdout], [], [], max(0.0, end - time.monotonic()))[0]:
                return f"not returned {timeout:g} s later"
            more = os.read(d.stdout.fileno(), 4096)
            if not more:
                return "D has ended"
            held[0] += more
        text, held[0] = held[0].split(b"\n", 1)
        text = text.decode().strip()
        text = text[len(word):].strip() if text.startswith(word) else text
        return re.sub(r"signal (\d+)", lambda m: kit.NAMES.get(int(m.group(1)), m.group(0)), text)

    def settled():
        """P's wait for T, asked for up to a second while there is nothing to report."""
        end, seen = time.monotonic() + 1, wait_now(t)
        while seen == "nothing to report" and time.monotonic() < end:
            time.sleep(0.005)
            seen = wait_now(t)
        return seen

    try:
        out = [f"D's PT_ATTACH: {line('attach')}", f"D's wait after it: {line('wait')}", f"P's wait for T while D holds it: {wait_now(t)}",
               f"the null signal from P: {kit.attempt(os.kill, t, 0)}", f"the list of P's children: {listed(t)}"]
        d.stdin.write(b"go on\n")
        out.append(f"D's PT_CONTINUE: {line('continue')}")
        t_go.open()
        note = kq.control(None, 1, 0.5)
        out += [f"P's exit watch within 0.5 s of T's exit: {'the note' if note else 'no note'}", f"P's wait then: {wait_now(t)}"]
        d.stdin.write(b"wait\n")
        out.append(f"D's wait: {line('lastwait')}")
        if note:
            out.append("P's exit watch after D's wait, D still there: it had given the note before")
        else:
            note = kq.control(None, 1, 1.0)
            out.append(f"P's exit watch after D's wait, D still there: {'the note' if note else 'no note within 1 s'}")
        out.append(f"P's wait for T after D's wait, D still there: {settled()}")
        d.stdin.write(b"end\n")
        out.append(f"D is told to end: {kit._wait(d.pid, 3.0) or 'not ended 3 s later'}")
        late = None if note else kq.control(None, 1, 1.0)
        out.append("P's exit watch after D's end: " + ("it had given the note before" if note else "the note" if late else "no note within 1 s"))
        out += [f"P's wait for T after D's end: {settled()}", f"P's wait for T once more: {wait_now(t)}"]
        return out
    finally:
        kq.close()
        kill_ours(t, d.pid)
        kit._wait(d.pid, 2.0)
        kit._wait(t, 1.0)
        d.stdin.close(), d.stdout.close()


def listed(pid):
    if SYS != "Darwin":
        return "not asked on this system"
    buf = (ctypes.c_int * 4096)()
    n = libc.proc_listpids(PROC_PPID_ONLY, os.getpid(), buf, ctypes.sizeof(buf))
    return "not given" if n <= 0 else ("lists T" if pid in buf[:n // 4] else "does not list T")


kit.main("traced", [("plain", lambda: case(False)), ("trace-me", lambda: case(True)), ("exec-detach", lambda: case(True, "detach")),
                    ("exec-continue", lambda: case(True, "continue")), ("stop-detach-signal", stop_case(True, False)), ("stop-detach-zero", stop_case(False, False)),
                    ("stop-kill", stop_case(True, True)), ("attach", attach)])
