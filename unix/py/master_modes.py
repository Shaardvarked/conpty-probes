#!/usr/bin/env python3
"""The master's modes: packet mode (TIOCPKT) and the other requests that change what passes between master and slave.

  python3 -I master_modes.py RUNS [case ...]

Each case opens a pty of its own with openpty; the top process holds both ends, the master non-blocking, the slave
non-blocking where a case reads or writes it, and is in no session with the terminal. A "read" of the master is one
read of up to 64 bytes, given as its length and, in packet mode, its first byte by the names of the bits it holds;
"poll" is poll with a zero timeout for POLLIN and POLLPRI. A request of one family that the other has no number for
is not made: TIOCSTOP, TIOCSTART, TIOCREMOTE, TIOCUCNTL, UIOCCMD and TIOCEXT on Linux, TIOCGPTPEER, TIOCGPKT and
TIOCGEXCL on Darwin and the BSDs; such an item says "not defined here". On Darwin and the BSDs every request of
their family is made, with that family's number, also where the system's own headers no longer define it (TIOCREMOTE
on Darwin and FreeBSD, TIOCSTI on OpenBSD), and the system's answer is printed. Numbers not in Python's termios
module: Darwin and the BSDs: TIOCSTOP _IO('t', 111), TIOCSTART _IO('t', 110), TIOCREMOTE _IOW('t', 105, int),
TIOCUCNTL _IOW('t', 102, int), UIOCCMD(n) _IO('u', n), TIOCEXT _IOW('t', 96, int), TIOCSTI _IOW('t', 114, char)
where the module lacks it; Linux: TIOCGPTPEER _IO('T', 0x41), TIOCGPKT _IOR('T', 0x38, int), TIOCGEXCL
_IOR('T', 0x40, int), and TIOCPKT_IOCTL 0x40 everywhere; EXTPROC, where the module lacks it, 0200000 on Linux and
0x800 elsewhere. "the slave goes raw" is tcsetattr on the slave with ICANON and ECHO cleared, so that a byte that
reaches the slave's input can be read at once and is not echoed back to the master.

pkt-data      TIOCPKT on; the slave writes "abc"; poll and read of the master; TIOCGPKT where there is one.
pkt-flush     TIOCPKT on; the slave goes raw; the slave writes "abc", unread, then tcflush(TCOFLUSH) on the slave:
              poll and read of the master; the master writes "xyz", unread, then tcflush(TCIFLUSH) on the slave:
              the same, and a read of the slave (EAGAIN where the flush took "xyz"); then tcflush(TCIOFLUSH) on
              the slave: the same.
pkt-flow      TIOCPKT on; tcflow(TCOOFF) on the slave: poll and read; the slave writes "abc": its answer; poll and
              read; tcflow(TCOON) on the slave: poll and two reads.
pkt-ixon      TIOCPKT on; the slave clears IXON: poll and read; sets it again: poll and read; then sets VSTOP to ^X:
              poll and read; then VSTOP back to ^S: poll and read.
pkt-extproc   TIOCPKT on; the slave sets EXTPROC in its local modes with tcsetattr, and whether tcgetattr then
              gives it set: poll and read; then the slave clears ECHO: the same. Then TIOCEXT on the master with 1
              (Darwin and the BSDs): whether EXTPROC is then set, poll and read; then the slave sets ECHO again:
              poll and read.
pkt-hangup    TIOCPKT on; the slave writes "abc", unread, and closes its only descriptor: poll and three reads.
remote        TIOCREMOTE on the master (the slave in canonical mode); the master writes "ab" with no newline: the
              slave's read; the master writes nothing (a write of 0 bytes): the slave's read; the master writes
              "cd" with the erase character between: the slave's read; TIOCREMOTE off.
ucntl         TIOCUCNTL on the master; UIOCCMD(5) on the slave: its answer, poll and read of the master (its bytes
              as they are: the first is the command's number, not packet bits).
excl          TIOCEXCL on the slave; TIOCGEXCL; an open of the slave by its name; TIOCNXCL; the open again; then
              TIOCEXCL on the master, and an open of the slave by its name.
stop-start    TIOCSTOP on the master; the slave writes "abc": its answer; read of the master; TIOCSTART on the
              master; read of the master; then tcflow(TCOOFF) on the master, the slave writes "def", read of the
              master, tcflow(TCOON) on the master, read of the master.
queues        the slave writes 5 bytes: FIONREAD on the master, TIOCOUTQ on the slave; the master reads them, and
              the two again. The slave clears ECHO; the master writes "seven!!" (no newline): FIONREAD on the
              slave, TIOCOUTQ on the master, TIOCOUTQ on the slave; the master writes a newline: FIONREAD on the
              slave.
queues-echo   ECHO as the terminal was made (set): the master writes "seven!!" (no newline), nothing else written
              before: TIOCOUTQ on the slave (the echo the master has not read), FIONREAD on the master, TIOCOUTQ
              on the master, FIONREAD on the slave; the master's read; TIOCOUTQ on the slave after it.
gptpeer       TIOCGPTPEER on the master with O_RDWR|O_NOCTTY: the descriptor's name and the slave's.
sti           (Linux: dev.tty.legacy_tiocsti first) the slave goes raw; TIOCSTI of the byte "q" on the slave
              and on the master, the top process having no controlling terminal; a read of the slave after each,
              and of the master at the end.
sti-ctty      C, the top process's child, leads a session with the slave as its controlling terminal; the slave
              goes raw; C's TIOCSTI of "q" on its slave descriptor, and C's read of the slave then.
"""
import fcntl
import os
import select
import struct
import sys
import termios

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

