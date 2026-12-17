#!/usr/bin/env python3
"""What the master's side of a pseudo-terminal does to a session, and what a session's processes then see.

  python3 -I tty_master.py RUNS [case ...]

The top process holds the master and no slave descriptor. L leads a session with the slave as its controlling
terminal. Where a case has them, F and B are L's children, each in a group of its own; F's group is the terminal's
foreground group. L, F and B record SIGHUP, SIGCONT, SIGINT, SIGWINCH, SIGTERM, SIGQUIT and SIGTSTP, and do one
call when the top process asks.

signals             TIOCSIG on the master, and a new window size set on the master and on the slave. The terminal
                    has NOFLSH clear, as a new terminal has.
tiocsig-queues      F has cleared ECHO. 10 bytes of output and a 4-byte line of input are unread; TIOCSIG SIGINT on
                    the master; what is left of the two. Then the same with TIOCSIG SIGWINCH. Then F sets NOFLSH, the
                    two are filled again, and TIOCSIG SIGINT.
queues-other-ways   as tiocsig-queues, for three other ways of reaching the foreground group, NOFLSH clear: a new
                    window size set on the master, SIGINT sent to F's group with kill by the top process, and the
                    INTR character (byte 3) written to the master. Then F sets NOFLSH and the INTR character is
                    written again.
leader-killed       L is killed by SIGKILL
clocal-set          the terminal has CLOCAL set; the top process closes the master; L, F, B and D live. D, a fourth
                    process of the session in a group of its own, opens /dev/tty before and after; then L exits.
clocal-clear        the same with CLOCAL clear
clocal-set-first-open, clocal-clear-first-open
                    the same two, but D's open after the master's close is the first open of /dev/tty that any
                    process of the session makes
clocal-set-first-open-nonblocking, clocal-clear-first-open-nonblocking
                    the same two, D's open made with O_NONBLOCK
clocal-clear-first-open-b-before
                    as clocal-clear-first-open, but B has opened and closed /dev/tty before the master's close; D's
                    open after it is D's first
open-ctty           a process that has just called setsid opens the slave by its path, without O_NOCTTY, and then
                    opens /dev/tty; no process has the terminal for its controlling terminal before
open-ctty-noctty    the same, the first open with O_NOCTTY
revoke-live         a process of its own, which holds no descriptor of the pair, calls revoke on the slave's path
                    while L, F, B and D live and nothing is unread. Where revoke does not succeed the case ends there.
input-full-cooked   F does not read; the top process writes "a" to the master, 256 bytes a write, until a write is
                    refused or 65,536 bytes are taken, and reads nothing meanwhile; then it reads the master until
                    nothing is left (a read that finds nothing is followed by a poll of up to 0.2 s, and the reading
                    goes on if the master becomes readable). ECHO is set, as on a new terminal.
input-full-cooked-noecho
                    the same after F has cleared ECHO
input-full-cooked-drained
                    as input-full-cooked, but the top process reads the master empty after every write
input-full-raw      as input-full-cooked after F has put the terminal into raw mode (cfmakeraw)
pair                a pair made with posix_openpt, grantpt and unlockpt: whether the caller is root, the slave's mode
                    and owner, an open of the slave before grantpt, and one after grantpt and before unlockpt,
                    posix_openpt with O_CLOEXEC, and the slave's path after the master's close
master-pgrp         tcgetpgrp on the master, stage by stage
outq                TIOCOUTQ and FIONREAD with 10 bytes of output unread
slave-close-*       L, alone, closes its slave descriptor, the only one there is: unread (after writing 10 bytes that
                    nobody reads), unread-nonblocking (the same, the descriptor non-blocking), read (the top process
                    reads the master 0.2 s after the close began), empty (nothing written). Where the close has not
                    returned 3 s after it began, the top process reads the master once and then waits up to 3 s for
                    the close to return before it reads again.
exit-alone-*        L, alone, writes 10 bytes that nobody reads and exits; its slave descriptor is the only one:
                    blocking, nonblocking. Where L cannot be reaped 3 s after its exit began, the top process reads
                    the master once and then waits up to 3 s for L before it reads again.
exit-wait-*         L writes 10 bytes that nobody reads and exits, while B holds the slave too. 0.4 s later the top
                    process does one thing and then waits 2 s for L, counted from the moment that thing was done (a
                    call's own time is given with its result): none (nothing), kill (SIGKILL to L), read (reads the
                    master), close (closes the master), flush-in, flush-out (tcflush on the master, called by a
                    process of its own that holds a copy of the master) or revoke (revoke on the slave's path, called
                    by a process of its own that holds no descriptor of the pair); nonblocking is none with the slave
                    descriptor non-blocking; long is none with a wait of 10 s

The top process holds the only master in every case but the two flushes, and makes no call on the slave's path
itself: a call that does not return there would leave nobody to read or close the master.

A count of unread bytes taken right after bytes were written (TIOCOUTQ and FIONREAD, "before") is taken once poll has
seen the bytes (POLLIN on the descriptor that would read them, up to 1 s): Linux moves written bytes to the other
side's queue in a worker of its own, after the write has returned. A process of the session that has not answered
a call 3 s after it was asked is asked nothing more in that case.

The slave descriptor that L, F, B and D hold is blocking in slave-close-unread, slave-close-read, slave-close-empty,
exit-alone-blocking and every exit-wait case but exit-wait-nonblocking; in every other case it is non-blocking. An
open of /dev/tty is a blocking open (no O_NONBLOCK) unless the case says otherwise; its item gives the time the
call took.
"""
import ctypes
import fcntl
import os
import select
import signal
import struct
import sys
import termios
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

