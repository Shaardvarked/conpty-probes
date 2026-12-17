#!/usr/bin/env python3
"""A process group loses its last member whose parent is in another group of the same session. Is the group sent
SIGHUP and SIGCONT? No terminal is involved.

  python3 -I orphaned_group.py RUNS [case ...]

L leads a new session. M is the member the cases look at; it counts SIGHUP and SIGCONT unless the case says
otherwise. The top process stops M with SIGSTOP (and waits until ps shows it stopped) before the step that takes
the group's last such member away, and looks at M one second after that step.

ordinary              T, L's child, leads a group; M is T's child in that group. T exits and L reaps it.
ordinary-not-stopped  the same, but M is not stopped.
ordinary-default      as ordinary, but M has SIGHUP and SIGCONT at their default actions.
xsess-A-exits         A, L's child, leads a group; P is A's child in it and forks M (in the group); then P calls
                      setsid, so M's parent is in another session. A exits and L reaps it.
xsess-P-then-A        the same, but first P exits (A reaps it) and the top process looks at M a second later; then
                      A exits.
ordinary-ctty         as ordinary, but L's session has a controlling terminal: L takes the slave of a pty whose master
                      the top process holds (T's group is a background group); after the look, tcgetpgrp on the master.
ordinary-ctty-fg      the same, but L makes T's group the terminal's foreground group.
setpgid               K is L's child, in L's group; T, K's child, leads a group; M is T's child in that group. L
                      exits and is reaped, so K's parent is outside the session. Then, with M stopped, K moves
                      itself into T's group with setpgid: no member of the group has a parent in another group of
                      the session any more, and no process has exited. K and T count SIGHUP and SIGCONT too.

Each process says at its start which group and session it is in and who its parent is, as whose number each is.
Every process is told to exit at the end, and any that ps still shows is sent SIGKILL by its number.
"""
import fcntl
import os
import select
import signal
import sys
import termios

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

CASES = ["ordinary", "ordinary-not-stopped", "ordinary-default", "xsess-A-exits", "xsess-P-then-A", "setpgid", "ordinary-ctty", "ordinary-ctty-fg"]
TTY = {}                                              # the pty's two ends, in the ctty cases
BOTH = (signal.SIGHUP, signal.SIGCONT)


def serve(gate, log, who, kids):
    """Waits until the gate is opened, reaping children meanwhile and saying whom."""
    while True:
        r, _, _ = select.select([gate.r], [], [], 0.02)
        try:
            while True:
                p, _ = os.waitpid(-1, os.WNOHANG)
                if p <= 0:
                    break
                log.put(who, f"reaped {kids.get(p, 'another process')}")
        except ChildProcessError:
            pass
        if r:
            os.read(gate.r, 1)
            return


def where(names):
    """"in T's group, in L's session, its parent is T" for the calling process."""
    try:
        sess = f"in {names.get(os.getsid(0), 'another')} session"
    except OSError as e:
        sess = f"getsid(0) gives {kit.en(e.errno)}"
    return f"in {names.get(os.getpgrp(), 'another')} group, {sess}, its parent is {names.get(os.getppid(), 'another process').replace(chr(39) + 's', '')}"


def member(case, log, sig, names, done):
    if case == "ordinary-default":
        kit.unwatched(*BOTH)
    else:
        sig["M"].watch(*BOTH)
    log.put("M", f"pid {os.getpid()}")
    log.put("M", "start " + where(names))
    done.wait(120)
    os._exit(0)


def session(case, log, sig, cmd, done):
    """L and everything below it."""
    os.setsid()
    if "slave" in TTY:
        os.close(TTY["master"])
        fcntl.ioctl(TTY["slave"], termios.TIOCSCTTY, 0)
    kit.unwatched()
    names = {os.getpid(): "L's"}
    log.put("L", f"pid {os.getpid()}")
    if case == "setpgid":
        k = os.fork()
        if k == 0:
            names[os.getpid()] = "K's"
            sig["K"].watch(*BOTH)
            t = os.fork()
            if t == 0:
                os.setpgid(0, 0)
                names[os.getpid()] = "T's"
                sig["T"].watch(*BOTH)
                m = os.fork()
                if m == 0:
                    member(case, log, sig, names, done)
                log.put("T", f"pid {os.getpid()}")
                serve(cmd["T"], log, "T", {m: "M"})
                os._exit(0)
            os.setpgid(t, t)
            log.put("K", f"pid {os.getpid()}")
            serve(cmd["K"], log, "K", {t: "T"})
            log.put("K", "before setpgid, its parent is L: " + ("yes" if os.getppid() in names and names[os.getppid()] == "L's" else "no"))
            log.put("K", "setpgid " + kit.attempt(os.setpgid, 0, t))
            log.put("K", "after " + where({**names, t: "T's"}))
            serve(cmd["K2"], log, "K", {t: "T"})
            os._exit(0)
        serve(cmd["L"], log, "L", {k: "K"})
        os._exit(0)
    xname = "T" if case.startswith("ordinary") else "A"
    x = os.fork()
    if x == 0:
        os.setpgid(0, 0)
        kit.unwatched()
        names[os.getpid()] = f"{xname}'s"
        log.put(xname, f"pid {os.getpid()}")
        if xname == "T":
            m = os.fork()
            if m == 0:
                member(case, log, sig, names, done)
            serve(cmd["X"], log, xname, {m: "M"})
            os._exit(0)
        p = os.fork()
        if p == 0:
            names[os.getpid()] = "P's"
            m = os.fork()
            if m == 0:
                member(case, log, sig, names, done)
            log.put("P", f"pid {os.getpid()}")
            serve(cmd["P0"], log, "P", {m: "M"})           # until M has said where it is
            os.setsid()
            log.put("P", "setsid " + ("leads a session of its own" if os.getsid(0) == os.getpid() else "does not lead a session"))
            log.put("P", "getpgid " + kit.group_text(lambda: os.getpgid(m), {k: v + " group" for k, v in names.items()}))
            serve(cmd["P"], log, "P", {m: "M"})
            os._exit(0)
        serve(cmd["X"], log, xname, {p: "P"})
        os._exit(0)
    os.setpgid(x, x)
    if case == "ordinary-ctty-fg":
        os.tcsetpgrp(TTY["slave"], x)
    serve(cmd["L"], log, "L", {x: xname})
    os._exit(0)


