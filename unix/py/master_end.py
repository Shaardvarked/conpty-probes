#!/usr/bin/env python3
"""What the master reads when the slave's side goes away, and whether a write that comes later still arrives.

  python3 -I master_end.py RUNS [case ...]

The top process holds the master of a pty, non-blocking, and looks at it at each step with two polls of zero
timeout, one for POLLIN alone and one for POLLOUT alone, and one read of up to 16 bytes. D counts SIGHUP and SIGCONT and does what the top process
tells it, one thing at a time: write the 5 bytes "late!" on its slave descriptor; close that descriptor; open
/dev/tty (a blocking open, O_NOCTTY) and write the 5 bytes "back!" there; close that; exit. No newline is written,
so the terminal adds no byte of its own. A step that D has not answered after 3 s is given as "has not returned
after 3 s", and D is then killed.

leader-exits        L leads a session with the slave as its controlling terminal; D is L's child, in L's group,
                    the terminal's foreground group, and holds the slave. The top process holds no slave
                    descriptor. L exits (by _exit) and is reaped; 0.3 s later D writes; then D closes its
                    descriptor; then D opens /dev/tty; then D exits.
leader-exits-top-holds
                    the same, but the top process holds a slave descriptor of its own, opened by the slave's name
                    (O_NOCTTY, O_NONBLOCK) after L and D had theirs, and writes 1 byte on it after D's write.
leader-stays        L leads the session and holds no slave descriptor after the set-up. C is L's child and leads
                    the terminal's foreground group; D is C's child in that group; both hold the slave. C exits and
                    L reaps it; D writes; D closes its descriptor, the slave's last, while L lives; D opens
                    /dev/tty, writes there and closes it; then L exits and is reaped; D opens /dev/tty again; then
                    D exits. No process of the session has opened /dev/tty before D does.
leader-stays-devtty-once
                    the same, but in the set-up, after C was made, L opens /dev/tty once and closes it again.
leader-stays-devtty-held
                    the same, but L keeps that /dev/tty descriptor until its exit. L opens it after C was made, so
                    neither C nor D holds a copy of it.
leader-killed       as leader-exits, but L is ended by the top process's SIGKILL instead of calling _exit.
leader-notty        as leader-exits, but first L gives up the terminal and lives on: ioctl TIOCNOTTY on its slave
                    descriptor, and where that is refused, on a descriptor of /dev/tty that L opens for it (and
                    closes); then the master is looked at, D writes, ps shows L, and only then is L told to exit.
leader-notty-ignored
                    as leader-notty, but L ignores SIGHUP (SIG_IGN), set before its TIOCNOTTY.
leader-notty-caught as leader-notty, but L has handlers that count SIGHUP and SIGCONT; what ran in L from its
                    TIOCNOTTY to 0.3 s after it.
member-notty        as leader-exits, but before L's exit D gives up the terminal as leader-notty's L does, then D
                    opens /dev/tty (and closes it where that opens), and only then is L told to exit.
leader-exits-clocal as leader-exits, but L sets CLOCAL on the slave in the set-up.
leader-exits-unread as leader-exits, but D writes its 5 bytes before L's exit, unread: 0.3 s after L is told to
                    exit, before the master reads, ps for L, whether L can be reaped, and the master's poll; then the
                    master reads, and the time until L can be reaped after that read (5 s at most).
leader-exits-master-write
                    as leader-exits, but 0.3 s after L's exit, D still holding the slave, the top process writes 1 byte
                    on the master before D's steps.
no-session          no process has the slave as its controlling terminal. The top process holds the slave too,
                    writes 1 byte on it and closes it, the slave's last descriptor. Then H, a child of the top
                    process that holds neither side, opens the slave by its name (O_NOCTTY, O_NONBLOCK), writes the
                    5 bytes "again" there, and closes it when told.

The five cases with a session end the same way: once D has ended (and in leader-exits-top-holds the top process has
closed its own slave descriptor), no process holds the slave, and H opens it by its name and writes "again" there,
as in no-session.

Every case then ends with writes on the master, H's descriptor closed and no process holding the slave: one write of
the byte "y", then writes of 256 bytes ("z") one after another until one is refused or 65,536 bytes have been taken;
the master is looked at after the first write and after the last. Last, a child of the top process clears O_NONBLOCK
on the master (it is the top process's open file, so the flag is cleared for both) and writes 1 byte: what that write
gave, or that it had not returned 2 s later (the child is then killed).
"""
import fcntl
import os
import select
import termios
import signal
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