SYS = os.uname().sysname
# each system's own value (sys/ttycom.h; Linux: asm-generic/ioctls.h); OpenBSD's takes a pointer to the signal's number, the others the number
TIOCSIG = {"Darwin": 0x2000745F, "FreeBSD": 0x2004745F, "NetBSD": 0x2000745F, "DragonFly": 0x2000745F, "OpenBSD": 0x8004745F, "Linux": 0x40045436}.get(SYS)
CAUGHT = (signal.SIGHUP, signal.SIGCONT, signal.SIGINT, signal.SIGWINCH, signal.SIGTERM, signal.SIGQUIT, signal.SIGTSTP)


def count(fd, request):
    """An ioctl that gives a count of bytes."""
    try:
        return str(struct.unpack("i", fcntl.ioctl(fd, request, b"\0\0\0\0"))[0])
    except OSError as e:
        return kit.en(e.errno)


def rd(fd):
    try:
        b = os.read(fd, 1024)
        return f"{len(b)} byte(s)" if b else "end of file"
    except OSError as e:
        return kit.en(e.errno)


def ok(f, *a):
    """"ok" or the errno's name, whatever the call returns."""
    try:
        f(*a)
        return "ok"
    except OSError as e:
        return kit.en(e.errno)


def tiocsig(fd, sig):
    return ok(fcntl.ioctl, fd, TIOCSIG, struct.pack("i", int(sig)) if SYS == "OpenBSD" else int(sig))


def size(fd, rows, cols):
    return ok(fcntl.ioctl, fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))


LIBC = ctypes.CDLL(None, use_errno=True)


def raw_open(path, flags):
    """open(2) as the system gives it: a call that a signal interrupts returns EINTR and is not made again."""
    ctypes.set_errno(0)
    fd = LIBC.open(path.encode(), flags)
    return fd, (None if fd >= 0 else kit.en(ctypes.get_errno()))


def revoke(path):
    if not hasattr(LIBC, "revoke"):
        return "this system's C library has no revoke"
    ctypes.set_errno(0)
    return "ok" if LIBC.revoke(path.encode()) == 0 else kit.en(ctypes.get_errno())


