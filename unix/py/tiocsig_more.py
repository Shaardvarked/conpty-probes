#!/usr/bin/env python3
"""TIOCSIG on the master, signal by signal, and what it answers where the terminal has nobody to signal.

  python3 -I tiocsig_more.py RUNS [case ...]

The top process holds the master, non-blocking, and no slave descriptor; every call it makes is on the master.
L leads a session with the slave as its controlling terminal. F and B are L's children, each in a group of its
own; F's group is the terminal's foreground group. L, F and B hold the slave, and each has handlers that record
SIGINT, SIGQUIT, SIGTSTP, SIGHUP, SIGWINCH, SIGCONT, SIGTERM, SIGUSR1, SIGUSR2 and, where the system has it,
SIGINFO, unless a case says otherwise. "recorded" names the signals the three recorded in the 0.3 s after a call.
TIOCSIG's number is each system's own; OpenBSD's takes a pointer to the signal's number, the others the number.

each-signal     TIOCSIG with each of those signals, one after the other; then with the number 0 and with a number
                above every signal's (the system's NSIG); then with SIGKILL, and what L's wait gives for F and B
                (no "recorded" for SIGKILL, which no handler sees).
tstp-default    F has put SIGTSTP back to its default. TIOCSIG SIGTSTP; what L's waitpid for F with WUNTRACED and
                WNOHANG gives 0.3 s later; then the top process sends F SIGCONT with kill.
isig-clear      F has cleared ISIG in the terminal's settings. TIOCSIG SIGINT.
no-foreground   the top process kills F (SIGKILL, with kill) and L reaps it (waited for up to 3 s): the foreground
                group has no member. tcgetpgrp on the master; TIOCSIG SIGINT, SIGQUIT and SIGTSTP; then kill to
                the group tcgetpgrp named (kill with its number negated), with SIGTERM, SIGHUP and SIGINT.
leader-exited   L exits and the top process reaps it; F and B live and hold the slave. 0.3 s later tcgetpgrp on
                the master, TIOCSIG SIGINT, and kill with SIGTERM to the group tcgetpgrp named.
nobody          L, F and B exit, so no process holds the slave. 0.3 s later tcgetpgrp on the master, TIOCSIG SIGINT
                (no "recorded": nobody is there to record), and kill with SIGTERM to the group tcgetpgrp named.

kill to the group is not asked where tcgetpgrp gave no positive number, or gave this process's own group.
"""
import fcntl
import os
import signal
import struct
import sys
import termios
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

SYS = os.uname().sysname
# each system's own value (sys/ttycom.h; Linux: asm-generic/ioctls.h)
TIOCSIG = {"Darwin": 0x2000745F, "FreeBSD": 0x2004745F, "NetBSD": 0x2000745F, "DragonFly": 0x2000745F, "OpenBSD": 0x8004745F, "Linux": 0x40045436}.get(SYS)
SENT = [getattr(signal, n) for n in ("SIGINT", "SIGQUIT", "SIGTSTP", "SIGHUP", "SIGWINCH", "SIGCONT", "SIGTERM", "SIGUSR1", "SIGUSR2", "SIGINFO") if hasattr(signal, n)]
LATE = "has not answered after 3 s"


def tiocsig(fd, sig):
    if TIOCSIG is None:
        return "not asked on this system"
    try:
        fcntl.ioctl(fd, TIOCSIG, struct.pack("i", int(sig)) if SYS == "OpenBSD" else int(sig))
        return "ok"
    except OSError as e:
        return kit.en(e.errno)


