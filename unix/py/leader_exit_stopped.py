#!/usr/bin/env python3
"""What a session leader's exit sends to a foreground group that has a stopped member, and what becomes of a read of
the slave that was blocked at that moment.

  python3 -I leader_exit_stopped.py RUNS [case ...]

The top process holds the master of a pty. L leads a new session with the slave as its controlling terminal. T is
L's child and leads a group of its own, which L makes the terminal's foreground group. Every process holds the
slave. L exits by _exit and is reaped by the top process, which looks one second later.

fg-leader-stopped                T is stopped (SIGSTOP from the top process) and counts SIGHUP and SIGCONT. R, T's
                                 child in T's group, is blocked in a read of the slave. B, L's child, runs in a
                                 background group of its own. R and B count SIGHUP and SIGCONT. The master is open.
fg-leader-stopped-master-closed  the same, but the top process closes the master 0.5 s before L exits.
fg-leader-stopped-default-hup    as the first, but T has SIGHUP at its default action (it counts SIGCONT).
all-running                      as the first, but nobody is stopped.
orphaned-fg-member-stopped       T leaves a child F in its group and exits, and L reaps T; then the top process
                                 stops F, which counts SIGHUP and SIGCONT; then L exits. A second after that the
                                 top process sends F SIGCONT and looks again half a second later.
orphaned-fg-member-stopped-default-hup
                                 the same, but F has SIGHUP and SIGCONT at their default actions.

R reads through a blocking descriptor of its own (a separate open of the slave), with libc's read called directly,
so that a read which a signal interrupts is seen: R counts those and reads again. "Pending signals" are what ps
shows for a process, on the systems whose ps shows them. At the end every process the case started is told to exit,
and any that ps still shows is sent SIGKILL by its number.
"""
import os
import signal
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

CASES = ["fg-leader-stopped", "fg-leader-stopped-master-closed", "fg-leader-stopped-default-hup", "all-running", "orphaned-fg-member-stopped",
         "orphaned-fg-member-stopped-default-hup"]
BOTH = (signal.SIGHUP, signal.SIGCONT)


def reader(name, log, done):
    fd = os.open(name, os.O_RDWR | os.O_NOCTTY)
    log.put("R", "reading")
    while True:
        data, err = kit.raw_read(fd, 10)
        if err == "EINTR":
            log.put("R", "interrupted")
            continue
        log.put("R", f"returned {'end of file (0 bytes)' if data == b'' else f'{len(data)} bytes'}" if err is None else f"failed with {err}")
        break
    done.wait(120)
    os._exit(0)


def leader(case, master, slave, name, sig, log, ready, leave, done, pid_w):
    os.close(master)
    kit.take_terminal(slave)
    sig["L"].watch(*BOTH)
    signal.signal(signal.SIGTTOU, signal.SIG_IGN)
    orphaned = case.startswith("orphaned")
    go = kit.Gate()
    if not orphaned:
        b = os.fork()
        if b == 0:
            os.setpgid(0, 0)
            sig["B"].watch(*BOTH)
            ready.open()
            done.wait(120)
            os._exit(0)
        os.setpgid(b, b)
        os.write(pid_w, f"B {b}\n".encode())
    t = os.fork()
    if t == 0:
        os.setpgid(0, 0)
        go.wait(30)
        if orphaned:
            f = os.fork()
            if f == 0:
                if case.endswith("default-hup"):
                    kit.unwatched(*BOTH)
                else:
                    sig["F"].watch(*BOTH)
                ready.open()
                done.wait(120)
                os._exit(0)
            os.write(pid_w, f"F {f}\n".encode())
            os._exit(0)
        r = os.fork()
        if r == 0:
            sig["R"].watch(*BOTH)
            reader(name, log, done)
        os.write(pid_w, f"R {r}\n".encode())
        if case.endswith("default-hup"):
            kit.unwatched(signal.SIGHUP)
            sig["T"].watch(signal.SIGCONT)
        else:
            sig["T"].watch(*BOTH)
        ready.open()
        done.wait(120)
        os._exit(0)
    os.setpgid(t, t)
    os.tcsetpgrp(slave, t)
    os.write(pid_w, f"T {t}\n".encode())
    go.open()
    if orphaned:
        os.waitpid(t, 0)
        os.write(pid_w, ("fg " + ("T's group" if os.tcgetpgrp(slave) == t else "another group") + "\n").encode())
    leave.wait(120)
    os._exit(0)


def stop(pid):
    """SIGSTOP, then ps until it shows the process stopped (2 s at most): the state ps gave last."""
    os.kill(pid, signal.SIGSTOP)
    for _ in range(100):
        s = kit.ps_state(pid)
        if s.startswith("T") or s == "gone":
            break
        kit.pause(0.02)
    return s