class Session:
    def __init__(self, members="FB", clocal=None, foreground=True, nonblocking=True):
        self.log = kit.Log()
        self.master, slave = os.openpty()
        self.name = os.ttyname(slave)
        self.members = "L" + members
        pipes = {w: os.pipe() for w in self.members}
        self.cmd = {w: p[1] for w, p in pipes.items()}
        self.leader = os.fork()
        if self.leader == 0:
            try:
                os.close(self.master)
                self._leader(slave, members, pipes, clocal, foreground, nonblocking)
            finally:
                os._exit(9)
        os.close(slave)
        for p in pipes.values():
            os.close(p[0])
        kit.nonblocking(self.master)
        end = time.monotonic() + 5
        while time.monotonic() < end and sum(1 for _, _, x in self.log.read(0.02) if x == "ready") < len(self.members):
            pass
        self.pid = {w: int(x[4:]) for _, w, x in self.log.read(0) if x.startswith("pid ")}
        self.stuck = set()

    # ---- in the session's processes

    def _leader(self, slave, members, pipes, clocal, foreground, nonblocking):
        for p in pipes.values():                     # the top process alone writes to them: its close is then their end
            os.close(p[1])
        kit.take_terminal(slave)
        if clocal is not None:
            a = termios.tcgetattr(slave)
            a[2] = (a[2] | termios.CLOCAL) if clocal else (a[2] & ~termios.CLOCAL)
            termios.tcsetattr(slave, termios.TCSANOW, a)
        if nonblocking:
            kit.nonblocking(slave)
        kids = {}
        for who in members:
            gate = kit.Gate()
            pid = os.fork()
            if pid == 0:
                os.setpgid(0, 0)
                for other, p in pipes.items():
                    if other != who:
                        os.close(p[0])
                self._serve(who, {"slave": slave}, pipes[who][0], gate)
            gate.wait(5)
            kids[who] = pid
        signal.signal(signal.SIGCHLD, lambda n, f: self._reaped())
        state = {"slave": slave, "kids": kids}
        if foreground and "F" in kids:
            os.tcsetpgrp(slave, kids["F"])
        self._serve("L", state, pipes["L"][0], None)

    def _reaped(self):
        try:
            while True:
                pid = os.waitpid(-1, os.WNOHANG)[0]
                if not pid:
                    return
                self.log.put("L", f"reaped {pid}")
        except ChildProcessError:
            pass

    def _serve(self, who, state, cmd, gate):
        self.log.catch(who, *CAUGHT)
        self.log.put(who, f"pid {os.getpid()}")
        if gate:
            gate.open()
        self.log.put(who, "ready")
        while True:
            c = os.read(cmd, 1)
            if not c:
                os._exit(0)
            self._act(who, c.decode(), state)

    def _act(self, who, c, state):
        log, slave = self.log, state["slave"]
        if c == "x":
            os._exit(0)
        if c == "w":
            r = kit.attempt(os.write, slave, b"0123456789")
        elif c == "r":
            r = rd(slave)
        elif c == "q":
            r = count(slave, termios.TIOCOUTQ)
        elif c == "g":
            r = kit.attempt(os.tcgetpgrp, slave)
        elif c in "tT":
            t0 = time.monotonic()
            fd, r = raw_open("/dev/tty", os.O_RDWR | os.O_NOCTTY | (os.O_NONBLOCK if c == "T" else 0))
            took = time.monotonic() - t0
            if fd >= 0:
                os.close(fd)
            r = f"{r or 'ok'}, in {took:.3f} s"
        elif c == "i":
            r = count(slave, termios.FIONREAD)
        elif c == "I":                                # FIONREAD once poll has seen the bytes (up to 1 s)
            settle(slave)
            r = count(slave, termios.FIONREAD)
        elif c in "EN":
            a = termios.tcgetattr(slave)
            a[3] = (a[3] & ~termios.ECHO) if c == "E" else (a[3] | termios.NOFLSH)
            r = ok(termios.tcsetattr, slave, termios.TCSANOW, a)
        elif c == "c":
            t0 = time.monotonic()
            r = kit.attempt(os.close, slave)
            r = f"{r}, in {time.monotonic() - t0:.3f} s"
        elif c in "oO":
            try:
                state["slave"] = os.open(self.name, os.O_RDWR | (os.O_NOCTTY if c == "o" else 0))
                r = "ok"
            except OSError as e:
                r = kit.en(e.errno)
        elif c == "f":
            r = kit.attempt(os.tcsetpgrp, slave, state["kids"]["F"])
        elif c == "z":
            r = size(slave, 31, 101)
        elif c == "R":
            a = termios.tcgetattr(slave)
            a[0] &= ~(termios.IGNBRK | termios.BRKINT | termios.PARMRK | termios.ISTRIP | termios.INLCR | termios.IGNCR | termios.ICRNL | termios.IXON)
            a[1] &= ~termios.OPOST
            a[3] &= ~(termios.ECHO | termios.ECHONL | termios.ICANON | termios.ISIG | termios.IEXTEN)
            r = ok(termios.tcsetattr, slave, termios.TCSANOW, a)
        else:
            r = "?"
        log.put(who, f"answer {r}")
        log.put(who, f"done {c}")

    # ---- in the top process

    def tell(self, who, c):
        """Starts one call in one of the session's processes; the time it was asked."""
        t0 = time.monotonic()
        os.write(self.cmd[who], c.encode())
        return t0

    def answer(self, who, c, t0, timeout=3.0):
        """The call's result, or None when it has not returned in time."""
        while True:
            mine = [x for t, w, x in self.log.read(0.02) if t >= t0 and w == who]
            if f"done {c}" in mine:
                return next(x[7:] for x in reversed(mine) if x.startswith("answer "))
            if time.monotonic() >= t0 + timeout:
                return None

    def ask(self, who, c, timeout=3.0):
        if who in self.stuck:
            return "not asked, it had not returned from an earlier call"
        r = self.answer(who, c, self.tell(who, c), timeout)
        if r is None:
            self.stuck.add(who)
        return r or f"not returned {timeout:g} s later"

    def reaped_by_l(self, who):
        """Whether L's record says it reaped that process."""
        return any(x == f"reaped {self.pid.get(who)}" for _, w, x in self.log.read(0.02) if w == "L")

    def got(self, since, wait=0.5):
        kit.pause(wait)
        return kit.got(self.log.read(0.05), since)

    def group(self, value):
        """A group number in words."""
        if not value.isdigit():
            return value
        names = {self.pid.get("L"): "L's group", self.pid.get("F"): "F's group", self.pid.get("B"): "B's group"}
        return names.get(int(value), f"the number {value}")

    def close_master(self):
        if self.master is not None:
            os.close(self.master)
            self.master = None

    def end(self):
        """The master and the command pipes are closed (a process that reads its pipe's end exits); then SIGKILL goes to
        the processes still there, and to no other: a number that was a process of the session may be another's by now.
        L is the top process's child: until it is reaped its number is its own. F, B and D are L's: each leads a group
        of its own, so a process with that number that does not lead a group with it is not theirs."""
        self.close_master()
        for fd in self.cmd.values():
            os.close(fd)
        kit.pause(0.1)
        for who, pid in self.pid.items():
            if who != "L" and not self.reaped_by_l(who):
                try:
                    if os.getpgid(pid) == pid:
                        os.kill(pid, signal.SIGKILL)
                except OSError:
                    pass
        last = None
        if child_there(self.leader):
            last = kit.reap(self.leader, 3.0)
        self.log.close()
        return last


