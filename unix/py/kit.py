"""Shared pieces of the one-line probes: each case of a probe prints one line, "case run N: item; item; ...".

A probe's processes write short records to one pipe (Log); the top process reads them back when the case is over
and makes the line from them. Nothing here is specific to one system."""
import errno
import fcntl
import os
import select
import signal
import sys
import termios
import time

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
