#!/usr/bin/env python3
"""A session leader ended by a signal other than SIGKILL, a leader's TIOCNOTTY with SIGHUP blocked, and TIOCNOTTY on
the slave from outside its session (the eighth batch).

  python3 -I leader_ends.py RUNS [case ...]

The cases whose names begin "leader-" are master_end.py's set-up (its head says it in full): the top process holds
the master, non-blocking; L leads a session with the slave as its controlling terminal; D is L's child, in L's
group, the terminal's foreground group, holds the slave and counts SIGHUP and SIGCONT. leader-exits, leader-killed
and leader-notty are master_end.py's own cases, run unchanged here as controls. The others end with fewer steps than
master_end.py's: after L's end, D writes on its slave descriptor, closes it, opens /dev/tty (and writes there and
closes it), and exits; the master is looked at after each step (two polls of zero timeout, for POLLIN and for
POLLOUT, and one read of up to 16 bytes).

leader-killed-term  as master_end.py's leader-killed, but the top process's signal to L is SIGTERM (L has it at its
                    default action).
leader-killed-hup   the same with SIGHUP.
leader-notty-blocked
                    as master_end.py's leader-notty, but L blocks SIGHUP (pthread_sigmask) before its TIOCNOTTY (it
                    does so after D was forked, so D's mask is not changed). 0.3 s after the TIOCNOTTY: D's handlers,
                    ps for L, the signals pending in L (sigpending), the master, and D's write. Then L unblocks
                    SIGHUP; 0.3 s later, whether L can be reaped (and its wait status), and ps for it where it cannot.
                    A living L is then told to exit.
outsider-notty      before L's exit, two children of the top process call TIOCNOTTY on a descriptor of the slave
                    that each opens by its name (O_RDWR, O_NOCTTY, O_NONBLOCK): X leads a session of its own with no
                    controlling terminal; Y leads a session of its own with the slave of a second pty (whose master
                    the top process keeps) as its controlling terminal, and then opens /dev/tty to see whether it
                    still has a controlling terminal, and gives the device an fstat of that descriptor reports (the
                    second pty's slave's, /dev/tty's own, or another). Then D's handlers, the master and D's write;
                    then L exits as in leader-exits.
hup-exit-first      leader_exit_hup.py's exit-first, unchanged, as the control of hup-term-first.
hup-term-first      as leader_exit_hup.py's exit-first (its head says it in full: a leader, a foreground group fg
                    with no member whose parent is in the session, a background group bg; each counts SIGHUP and
                    SIGCONT), but the leader is ended by the top process's SIGTERM instead of calling _exit; a second
                    later the top process closes the master.
"""
import fcntl
import os
import select
import signal
import sys
import termios

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402
import leader_exit_hup as lh  # noqa: E402
import master_end as me  # noqa: E402

CASES = ["leader-exits", "leader-killed", "leader-killed-term", "leader-killed-hup", "leader-notty", "leader-notty-blocked", "outsider-notty",
         "hup-exit-first", "hup-term-first"]


def pending():
    """In L: the signals pending in it, by name."""
    return ", ".join(sorted(signal.Signals(s).name for s in signal.sigpending())) or "none"


def unblock():
    """In L: SIGHUP unblocked. A pending SIGHUP at its default action ends L before it can answer."""
    signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGHUP})
    return "done, and L lives"


