#!/usr/bin/env python3
"""A stopped process (SIGSTOP) is sent SIGHUP or SIGTERM.

mode "default": the signal is at its default action.  Does the process die at
once, or stay stopped until SIGCONT?
mode "handler": a handler is installed.  Does it run before a SIGCONT?

The child is in a group of its own; the parent watches it with waitpid and ps.
Output: one line per run.  Run as: python3 -I stopped_signal.py RUNS
"""
import os
import select
import signal
import subprocess
import sys
import time


def ps_stat(pid):
    r = subprocess.run(["/bin/ps", "-o", "stat=", "-p", str(pid)],
                       capture_output=True, text=True)
    return r.stdout.strip() or "-"


def child(mode, sig, w):
    os.setpgid(0, 0)
    if mode == "handler":
        signal.signal(sig, lambda s, f: os.write(w, b"H"))
        signal.signal(signal.SIGCONT, lambda s, f: os.write(w, b"C"))
    os.write(w, b"R")
    while True:
        time.sleep(0.005)


def drain(r, timeout):
    out = b""
    end = time.monotonic() + timeout
    while True:
        left = end - time.monotonic()
        if left <= 0:
            break
        ready, _, _ = select.select([r], [], [], left)
        if not ready:
            break
        chunk = os.read(r, 100)
        if not chunk:
            break
        out += chunk
    return out.decode()


def poll_dead(pid, timeout):
    """Return (seconds, status) if the child ends within timeout, else None."""
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        got, status = os.waitpid(pid, os.WNOHANG)
        if got == pid:
            return time.monotonic() - t0, status
        time.sleep(0.002)
    return None


def describe(status):
    if os.WIFSIGNALED(status):
        return "killed by %s" % signal.Signals(os.WTERMSIG(status)).name
    if os.WIFEXITED(status):
        return "exit %d" % os.WEXITSTATUS(status)
    return "status 0x%x" % status


def run(mode, sig):
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(r)
        try:
            child(mode, sig, w)
        finally:
            os._exit(0)
    os.close(w)
    try:
        os.setpgid(pid, pid)
    except OSError:
        pass
    assert os.read(r, 1) == b"R"
    os.kill(pid, signal.SIGSTOP)
    got, status = os.waitpid(pid, os.WUNTRACED)
    assert os.WIFSTOPPED(status)
    res = []
    res.append("stopped(ps %s)" % ps_stat(pid))
    os.kill(pid, sig)
    dead = poll_dead(pid, 1.0)
    if dead:
        res.append("after %s: died in %.3fs, %s" % (sig.name, dead[0], describe(dead[1])))
        os.close(r)
        return "; ".join(res)
    before = drain(r, 0.05)
    res.append("after %s: alive 1.0s, ps %s, handler output before CONT %r"
               % (sig.name, ps_stat(pid), before))
    os.kill(pid, signal.SIGCONT)
    dead = poll_dead(pid, 0.5)
    after = drain(r, 0.3)
    if dead:
        res.append("after CONT: died in %.3fs, %s, output %r" % (dead[0], describe(dead[1]), after))
    else:
        res.append("after CONT: alive, ps %s, output %r" % (ps_stat(pid), after))
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
    os.close(r)
    return "; ".join(res)


def kernel():
    u = os.uname()
    tags = [p[5:].split("/")[0] for p in u.version.replace(";", " ").split() if p.startswith("root:xnu")]
    return " ".join([u.sysname, u.release, u.machine] + tags)


def main():
    runs = int(sys.argv[1]) if len(sys.argv) > 1 else 3
    print("== stopped_signal", kernel())
    for mode in ("default", "handler"):
        for sig in (signal.SIGHUP, signal.SIGTERM):
            for i in range(runs):
                print("%-7s %-7s run %d: %s" % (mode, sig.name, i + 1, run(mode, sig)), flush=True)


main()
