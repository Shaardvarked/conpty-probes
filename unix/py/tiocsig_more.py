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

more-signals    TIOCSIG with SIGTTIN, SIGTTOU, SIGPIPE, SIGABRT and the first real-time signal (SIGRTMIN, where the
                system has one), which the three record too; then SIGSTOP: L's waitpid for F with WUNTRACED, ps for
                F and for B, then the top process's SIGCONT to F's group.
stopped-group   the top process stops F's group (kill SIGSTOP to it); L's waitpid for F with WUNTRACED; TIOCSIG
                SIGINT twice and SIGQUIT once, F stopped; what F has pending, as ps shows it; then kill SIGCONT to F's
                group, and the signals F's handlers ran for after it, in the order the handlers began.
blocked         F blocks SIGINT, SIGQUIT, SIGTERM, SIGUSR1 and SIGUSR2; TIOCSIG SIGUSR2, SIGINT, SIGQUIT, SIGINT
                again, SIGTERM and SIGUSR1, in that order; what F has pending, as ps shows it; then F unblocks them,
                and the signals F's handlers ran for, in the order the handlers began.
blocked-taken   as blocked, but F does not unblock them: it takes them one at a time with sigwait while
                sigpending names any of them, so each is taken as the kernel gives it out, in the kernel's order,
                and a signal the kernel holds twice is taken twice.
ignored         F ignores SIGINT (SIG_IGN); TIOCSIG SIGINT; what F has pending, as ps shows it.
no-foreground-every
                as no-foreground, but then TIOCSIG with every signal from 1 to the system's NSIG less 1, and kill to
                the group tcgetpgrp named with each of them: the answers, by signal number; then whether L and B are
                still there.

kill to the group is not asked where tcgetpgrp gave no positive number, or gave this process's own group. "in the
order the handlers began" is from F's wakeup descriptor (signal.set_wakeup_fd), which the interpreter's own C
handler writes a signal's number to as it begins, so a signal whose handler ran twice is there twice. The
interpreter's handlers block no other signal while they run, so where the kernel delivers several signals at once
the handler of the one delivered last may begin first: that order is not the kernel's (blocked-taken gives the
kernel's). Several answers of one call (no-foreground-every) are joined with " / ".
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
MORE = [getattr(signal, n) for n in ("SIGTTIN", "SIGTTOU", "SIGPIPE", "SIGABRT", "SIGRTMIN") if hasattr(signal, n)]
HELD = {signal.SIGINT, signal.SIGQUIT, signal.SIGTERM, signal.SIGUSR1, signal.SIGUSR2}
LATE = "has not answered after 3 s"
RTMIN = getattr(signal, "SIGRTMIN", None)


def name(sig):
    """A signal's name; the first real-time signal is SIGRTMIN (kit.NAMES leaves it out)."""
    if RTMIN is not None and int(sig) == int(RTMIN):
        return "SIGRTMIN"
    return kit.NAMES.get(int(sig), str(int(sig)))


def catch(log, who, *sigs):
    """As kit.Log.catch, with SIGRTMIN named."""
    for s in sigs:
        signal.signal(s, lambda n, f, who=who: log.put(who, f"got {name(n)}"))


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
        self.order_r, self.order_w = os.pipe()           # F's wakeup descriptor: its signals in the order they arrived
        os.set_blocking(self.order_r, False)
        os.set_blocking(self.order_w, False)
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
        os.close(self.order_w)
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
        catch(self.log, who, *SENT, *MORE)
        if who == "F":
            signal.set_wakeup_fd(self.order_w, warn_on_full_buffer=False)
        else:
            os.close(self.order_w)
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
        if c == "k":                                 # the signals of HELD blocked
            signal.pthread_sigmask(signal.SIG_BLOCK, HELD)
            return "ok"
        if c == "u":                                 # and unblocked
            signal.pthread_sigmask(signal.SIG_UNBLOCK, HELD)
            return "ok"
        if c == "t":                                 # the blocked signals of HELD taken one at a time, as the kernel gives them out
            taken = []
            while len(taken) < 64 and signal.sigpending() & HELD:
                taken.append(name(signal.sigwait(HELD)))
            return ", ".join(taken) or "none"
        if c == "g":                                 # SIGINT ignored
            signal.signal(signal.SIGINT, signal.SIG_IGN)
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

    def arrived(self):
        """The signals F's interpreter took since the last call, in the order they arrived, repeats kept."""
        seen = b""
        while True:
            try:
                chunk = os.read(self.order_r, 4096)
            except BlockingIOError:
                break
            if not chunk:
                break
            seen += chunk
        return ", ".join(name(n) for n in seen) or "none"

    def end(self):
        there = getattr(self, "there", {"L": self.leader})
        for pid in there.values():
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        for fd in [self.master, self.order_r] + list(self.cmd.values()):     # the master first: an exit that waits for the terminal ends at its close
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
        out.append(f"TIOCSIG {name(sig)}: {r}, recorded: {who}")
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
        out.append(f"TIOCSIG {name(sig)}: {r}, recorded: {who}")
    for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
        out.append(f"kill to that group with {name(sig)}: {s.kill_group(sig)}")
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


