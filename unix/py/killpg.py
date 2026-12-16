#!/usr/bin/env python3
"""kill at a process group that has no member the caller can signal.

  python3 -I killpg.py RUNS [case ...]

absent     a number that no process and no group has: a child is forked, exits and is reaped, and ps is asked that
           no process has its number as a group; then kill(-number, 0).
zombie     a child leads a group of its own and exits; it is not reaped yet. That it has exited and can be reaped
           is shown by waitid with WNOWAIT where the interpreter has waitid, else by ps. Then kill at its group and
           at the child itself with signal 0, SIGTERM, SIGSTOP and SIGCONT; then the child is reaped and kill(group,
           0) is made once more.
refusing   kill(group, 0) at a group of root's processes, made by a process that is not root's. The group is taken
           from ps: its number is above 1, one member's number is the group's, and every member's real, effective
           and saved user is 0. Where the probe runs as root the call is made by a helper that first becomes the
           user "nobody"; the item says so.

Each call is made through the interpreter's os.kill (libc's kill). On Darwin, where libc's kill sets the system
call's third argument to 1, the system call is also made directly with that argument 0 and 1. Signal 0 delivers
nothing. The probe never signals group 1, process 1 or -1.
"""
import os
import pwd
import signal
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

DARWIN = sys.platform == "darwin"


def both(target, sig):
    """[(how, result)] for one kill: libc's, and on Darwin the system call with its third argument 0 and 1."""
    out = [("", kit.kill_text(target, sig))]
    if DARWIN:
        out += [(", system call with third argument 0", kit.raw_kill(target, sig, 0)), (", system call with third argument 1", kit.raw_kill(target, sig, 1))]
    return out


def ps_column(*keys):
    args = ["/bin/ps", "-A"]
    for k in keys:
        args += ["-o", f"{k}="]
    r = subprocess.run(args, capture_output=True, text=True)
    return r.returncode, [line.split() for line in r.stdout.splitlines()]


def absent():
    pid = os.fork()
    if pid == 0:
        os._exit(0)
    os.waitpid(pid, 0)
    rc, rows = ps_column("pid", "pgid")
    taken = rc != 0 or any(str(pid) in row for row in rows)
    items = [f"the number is free, by ps: {'no' if taken else 'yes'}"]
    if not taken:
        items += [f"kill(the free number as a group, 0){how}: {r}" for how, r in both(-pid, 0)]
    return items


def zombie():
    ready = kit.Gate()
    pid = os.fork()
    if pid == 0:
        os.setpgid(0, 0)
        ready.open()
        os._exit(3)
    if not ready.wait(20):
        kit.reap(pid, 2.0)
        return ["the child did not get ready"]
    how = "not shown"
    for _ in range(500):
        if hasattr(os, "waitid") and hasattr(os, "WNOWAIT"):
            try:
                if os.waitid(os.P_PID, pid, os.WEXITED | os.WNOHANG | os.WNOWAIT) is not None:
                    how = "waitid with WNOWAIT"
                    break
            except OSError as e:
                how = f"waitid failed with {kit.en(e.errno)}"
                break
        elif kit.ps_state(pid).startswith("Z"):
            how = "ps"
            break
        time.sleep(0.01)
    items = [f"the child has exited and is not reaped, shown by: {how}", f"ps for the child: {kit.ps_state(pid)}",
             "getpgid(the child): " + kit.group_text(lambda: os.getpgid(pid), {pid: "its own number"})]
    for sig in (0, signal.SIGTERM, signal.SIGSTOP, signal.SIGCONT):
        name = "0" if sig == 0 else sig.name
        items += [f"kill(the child's group, {name}){how}: {r}" for how, r in both(-pid, sig)]
        items.append(f"kill(the child, {name}): {kit.kill_text(pid, sig)}")
    items.append(f"the child's wait status: {kit.reap(pid, 3.0)}")
    items += [f"after the reap, kill(the child's group, 0){how}: {r}" for how, r in both(-pid, 0)]
    return items


def root_group():
    me = os.getpgrp()
    rc, rows = ps_column("pid", "pgid", "uid", "ruid", "svuid")
    groups = {}
    for f in rows:
        if len(f) == 5 and all(x.lstrip("-").isdigit() for x in f):
            pid, pgid, uid, ruid, svuid = map(int, f)
            groups.setdefault(pgid, []).append((pid, uid, ruid, svuid))
    for pgid in sorted(groups):
        mem = groups[pgid]
        if pgid > 1 and pgid != me and any(p == pgid for p, *_ in mem) and all(u == 0 and ru == 0 and su == 0 for _, u, ru, su in mem):
            return rc, pgid
    return rc, None


def refusing():
    rc, pgid = root_group()
    if pgid is None:
        return [f"a group whose members are all root's: none found (ps ended with status {rc})"]
    if os.geteuid() != 0:
        return ["the caller: not root"] + [f"kill(a group whose members are all root's, 0){how}: {r}" for how, r in both(-pgid, 0)]

    def as_nobody():
        nobody = pwd.getpwnam("nobody")
        os.setgroups([])
        os.setgid(nobody.pw_gid)
        os.setuid(nobody.pw_uid)
        return "; ".join([f"its effective user after that is root: {'yes' if os.geteuid() == 0 else 'no'}"] +
                         [f"kill(a group whose members are all root's, 0){how}: {r}" for how, r in both(-pgid, 0)])
    text = kit.in_a_child(as_nobody, 10.0)
    return ["the caller: a helper of the probe (which runs as root) that became the user nobody"] + (text.split("; ") if text else ["the helper gave no answer"])


if __name__ == "__main__":
    kit.main("killpg", [("absent", absent), ("zombie", zombie), ("refusing", refusing)])
