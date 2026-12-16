"""Shared pieces of the one-line probes: each case of a probe prints one line, "case run N: item; item; ...".

A probe's processes write short records to one pipe (Log); the top process reads them back when the case is over
and makes the line from them. Nothing here is specific to one system."""
import errno
import fcntl
import os
import select
import signal
import stat
import subprocess
import sys
import termios
import time

try:                                    # libc called directly, for the calls whose own return value and errno are wanted
    import ctypes
    LIBC = ctypes.CDLL(None, use_errno=True)
except Exception:                        # a Python without ctypes: the cases that need it say "not run here"
    ctypes = LIBC = None

NAMES = {}
for _n in sorted(dir(signal)):
    if _n.startswith("SIG") and not _n.startswith("SIG_") and _n not in ("SIGCLD", "SIGPOLL", "SIGIOT", "SIGRTMIN", "SIGRTMAX"):
        NAMES.setdefault(int(getattr(signal, _n)), _n)


def en(e):
    """errno's name."""
    return errno.errorcode.get(e, f"errno {e}")


def attempt(f, *a):
    """The call's value as text, "ok" for None, or the errno's name."""
    try:
        r = f(*a)
        return "ok" if r is None else str(r)
    except OSError as e:
        return en(e.errno)


def status(st):
    if os.WIFEXITED(st):
        return f"exited {os.WEXITSTATUS(st)}"
    if os.WIFSIGNALED(st):
        return f"killed by {NAMES.get(os.WTERMSIG(st), os.WTERMSIG(st))}"
    if os.WIFSTOPPED(st):
        return f"stopped by {NAMES.get(os.WSTOPSIG(st), os.WSTOPSIG(st))}"
    return f"status {st:#x}"


class Log:
    """A pipe that every process of a case writes "who what" records to."""

    def __init__(self):
        self.r, self.w = os.pipe()
        self.all = []
        fcntl.fcntl(self.r, fcntl.F_SETFL, os.O_NONBLOCK)

    def put(self, who, what):
        os.write(self.w, f"{time.monotonic()!r}\t{who}\t{what}\n".encode())      # the whole number: callers compare it with their own clock readings

    def catch(self, who, *sigs):
        """Handlers that record each of the signals as "got SIGX"."""
        for s in sigs:
            signal.signal(s, lambda n, f, who=who: self.put(who, f"got {NAMES.get(n, n)}"))

    def read(self, settle=0.25):
        """Every (time, who, what) written so far, in time order; waits until nothing new has come for `settle` seconds."""
        buf = b""
        while True:
            ready, _, _ = select.select([self.r], [], [], settle)
            if not ready:
                break
            try:
                chunk = os.read(self.r, 65536)
            except BlockingIOError:
                continue
            if not chunk:
                break
            buf += chunk
        for line in buf.decode(errors="replace").splitlines():
            t, who, what = line.split("\t", 2)
            self.all.append((float(t), who, what))
        self.all.sort()
        return list(self.all)

    def close(self):
        os.close(self.r)
        os.close(self.w)


def got(records, since=None, until=None):
    """"F SIGINT, L SIGHUP" for the "got SIGX" records in a time window; "nobody" when there is none."""
    seen = []
    for t, who, what in records:
        if what.startswith("got ") and (since is None or t >= since) and (until is None or t < until):
            item = f"{who} {what[4:]}"
            if item not in seen:
                seen.append(item)
    return ", ".join(sorted(seen)) or "nobody"


class Gate:
    """A pipe one process waits on and another opens: wait() returns when open() was called (or the opener is gone)."""
    made = []

    def __init__(self):
        self.r, self.w = os.pipe()
        Gate.made.append(self)

    def close(self):
        """Closes both ends in the calling process; a second call does nothing."""
        for fd in (self.r, self.w):
            if fd is not None:
                os.close(fd)
        self.r = self.w = None

    @classmethod
    def close_all(cls):
        """The top process calls this when a case is over: every gate the case made is closed here."""
        for g in cls.made:
            g.close()
        cls.made.clear()

    def wait(self, timeout=10.0):
        ready, _, _ = select.select([self.r], [], [], timeout)
        return bool(ready) and os.read(self.r, 1) == b"g"

    def open(self, n=1):
        os.write(self.w, b"g" * n)