class Session:
    def __init__(self):
        self.log = kit.Log()
        self.master, slave = os.openpty()
        pipes = {w: os.pipe() for w in "LFB"}
        self.cmd = {w: p[1] for w, p in pipes.items()}
        self.leader = os.fork()
        if self.leader == 0:
            try:
                os.close(self.master)
                self._leader(slave, pipes)
            finally:
                os._exit(9)
        os.close(slave)
        for p in pipes.values():
            os.close(p[0])
        kit.nonblocking(self.master)
        end = time.monotonic() + 5
        while time.monotonic() < end and sum(1 for _, _, x in self.log.read(0.02) if x == "ready") < 3:
            pass
        self.pid = {w: int(x[4:]) for _, w, x in self.log.read(0) if x.startswith("pid ")}
        self.there = {"L": self.leader, **self.pid}  # the processes not yet known to be gone: the end signals these alone
        if len(self.pid) < 3:
            self.end()
            raise RuntimeError("the session's three processes did not start")

    # ---- in the session's processes

    def _leader(self, slave, pipes):
        for p in pipes.values():                     # the top process alone writes to them
            os.close(p[1])
        kit.take_terminal(slave)
        self.kids = {}
        for who in "FB":
            gate = kit.Gate()
            pid = os.fork()
            if pid == 0:
                os.setpgid(0, 0)
                for other, p in pipes.items():
                    if other != who:
                        os.close(p[0])
                self._serve(who, slave, pipes[who][0], gate)
            gate.wait(5)
            self.kids[pid] = who
        signal.signal(signal.SIGCHLD, lambda n, f: self._reaped())
        os.tcsetpgrp(slave, next(p for p, w in self.kids.items() if w == "F"))
        self._serve("L", slave, pipes["L"][0], None)

    def _reaped(self):
        try:
            while True:
                pid, st = os.waitpid(-1, os.WNOHANG)
                if not pid:
                    return
                self.log.put("L", f"reaped {self.kids.get(pid, 'another process')}: {kit.status(st)}")
        except ChildProcessError:
            pass

    def _serve(self, who, slave, cmd, gate):
        self.log.catch(who, *SENT)
        self.log.put(who, f"pid {os.getpid()}")
        if gate:
            gate.open()
        self.log.put(who, "ready")
        while True:
            c = os.read(cmd, 1)
            if not c or c == b"x":
                os._exit(0)
            try:
                text = self._act(who, c.decode(), slave)
            except OSError as e:
                text = kit.en(e.errno)
            self.log.put(who, f"did {c.decode()} {text}")

    def _act(self, who, c, slave):
        if c == "d":                                 # SIGTSTP back to its default
            signal.signal(signal.SIGTSTP, signal.SIG_DFL)
            return "ok"
        if c == "i":                                 # ISIG cleared
            a = termios.tcgetattr(slave)
            a[3] &= ~termios.ISIG
            termios.tcsetattr(slave, termios.TCSANOW, a)
            return "ok"
        if c == "w":                                 # L: what a wait for F gives now, stops included
            f = next(p for p, w in self.kids.items() if w == "F")
            try:
                pid, st = os.waitpid(f, os.WNOHANG | os.WUNTRACED)
            except ChildProcessError:
                return "ECHILD"
            return kit.status(st) if pid else "nothing to report"
        return f"unknown letter {c}"

    # ---- in the top process

    def ask(self, who, letter):
        """Tells one process to do one thing and gives its answer."""
        t0 = time.monotonic()
        os.write(self.cmd[who], letter.encode())
        while time.monotonic() - t0 < 3:
            for t, w, x in self.log.read(0.02):
                if t >= t0 and w == who and x.startswith(f"did {letter} "):
                    return x[len(f"did {letter} "):]
        return LATE

    def send(self, sig):
        """TIOCSIG on the master, and what the session's processes recorded in the 0.3 s after it."""
        t0 = time.monotonic()
        r = tiocsig(self.master, sig)
        kit.pause(0.3)
        return r, kit.got(self.log.read(0.05), since=t0)

    def reaped(self, who, since):
        """What L's SIGCHLD handler said of its child since a moment, or that it said nothing."""
        for t, w, x in self.log.read(0.05):
            if t >= since and w == "L" and x.startswith(f"reaped {who}: "):
                self.there.pop(who, None)
                return x[len(f"reaped {who}: "):]
        return "L has reaped nothing"

    def reap_leader(self):
        text = kit.reap(self.leader)
        self.there.pop("L", None)
        return text

    def group(self):
        """tcgetpgrp on the master, as whose group it is; the number is kept for kill_group."""
        self.number = None
        try:
            g = os.tcgetpgrp(self.master)
        except OSError as e:
            return kit.en(e.errno)
        self.number = g
        return {self.pid["L"]: "L's group", self.pid["F"]: "F's group", self.pid["B"]: "B's group"}.get(g, f"the number {g}")

    def kill_group(self, sig, record=True):
        """kill(-g, sig) for the group number the last tcgetpgrp gave, and what was recorded in the 0.3 s after it."""
        g = getattr(self, "number", None)
        if g is None or g <= 1 or g == os.getpgrp():
            return f"not asked, tcgetpgrp gave {g if g is not None else 'no number'}"
        t0 = time.monotonic()
        try:
            os.kill(-g, sig)
            r = "ok"
        except OSError as e:
            r = kit.en(e.errno)
        kit.pause(0.3)
        return f"{r}, recorded: {kit.got(self.log.read(0.05), since=t0)}" if record else r

    def gone(self, who, timeout=2.0):
        """Waits until a process that is not the top process's child is there no more."""
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            try:
                os.kill(self.pid[who], 0)
            except ProcessLookupError:
                self.there.pop(who, None)
                return True
            except PermissionError:
                pass
            time.sleep(0.01)
        return False

    def end(self):
        there = getattr(self, "there", {"L": self.leader})
        for pid in there.values():
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        for fd in [self.master] + list(self.cmd.values()):     # the master first: an exit that waits for the terminal ends at its close
            try:
                os.close(fd)
            except OSError:
                pass
        if "L" in there:
            kit.reap(self.leader)
        self.log.close()