SYS = os.uname().sysname
LINUX = SYS == "Linux"


def _io(group, num):
    return 0x20000000 | (ord(group) << 8) | num


def _iow_int(group, num):
    return 0x80000000 | (4 << 16) | (ord(group) << 8) | num


TIOCSTOP = None if LINUX else _io("t", 111)
TIOCSTART = None if LINUX else _io("t", 110)
TIOCREMOTE = None if LINUX else _iow_int("t", 105)
TIOCUCNTL = None if LINUX else _iow_int("t", 102)
UIOCCMD5 = None if LINUX else _io("u", 5)
TIOCEXT = None if LINUX else _iow_int("t", 96)
TIOCSTI = getattr(termios, "TIOCSTI", None) or (None if LINUX else 0x80000000 | (1 << 16) | (ord("t") << 8) | 114)
TIOCGPTPEER = 0x5441 if LINUX else None
TIOCGPKT = 0x80045438 if LINUX else None
TIOCGEXCL = 0x80045440 if LINUX else None
PKT_BITS = [("FLUSHREAD", 0x01), ("FLUSHWRITE", 0x02), ("STOP", 0x04), ("START", 0x08), ("NOSTOP", 0x10), ("DOSTOP", 0x20), ("IOCTL", 0x40)]


def call(fd, req, arg=0):
    """The ioctl with an int's address (or the bytes given) as its argument: "ok" or the errno's name."""
    if req is None:
        return "not defined here"
    try:
        fcntl.ioctl(fd, req, struct.pack("i", arg) if isinstance(arg, int) else arg)
        return "ok"
    except OSError as e:
        return kit.en(e.errno)


def get_int(fd, req):
    if req is None:
        return "not defined here"
    try:
        return str(struct.unpack("i", fcntl.ioctl(fd, req, struct.pack("i", 0)))[0])
    except OSError as e:
        return kit.en(e.errno)


def poll(fd):
    p = select.poll()
    p.register(fd, select.POLLIN | select.POLLPRI)
    got = p.poll(0)
    if not got:
        return "nothing"
    ev = got[0][1]
    return "|".join(n for n, v in kit.POLL_BITS if ev & v) or hex(ev)


def read_pkt(fd):
    try:
        b = os.read(fd, 64)
    except OSError as e:
        return kit.en(e.errno)
    if not b:
        return "end of file (0 bytes)"
    first = b[0]
    names = [n for n, v in PKT_BITS if first & v] or (["DATA"] if first == 0 else [hex(first)])
    rest = f", then {b[1:]!r}" if len(b) > 1 else ""
    return f"{len(b)} bytes, the first 0x{first:02x} ({'|'.join(names)}){rest}"


def read_plain(fd):
    try:
        b = os.read(fd, 64)
    except OSError as e:
        return kit.en(e.errno)
    return f"{len(b)} bytes {b!r}" if b else "end of file (0 bytes)"


def write(fd, data):
    try:
        return f"writes {os.write(fd, data)}"
    except OSError as e:
        return kit.en(e.errno)


def look(master, when, reads=1):
    items = [f"the master's poll {when}: {poll(master)}"]
    for i in range(reads):
        items.append(f"the master's read {when}{'' if reads == 1 else f' ({i + 1})'}: {read_pkt(master)}")
    return items


