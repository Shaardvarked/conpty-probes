#!/usr/bin/env python3
"""Can a session leader stop leading its session or its group through setsid or setpgid? (linux/leader.c, for every
system.)

  python3 -I leader_calls.py RUNS

O (the top process) forks N, which leads nothing and stays in O's session, and L, which calls setsid; K is L's child
and leads a group of its own in L's session. L tries setsid again, setpgid(0, 0), and setpgid into K's group. O, L's
parent, tries setpgid(L, L) and setpgid(L, O's own group), and, for comparison, setpgid(N, N). X, a child of O and so
no parent of L or of N, tries setpgid(L, L) and setpgid(N, N). Every process is told to exit at the end, and any
still there is sent SIGKILL by its number. The interpreter's setsid gives no number: a setsid that did not fail is
given with whether getsid then says L leads its own session.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402


def sid_text(r):
    """After a setsid that did not fail (the interpreter's setsid gives no number): whether L now leads a session."""
    return "succeeds, and L leads a session of its own" if os.getsid(0) == os.getpid() else "succeeds, but L leads no session"


def run():
    log = kit.Log()
    done = kit.Gate()
    n = os.fork()
    if n == 0:
        done.wait(60)
        os._exit(0)
    l = os.fork()
    if l == 0:
        try:
            log.put("L", "a " + sid_text(os.setsid()))
        except OSError as e:
            log.put("L", "a " + kit.en(e.errno))
        k = os.fork()
        if k == 0:
            os.setpgid(0, 0)
            done.wait(60)
            os._exit(0)
        try:
            os.setpgid(k, k)
        except OSError:
            pass
        try:
            log.put("L", "b " + sid_text(os.setsid()))
        except OSError as e:
            log.put("L", "b " + kit.en(e.errno))
        log.put("L", "c " + kit.attempt(os.setpgid, 0, 0))
        log.put("L", "d " + kit.attempt(os.setpgid, 0, k))
        log.put("L", "e " + ("yes" if os.getsid(0) == os.getpid() and os.getpgid(0) == os.getpid() else "no"))
        log.put("L", f"ready {k}")
        done.wait(60)
        os._exit(0)

    def said(who, prefix, wait=4.0):
        for _ in range(int(wait / 0.05)):
            for _, w, what in log.read(0.05):
                if w == who and what.startswith(prefix):
                    return what[len(prefix):]
        return None

    items = []
    ready = said("L", "ready ")
    k = int(ready) if ready and ready.isdigit() else None
    if k is None:
        items.append("L did not get ready")
    else:
        items += [f"L's first setsid: {said('L', 'a ', 0.1)}", f"L's second setsid: {said('L', 'b ', 0.1)}",
                  f"setpgid(0, 0) by L: {said('L', 'c ', 0.1)}", f"setpgid(0, K's group) by L: {said('L', 'd ', 0.1)}",
                  f"L still leads its session and its group after those calls: {said('L', 'e ', 0.1)}",
                  f"setpgid(L, L) by O, L's parent: {kit.attempt(os.setpgid, l, l)}",
                  f"setpgid(L, O's group) by O: {kit.attempt(os.setpgid, l, os.getpgrp())}",
                  f"setpgid(N, N) by O, N's parent: {kit.attempt(os.setpgid, n, n)}"]

        def by_x():
            return "; ".join([f"setpgid(L, L) by X, not L's parent: {kit.attempt(os.setpgid, l, l)}",
                              f"setpgid(N, N) by X, not N's parent: {kit.attempt(os.setpgid, n, n)}"])
        text = kit.in_a_child(by_x, 5.0)
        items += text.split("; ") if text else ["X gave no answer"]
    done.open(4)
    kit.reap(l, 3.0)
    kit.reap(n, 3.0)
    if k is not None and kit.ps_state(k) not in ("gone",):
        kit.end_all([k])
    log.close()
    return items


if __name__ == "__main__":
    kit.main("leader_calls", [("leader", run)])
