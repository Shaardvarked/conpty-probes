#!/usr/bin/env python3
"""A stopped process is sent SIGHUP or SIGTERM: does it die at once, or does the signal wait for a SIGCONT?

  python3 -I stopped_signal.py RUNS [case ...]

The top process forks a child, which leads a group of its own, and stops it with SIGSTOP (and waits until the
stop is reported). Then it sends the signal, and for one second looks every 2 ms whether the child can be reaped.
If the child is still there, the top process looks at it (ps; pending signals as ps shows them, on the systems
whose ps shows them), sends SIGCONT, and looks again for half a second.

default-SIGHUP, default-SIGTERM   the child has SIGHUP, SIGTERM and SIGCONT at their default actions.
handler-SIGHUP, handler-SIGTERM   the child counts that signal and SIGCONT.

No terminal is involved. A child that is alive at the end is sent SIGKILL and reaped.
"""
import os
import signal
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

CASES = [f"{mode}-{s}" for mode in ("default", "handler") for s in ("SIGHUP", "SIGTERM")]


def gone(pid, timeout):
    r = kit.wait_end(pid, timeout)
    return None if r is None else f"died in {r[0]:.3f} s, {kit.status(r[1])}"


def run(case):
    mode, name = case.split("-")
    sig = getattr(signal, name)
    count = kit.Signals()
    ready, done = kit.Gate(), kit.Gate()
    pid = os.fork()
    if pid == 0:
        try:
            os.setpgid(0, 0)
            if mode == "handler":
                count.watch(sig, signal.SIGCONT)
            else:
                kit.unwatched(signal.SIGHUP, signal.SIGTERM, signal.SIGCONT)
            ready.open()
            done.wait(120)
        finally:
            os._exit(0)
    try:
        os.setpgid(pid, pid)
    except OSError:
        pass
    if not ready.wait(20):
        kit.end_all([pid])
        kit.reap(pid, 2.0)
        return ["the child did not get ready"]
    os.kill(pid, signal.SIGSTOP)
    _, st = os.waitpid(pid, os.WUNTRACED)
    items = [f"the child after SIGSTOP: {kit.status(st)}, ps {kit.ps_state(pid)}"]
    os.kill(pid, sig)
    end = gone(pid, 1.0)
    items.append(f"the child after {name}, sent while it is stopped: " + (end or "alive one second later"))
    if end is None:
        items.append(f"ps for the child one second after {name}: {kit.ps_state(pid)}")
        items.append(f"the child's pending signals one second after {name}: {kit.ps_pending(pid)}")
        if mode == "handler":
            items.append(f"handlers that ran in the child from {name} to one second after it: {count.take()}")
        os.kill(pid, signal.SIGCONT)
        end = gone(pid, 0.5)
        items.append("the child after SIGCONT: " + (end or "alive half a second later"))
        if end is None:
            if mode == "handler":
                items.append(f"handlers that ran in the child from SIGCONT to half a second after it: {count.take()}")
            items.append(f"ps for the child half a second after SIGCONT: {kit.ps_state(pid)}")
            done.open()
            items.append(f"the child's wait status once told to exit: {kit.reap(pid, 3.0)}")
    count.close()
    return items


if __name__ == "__main__":
    kit.main("stopped_signal", [(c, lambda c=c: run(c)) for c in CASES])