def pty():
    master, slave = os.openpty()
    kit.nonblocking(master)
    kit.nonblocking(slave)
    return master, slave


def setattr_(slave, change):
    a = termios.tcgetattr(slave)
    change(a)
    try:
        termios.tcsetattr(slave, termios.TCSANOW, a)
        return "ok"
    except termios.error as e:
        return kit.en(e.args[0])


def raw(slave):
    """tcsetattr on the slave with ICANON and ECHO cleared."""
    def change(a):
        a[3] &= ~(termios.ICANON | termios.ECHO)
    return setattr_(slave, change)


def extproc_now(slave, ext):
    try:
        return "set" if termios.tcgetattr(slave)[3] & ext else "clear"
    except termios.error as e:
        return kit.en(e.args[0])


def with_pty(f):
    def run():
        master, slave = pty()
        held = [master, slave]
        try:
            return f(master, slave, held)
        finally:
            for fd in held:
                try:
                    os.close(fd)
                except OSError:
                    pass
    return run


def pkt_on(master):
    return f"TIOCPKT on: {call(master, termios.TIOCPKT, 1)}"


@with_pty
def pkt_data(master, slave, held):
    items = [pkt_on(master), f"the slave's write of \"abc\": {write(slave, b'abc')}"]
    kit.pause(0.1)
    items += look(master, "after it")
    items.append(f"TIOCGPKT: {get_int(master, TIOCGPKT)}")
    return items


@with_pty
def pkt_flush(master, slave, held):
    items = [pkt_on(master), f"the slave goes raw: {raw(slave)}", f"the slave's write of \"abc\": {write(slave, b'abc')}"]
    kit.pause(0.1)
    items.append(f"tcflush(TCOFLUSH) on the slave: {kit.ok(termios.tcflush, slave, termios.TCOFLUSH)}")
    items += look(master, "after it", 2)
    items.append(f"the master's write of \"xyz\": {write(master, b'xyz')}")
    kit.pause(0.1)
    items.append(f"tcflush(TCIFLUSH) on the slave: {kit.ok(termios.tcflush, slave, termios.TCIFLUSH)}")
    items += look(master, "after it", 2)
    items.append(f"the slave's read then: {read_plain(slave)}")
    items.append(f"tcflush(TCIOFLUSH) on the slave: {kit.ok(termios.tcflush, slave, termios.TCIOFLUSH)}")
    items += look(master, "after that", 2)
    return items


@with_pty
def pkt_flow(master, slave, held):
    items = [pkt_on(master), f"tcflow(TCOOFF) on the slave: {kit.ok(termios.tcflow, slave, termios.TCOOFF)}"]
    items += look(master, "after it")
    items.append(f"the slave's write of \"abc\" then: {write(slave, b'abc')}")
    kit.pause(0.1)
    items += look(master, "after that write")
    items.append(f"tcflow(TCOON) on the slave: {kit.ok(termios.tcflow, slave, termios.TCOON)}")
    kit.pause(0.1)
    items += look(master, "after it", 2)
    return items


@with_pty
def pkt_ixon(master, slave, held):
    items = [pkt_on(master)]

    def iflag(on):
        def change(a):
            a[0] = a[0] | termios.IXON if on else a[0] & ~termios.IXON
        return change

    def vstop(c):
        def change(a):
            a[6][termios.VSTOP] = bytes([c])
        return change
    for what, change in (("clears IXON", iflag(False)), ("sets IXON again", iflag(True)), ("sets VSTOP to ^X", vstop(0x18)),
                         ("sets VSTOP back to ^S", vstop(0x13))):
        items.append(f"the slave {what}: {setattr_(slave, change)}")
        items += look(master, "after it")
    return items


@with_pty
def pkt_extproc(master, slave, held):
    items = [pkt_on(master)]
    ext = getattr(termios, "EXTPROC", 0o200000 if LINUX else 0x800)   # Linux's bits/termios.h; Darwin's and the BSDs' sys/termios.h

    def on(a):
        a[3] |= ext

    def echo(set_it):
        def change(a):
            a[3] = a[3] | termios.ECHO if set_it else a[3] & ~termios.ECHO
        return change
    items.append(f"the slave sets EXTPROC with tcsetattr: {setattr_(slave, on)}")
    items.append(f"EXTPROC then, as tcgetattr on the slave gives it: {extproc_now(slave, ext)}")
    items += look(master, "after it")
    items.append(f"the slave clears ECHO: {setattr_(slave, echo(False))}")
    items.append(f"EXTPROC then: {extproc_now(slave, ext)}")
    items += look(master, "after it")
    items.append(f"TIOCEXT on the master with 1: {call(master, TIOCEXT, 1)}")
    if TIOCEXT is not None:
        items.append(f"EXTPROC after TIOCEXT: {extproc_now(slave, ext)}")
        items += look(master, "after TIOCEXT")
        items.append(f"the slave sets ECHO again: {setattr_(slave, echo(True))}")
        items += look(master, "after it")
    return items