def settle(fd, timeout=1.0):
    """Waits until poll sees the descriptor readable, for up to timeout seconds."""
    p = select.poll()
    p.register(fd, select.POLLIN)
    p.poll(int(timeout * 1000))


def child_there(pid):
    """Whether a child of this process has not been reaped yet (one that has exited and was not reaped is reaped here,
    and is then not there)."""
    try:
        return os.waitpid(pid, os.WNOHANG)[0] == 0
    except ChildProcessError:
        return False


def case(f, *args, **kwargs):
    """Runs f(session) and always ends the session."""
    def run():
        s = Session(*args, **kwargs)
        try:
            return f(s)
        finally:
            s.end()
    return run


def signals(s):
    out = []
    if TIOCSIG is None:
        out.append("TIOCSIG: not asked on this system")
    else:
        out.append(f"F writes 10 bytes: {s.ask('F', 'w')}")
        out.append(f"TIOCOUTQ on the master: {count(s.master, termios.TIOCOUTQ)}")
        for sig in (signal.SIGINT, signal.SIGHUP):
            t = time.monotonic()
            out.append(f"TIOCSIG {kit.NAMES[sig]} on the master: {tiocsig(s.master, sig)}")
            out.append(f"recorded {kit.NAMES[sig]}: {s.got(t, 0.3)}")
            if sig == signal.SIGINT:
                out += [f"TIOCOUTQ on the master after TIOCSIG SIGINT: {count(s.master, termios.TIOCOUTQ)}", f"the master reads after TIOCSIG SIGINT: {rd(s.master)}"]
    for label, f in (("a new size set on the master", lambda: size(s.master, 30, 100)), ("the same size set on the master again", lambda: size(s.master, 30, 100)),
                     ("a new size set on the slave by F", lambda: s.ask("F", "z"))):
        t = time.monotonic()
        out.append(f"{label}: {f()}, recorded SIGWINCH: {s.got(t, 0.3)}")
    return out


def tiocsig_queues(s):
    if TIOCSIG is None:
        return ["TIOCSIG: not asked on this system"]
    out = [f"F clears ECHO: {s.ask('F', 'E')}"]
    for sig, noflsh in ((signal.SIGINT, False), (signal.SIGWINCH, False), (signal.SIGINT, True)):
        name = kit.NAMES[sig]
        mode = f"{'NOFLSH set' if noflsh else 'NOFLSH clear'}, {name}"
        if noflsh:
            out.append(f"F sets NOFLSH: {s.ask('F', 'N')}")
        out += fill(s, mode)
        t = time.monotonic()
        out += [f"{mode}, TIOCSIG {name} on the master: {tiocsig(s.master, sig)}", f"{mode}, recorded {name}: {s.got(t, 0.3)}"] + emptied(s, mode)
    return out


def fill(s, mode):
    """10 bytes of output and a 4-byte line of input, unread, and the counts of both once poll has seen them."""
    out = [f"{mode}, F writes 10 bytes: {s.ask('F', 'w')}"]
    settle(s.master)
    out += [f"{mode}, the master's write of a 4-byte line: {kit.attempt(os.write, s.master, b'abc' + bytes([10]))}",
            f"{mode}, TIOCOUTQ on the master before: {count(s.master, termios.TIOCOUTQ)}", f"{mode}, FIONREAD on the master before: {count(s.master, termios.FIONREAD)}",
            f"{mode}, FIONREAD on the slave before, asked by F: {s.ask('F', 'I')}"]
    return out


def emptied(s, mode):
    """What is left of the two: the counts, then a read of each side."""
    return [f"{mode}, TIOCOUTQ on the master after: {count(s.master, termios.TIOCOUTQ)}", f"{mode}, FIONREAD on the master after: {count(s.master, termios.FIONREAD)}",
            f"{mode}, FIONREAD on the slave after: {s.ask('F', 'i')}", f"{mode}, the master reads: {rd(s.master)}", f"{mode}, F's read of the slave: {s.ask('F', 'r')}"]