def read_state(log):
    """What R's read has done so far: (how it stands, how many times a signal interrupted it)."""
    recs = [what for _, who, what in log.read(0.05) if who == "R"]
    end = [w for w in recs if w.startswith(("returned", "failed"))]
    return (end[0] if end else ("still blocked" if "reading" in recs else "not started")), recs.count("interrupted")


def run(case):
    orphaned = case.startswith("orphaned")
    master, slave = os.openpty()
    name = os.ttyname(slave)
    sig = {k: kit.Signals() for k in ("L", "T", "R", "B", "F")}
    log = kit.Log()
    ready, leave, done = kit.Gate(), kit.Gate(), kit.Gate()
    pid_r, pid_w = os.pipe()
    lpid = os.fork()
    if lpid == 0:
        try:
            os.close(pid_r)
            leader(case, master, slave, name, sig, log, ready, leave, done, pid_w)
        finally:
            os._exit(1)
    os.close(slave)
    os.close(pid_w)
    want = {"T", "F", "fg"} if orphaned else {"T", "R", "B"}
    got, buf = {}, b""
    while not want.issubset(got) and kit.select.select([pid_r], [], [], 20)[0]:
        chunk = os.read(pid_r, 200)
        if not chunk:
            break
        buf += chunk
        *lines, buf = buf.split(b"\n")
        for line in lines:
            k, v = line.decode().split(" ", 1)
            got[k] = v
    os.close(pid_r)
    watched = ["F"] if orphaned else ["T", "R", "B"]
    pids = {k: int(got[k]) for k in ("T", "R", "B", "F") if k in got}

    def finish(items):
        done.open(8)
        kit.pause(0.3)
        left = [k for k in sorted(pids) if kit.ps_state(pids[k]) != "gone"]
        kit.end_all([pids[k] for k in left])
        for s in sig.values():
            s.close()
        log.close()
        return items

    if not want.issubset(got) or not all(ready.wait(20) for _ in range(1 if orphaned else 2)):
        kit.end_all([lpid])
        kit.reap(lpid, 2.0)
        os.close(master)
        return finish(["the processes did not get ready"])
    kit.pause(0.3)                                             # R is in its read by now
    items = []
    if orphaned:
        items.append(f"the terminal's foreground group once T is reaped: {got['fg']}")
    victim = None if case == "all-running" else ("F" if orphaned else "T")
    if victim:
        items.append(f"ps for {victim} after the top process's SIGSTOP: {stop(pids[victim])}")
    for k in watched + ["L"]:
        sig[k].take()                                          # what ran before this point is not part of the case
    if orphaned:
        items.append(f"pending signals of F before L's exit: {kit.ps_pending(pids['F'])}")
    if case.endswith("master-closed"):
        os.close(master)
        master = None
        kit.pause(0.5)
        items.append(f"handlers that ran from the master's close to 0.5 s after it, in L: {sig['L'].take()}")
        items += [f"in {k}: {sig[k].take()}" for k in watched]
        state, n = read_state(log)
        items.append(f"R's read by then: {state}")
        items.append(f"times a signal interrupted R's read by then: {n}")
    leave.open()
    items.append(f"L's wait status: {kit.reap(lpid, 5.0)}")
    kit.pause(1.0)
    if case.endswith("default-hup"):
        who = [k for k in watched if k != "F"]
    else:
        who = watched
    if who:
        items.append(f"handlers that ran from L's exit to 1 s after it, in {who[0]}: {sig[who[0]].take()}")
        items += [f"in {k}: {sig[k].take()}" for k in who[1:]]
    items += [f"ps for {k} 1 s after L's exit: {kit.ps_state(pids[k])}" for k in watched]
    if orphaned:
        items.append(f"pending signals of F then: {kit.ps_pending(pids['F'])}")
        items.append(f"kill(F, SIGCONT) from the top process then: {kit.kill_text(pids['F'], signal.SIGCONT)}")
        kit.pause(0.5)
        if not case.endswith("default-hup"):
            items.append(f"handlers that ran in F from that SIGCONT to 0.5 s after it: {sig['F'].take()}")
        items.append(f"ps for F 0.5 s after that SIGCONT: {kit.ps_state(pids['F'])}")
    else:
        state, n = read_state(log)
        items.append(f"R's read 1 s after L's exit: {state}")
        items.append(f"times a signal interrupted R's read in all: {n}")
    if master is not None:
        os.close(master)
    return finish(items)


if __name__ == "__main__":
    kit.main("leader_exit_stopped", [(c, lambda c=c: run(c)) for c in CASES])