def case(f):
    def run():
        s = Session()
        try:
            return f(s)
        finally:
            s.end()
    return run


def each_signal(s):
    out = []
    for sig in SENT:
        r, who = s.send(sig)
        out.append(f"TIOCSIG {kit.NAMES[int(sig)]}: {r}, recorded: {who}")
    r, who = s.send(0)
    out.append(f"TIOCSIG with the number 0: {r}, recorded: {who}")
    r, who = s.send(signal.NSIG)
    out.append(f"TIOCSIG with a number above every signal's: {r}, recorded: {who}")
    t0 = time.monotonic()
    r, _ = s.send(signal.SIGKILL)
    out.append(f"TIOCSIG SIGKILL: {r}")
    out.append(f"F after TIOCSIG SIGKILL, as L's wait gives it: {s.reaped('F', t0)}")
    out.append(f"B after it: {s.reaped('B', t0)}")
    return out


def tstp_default(s):
    out = [f"F puts SIGTSTP back to its default: {s.ask('F', 'd')}"]
    r, who = s.send(signal.SIGTSTP)
    out.append(f"TIOCSIG SIGTSTP: {r}, recorded: {who}")
    out.append(f"L's waitpid for F with WUNTRACED: {s.ask('L', 'w')}")
    t0 = time.monotonic()
    out.append(f"the top process's SIGCONT to F: {kit.attempt(os.kill, s.pid['F'], signal.SIGCONT)}")
    kit.pause(0.3)
    out.append(f"recorded after it: {kit.got(s.log.read(0.05), since=t0)}")
    return out


def isig_clear(s):
    out = [f"F clears ISIG: {s.ask('F', 'i')}"]
    r, who = s.send(signal.SIGINT)
    out.append(f"TIOCSIG SIGINT: {r}, recorded: {who}")
    return out


def no_foreground(s):
    t0 = time.monotonic()
    out = [f"the top process's SIGKILL to F: {kit.attempt(os.kill, s.pid['F'], signal.SIGKILL)}"]
    end = time.monotonic() + 3
    while s.reaped("F", t0) == "L has reaped nothing" and time.monotonic() < end:
        pass
    out.append(f"F, as L's wait gives it: {s.reaped('F', t0)}")
    out.append(f"tcgetpgrp on the master: {s.group()}")
    for sig in (signal.SIGINT, signal.SIGQUIT, signal.SIGTSTP):
        r, who = s.send(sig)
        out.append(f"TIOCSIG {kit.NAMES[int(sig)]}: {r}, recorded: {who}")
    for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
        out.append(f"kill to that group with {kit.NAMES[int(sig)]}: {s.kill_group(sig)}")
    return out


def leader_exited(s):
    t0 = time.monotonic()
    os.write(s.cmd["L"], b"x")
    out = [f"L: {s.reap_leader()}"]
    kit.pause(0.3)
    out.append(f"recorded from L's exit to 0.3 s after it: {kit.got(s.log.read(0.05), since=t0)}")
    out.append(f"tcgetpgrp on the master: {s.group()}")
    r, who = s.send(signal.SIGINT)
    out.append(f"TIOCSIG SIGINT: {r}, recorded: {who}")
    out.append(f"kill to that group with SIGTERM: {s.kill_group(signal.SIGTERM)}")
    return out


def nobody(s):
    for w in "FBL":
        os.write(s.cmd[w], b"x")
    out = [f"L: {s.reap_leader()}"]
    out.append("F and B: " + ("gone" if s.gone("F") and s.gone("B") else "still there 2 s later"))
    kit.pause(0.3)
    out.append(f"tcgetpgrp on the master: {s.group()}")
    r, _ = s.send(signal.SIGINT)
    out.append(f"TIOCSIG SIGINT: {r}")
    out.append(f"kill to that group with SIGTERM: {s.kill_group(signal.SIGTERM, record=False)}")
    return out


CASES = [("each-signal", case(each_signal)), ("tstp-default", case(tstp_default)), ("isig-clear", case(isig_clear)),
         ("no-foreground", case(no_foreground)), ("leader-exited", case(leader_exited)), ("nobody", case(nobody))]
kit.main("tiocsig_more", CASES)