def queues_other_ways(s):
    out = [f"F clears ECHO: {s.ask('F', 'E')}"]
    ways = [("window size", "a new window size set on the master", lambda: size(s.master, 31, 101), "SIGWINCH"),
            ("kill", "SIGINT sent to F's group with kill", lambda: ok(os.killpg, s.pid["F"], signal.SIGINT), "SIGINT"),
            ("INTR", "the master's write of the INTR character", lambda: kit.attempt(os.write, s.master, bytes([3])), "SIGINT"),
            ("INTR with NOFLSH set", "the master's write of the INTR character", lambda: kit.attempt(os.write, s.master, bytes([3])), "SIGINT")]
    for mode, what, act, name in ways:
        if mode == "INTR with NOFLSH set":
            out.append(f"F sets NOFLSH: {s.ask('F', 'N')}")
        out += fill(s, mode)
        t = time.monotonic()
        out += [f"{mode}, {what}: {act()}", f"{mode}, recorded {name}: {s.got(t, 0.3)}"] + emptied(s, mode)
    return out


def leader_killed(s):
    t = time.monotonic()
    os.kill(s.leader, signal.SIGKILL)
    out = [f"at L's kill: {s.got(t)}", f"L: {kit.reap(s.leader)}", f"tcgetpgrp on the master: {s.group(kit.attempt(os.tcgetpgrp, s.master))}"]
    out += [f"F's read of the slave: {s.ask('F', 'r')}", f"F's write: {s.ask('F', 'w')}", f"F's open of /dev/tty: {s.ask('F', 't')}", f"B's write: {s.ask('B', 'w')}"]
    return out


def clocal(s, prior=True, nonblock=False, other=False):
    out = [f"D's open of /dev/tty, the master open: {s.ask('D', 't')}"] if prior else []
    if other:
        out.append(f"B's open of /dev/tty, the master open: {s.ask('B', 't')}")
    t = time.monotonic()
    s.close_master()
    out.append(f"at the master's close: {s.got(t)}")
    out += [f"F's read of the slave: {s.ask('F', 'r')}", f"F's write: {s.ask('F', 'w')}", f"B's read of the slave: {s.ask('B', 'r')}", f"B's write: {s.ask('B', 'w')}",
            f"L's tcgetpgrp on the slave: {s.group(s.ask('L', 'g'))}"]
    c = "T" if nonblock else "t"
    asked = s.tell("D", c)
    first = s.answer("D", c, asked, 1.0)
    out.append(f"D's open of /dev/tty{' with O_NONBLOCK' if nonblock else ''}, the master closed: {first or 'not returned 1 s later'}")
    t = time.monotonic()
    os.write(s.cmd["L"], b"x")
    r = kit._wait(s.leader, 2.0)
    out.append(f"L then exits: {r}, in {time.monotonic() - t:.3f} s" if r else "L then exits: cannot be reaped 2 s later")
    out.append(f"at L's exit: {s.got(t, 0.3)}")
    if first is None:
        late = s.answer('D', c, asked, 0)
        out.append(f"D's open by then: {late.split(', in ')[0] + ' (it had been waiting since before L was told to exit)' if late else 'not returned'}")
    if r is None:
        t = time.monotonic()
        os.kill(s.pid["D"], signal.SIGKILL)
        r = kit._wait(s.leader, 2.0)
        out.append(f"D is killed, L after that: {r}, {time.monotonic() - t:.3f} s later" if r else "D is killed, L after that: cannot be reaped 2 s later")
    return out


def open_ctty(noctty):
    def f():
        master, slave = os.openpty()
        name = os.ttyname(slave)
        os.close(slave)
        r, w = os.pipe()
        pid = os.fork()
        if pid == 0:
            os.close(master)
            os.setsid()
            fd, err = raw_open(name, os.O_RDWR | (os.O_NOCTTY if noctty else 0))
            tty, tty_err = raw_open("/dev/tty", os.O_RDWR | os.O_NOCTTY)
            fg = kit.attempt(os.tcgetpgrp, fd) if fd >= 0 else "not asked"
            text = (f"the process is root: {'yes' if os.geteuid() == 0 else 'no'}; its open of the slave: {err or 'ok'}; its open of /dev/tty then: {tty_err or 'ok'}; "
                    f"tcgetpgrp on the slave: {'its own group' if fg == str(os.getpid()) else ('the number ' + fg if fg.isdigit() else fg)}")
            os.write(w, text.encode())
            os._exit(0)
        os.close(w)
        try:
            ready = select.select([r], [], [], 3)[0]
            return os.read(r, 1024).decode().split("; ") if ready else ["the process's report: not returned 3 s later"]
        finally:
            kit.end_all([pid])
            kit._wait(pid, 2.0)
            os.close(r), os.close(master)
    return f