def more_signals(s):
    out = []
    for sig in MORE:
        r, who = s.send(sig)
        out.append(f"TIOCSIG {name(sig)}: {r}, recorded: {who}")
    r, who = s.send(signal.SIGSTOP)
    out.append(f"TIOCSIG SIGSTOP: {r}, recorded: {who}")
    out.append(f"L's waitpid for F with WUNTRACED: {s.ask('L', 'w')}")
    out.append(f"ps for F and for B: {kit.ps_state(s.pid['F'])} and {kit.ps_state(s.pid['B'])}")
    t0 = time.monotonic()
    out.append(f"the top process's SIGCONT to F's group: {kit.attempt(os.kill, -s.pid['F'], signal.SIGCONT)}")
    kit.pause(0.3)
    out.append(f"recorded after it: {kit.got(s.log.read(0.05), since=t0)}")
    return out


def stopped_group(s):
    s.arrived()
    out = [f"the top process's SIGSTOP to F's group: {kit.attempt(os.kill, -s.pid['F'], signal.SIGSTOP)}"]
    kit.pause(0.3)
    out.append(f"L's waitpid for F with WUNTRACED: {s.ask('L', 'w')}")
    for sig in (signal.SIGINT, signal.SIGINT, signal.SIGQUIT):
        r, who = s.send(sig)
        out.append(f"TIOCSIG {name(sig)}, F stopped: {r}, recorded: {who}")
    out.append(f"ps for F then: {kit.ps_state(s.pid['F'])}, pending: {kit.ps_pending(s.pid['F'])}")
    t0 = time.monotonic()
    out.append(f"the top process's SIGCONT to F's group: {kit.attempt(os.kill, -s.pid['F'], signal.SIGCONT)}")
    kit.pause(0.3)
    out.append(f"recorded after it: {kit.got(s.log.read(0.05), since=t0)}")
    out.append(f"F's signals after it, in the order the handlers began: {s.arrived()}")
    return out


def blocked(s, take=False):
    out = [f"F blocks SIGINT, SIGQUIT, SIGTERM, SIGUSR1 and SIGUSR2: {s.ask('F', 'k')}"]
    s.arrived()
    for sig in (signal.SIGUSR2, signal.SIGINT, signal.SIGQUIT, signal.SIGINT, signal.SIGTERM, signal.SIGUSR1):
        r, who = s.send(sig)
        out.append(f"TIOCSIG {name(sig)}, F blocking it: {r}, recorded: {who}")
    out.append(f"what F has pending, as ps shows it: {kit.ps_pending(s.pid['F'])}")
    if take:
        out.append(f"F takes them with sigwait, in the order the kernel gives them out: {s.ask('F', 't')}")
        kit.pause(0.3)
        out.append(f"what F has pending then, as ps shows it: {kit.ps_pending(s.pid['F'])}")
        out.append(f"handlers that ran in F meanwhile: {s.arrived()}")
        return out
    t0 = time.monotonic()
    out.append(f"F unblocks them: {s.ask('F', 'u')}")
    kit.pause(0.3)
    out.append(f"recorded after it: {kit.got(s.log.read(0.05), since=t0)}")
    out.append(f"F's signals after it, in the order the handlers began: {s.arrived()}")
    return out


def ignored(s):
    out = [f"F ignores SIGINT: {s.ask('F', 'g')}"]
    r, who = s.send(signal.SIGINT)
    out.append(f"TIOCSIG SIGINT: {r}, recorded: {who}")
    out.append(f"what F has pending, as ps shows it: {kit.ps_pending(s.pid['F'])}")
    return out


def spans(answers):
    """{signal number: answer} as "ok: 1-31, 34-64 / EINVAL: 32-33"."""
    by = {}
    for n in sorted(answers):
        by.setdefault(answers[n], []).append(n)
    parts = []
    for text, nums in by.items():
        runs, start = [], nums[0]
        for a, b in zip(nums, nums[1:] + [None]):
            if b != a + 1:
                runs.append(f"{start}" if start == a else f"{start}-{a}")
                start = b
        parts.append(f"{text}: {', '.join(runs)}")
    return " / ".join(parts)


def no_foreground_every(s):
    out = no_foreground(s)
    t0 = time.monotonic()
    out.append(f"TIOCSIG with each signal from 1 to {signal.NSIG - 1}: " + spans({n: tiocsig(s.master, n) for n in range(1, signal.NSIG)}))
    g = getattr(s, "number", None)
    if g is None or g <= 1 or g == os.getpgrp():
        out.append(f"kill to that group with each signal: not asked, tcgetpgrp gave {g if g is not None else 'no number'}")
    else:
        out.append(f"kill to that group with each signal from 1 to {signal.NSIG - 1}: " + spans({n: kit.attempt(os.kill, -g, n) for n in range(1, signal.NSIG)}))
    kit.pause(0.3)
    out.append(f"recorded after them: {kit.got(s.log.read(0.05), since=t0)}")
    out.append(f"ps for L and for B then: {kit.ps_state(s.pid['L'])} and {kit.ps_state(s.pid['B'])}")
    return out


CASES = [("each-signal", case(each_signal)), ("tstp-default", case(tstp_default)), ("isig-clear", case(isig_clear)),
         ("no-foreground", case(no_foreground)), ("leader-exited", case(leader_exited)), ("nobody", case(nobody)),
         ("more-signals", case(more_signals)), ("stopped-group", case(stopped_group)), ("blocked", case(blocked)),
         ("blocked-taken", case(lambda s: blocked(s, take=True))), ("ignored", case(ignored)),
         ("no-foreground-every", case(no_foreground_every))]
kit.main("tiocsig_more", CASES)