@with_pty
def pkt_hangup(master, slave, held):
    items = [pkt_on(master), f"the slave's write of \"abc\": {write(slave, b'abc')}"]
    kit.pause(0.1)
    items.append(f"the close of the slave's only descriptor: {kit.ok(os.close, slave)}")
    held.remove(slave)
    kit.pause(0.1)
    items += look(master, "after it", 3)
    return items


@with_pty
def remote(master, slave, held):
    items = [f"TIOCREMOTE on: {call(master, TIOCREMOTE, 1)}"]
    erase = termios.tcgetattr(slave)[6][termios.VERASE]
    for what, data in (("\"ab\", no newline", b"ab"), ("nothing (0 bytes)", b""), ("\"cd\" with the erase character between", b"c" + erase + b"d")):
        items.append(f"the master's write of {what}: {write(master, data)}")
        kit.pause(0.1)
        items.append(f"the slave's read after it: {read_plain(slave)}")
    items.append(f"TIOCREMOTE off: {call(master, TIOCREMOTE, 0)}")
    return items


@with_pty
def ucntl(master, slave, held):
    items = [f"TIOCUCNTL on: {call(master, TIOCUCNTL, 1)}"]
    items.append(f"UIOCCMD(5) on the slave: {call(slave, UIOCCMD5, 0)}")
    kit.pause(0.1)
    items.append(f"the master's poll after it: {poll(master)}")
    items.append(f"the master's read after it: {read_plain(master)}")
    return items