def revoke_live(s):
    t = time.monotonic()
    aside = kit.Aside(lambda: revoke(s.name), close=[s.master])
    r = aside.result(2.0)
    out = [f"revoke on the slave's path: {r or 'not returned 2 s later'}", f"recorded within 0.5 s: {s.got(t)}"]
    if r != "ok":
        if not aside.end():
            out.append("the process that called revoke: not ended by SIGKILL within 2 s")
        return out + ["the rest: not asked, revoke did not succeed"]
    out += [f"F's read of the slave: {s.ask('F', 'r')}", f"F's write: {s.ask('F', 'w')}", f"B's read of the slave: {s.ask('B', 'r')}", f"B's write: {s.ask('B', 'w')}",
            f"L's read of the slave: {s.ask('L', 'r')}", f"F's open of /dev/tty: {s.ask('F', 't', 1.0)}",
            f"L's tcgetpgrp on the slave: {s.group(s.ask('L', 'g'))}", f"tcgetpgrp on the master: {s.group(kit.attempt(os.tcgetpgrp, s.master))}",
            f"the master reads: {rd(s.master)}", f"the master's write of 4 bytes: {kit.attempt(os.write, s.master, b'abc' + bytes([10]))}",
            f"L opens the slave by its path with O_NOCTTY: {s.ask('L', 'o', 1.0)}", f"L's write of 10 bytes on that: {s.ask('L', 'w', 1.0)}",
            f"the master reads then: {rd(s.master)}"]
    if not aside.end():
        out.append("the process that called revoke: not ended by SIGKILL within 2 s")
    return out


def input_full(raw, echo=True, drain=False):
    def f(s):
        out = [f"F sets raw mode: {s.ask('F', 'R')}"] if raw else []
        if not echo:
            out.append(f"F clears ECHO: {s.ask('F', 'E')}")
        taken, last, got = 0, "65,536 bytes were taken", b""

        def empty():
            nonlocal got
            p = select.poll()
            p.register(s.master, select.POLLIN)
            while True:
                try:
                    more = os.read(s.master, 65536)
                except BlockingIOError:
                    if p.poll(200):
                        continue
                    return
                except OSError:
                    return
                if not more:
                    return
                got += more

        while taken < 65536:
            try:
                n = os.write(s.master, b"a" * 256)
            except OSError as e:
                last = f"a write was refused with {kit.en(e.errno)}"
                break
            taken += n
            if n < 256:
                last = f"a write took {n} of 256 bytes, and the next write: {kit.attempt(os.write, s.master, b'a' * 256)}"
                break
            if drain:
                empty()
        empty()
        out += [f"bytes the master's writes took: {taken}", f"the writing ended when: {last}", f"bytes the master read{' in all' if drain else ' afterwards'}: {len(got)}",
                f"of them the byte 7 (bell): {got.count(bytes([7]))}", f"of them the byte a: {got.count(b'a')}", f"F's read of the slave: {s.ask('F', 'r')}"]
        return out
    return f


def pair():
    LIBC.ptsname.restype = ctypes.c_char_p
    out = [f"the caller is root: {'yes' if os.geteuid() == 0 else 'no'}"]
    ctypes.set_errno(0)
    fd = LIBC.posix_openpt(os.O_RDWR | os.O_NOCTTY | os.O_CLOEXEC)
    out.append("posix_openpt with O_CLOEXEC: " + ("ok" if fd >= 0 else kit.en(ctypes.get_errno())))
    if fd >= 0:
        out.append(f"FD_CLOEXEC on that master: {'set' if fcntl.fcntl(fd, fcntl.F_GETFD) & fcntl.FD_CLOEXEC else 'clear'}")
        os.close(fd)
    master = LIBC.posix_openpt(os.O_RDWR | os.O_NOCTTY)
    if master < 0:
        return out + [f"posix_openpt: {kit.en(ctypes.get_errno())}"]
    try:
        out.append(f"FD_CLOEXEC on a master opened without O_CLOEXEC: {'set' if fcntl.fcntl(master, fcntl.F_GETFD) & fcntl.FD_CLOEXEC else 'clear'}")
        name = (LIBC.ptsname(master) or b"").decode()
        early, err = raw_open(name, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK) if name else (-1, "no name")
        out.append(f"an open of the slave before grantpt and unlockpt: {err or 'ok'}")
        if early >= 0:
            os.close(early)
        out.append(f"grantpt: {'ok' if LIBC.grantpt(master) == 0 else kit.en(ctypes.get_errno())}")
        between, err = raw_open(name, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK) if name else (-1, "no name")
        out.append(f"an open of the slave after grantpt and before unlockpt: {err or 'ok'}")
        if between >= 0:
            os.close(between)
        out.append(f"unlockpt: {'ok' if LIBC.unlockpt(master) == 0 else kit.en(ctypes.get_errno())}")
        st = os.stat(name)
        out += [f"the slave's mode: {st.st_mode & 0o7777:04o}", f"the slave's owner: {'the caller' if st.st_uid == os.getuid() else 'another user'}"]
        slave, err = raw_open(name, os.O_RDWR | os.O_NOCTTY)
        out.append(f"an open of the slave after them: {err or 'ok'}")
        os.close(master)
        master = -1
        out.append(f"stat of the slave's path after the master's close, the slave open: {ok(os.stat, name)}")
        if slave >= 0:
            os.close(slave)
        out.append(f"stat of it after the slave's close too: {ok(os.stat, name)}")
        return out
    finally:
        if master >= 0:
            os.close(master)