CASES = ["leader-exits", "leader-exits-top-holds", "leader-stays", "leader-stays-devtty-once", "leader-stays-devtty-held", "no-session",
         "leader-killed", "leader-notty", "leader-notty-ignored", "leader-notty-caught", "member-notty", "leader-exits-clocal", "leader-exits-unread",
         "leader-exits-master-write"]
LATE = "has not returned after 3 s"


class Told:
    """A process that does what it is told: one letter down a pipe, one line of text back."""

    def __init__(self):
        self.cmd_r, self.cmd_w = os.pipe()
        self.ans_r, self.ans_w = os.pipe()

    def serve(self, actions):
        """In the process that is told: actions is {letter: function that returns text}. The letter q, or the end of
        the pipe, ends the process."""
        os.close(self.cmd_w)
        os.close(self.ans_r)
        while True:
            b = os.read(self.cmd_r, 1)
            if not b or b == b"q":
                os._exit(0)
            try:
                text = actions[b.decode()]()
            except OSError as e:
                text = kit.en(e.errno)
            os.write(self.ans_w, (text + "\n").encode())

    def others(self):
        """In a process that neither tells nor is told: its copies of the four ends are closed."""
        for fd in (self.cmd_r, self.cmd_w, self.ans_r, self.ans_w):
            os.close(fd)

    def teller(self):
        """In the top process, after the fork."""
        os.close(self.cmd_r)
        os.close(self.ans_w)

    def ask(self, letter, timeout=3.0):
        """The answer, or LATE when none came in time."""
        try:
            os.write(self.cmd_w, letter.encode())
        except OSError as e:
            return f"could not be told ({kit.en(e.errno)})"
        buf, end = b"", time.monotonic() + timeout
        while not buf.endswith(b"\n"):
            left = end - time.monotonic()
            if left <= 0 or not select.select([self.ans_r], [], [], left)[0]:
                return LATE
            chunk = os.read(self.ans_r, 4096)
            if not chunk:
                return "gone without an answer"
            buf += chunk
        return buf.decode().strip()

    def leave(self):
        """Tells the process to exit; it gives no answer."""
        try:
            os.write(self.cmd_w, b"q")
        except OSError:
            pass

    def done(self):
        for fd in (self.cmd_w, self.ans_r):
            try:
                os.close(fd)
            except OSError:
                pass


def poll_for(fd, events):
    """poll with a zero timeout for the events named, on one descriptor: the bits it returned, by name."""
    try:
        p = select.poll()
        p.register(fd, events)
        got = p.poll(0)
    except OSError as e:
        return kit.en(e.errno)
    if not got:
        return "nothing"
    ev = got[0][1]
    rest = ev & ~sum(v for _, v in kit.POLL_BITS)
    return "|".join([n for n, v in kit.POLL_BITS if ev & v] + ([f"{rest:#x}"] if rest else []))


def look(master, when):
    return [f"the master's poll for POLLIN {when}: {poll_for(master, select.POLLIN)}", f"the master's poll for POLLOUT {when}: {poll_for(master, select.POLLOUT)}",
            f"the master's read {when}: {kit.read_text(master)}"]