@with_pty
def excl(master, slave, held):
    name = os.ttyname(slave)

    def open_slave():
        try:
            fd = os.open(name, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except OSError as e:
            return kit.en(e.errno)
        os.close(fd)
        return "opens"
    items = [f"TIOCEXCL on the slave: {call(slave, termios.TIOCEXCL, 0)}", f"TIOCGEXCL on the slave: {get_int(slave, TIOCGEXCL)}",
             f"an open of the slave by its name then: {open_slave()}", f"TIOCNXCL on the slave: {call(slave, termios.TIOCNXCL, 0)}",
             f"an open of the slave by its name then: {open_slave()}", f"TIOCEXCL on the master: {call(master, termios.TIOCEXCL, 0)}",
             f"an open of the slave by its name then: {open_slave()}"]
    return items


@with_pty
def stop_start(master, slave, held):
    items = [f"TIOCSTOP on the master: {call(master, TIOCSTOP, 0)}", f"the slave's write of \"abc\" then: {write(slave, b'abc')}"]
    kit.pause(0.1)
    items.append(f"the master's read then: {read_plain(master)}")
    items.append(f"TIOCSTART on the master: {call(master, TIOCSTART, 0)}")
    kit.pause(0.1)
    items.append(f"the master's read then: {read_plain(master)}")
    items.append(f"tcflow(TCOOFF) on the master: {kit.ok(termios.tcflow, master, termios.TCOOFF)}")
    items.append(f"the slave's write of \"def\" then: {write(slave, b'def')}")
    kit.pause(0.1)
    items.append(f"the master's read then: {read_plain(master)}")
    items.append(f"tcflow(TCOON) on the master: {kit.ok(termios.tcflow, master, termios.TCOON)}")
    kit.pause(0.1)
    items.append(f"the master's read then: {read_plain(master)}")
    return items


@with_pty
def queues(master, slave, held):
    items = [f"the slave's write of 5 bytes: {write(slave, b'12345')}"]
    kit.pause(0.1)
    items += [f"FIONREAD on the master: {get_int(master, termios.FIONREAD)}", f"TIOCOUTQ on the slave: {get_int(slave, termios.TIOCOUTQ)}"]
    items.append(f"the master's read then: {read_plain(master)}")
    kit.pause(0.1)
    items += [f"FIONREAD on the master after that read: {get_int(master, termios.FIONREAD)}",
              f"TIOCOUTQ on the slave after that read: {get_int(slave, termios.TIOCOUTQ)}"]

    def echo_off(a):
        a[3] &= ~termios.ECHO
    items.append(f"the slave clears ECHO: {setattr_(slave, echo_off)}")
    items.append(f"the master's write of \"seven!!\": {write(master, b'seven!!')}")
    kit.pause(0.1)
    items += [f"FIONREAD on the slave: {get_int(slave, termios.FIONREAD)}", f"TIOCOUTQ on the master: {get_int(master, termios.TIOCOUTQ)}",
              f"TIOCOUTQ on the slave then: {get_int(slave, termios.TIOCOUTQ)}"]
    nl = write(master, b"\n")
    items.append(f"the master's write of a newline: {nl}")
    kit.pause(0.1)
    items.append(f"FIONREAD on the slave then: {get_int(slave, termios.FIONREAD)}")
    return items


@with_pty
def queues_echo(master, slave, held):
    items = [f"the master's write of \"seven!!\", ECHO set: {write(master, b'seven!!')}"]
    kit.pause(0.1)
    items += [f"TIOCOUTQ on the slave: {get_int(slave, termios.TIOCOUTQ)}", f"FIONREAD on the master: {get_int(master, termios.FIONREAD)}",
              f"TIOCOUTQ on the master: {get_int(master, termios.TIOCOUTQ)}", f"FIONREAD on the slave: {get_int(slave, termios.FIONREAD)}"]
    items.append(f"the master's read then: {read_plain(master)}")
    kit.pause(0.1)
    items.append(f"TIOCOUTQ on the slave after that read: {get_int(slave, termios.TIOCOUTQ)}")
    return items


@with_pty
def gptpeer(master, slave, held):
    if TIOCGPTPEER is None:
        return ["TIOCGPTPEER: not defined here"]
    try:
        fd = fcntl.ioctl(master, TIOCGPTPEER, os.O_RDWR | os.O_NOCTTY)
    except OSError as e:
        return [f"TIOCGPTPEER on the master: {kit.en(e.errno)}"]
    held.append(fd)
    same = os.ttyname(fd) == os.ttyname(slave)
    return [f"TIOCGPTPEER on the master: a descriptor, named {'as the slave is' if same else os.ttyname(fd) + ', the slave ' + os.ttyname(slave)}",
            f"its flags: {kit.flags_text(kit.raw_fcntl(fd, fcntl.F_GETFL))}"]


def legacy_tiocsti():
    p = "/proc/sys/dev/tty/legacy_tiocsti"
    try:
        with open(p) as f:
            return f.read().strip()
    except OSError as e:
        return kit.en(e.errno)


@with_pty
def sti(master, slave, held):
    items = [f"dev.tty.legacy_tiocsti: {legacy_tiocsti()}"] if LINUX else []
    items.append(f"the slave goes raw: {raw(slave)}")
    items.append(f"TIOCSTI of \"q\" on the slave: {call(slave, TIOCSTI, b'q')}")
    kit.pause(0.1)
    items.append(f"the slave's read then: {read_plain(slave)}")
    items.append(f"TIOCSTI of \"q\" on the master: {call(master, TIOCSTI, b'q')}")
    kit.pause(0.1)
    items.append(f"the slave's read then: {read_plain(slave)}")
    items.append(f"the master's read then: {read_plain(master)}")
    return items


@with_pty
def sti_ctty(master, slave, held):
    def c_side():
        os.close(master)
        kit.take_terminal(slave)
        r = raw(slave)
        sent = call(slave, TIOCSTI, b"q")
        kit.pause(0.1)
        return "; ".join([f"C's slave goes raw: {r}", f"C's TIOCSTI of \"q\" on its slave descriptor: {sent}", f"C's read of the slave then: {read_plain(slave)}"])
    text = kit.in_a_child(c_side, 10.0)
    items = [f"dev.tty.legacy_tiocsti: {legacy_tiocsti()}"] if LINUX else []
    return items + (text.split("; ") if text else ["C gave no answer within 10 s"])


CASES = [("pkt-data", pkt_data), ("pkt-flush", pkt_flush), ("pkt-flow", pkt_flow), ("pkt-ixon", pkt_ixon), ("pkt-extproc", pkt_extproc),
         ("pkt-hangup", pkt_hangup), ("remote", remote), ("ucntl", ucntl), ("excl", excl), ("stop-start", stop_start), ("queues", queues),
         ("queues-echo", queues_echo), ("gptpeer", gptpeer), ("sti", sti), ("sti-ctty", sti_ctty)]

if __name__ == "__main__":
    kit.main("master_modes", CASES)