def master_pgrp(s):
    def ask():
        return s.group(kit.attempt(os.tcgetpgrp, s.master))
    out = [f"L leads the session, F is in a group of its own: {ask()}"]
    out.append(f"L makes F's group the foreground group ({s.ask('L', 'f')}): {ask()}")
    os.kill(s.pid["F"], signal.SIGKILL)
    end = time.monotonic() + 3
    while time.monotonic() < end and not s.reaped_by_l("F"):
        pass
    out.append(f"F is killed and L has reaped it: {ask()}" if s.reaped_by_l("F") else f"F is killed, and L had not reaped it 3 s later: {ask()}")
    out.append(f"L's tcgetpgrp on the slave then: {s.group(s.ask('L', 'g'))}")
    os.kill(s.leader, signal.SIGKILL)
    out += [f"L is killed: {kit.reap(s.leader)}", f"after L's end: {ask()}"]
    return out


def master_pgrp_case():
    master, slave = os.openpty()
    before = kit.attempt(os.tcgetpgrp, master)
    os.close(master), os.close(slave)
    return [f"a new pair, no session has it: {before if not before.isdigit() else 'the number ' + before}"] + case(master_pgrp, "F", foreground=False)()


def outq(s):
    out = [f"F writes 10 bytes: {s.ask('F', 'w')}", f"TIOCOUTQ on the slave, asked by F: {s.ask('F', 'q')}", f"TIOCOUTQ on the master: {count(s.master, termios.TIOCOUTQ)}",
           f"FIONREAD on the master: {count(s.master, termios.FIONREAD)}", f"the master reads: {rd(s.master)}", f"TIOCOUTQ on the slave then: {s.ask('F', 'q')}"]
    return out


def slave_close(what):
    def f(s):
        out = [f"L writes 10 bytes: {s.ask('L', 'w')}"] if what != "empty" else []
        if what == "read":
            asked = s.tell("L", "c")
            kit.pause(0.2)
            out += [f"0.2 s after L's close began, the master reads: {rd(s.master)}", f"L's close of the slave: {s.answer('L', 'c', asked) or 'not returned 3 s later'}"]
        else:
            asked = s.tell("L", "c")
            closed = s.answer("L", "c", asked)
            out.append(f"L's close of the slave: {closed or 'not returned 3 s later'}")
        out += [f"TIOCOUTQ on the master: {count(s.master, termios.TIOCOUTQ)}", f"the master reads: {rd(s.master)}"]
        if what != "read" and closed is None:
            t1 = time.monotonic()
            late = s.answer("L", "c", asked)
            out.append(f"L's close after that read: {late.split(', in ')[0] + f', {time.monotonic() - t1:.3f} s after the read' if late else 'not returned 3 s later'}")
            if late is None:
                s.stuck.add("L")
        out += [f"the master reads again: {rd(s.master)}",
                f"L's open of /dev/tty: {s.ask('L', 't')}", f"L opens the slave by its path with O_NOCTTY: {s.ask('L', 'o')}", f"L's open of /dev/tty then: {s.ask('L', 't')}",
                f"the master reads: {rd(s.master)}", f"L closes it: {s.ask('L', 'c')}", f"L opens the slave by its path without O_NOCTTY: {s.ask('L', 'O')}",
                f"L's open of /dev/tty then: {s.ask('L', 't')}"]
        return out
    return f


def exit_alone(s):
    out = [f"L writes 10 bytes: {s.ask('L', 'w')}"]
    t = time.monotonic()
    os.write(s.cmd["L"], b"x")
    r = kit._wait(s.leader, 3.0)
    out.append(f"L's exit: {r}, in {time.monotonic() - t:.3f} s" if r else "L's exit: cannot be reaped 3 s later")
    out += [f"TIOCOUTQ on the master: {count(s.master, termios.TIOCOUTQ)}", f"the master reads: {rd(s.master)}"]
    if r is None:
        t1 = time.monotonic()
        r = kit._wait(s.leader, 3.0)
        out.append(f"L after that read: {r}, {time.monotonic() - t1:.3f} s after the read" if r else "L after that read: cannot be reaped 3 s later")
    out.append(f"the master reads again: {rd(s.master)}")
    return out