def late_open(master, name):
    """H, a child of the top process that holds neither side and is in no session of the pair, opens the slave by its
    name and writes "again" there; what the master shows then and after H's close."""
    h = Told()
    held = {}

    def again():
        held["fd"] = os.open(name, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        return f"opens, and the write of 5 bytes there {kit.write_text(held['fd'], b'again')}"
    hpid = os.fork()
    if hpid == 0:
        try:
            os.close(master)
            h.serve({"p": lambda: "ready", "o": again, "c": lambda: kit.ok(os.close, held.pop("fd")) if "fd" in held else "not open"})
        finally:
            os._exit(0)
    h.teller()
    try:
        if h.ask("p", 8.0) != "ready":
            return ["H: did not get ready"]
        answer = h.ask("o")
        items = [f"H's open of the slave by its name then: {answer}"]
        kit.pause(0.1)
        items += look(master, "after H's open and write")
        if answer.startswith("opens"):
            items.append(f"H's close of that descriptor: {h.ask('c')}")
            kit.pause(0.1)
            items += look(master, "after H's close")
        return items
    finally:
        h.leave()
        if kit._wait(hpid, 3.0) is None:
            kit.end_all([hpid])                       # not reaped yet: the number is still H's
            kit._wait(hpid, 2.0)
        h.done()


def master_writes(master):
    """The writes on the master at the end of a case, no process holding the slave."""
    items = [f"the master's write of 1 byte at the end: {kit.write_text(master, b'y')}"]
    kit.pause(0.1)
    items += look(master, "after that write")
    taken, refused = 0, None
    while taken < 65536:
        try:
            taken += os.write(master, b"z" * 256)
        except OSError as e:
            refused = kit.en(e.errno)
            break
    items.append(f"the master's writes of 256 bytes at the end, until one is refused or 65,536 bytes were taken: {taken} bytes taken, "
                 f"{'then ' + refused if refused else 'none refused'}")
    kit.pause(0.1)
    items += look(master, "after those writes")

    def blocking():
        fcntl.fcntl(master, fcntl.F_SETFL, fcntl.fcntl(master, fcntl.F_GETFL) & ~os.O_NONBLOCK)
        return kit.write_text(master, b"y")
    text = kit.in_a_child(blocking, 2.0)
    items.append(f"a blocking write of 1 byte on the master, in a child: {text if text is not None else 'has not returned after 2 s'}")
    return items


def notty(slave):
    """ioctl TIOCNOTTY on the slave descriptor and, where that is refused, on a descriptor of /dev/tty opened for it."""
    text = kit.ok(fcntl.ioctl, slave, termios.TIOCNOTTY)
    if text == "succeeds":
        return "succeeds on the slave descriptor"
    try:
        fd = os.open("/dev/tty", os.O_RDWR)
    except OSError as e:
        return f"{text} on the slave descriptor, and the open of /dev/tty for it {kit.en(e.errno)}"
    again = kit.ok(fcntl.ioctl, fd, termios.TIOCNOTTY)
    os.close(fd)
    return f"{text} on the slave descriptor, then {again} on a descriptor of /dev/tty opened for it"


def d_actions(slave):
    held = {}

    def tty():
        held["fd"] = os.open("/dev/tty", os.O_RDWR | os.O_NOCTTY)
        return f"opens, and the write of 5 bytes there {kit.write_text(held['fd'], b'back!')}"

    def tty_close():
        return kit.ok(os.close, held.pop("fd")) if "fd" in held else "not open"
    return {"w": lambda: kit.write_text(slave, b"late!"), "c": lambda: kit.ok(os.close, slave), "t": tty, "u": tty_close, "p": lambda: str(os.getpid()),
            "n": lambda: notty(slave)}


class D:
    """The top process's side of D: its steps as items, and its end."""

    def __init__(self, told, pid, master):
        self.told, self.pid, self.master, self.stuck = told, pid, master, False

    def step(self, letter, what, when):
        """One thing D is told to do, and what the master shows 0.1 s later."""
        if self.stuck:
            return [f"{what}: not asked, D had not returned from an earlier step"]
        answer = self.told.ask(letter)
        self.stuck = answer == LATE
        kit.pause(0.1)
        return [f"{what}: {answer}"] + look(self.master, when)

    def devtty(self, when):
        items = self.step("t", f"D's open of /dev/tty {when}", f"after D's open of /dev/tty {when}")
        if items[0].split(": ", 1)[1].startswith("opens"):
            items += self.step("u", f"D's close of the /dev/tty descriptor it opened {when}", f"after D's close of the /dev/tty descriptor it opened {when}")
        return items

    def end(self):
        """D is told to exit: what ps shows of it 0.2 s later; one that is still there is killed."""
        self.told.leave()
        kit.pause(0.2)
        state = kit.ps_state(self.pid)
        if state != "gone":
            kit.end_all([self.pid])
        self.told.done()
        return f"ps for D 0.2 s after it was told to exit: {state}"


def leader_exits(top_holds, variant=None):
    master, slave = os.openpty()
    name = os.ttyname(slave)
    kit.nonblocking(master)
    sig_d = kit.Signals()
    sig_l = kit.Signals()                             # L's own, in leader-notty-caught
    told = Told()
    el = Told()                                       # L: told to give up the terminal (n) or to exit (q)
    lpid = os.fork()
    if lpid == 0:
        try:
            os.close(master)
            kit.take_terminal(slave)
            kit.unwatched()
            if variant == "notty-ignored":
                signal.signal(signal.SIGHUP, signal.SIG_IGN)
            elif variant == "notty-caught":
                sig_l.watch(signal.SIGHUP, signal.SIGCONT)
            clocal = "not asked"
            if variant == "clocal":
                a = termios.tcgetattr(slave)
                a[2] |= termios.CLOCAL
                clocal = kit.ok(termios.tcsetattr, slave, termios.TCSANOW, a)
            if os.fork() == 0:
                el.others()
                sig_d.watch(signal.SIGHUP, signal.SIGCONT)
                told.serve(d_actions(slave))
            told.others()
            el.serve({"n": lambda: notty(slave), "c": lambda: clocal})
        finally:
            os._exit(0)
    told.teller()
    el.teller()
    os.close(slave)
    own = os.open(name, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK) if top_holds else None      # its own open file, not L's and D's
    dpid = told.ask("p", 8.0)
    if not dpid.isdigit():
        kit.end_all([lpid])
        kit.reap(lpid, 2.0)
        for fd in (master, own):
            if fd is not None:
                os.close(fd)
        told.done()
        el.done()
        sig_d.close()
        sig_l.close()
        return ["the processes did not get ready"]
    d = D(told, int(dpid), master)
    items = [f"L's setting of CLOCAL on the slave in the set-up: {el.ask('c')}"] if variant == "clocal" else []
    items += look(master, "before L's exit")
    if variant in ("notty", "notty-ignored", "notty-caught"):
        items.append(f"L's TIOCNOTTY: {el.ask('n')}")
        kit.pause(0.3)
        if variant == "notty-caught":
            items.append(f"handlers that ran in L from its TIOCNOTTY to 0.3 s after it: {sig_l.take()}")
        items.append(f"handlers that ran in D from L's TIOCNOTTY to 0.3 s after it: {sig_d.take()}")
        items.append(f"ps for L 0.3 s after its TIOCNOTTY: {kit.ps_state(lpid)}")
        items += look(master, "0.3 s after L's TIOCNOTTY")
        items += d.step("w", "D's write of 5 bytes on its slave descriptor after L's TIOCNOTTY, before L is told to exit", "after that write")
        items.append(f"ps for L then: {kit.ps_state(lpid)}")
    if variant == "unread":
        items.append(f"D's write of 5 bytes on its slave descriptor before L's exit, the master not reading: {told.ask('w')}")
    if variant == "member-notty":
        items += d.step("n", "D's TIOCNOTTY", "after D's TIOCNOTTY")
        items.append(f"handlers that ran in D from its TIOCNOTTY to 0.1 s after it: {sig_d.take()}")
        items += d.devtty("after its TIOCNOTTY, L alive")
    if variant == "killed":
        items.append(f"the top process's SIGKILL to L: {kit.ok(os.kill, lpid, signal.SIGKILL)}")
    else:
        el.leave()
    if variant == "unread":
        kit.pause(0.3)
        got = os.waitpid(lpid, os.WNOHANG)
        items.append(f"ps for L 0.3 s after it was told to exit, the master not read: {kit.ps_state(lpid) if not got[0] else 'reaped'}")
        items.append(f"L then: {('reaped, ' + kit.status(got[1])) if got[0] else 'cannot be reaped yet'}")
        items.append(f"handlers that ran in D from then to 0.3 s after it: {sig_d.take()}")
        items.append(f"the master's poll for POLLIN then: {poll_for(master, select.POLLIN)}")
        items.append(f"the master's read then: {kit.read_text(master, 64)}")
        if not got[0]:
            done = kit.wait_end(lpid, 5.0)
            items.append("L after that read: " + (f"reaped {done[0]:.3f} s later, {kit.status(done[1])}" if done else f"cannot be reaped 5 s later; at the end: {kit.reap(lpid, 1.0)}"))
    else:
        items.append(f"L's wait status: {kit.reap(lpid, 5.0)}")
    kit.pause(0.3)
    items.append(f"handlers that ran in D from L's exit to 0.3 s after it: {sig_d.take()}")
    items += look(master, "0.3 s after L's exit")
    if variant == "master-write":
        items.append(f"the master's write of 1 byte 0.3 s after L's exit, D holding the slave: {kit.write_text(master, b'm')}")
        kit.pause(0.1)
        items += look(master, "after that write")
    items += d.step("w", "D's write of 5 bytes on its slave descriptor after L's exit", "after D's write")
    if top_holds:
        items.append(f"the top process's write of 1 byte on its own slave descriptor: {kit.write_text(own, b'x')}")
        items += look(master, "after the top process's write")
    items += d.step("c", "D's close of its slave descriptor", "after D's close of its slave descriptor")
    items += d.devtty("after L's exit")
    items.append(d.end())
    items += look(master, "after D's end")
    if top_holds:
        os.close(own)
        items += look(master, "after the top process closed its slave descriptor")
    items += late_open(master, name)
    items += master_writes(master)
    sig_d.close()
    sig_l.close()
    el.done()
    os.close(master)
    return items


def leader_stays(devtty):
    master, slave = os.openpty()
    name = os.ttyname(slave)
    kit.nonblocking(master)
    sig_d = kit.Signals()
    el, c, told = Told(), Told(), Told()
    lpid = os.fork()
    if lpid == 0:
        try:
            os.close(master)
            kit.take_terminal(slave)
            kit.unwatched()
            signal.signal(signal.SIGTTOU, signal.SIG_IGN)
            opened = "not made"
            go = kit.Gate()
            cpid = os.fork()
            if cpid == 0:
                os.setpgid(0, 0)
                el.others()
                go.wait(30)
                if os.fork() == 0:
                    c.others()
                    sig_d.watch(signal.SIGHUP, signal.SIGCONT)
                    told.serve(d_actions(slave))
                told.others()
                os.close(slave)
                c.serve({})
            if devtty:                                 # after C's fork: no other process has a copy of this descriptor
                try:
                    fd = os.open("/dev/tty", os.O_RDWR | os.O_NOCTTY)
                    opened = "opens"
                    if devtty == "once":
                        os.close(fd)
                except OSError as e:
                    opened = kit.en(e.errno)
            os.setpgid(cpid, cpid)
            os.tcsetpgrp(slave, cpid)
            os.close(slave)
            c.others()
            told.others()
            go.open()
            el.serve({"r": lambda: kit.reap(cpid, 5.0), "o": lambda: opened})
        finally:
            os._exit(0)
    for t in (el, c, told):
        t.teller()
    os.close(slave)
    dpid, opened = told.ask("p", 8.0), el.ask("o", 8.0)
    if not dpid.isdigit():
        kit.end_all([lpid])
        kit.reap(lpid, 2.0)
        os.close(master)
        for t in (el, c, told):
            t.done()
        sig_d.close()
        return ["the processes did not get ready"]
    d = D(told, int(dpid), master)
    items = [f"L's open of /dev/tty in the set-up: {opened}"] if devtty else []
    items += look(master, "before C's exit")
    c.leave()
    items.append(f"C's wait status, as L reaps it: {el.ask('r', 8.0)}")
    kit.pause(0.3)
    items.append(f"handlers that ran in D from C's exit to 0.3 s after it: {sig_d.take()}")
    items += look(master, "0.3 s after C's exit")
    items += d.step("w", "D's write of 5 bytes on its slave descriptor after C's exit", "after D's write")
    last = ("D's close of its slave descriptor, the last one opened on the slave itself, L alive and holding its /dev/tty descriptor" if devtty == "held" else
            "D's close of its slave descriptor, the last descriptor of the slave that any process holds, L alive")
    items += d.step("c", last, "after that close")
    items += look(master, "after that close, a second time")
    items += d.devtty("while L lives")
    el.leave()
    items.append(f"L's wait status: {kit.reap(lpid, 5.0)}")
    kit.pause(0.3)
    items.append(f"handlers that ran in D from L's exit to 0.3 s after it: {sig_d.take()}")
    items += look(master, "0.3 s after L's exit")
    items += d.devtty("after L's exit")
    items.append(d.end())
    items += look(master, "after D's end")
    items += late_open(master, name)
    items += master_writes(master)
    for t in (el, c):
        t.done()
    sig_d.close()
    os.close(master)
    return items


def no_session():
    master, slave = os.openpty()
    kit.nonblocking(master)
    kit.nonblocking(slave)
    name = os.ttyname(slave)
    items = [f"the top process's write of 1 byte on the slave: {kit.write_text(slave, b'x')}"]
    items += look(master, "after that write")
    os.close(slave)
    items += look(master, "after the slave's last close")
    items += look(master, "after the slave's last close, a second time")
    items += late_open(master, name)
    items += master_writes(master)
    os.close(master)
    return items


def run(case):
    variants = {"leader-killed": "killed", "leader-notty": "notty", "leader-notty-ignored": "notty-ignored", "leader-notty-caught": "notty-caught",
                "member-notty": "member-notty", "leader-exits-clocal": "clocal",
                "leader-exits-unread": "unread",
                "leader-exits-master-write": "master-write"}
    if case in variants:
        return leader_exits(False, variants[case])
    if case.startswith("leader-exits"):
        return leader_exits(case.endswith("top-holds"))
    if case.startswith("leader-stays"):
        return leader_stays("once" if case.endswith("once") else "held" if case.endswith("held") else None)
    return no_session()


if __name__ == "__main__":
    kit.main("master_end", [(c, lambda c=c: run(c)) for c in CASES])