def pause(seconds):
    """Sleeps the whole time even when signal handlers run."""
    end = time.monotonic() + seconds
    while True:
        left = end - time.monotonic()
        if left <= 0:
            return
        time.sleep(left)


def take_terminal(slave):
    """Makes the caller a session leader with the slave as its controlling terminal."""
    os.setsid()
    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)


def _wait(pid, timeout):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            p, st = os.waitpid(pid, os.WNOHANG)
        except ChildProcessError:
            return "not a child"
        if p:
            return status(st)
        time.sleep(0.005)
    return None


def reap(pid, timeout=3.0):
    """The child's wait status in words. One that has not ended in time is killed, and never waited for without a limit."""
    r = _wait(pid, timeout)
    if r is not None:
        return r
    try:
        os.kill(pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    return "still running, killed by the probe" if _wait(pid, 1.0) is not None else "not ended by the probe's SIGKILL either"


def timed_reap(pid, timeout=3.0):
    """(wait status in words, seconds until the child could be reaped as "N.NNN s")."""
    t0 = time.monotonic()
    text = reap(pid, timeout)
    return text, f"{time.monotonic() - t0:.3f} s"


def nonblocking(fd):
    fcntl.fcntl(fd, fcntl.F_SETFL, fcntl.fcntl(fd, fcntl.F_GETFL) | os.O_NONBLOCK)


class Aside:
    """Runs f() in a child of its own, so that a call that does not return cannot hold the caller. f returns text."""

    def __init__(self, f, close=()):
        self.r, w = os.pipe()
        self.pid = os.fork()
        if self.pid == 0:
            for fd in close:
                os.close(fd)
            try:
                text = f()
            except OSError as e:
                text = en(e.errno)
            os.write(w, text.encode())
            os._exit(0)
        os.close(w)
        self.text = None

    def result(self, timeout):
        """What f returned, or None while it has not returned."""
        if self.text is None and select.select([self.r], [], [], timeout)[0]:
            self.text = os.read(self.r, 4096).decode() or "ended without a result"
        return self.text

    def end(self):
        """Ends the helper. False when SIGKILL did not end it within 2 s."""
        try:
            os.kill(self.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        ended = _wait(self.pid, 2.0) is not None
        os.close(self.r)
        return ended


def end_all(pids):
    for p in pids:
        try:
            os.kill(p, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass


TIMES = {1: "once", 2: "twice"}


class Signals:
    """Counts the signals whose handlers ran in one process, whatever becomes of the process afterwards.

    The top process makes one of these before it forks. The process to be watched installs its handlers and calls
    watch(): from then on the interpreter's own C handler writes each signal's number to a pipe at the moment it
    runs. The top process calls take() to get, as words, what ran since its last take(): "SIGHUP once, SIGCONT
    once", or "no signal". Two signals of one kind that are pending together reach a process as one, so "once" is
    one run of the handler. The order in which handlers ran is not given. SIGALRM is left out: a probe uses it as
    its own timer."""

    def __init__(self):
        self.r, self.w = os.pipe()
        os.set_blocking(self.r, False)
        os.set_blocking(self.w, False)

    def watch(self, *sigs):
        for s in sigs:
            signal.signal(s, lambda n, f: None)
        signal.set_wakeup_fd(self.w, warn_on_full_buffer=False)

    def take(self):
        seen = []
        while True:
            try:
                chunk = os.read(self.r, 4096)
            except BlockingIOError:
                break
            if not chunk:
                break
            seen += [n for n in chunk if n != signal.SIGALRM]      # SIGALRM is a probe's own timer
        if not seen:
            return "no signal"
        return ", ".join(f"{NAMES.get(n, n)} {TIMES.get(seen.count(n), f'{seen.count(n)} times')}" for n in sorted(set(seen)))

    def close(self):
        os.close(self.r)
        os.close(self.w)


def unwatched(*sigs):
    """For a process that must not write to the pipe of the process it was forked from: no counting, and the named
    signals at their default action."""
    signal.set_wakeup_fd(-1)
    for s in sigs:
        signal.signal(s, signal.SIG_DFL)


def ps_state(pid):
    """The state ps gives for a process, or "gone". A "<" or "N" (priority) and the CPU number that some systems add
    after a "/" are left out."""
    r = subprocess.run(["/bin/ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True)
    s = r.stdout.strip().split("/")[0].replace("<", "").replace("N", "")
    return s or "gone"


def ps_pending(pid):
    """The pending signals ps gives for a process, by name, where the system's ps shows them (Darwin's shows none
    for any process): "none", "SIGHUP", "not shown by ps here", or "gone"."""
    if os.uname().sysname == "Darwin":
        return "not shown by ps here"
    r = subprocess.run(["/bin/ps", "-o", "sig=", "-p", str(pid)], capture_output=True, text=True)
    s = r.stdout.strip()
    if not s:
        return "gone" if r.returncode else "not shown by ps here"
    try:
        mask = int(s, 16)
    except ValueError:
        return f"ps printed {s}"
    return ", ".join(NAMES.get(n, str(n)) for n in range(1, 65) if mask >> (n - 1) & 1) or "none"


def raw_fcntl(fd, cmd, arg=None):
    """libc's fcntl, called directly with errno set to 0 first: (return value, errno's name or None when errno is
    still 0)."""
    f = LIBC.fcntl
    f.restype = ctypes.c_int
    f.argtypes = [ctypes.c_int, ctypes.c_int]
    ctypes.set_errno(0)
    r = f(fd, cmd) if arg is None else f(fd, cmd, ctypes.c_int(arg))
    e = ctypes.get_errno()
    return r, (en(e) if e else None)


def flags_text(pair):
    """What F_GETFL gave, in words: the access mode and whether O_NONBLOCK is set; other bits are not shown."""
    r, err = pair
    if r < 0:
        return f"returns {r}, {err}" if err else f"returns {r} and leaves errno 0"
    mode = {os.O_RDONLY: "read-only", os.O_WRONLY: "write-only", os.O_RDWR: "read-write"}.get(r & os.O_ACCMODE, "access mode 3")
    return f"{mode}, {'non-blocking' if r & os.O_NONBLOCK else 'blocking'}"


def call_text(pair):
    """A raw call's result in words: "0", or "-1, ENOTTY"."""
    r, err = pair
    return str(r) if r >= 0 else (f"{r}, {err}" if err else f"{r} and leaves errno 0")


def raw_read(fd, n):
    """libc's read, called directly, so that a read which a signal interrupts is seen as such (the interpreter's own
    read starts again without saying so): (the bytes, None) or (None, errno's name)."""
    f = LIBC.read
    f.restype = ctypes.c_ssize_t
    f.argtypes = [ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t]
    buf = ctypes.create_string_buffer(n)
    ctypes.set_errno(0)
    r = f(fd, buf, n)
    e = ctypes.get_errno()
    return (buf.raw[:r], None) if r >= 0 else (None, en(e))


def read_text(fd, n=16):
    """One read through the interpreter, in words."""
    try:
        d = os.read(fd, n)
    except OSError as e:
        return en(e.errno)
    return "end of file (0 bytes)" if not d else f"{len(d)} bytes"


def write_text(fd, data=b"x"):
    try:
        return f"writes {os.write(fd, data)}"
    except OSError as e:
        return en(e.errno)


def ready_text(fd):
    """select with a zero timeout on one descriptor, in words."""
    try:
        r, w, x = select.select([fd], [fd], [fd], 0)
    except OSError as e:
        return en(e.errno)
    return ", ".join(n for n, got in (("readable", r), ("writable", w), ("exceptional", x)) if got) or "nothing ready"


POLL_BITS = [(n, getattr(select, n)) for n in ("POLLIN", "POLLPRI", "POLLOUT", "POLLERR", "POLLHUP", "POLLNVAL") if hasattr(select, n)]


def poll_text(fd):
    """poll for POLLIN and POLLOUT with a zero timeout on one descriptor: the bits it returned, by name."""
    try:
        p = select.poll()
        p.register(fd, select.POLLIN | select.POLLOUT)
        got = p.poll(0)
    except OSError as e:
        return en(e.errno)
    if not got:
        return "nothing"
    ev = got[0][1]
    rest = ev & ~sum(v for _, v in POLL_BITS)
    return "|".join([n for n, v in POLL_BITS if ev & v] + ([f"{rest:#x}"] if rest else []))


def fstat_text(fd):
    try:
        st = os.fstat(fd)
    except OSError as e:
        return en(e.errno)
    return "a character device" if stat.S_ISCHR(st.st_mode) else f"mode {st.st_mode:o}"


def group_text(f, names):
    """A call that gives a process group or session number, in words: names is {number: whose it is}."""
    try:
        v = f()
    except OSError as e:
        return en(e.errno)
    return names.get(v, "another number")


def ok(f, *a):
    """"succeeds", or the errno's name, for a call whose value is not wanted (termios calls too)."""
    try:
        f(*a)
    except OSError as e:
        return en(e.errno)
    except termios.error as e:
        return en(e.args[0])
    return "succeeds"


def kill_text(pid, sig):
    """kill through the interpreter: "0" or the errno's name. Never called with 0, 1 or -1."""
    assert pid not in (0, 1, -1)
    try:
        os.kill(pid, sig)
    except OSError as e:
        return en(e.errno)
    return "0"


def raw_kill(pid, sig, posix):
    """Darwin's kill system call with its third argument, which libc's kill sets to 1: "0" or the errno's name."""
    assert pid not in (0, 1, -1)
    f = LIBC.syscall
    f.restype = ctypes.c_int
    f.argtypes = [ctypes.c_int]                  # the rest are variadic
    ctypes.set_errno(0)
    r = f(37, ctypes.c_int(pid), ctypes.c_int(sig), ctypes.c_int(posix))
    return "0" if r == 0 else en(ctypes.get_errno())


def wait_end(pid, timeout):
    """(seconds, wait status) once the child can be reaped, looking every 2 ms; None when it cannot within timeout."""
    t0 = time.monotonic()
    while True:
        got, st = os.waitpid(pid, os.WNOHANG)
        if got == pid:
            return time.monotonic() - t0, st
        if time.monotonic() - t0 >= timeout:
            return None
        time.sleep(0.002)


def in_a_child(f, timeout=10.0):
    """Runs f() in a child and gives its text, or None when it has not answered in time (the child is then killed)."""
    a = Aside(f)
    text = a.result(timeout)
    a.end()
    return text


def header(name):
    u = os.uname()
    print(f"== {name} {u.sysname} {u.release} {u.machine}", flush=True)


def main(name, cases):
    """cases: [(case name, function returning the list of items)]. Prints one line a case a run."""
    runs = int(sys.argv[1]) if len(sys.argv) > 1 else 1
    only = sys.argv[2:] or None
    header(name)
    for case, f in cases:
        if only and case not in only:
            continue
        for n in range(1, runs + 1):
            try:
                items = f()
            except Exception as e:                      # a case that cannot run here says so and the others go on
                items = [f"not run here: {e.__class__.__name__} {e}"]
            Gate.close_all()
            print(f"{case} run {n}: " + "; ".join(items), flush=True)