def outsider(master, name, own_terminal):
    """X (own_terminal False) or Y (True): its TIOCNOTTY on a descriptor of the slave opened by its name, and for Y its
    open of /dev/tty after it. Gives the items."""
    who = "Y" if own_terminal else "X"
    m2 = s2 = None
    if own_terminal:
        m2, s2 = os.openpty()
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        try:
            os.close(r)
            os.close(master)
            if m2 is not None:
                os.close(m2)
            os.setsid()
            parts = []
            if own_terminal:
                parts.append(f"{who}'s TIOCSCTTY on the second pty's slave: {kit.ok(fcntl.ioctl, s2, termios.TIOCSCTTY, 0)}")
            fd = os.open(name, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
            parts.append(f"{who}'s TIOCNOTTY on the slave: {kit.ok(fcntl.ioctl, fd, termios.TIOCNOTTY)}")
            os.close(fd)
            if own_terminal:
                try:
                    t = os.open("/dev/tty", os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
                    parts.append(f"{who}'s open of /dev/tty after it: opens")
                    dev = os.fstat(t).st_rdev
                    if dev == os.fstat(s2).st_rdev:
                        kind = "the second pty's slave's"
                    elif dev == os.stat("/dev/tty").st_rdev:
                        kind = "/dev/tty's own"
                    else:
                        kind = "another"
                    parts.append(f"the device an fstat of that descriptor gives: {kind}")
                    os.close(t)
                except OSError as e:
                    parts.append(f"{who}'s open of /dev/tty after it: {kit.en(e.errno)}")
            os.write(w, "\t".join(parts).encode())
        except OSError as e:
            os.write(w, f"{who}'s set-up: {kit.en(e.errno)}".encode())
        finally:
            os._exit(0)
    os.close(w)
    if s2 is not None:
        os.close(s2)
    got = os.read(r, 2000).decode() if select.select([r], [], [], 5.0)[0] else ""
    os.close(r)
    kit.reap(pid, 3.0)
    if m2 is not None:
        os.close(m2)
    return got.split("\t") if got else [f"{who}'s answer: none came"]


def leader_end(variant):
    """master_end.py's leader_exits, for the variants killed-term, killed-hup, notty-blocked and outsider."""
    master, slave = os.openpty()
    name = os.ttyname(slave)
    kit.nonblocking(master)
    sig_d = kit.Signals()
    told = me.Told()
    el = me.Told()                                    # L: told to give up the terminal (n), say what is pending (s), unblock SIGHUP (u), exit (q)
    lpid = os.fork()
    if lpid == 0:
        try:
            os.close(master)
            kit.take_terminal(slave)
            kit.unwatched()
            if os.fork() == 0:
                el.others()
                sig_d.watch(signal.SIGHUP, signal.SIGCONT)
                told.serve(me.d_actions(slave))
            told.others()
            if variant == "notty-blocked":
                signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGHUP})
            el.serve({"n": lambda: me.notty(slave), "s": pending, "u": unblock})
        finally:
            os._exit(0)
    told.teller()
    el.teller()
    os.close(slave)
    dpid = told.ask("p", 8.0)
    if not dpid.isdigit():
        kit.end_all([lpid])
        kit.reap(lpid, 2.0)
        os.close(master)
        told.done()
        el.done()
        sig_d.close()
        return ["the processes did not get ready"]
    d = me.D(told, int(dpid), master)
    items = me.look(master, "before L's exit")
    lgone = None
    if variant == "notty-blocked":
        items.append(f"L's TIOCNOTTY, SIGHUP blocked in L: {el.ask('n')}")
        kit.pause(0.3)
        items.append(f"handlers that ran in D from L's TIOCNOTTY to 0.3 s after it: {sig_d.take()}")
        items.append(f"ps for L 0.3 s after its TIOCNOTTY: {kit.ps_state(lpid)}")
        items.append(f"signals pending in L then: {el.ask('s')}")
        items += me.look(master, "0.3 s after L's TIOCNOTTY")
        items += d.step("w", "D's write of 5 bytes on its slave descriptor after L's TIOCNOTTY, SIGHUP still blocked in L", "after that write")
        items.append(f"L's unblocking of SIGHUP: {el.ask('u')}")
        kit.pause(0.3)
        got = os.waitpid(lpid, os.WNOHANG)
        if got[0]:
            lgone = kit.status(got[1])
            items.append(f"L 0.3 s after it unblocked SIGHUP: reaped, {lgone}")
            items.append("ps for L then: not asked (reaped)")
        else:
            items.append("L 0.3 s after it unblocked SIGHUP: cannot be reaped yet")
            items.append(f"ps for L then: {kit.ps_state(lpid)}")
        items.append(f"handlers that ran in D from L's unblocking to 0.3 s after it: {sig_d.take()}")
    if variant == "outsider":
        items += outsider(master, name, False)
        items += outsider(master, name, True)
        kit.pause(0.3)
        items.append(f"handlers that ran in D from the outsiders' TIOCNOTTY to 0.3 s after it: {sig_d.take()}")
        items.append(f"ps for L then: {kit.ps_state(lpid)}")
        items += me.look(master, "after the outsiders' TIOCNOTTY")
        items += d.step("w", "D's write of 5 bytes on its slave descriptor after the outsiders' TIOCNOTTY, before L's exit", "after that write")
    if variant in ("killed-term", "killed-hup"):
        sig = signal.SIGTERM if variant == "killed-term" else signal.SIGHUP
        items.append(f"the top process's {sig.name} to L: {kit.ok(os.kill, lpid, sig)}")
        items.append(f"L's wait status: {kit.reap(lpid, 5.0)}")
    elif lgone is None:
        el.leave()
        items.append(f"L's wait status: {kit.reap(lpid, 5.0)}")
    kit.pause(0.3)
    items.append(f"handlers that ran in D from L's exit to 0.3 s after it: {sig_d.take()}")
    items += me.look(master, "0.3 s after L's exit")
    items += d.step("w", "D's write of 5 bytes on its slave descriptor after L's exit", "after D's write")
    items += d.step("c", "D's close of its slave descriptor", "after D's close of its slave descriptor")
    items += d.devtty("after L's exit")
    items.append(d.end())
    items += me.look(master, "after D's end")
    sig_d.close()
    el.done()
    os.close(master)
    return items