def exit_wait(what):
    def f(s):
        wait = 10.0 if what == "long" else 2.0
        out = [f"L writes 10 bytes: {s.ask('L', 'w')}"]
        os.write(s.cmd["L"], b"x")
        kit.pause(0.4)
        got, st = os.waitpid(s.leader, os.WNOHANG)
        done = got != 0
        out.append("0.4 s after L's exit began: " + (f"L can be reaped ({kit.status(st)})" if done else "L cannot be reaped"))
        if done:
            return out + [f"the master reads: {rd(s.master)}"]
        aside, pending = None, False
        if what == "kill":
            out.append(f"SIGKILL to L: {ok(os.kill, s.leader, signal.SIGKILL)}")
        elif what == "read":
            out.append(f"the master reads: {rd(s.master)}")
        elif what == "close":
            s.close_master()
            out.append("the master is closed")
        elif what in ("flush-in", "flush-out"):
            master, queue = s.master, termios.TCIFLUSH if what == "flush-in" else termios.TCOFLUSH
            t1 = time.monotonic()
            aside = kit.Aside(lambda: ok(termios.tcflush, master, queue))
            res = aside.result(2.0)
            out.append(f"tcflush({'TCIFLUSH' if what == 'flush-in' else 'TCOFLUSH'}) on the master: {f'{res}, in {time.monotonic() - t1:.3f} s' if res else 'not returned 2 s later'}")
        elif what == "revoke":
            t1 = time.monotonic()
            aside = kit.Aside(lambda: revoke(s.name), close=[s.master])
            res = aside.result(2.0)
            pending = res is None
            out.append(f"revoke on the slave's path: {f'{res}, in {time.monotonic() - t1:.3f} s' if res else 'not returned 2 s later'}")
        t0 = time.monotonic()
        r = kit._wait(s.leader, wait)
        label = f"L in the next {wait:g} s" if what in ("none", "nonblocking", "long") else f"L in the {wait:g} s after that"
        out.append(f"{label}: {r}, {time.monotonic() - t0:.3f} s later" if r else f"{label}: cannot be reaped")
        if s.master is not None:
            out.append(f"TIOCOUTQ on the master at the end: {count(s.master, termios.TIOCOUTQ)}")
            if what != "read":
                t1 = time.monotonic()
                out.append(f"the master reads at the end: {rd(s.master)}")
                if r is None:
                    r = kit._wait(s.leader, 2.0)
                    out.append(f"L after that read: {r}, {time.monotonic() - t1:.3f} s later" if r else "L after that read: cannot be reaped 2 s later")
        if aside is not None:
            if pending:
                out.append(f"the revoke by then: {aside.result(1.0) or 'not returned'}")
            if not aside.end():
                out.append("the process of its own: not ended by SIGKILL within 2 s")
        out.append(f"signals recorded by B: {kit.got([x for x in s.log.read(0.05) if x[1] == 'B'])}")
        return out
    return f


CASES = [("signals", case(signals)), ("tiocsig-queues", case(tiocsig_queues, "F")), ("queues-other-ways", case(queues_other_ways, "F")), ("leader-killed", case(leader_killed)), ("clocal-set", case(clocal, "FBD", clocal=True)), ("clocal-clear", case(clocal, "FBD", clocal=False)),
         ("master-pgrp", master_pgrp_case), ("outq", case(outq, "F")),
         ("clocal-set-first-open", case(lambda s: clocal(s, False), "FBD", clocal=True)), ("clocal-clear-first-open", case(lambda s: clocal(s, False), "FBD", clocal=False)),
         ("clocal-set-first-open-nonblocking", case(lambda s: clocal(s, False, True), "FBD", clocal=True)),
         ("clocal-clear-first-open-nonblocking", case(lambda s: clocal(s, False, True), "FBD", clocal=False)),
         ("clocal-clear-first-open-b-before", case(lambda s: clocal(s, False, False, True), "FBD", clocal=False)),
         ("open-ctty", open_ctty(False)), ("open-ctty-noctty", open_ctty(True)), ("revoke-live", case(revoke_live, "FBD")),
         ("input-full-cooked", case(input_full(False), "F")), ("input-full-cooked-noecho", case(input_full(False, echo=False), "F")),
         ("input-full-cooked-drained", case(input_full(False, drain=True), "F")), ("input-full-raw", case(input_full(True), "F")), ("pair", pair)]
CASES += [(f"slave-close-{w}", case(slave_close(w), "", nonblocking=(w == "unread-nonblocking"))) for w in ("unread", "unread-nonblocking", "read", "empty")]
CASES += [(f"exit-alone-{w}", case(exit_alone, "", nonblocking=(w == "nonblocking"))) for w in ("blocking", "nonblocking")]
CASES += [(f"exit-wait-{w}", case(exit_wait(w), "B", nonblocking=(w == "nonblocking"))) for w in ("none", "kill", "read", "close", "flush-in", "flush-out", "revoke", "nonblocking", "long")]
kit.main("tty_master", CASES)