def said(log, who, prefix, wait=5.0):
    """The rest of the first record of `who` that starts with prefix; waits up to `wait` seconds for it."""
    for _ in range(int(wait / 0.1)):
        for _, w, what in log.read(0.1):
            if w == who and what.startswith(prefix):
                return what[len(prefix):].strip()
    return None


def run(case):
    TTY.clear()
    if case.startswith("ordinary-ctty"):
        TTY["master"], TTY["slave"] = os.openpty()
    log = kit.Log()
    sig = {k: kit.Signals() for k in ("M", "K", "T")}
    cmd = {k: kit.Gate() for k in ("L", "X", "P0", "P", "K", "K2", "T")}
    done = kit.Gate()
    l = os.fork()
    if l == 0:
        try:
            session(case, log, sig, cmd, done)
        finally:
            os._exit(1)
    xname = "T" if case.startswith("ordinary") or case == "setpgid" else "A"
    roles = ["M", xname] + (["P"] if case.startswith("xsess") else []) + (["K"] if case == "setpgid" else [])
    pids = {k: said(log, k, "pid ") for k in roles}
    start = said(log, "M", "start ")

    def finish(items):
        done.open(4)
        for g in cmd.values():
            try:
                g.open()
            except OSError:
                pass
        kit.reap(l, 3.0)
        kit.pause(0.3)
        kit.end_all([int(v) for v in pids.values() if v and kit.ps_state(int(v)) != "gone"])
        for s in sig.values():
            s.close()
        log.close()
        for fd in TTY.values():
            os.close(fd)
        return items

    if start is None or not all(pids.values()):
        return finish(["the processes did not get ready"])
    m = int(pids["M"])
    items = [f"M at its start: {start}"]
    if case.startswith("xsess"):
        cmd["P0"].open()
        items.append(f"P after its setsid: {said(log, 'P', 'setsid ') or 'no answer'}")
        items.append(f"getpgid(M) from P after P's setsid: {said(log, 'P', 'getpgid ') or 'no answer'}")
    if case == "setpgid":
        cmd["L"].open()
        items.append(f"L's wait status: {kit.reap(l, 5.0)}")
        kit.pause(0.3)
        items += [f"handlers that ran in {k} from L's exit to 0.3 s after it: {sig[k].take()}" for k in ("M", "T", "K")]
    if case != "ordinary-not-stopped":
        os.kill(m, signal.SIGSTOP)
        for _ in range(100):
            if kit.ps_state(m).startswith("T"):
                break
            kit.pause(0.02)
        items.append(f"ps for M after the top process's SIGSTOP: {kit.ps_state(m)}")
    counted = case != "ordinary-default"
    if counted:
        sig["M"].take()

    def look(after):
        kit.pause(1.0)
        if counted:
            items.append(f"handlers that ran in M from {after} to 1 s after it: {sig['M'].take()}")
        items.append(f"ps for M 1 s after {after}: {kit.ps_state(m)}")
        items.append(f"pending signals of M 1 s after {after}: {kit.ps_pending(m)}")

    if case == "xsess-P-then-A":
        cmd["P"].open()
        items.append(f"A reaped P: {'yes' if said(log, 'A', 'reaped P', 3.0) is not None else 'not within 3 s'}")
        look("P's exit")
    if case == "setpgid":
        cmd["K"].open()
        items.append(f"K before its setpgid, its parent is L: {said(log, 'K', 'before setpgid, its parent is L: ') or 'no answer'}")
        items.append(f"K's setpgid into T's group: {said(log, 'K', 'setpgid ') or 'no answer'}")
        items.append(f"K after its setpgid: {said(log, 'K', 'after ') or 'no answer'}")
        look("K's setpgid")
        items += [f"handlers that ran in {k} from K's setpgid to 1 s after it: {sig[k].take()}" for k in ("T", "K")]
    else:
        cmd["X"].open()
        items.append(f"L reaped {xname}: {'yes' if said(log, 'L', f'reaped {xname}', 3.0) is not None else 'not within 3 s'}")
        look(f"{xname}'s exit")
        if "master" in TTY:
            try:
                g = os.tcgetpgrp(TTY["master"])
                items.append(f"tcgetpgrp on the master then: {'T' + chr(39) + 's group' if str(g) == pids.get('T') else 'L' + chr(39) + 's group' if g == l else 'another group'}")
            except OSError as e:
                items.append(f"tcgetpgrp on the master then: {kit.en(e.errno)}")
    return finish(items)


if __name__ == "__main__":
    kit.main("orphaned_group", [(c, lambda c=c: run(c)) for c in CASES])