def hup_case(term):
    """leader_exit_hup.py's exit-first; with term, the leader is ended by SIGTERM instead of calling _exit."""
    if not term:
        return lh.run("exit-first")
    master, slave = os.openpty()
    sig = {k: kit.Signals() for k in ("leader", "fg", "bg")}
    ready, leave, done = kit.Gate(), kit.Gate(), kit.Gate()
    info_r, info_w = os.pipe()
    lpid = os.fork()
    if lpid == 0:
        try:
            os.close(info_r)
            lh.leader("exit-first", master, slave, sig, ready, leave, done, info_w)
        finally:
            os._exit(1)
    os.close(slave)
    os.close(info_w)
    up = ready.wait(20) and ready.wait(20)
    info = os.read(info_r, 200).decode() if up and select.select([info_r], [], [], 20)[0] else ""
    os.close(info_r)
    if "\t" not in info:
        done.open(4)
        kit.end_all([lpid])
        kit.reap(lpid, 2.0)
        os.close(master)
        return ["the processes did not get ready"]
    fgrp, clocal = info.split("\t")
    items = [f"the terminal's foreground group once the target is reaped: {fgrp}", f"CLOCAL on the terminal, as the leader read it back: {clocal}",
             f"handlers that ran in the leader before anything was done: {sig['leader'].take()}", f"handlers that ran in fg before anything was done: {sig['fg'].take()}",
             f"handlers that ran in bg before anything was done: {sig['bg'].take()}"]
    items.append(f"the top process's SIGTERM to the leader: {kit.ok(os.kill, lpid, signal.SIGTERM)}")
    items.append(f"the leader's wait status: {kit.reap(lpid, 5.0)}")
    kit.pause(1.0)
    sig["leader"].take()
    items.extend([f"handlers that ran in {k} from the leader's exit to 1 s after it: {sig[k].take()}" for k in ("fg", "bg")])
    os.close(master)
    kit.pause(1.0)
    items.extend([f"handlers that ran in {'the leader' if k == 'leader' else k} from the master's close to 1 s after it: {sig[k].take()}" for k in ("leader", "fg", "bg")])
    done.open(4)
    for s in sig.values():
        s.close()
    return items


def run(case):
    if case in ("leader-exits", "leader-killed", "leader-notty"):
        return me.run(case)
    if case.startswith("hup-"):
        return hup_case(case == "hup-term-first")
    return leader_end({"leader-killed-term": "killed-term", "leader-killed-hup": "killed-hup", "leader-notty-blocked": "notty-blocked",
                       "outsider-notty": "outsider"}[case])


if __name__ == "__main__":
    kit.main("leader_ends", [(c, lambda c=c: run(c)) for c in CASES])
