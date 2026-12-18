#!/usr/bin/env python3
"""What a process may do to a process that has other user ids, and to a child that runs a set-user-id program.
Darwin, the BSDs and Linux.

  sudo -n python3 -I refuse.py RUNS UID

The top process is root. A process that "takes UID's ids" drops every supplementary group and takes UID's group id
and then UID's user ids (real, effective and saved). In the first four cases A, the top process's child, in a group
of its own, is stopped by the top process's SIGSTOP before each SIGCONT. B, another child, takes UID's ids and then,
one call at a time:
the null signal to A and to A's group, SIGCONT to A, SIGCONT to A's group, SIGHUP to A, an exit watch on A (a kqueue's
EVFILT_PROC with NOTE_EXIT) without and with NOTE_EXITSTATUS, and (Darwin) libproc's short and full record of A.
After each SIGCONT the top process looks whether A still is stopped. Linux has no kqueue: there B opens a pidfd for
A (pidfd_open) and sends the null signal through it (pidfd_send_signal).

root-same-session   A keeps root's ids; A and B are in the top process's session
root-other-session  A keeps root's ids and leads a session of its own
same-user           A takes UID's ids too and then execs a program that sleeps (/bin/sleep, or the interpreter where
                    there is none), as a program of UID's that never changed its ids would be (the control). The one
                    case that runs when the top process is not root: A then has the top process's ids, and execs too.
same-user-no-exec   A takes UID's ids too and does not exec after it
setid-child         P, the top process's child, takes UID's ids. T, P's child, waits, and then execs a copy of the
                    program that sleeps, which the top process has made set-user-id root, in a directory of its own
                    on a file system that is not mounted nosuid. P watches T for its exit (a kqueue's EVFILT_PROC
                    with NOTE_EXIT, and NOTE_EXITSTATUS on Darwin; Linux: P opens a pidfd for T) before T's exec and
                    again after it; sends T the null signal, SIGCONT and SIGWINCH; ends T with SIGTERM (SIGKILL where
                    SIGTERM is refused); and gives what each watch then shows and what its wait for T gives.
setid-winch         P, the top process's child, takes UID's ids and opens a new pty pair. T, P's child, leads a
                    session with the slave as its controlling terminal (its group the terminal's foreground group)
                    and execs c/winch.c (built with cc where the probe runs; on the QEMU guests, which have no cc,
                    built static on the runner beforehand), which counts the SIGWINCH it receives and tells P the
                    count when asked; the top process has made the copy T execs set-user-id root, as in
                    setid-child. P sets a new window size on the master (TIOCSWINSZ, 30 rows and 100 columns),
                    then sends SIGWINCH to T with kill, then to T's group with kill, and asks T's count 0.3 s after
                    each; then P closes its end of the pipe T reads, and T exits.
same-user-winch     the same, but the copy is not set-user-id (the control). The one other case that runs when the
                    top process is not root: P then has the top process's ids.
other-user          as same-user-no-exec, but A takes OTHER's ids (another user id, 4343, that is neither root nor UID
                    and need have no account): a caller that is not root asks about another user that is not root.
setreuid-real       as root-same-session, but A, root, calls setreuid(UID, -1) and does not exec: its real user id
                    becomes UID's, its effective one stays root's. A's ids are given as A read them (its saved
                    user id from getresuid, or, where the interpreter has none, as ps gives it: svuid).
setreuid-effective  the same with setreuid(-1, UID): A's effective user id becomes UID's.
setgid-child        as setid-child, but the copy is set-group-id, group 0 (owner root, mode 2755); T's group ids are
                    given too. T's ids come from ps, one call an id (the effective group id from its gid keyword, or
                    egid where ps has no gid).
setuid-other-child  as setid-child, but the copy is set-user-id to OTHER (owner OTHER, mode 4755).
setid-winch-slave   as setid-winch, but P keeps a descriptor of the slave and sets the window size on it, not on the
                    master.
setid-winch-same    as setid-winch, but P sets the same window size twice, asking T's count after each; then the
                    kill to T.
setid-winch-member  as setid-winch, but before its exec T forks U, which stays in T's group and execs a copy of the
                    same program that is not set-user-id; T's count and U's are asked after each step.
"""
import ctypes
import fcntl
import os
import pwd
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kit  # noqa: E402

HERE_UP = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))     # unix/, or the copy's directory above py/

DARWIN = os.uname().sysname == "Darwin"
LINUX = os.uname().sysname == "Linux"
NOTE_EXITSTATUS = 0x04000000 if DARWIN else 0
ROOT = os.geteuid() == 0
OTHER = 4343                                          # another user id, neither root nor UID
UID = int(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[2].isdigit() else os.getuid()
try:
    GID = pwd.getpwuid(UID).pw_gid
except KeyError:
    GID = UID


def take_ids():
    """No supplementary groups, UID's group id, then UID's user ids."""
    os.setgroups([])
    os.setgid(GID)
    os.setuid(UID)


def sleeper():
    """argv of a program that sleeps 600 s: /bin/sleep where there is one, else this interpreter."""
    for path in ("/bin/sleep", "/usr/bin/sleep"):
        if os.access(path, os.X_OK):
            return [path, "600"]
    return [sys.executable, "-I", "-c", "import time; time.sleep(600)"]


def call(f, *a):
    try:
        f(*a)
        return "ok"
    except OSError as e:
        return kit.en(e.errno)


def watch(pid, fflags):
    kq = select.kqueue()
    try:
        kq.control([select.kevent(pid, select.KQ_FILTER_PROC, select.KQ_EV_ADD, fflags)], 0, 0)
        return "ok"
    except OSError as e:
        return kit.en(e.errno)
    finally:
        kq.close()


def pidfd(pid, send):
    """Linux: pidfd_open for the process; with send, the null signal through the pidfd instead."""
    try:
        fd = os.pidfd_open(pid)
    except OSError as e:
        return kit.en(e.errno) if not send else f"not asked, pidfd_open gave {kit.en(e.errno)}"
    try:
        return "ok" if not send else call(signal.pidfd_send_signal, fd, 0)
    finally:
        os.close(fd)


def record(pid, flavor, size):
    libc = ctypes.CDLL(None, use_errno=True)
    buf = ctypes.create_string_buffer(size)
    ctypes.set_errno(0)
    return "given" if libc.proc_pidinfo(pid, flavor, ctypes.c_uint64(0), buf, size) > 0 else kit.en(ctypes.get_errno())


def stopped(pid):
    state = subprocess.run(["ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True).stdout.strip()
    return "A is still stopped" if state.startswith("T") else ("A runs" if state else "A is gone")


def serve(a, ask, answer):
    """B: one call for each letter."""
    calls = {"n": lambda: call(os.kill, a, 0), "N": lambda: call(os.kill, -a, 0), "c": lambda: call(os.kill, a, signal.SIGCONT),
             "C": lambda: call(os.kill, -a, signal.SIGCONT), "h": lambda: call(os.kill, a, signal.SIGHUP), "w": lambda: watch(a, select.KQ_NOTE_EXIT),
             "W": lambda: watch(a, select.KQ_NOTE_EXIT | NOTE_EXITSTATUS), "s": lambda: record(a, 13, 64), "f": lambda: record(a, 3, 136),
             "p": lambda: pidfd(a, False), "P": lambda: pidfd(a, True)}
    while True:
        c = os.read(ask, 1)
        if not c:
            os._exit(0)
        os.write(answer, (calls[c.decode()]() + "\n").encode())


def ps_ids(pid, keys):
    """{key: number} as ps gives them for pid, one ps call a key (a key this system's ps does not know gives no
    number, and the others are not lost with it)."""
    out = {}
    for k in keys:
        r = subprocess.run(["ps", "-o", f"{k}=", "-p", str(pid)], capture_output=True, text=True)
        v = r.stdout.strip()
        if r.returncode == 0 and v.isdigit():
            out[k] = int(v)
    return out


def resuid():
    """This process's real, effective and saved user ids as words. The saved one from getresuid where the interpreter
    has it, else from ps (its svuid), else not given."""
    name = {UID: "UID's", 0: "root's", OTHER: "OTHER's"}
    if hasattr(os, "getresuid"):
        r, e, s = os.getresuid()
        return f"real {name.get(r, r)}, effective {name.get(e, e)}, saved {name.get(s, s)}"
    sv = ps_ids(os.getpid(), ["svuid"]).get("svuid")
    saved = f"saved {name.get(sv, sv)} (as ps gives it)" if sv is not None else "saved not given (no getresuid, and ps gave no svuid)"
    return f"real {name.get(os.getuid(), os.getuid())}, effective {name.get(os.geteuid(), os.geteuid())}, {saved}"


def case(a_root, own_session, exec_after=False, change=None):
    def f():
        if (a_root or not exec_after) and not ROOT:
            return ["not run here: the top process is not root"]
        if ROOT and UID == 0:
            return ["not run here: the top process is root and was given no other user id for B"]
        ready_r, ready_w = os.pipe()                  # close-on-exec: an exec ends the write end as a byte would
        a = os.fork()
        if a == 0:
            try:
                os.close(ready_r)
                signal.signal(signal.SIGHUP, signal.SIG_IGN)
                if own_session:
                    os.setsid()
                else:
                    os.setpgid(0, 0)
                if change == "other":
                    os.setgroups([])
                    os.setgid(OTHER)
                    os.setuid(OTHER)
                elif change == "real":
                    os.setreuid(UID, -1)
                elif change == "effective":
                    os.setreuid(-1, UID)
                elif not a_root and ROOT:
                    take_ids()
                if exec_after:
                    argv = sleeper()
                    os.execv(argv[0], argv)
                os.write(ready_w, ("g" + resuid()).encode())
                while True:
                    time.sleep(1)
            finally:
                os._exit(127)
        os.close(ready_w)
        ids = os.read(ready_r, 200).decode()[1:] if select.select([ready_r], [], [], 10)[0] else ""
        os.close(ready_r)
        kit.pause(0.1)
        if stopped(a) == "A is gone":
            kit._wait(a, 2.0)
            return ["A: gone before the questions (its exec failed)"]
        ask_r, ask_w = os.pipe()
        ans_r, ans_w = os.pipe()
        b = os.fork()
        if b == 0:
            os.close(ask_w)
            if ROOT:
                take_ids()
            serve(a, ask_r, ans_w)
        os.close(ask_r), os.close(ans_w)

        def ask(c):
            os.write(ask_w, c.encode())
            return os.read(ans_r, 64).decode().strip() if select.select([ans_r], [], [], 3)[0] else "not returned 3 s later"

        def stop():
            """Stops A; the words say whether A was then seen stopped (asked for up to a second)."""
            os.kill(a, signal.SIGSTOP)
            end = time.monotonic() + 1
            while stopped(a) != "A is still stopped" and time.monotonic() < end:
                time.sleep(0.02)
            return "A is stopped" if stopped(a) == "A is still stopped" else "A was not seen stopped within 1 s"

        try:
            out = [f"the top process is root: {'yes' if ROOT else 'no'}"]
            if change:
                out.append(f"A's ids, as A read them: {ids or 'not given'}")
            out += [f"the null signal to A: {ask('n')}", f"the null signal to A's group: {ask('N')}"]
            out.append(f"the top process sends SIGSTOP to A: {stop()}")
            out.append(f"SIGCONT to A: {ask('c')}")
            kit.pause(0.2)
            out.append(f"0.2 s after that SIGCONT: {stopped(a)}")
            out.append(f"the top process sends SIGSTOP to A again: {stop()}")
            out.append(f"SIGCONT to A's group: {ask('C')}")
            kit.pause(0.2)
            out.append(f"0.2 s after the SIGCONT to the group: {stopped(a)}")
            os.kill(a, signal.SIGCONT)                # from the top process: A runs for the questions that follow, in every case
            out.append(f"SIGHUP to A: {ask('h')}")
            if LINUX:
                out += [f"pidfd_open for A: {ask('p')}", f"the null signal to A through a pidfd: {ask('P')}"]
            else:
                out.append(f"an exit watch on A: {ask('w')}")
            if DARWIN:
                out += [f"an exit watch on A with NOTE_EXITSTATUS: {ask('W')}", f"libproc's short record of A: {ask('s')}", f"libproc's full record of A: {ask('f')}"]
            return out
        finally:
            kit.end_all([a, b])                       # neither is reaped before this: the numbers are still theirs
            kit._wait(a, 2.0), kit._wait(b, 2.0)
            os.close(ask_w), os.close(ans_r)
    return f


def ids_of(pid, groups=False):
    """T's real and effective user ids (and group ids), as ps gives them, in words; one ps call an id, so that an id
    this system's ps has no keyword for is named as such (the effective group id: gid, else egid, else svgid is not
    taken for it)."""
    got = ps_ids(pid, ["ruid", "uid"] + (["rgid", "gid", "egid"] if groups else []))
    name = {UID: "UID's", 0: "root's", OTHER: "OTHER's"}

    def say(k, names):
        return names.get(got[k], got[k]) if k in got else f"not given (ps has no {k} here)"
    text = f"real {say('ruid', name)}, effective {say('uid', name)}"
    if groups:
        gname = {GID: "UID's group", 0: "group 0", OTHER: "OTHER's group"}
        eff = say("gid", gname) if "gid" in got else say("egid", gname)
        text += f", group ids real {say('rgid', gname)}, effective {eff}"
    return text


def exit_watch(pid):
    """(kqueue or None, "ok" or the errno's name): an exit watch on pid, with NOTE_EXITSTATUS where the system has it."""
    kq = select.kqueue()
    try:
        kq.control([select.kevent(pid, select.KQ_FILTER_PROC, select.KQ_EV_ADD, select.KQ_NOTE_EXIT | NOTE_EXITSTATUS)], 0, 0)
        return kq, "ok"
    except OSError as e:
        kq.close()
        return None, kit.en(e.errno)


def note(kq, timeout=1.0):
    if kq is None:
        return "no watch"
    ev = kq.control(None, 1, timeout)
    if not ev:
        return f"no note within {timeout:g} s"
    e = ev[0]
    data = kit.status(e.data) if (NOTE_EXITSTATUS and e.fflags & NOTE_EXITSTATUS) or not DARWIN else str(e.data)
    return f"{'NOTE_EXIT' if e.fflags & select.KQ_NOTE_EXIT else hex(e.fflags)}, data {data}"


def watcher(argv, groups=False):
    """In P, with UID's ids: T, its exec of the set-id copy, and what P may do to T. The lines of the case's items."""
    go_r, go_w = os.pipe()
    ex_r, ex_w = os.pipe()                           # close-on-exec: T's exec ends it
    t = os.fork()
    if t == 0:
        try:
            os.close(go_w), os.close(ex_r)
            os.read(go_r, 1)
            os.execv(argv[0], argv)
        finally:
            os._exit(127)
    os.close(go_r), os.close(ex_w)
    out = [f"T {t}"]
    fds = {}
    if LINUX:
        try:
            fds["before"] = os.pidfd_open(t)
            out.append("P's pidfd_open for T before T's exec: opens")
        except OSError as e:
            out.append(f"P's pidfd_open for T before T's exec: {kit.en(e.errno)}")
        kq1 = kq2 = None
    else:
        kq1, r = exit_watch(t)
        out.append(f"P's exit watch on T before T's exec: {r}")
    os.write(go_w, b"g")
    done = select.select([ex_r], [], [], 3)[0]
    state = kit.ps_state(t)
    out.append(f"T's exec: {'not done 3 s later' if not done else 'T ended without it' if os.read(ex_r, 1) or state == 'gone' or state.startswith('Z') else 'done'}")
    os.close(ex_r), os.close(go_w)
    out.append(f"T's ids after the exec: {ids_of(t, groups)}")
    if LINUX:
        try:
            fds["after"] = os.pidfd_open(t)
            out.append("P's pidfd_open for T after T's exec: opens")
        except OSError as e:
            out.append(f"P's pidfd_open for T after T's exec: {kit.en(e.errno)}")
        fd = fds.get("after", fds.get("before"))
        out.append(f"P's null signal to T through a pidfd: {call(signal.pidfd_send_signal, fd, 0) if fd is not None else 'no pidfd'}")
    else:
        kq2, r = exit_watch(t)
        out.append(f"P's exit watch on T after T's exec: {r}")
    for sig, name in ((0, "the null signal"), (signal.SIGCONT, "SIGCONT"), (signal.SIGWINCH, "SIGWINCH")):
        out.append(f"P's {name} to T: {call(os.kill, t, sig)}")
    r = call(os.kill, t, signal.SIGTERM)
    out.append(f"P's SIGTERM to T: {r}")
    if r != "ok":
        out.append(f"P's SIGKILL to T: {call(os.kill, t, signal.SIGKILL)}")
    end = time.monotonic() + 3
    while kit.ps_state(t) != "gone" and not kit.ps_state(t).startswith("Z") and time.monotonic() < end:
        time.sleep(0.02)
    if LINUX:
        for when in ("before", "after"):
            if when in fds:
                p = select.poll()
                p.register(fds[when], select.POLLIN)
                got = p.poll(1000)
                out.append(f"the pidfd opened {when} T's exec, polled for POLLIN at T's end: {'POLLIN' if got and got[0][1] & select.POLLIN else 'nothing within 1 s'}")
    else:
        out.append(f"the watch made before T's exec, at T's end: {note(kq1)}")
        out.append(f"the watch made after T's exec, at T's end: {note(kq2)}")
    out.append(f"P's wait for T: {kit.reap(t, 3.0)}")
    for fd in fds.values():
        os.close(fd)
    for kq in (kq1, kq2):
        if kq is not None:
            kq.close()
    return out


WINCH_SOURCE = os.path.join(HERE_UP, "c", "winch.c")
WINCH_BUILT = os.path.join(HERE_UP, "winch")             # built ahead, static, where there is no cc (the QEMU guests)


def setid_place():
    """A new directory, mode 755, on a file system that honours set-id bits; None where there is none."""
    for base in ("/tmp", "/var/tmp", os.path.dirname(os.path.abspath(__file__))):
        try:
            if os.statvfs(base).f_flag & os.ST_NOSUID:
                continue
            place = tempfile.mkdtemp(prefix="refuse-", dir=base)
            os.chmod(place, 0o755)
            return place
        except OSError:
            continue
    return None


def times(n):
    return {"0": "none", "1": "once", "2": "twice"}.get(n, f"{n} times" if n.isdigit() else n)


def line_from(fd, timeout):
    """One line from fd within timeout seconds, without its newline; "" if none came."""
    text, end = b"", time.monotonic() + timeout
    while not text.endswith(b"\n") and select.select([fd], [], [], max(0.0, end - time.monotonic()))[0]:
        more = os.read(fd, 1)
        if not more:
            break
        text += more
    return text.decode(errors="replace").strip()


def winch_watch(exe, mode="master", plain=None):
    """In P: T leads a session on a new pty's slave and execs exe; what P's calls do. The lines of the case's items.
    mode: "master" (the size set on the master), "slave" (on P's descriptor of the slave), "same" (the same size set
    twice), "member" (T's child U, in T's group, execs plain)."""
    master, slave = os.openpty()
    cmd_r, cmd_w = os.pipe()
    ans_r, ans_w = os.pipe()
    ucmd_r, ucmd_w = os.pipe()
    uans_r, uans_w = os.pipe()
    t = os.fork()
    if t == 0:
        try:
            os.close(master)
            kit.take_terminal(slave)
            if mode == "member" and os.fork() == 0:
                os.dup2(ucmd_r, 0)
                os.dup2(uans_w, 1)
                os.dup2(slave, 2)
                os.execv(plain, [plain])
            os.dup2(cmd_r, 0)
            os.dup2(ans_w, 1)
            os.dup2(slave, 2)
            os.execv(exe, [exe])
        finally:
            os._exit(127)
    os.close(cmd_r), os.close(ans_w), os.close(ucmd_r), os.close(uans_w)
    if mode != "slave":
        os.close(slave)
    out = [f"T {t}"]

    def ask(w, r, who):
        try:
            os.write(w, b"?")
        except OSError as e:
            return f"{who} did not answer ({kit.en(e.errno)})"
        return times(line_from(r, 2.0)) or f"{who} did not answer within 2 s"

    def count():
        text = ask(cmd_w, ans_r, "T")
        return text if mode != "member" else f"{text}, U's {ask(ucmd_w, uans_r, 'U')}"
    if mode == "member":
        u_ready = line_from(uans_r, 5.0).split()
        uname = {str(UID): "UID's", "0": "root's"}
        out.append(f"U's exec: {'done, its ids real ' + uname.get(u_ready[1], u_ready[1]) + ', effective ' + uname.get(u_ready[2], u_ready[2]) if u_ready[:1] == ['ready'] and len(u_ready) == 3 else 'no word from U within 5 s'}")
    ready = line_from(ans_r, 5.0).split()
    if ready[:1] != ["ready"] or len(ready) != 3:
        out.append(f"T's exec: {'T gave ' + ' '.join(ready) if ready else 'no word from T within 5 s'}")
    else:
        name = {str(UID): "UID's", "0": "root's"}
        out.append(f"T's ids after the exec: real {name.get(ready[1], ready[1])}, effective {name.get(ready[2], ready[2])}")
        try:
            g = os.tcgetpgrp(master)
            out.append(f"tcgetpgrp on the master: {'T' + chr(39) + 's group' if g == t else 'another group' if g > 0 else g}")
        except OSError as e:
            out.append(f"tcgetpgrp on the master: {kit.en(e.errno)}")
        size = struct.pack("HHHH", 30, 100, 0, 0)
        where = "on P's descriptor of the slave" if mode == "slave" else "on the master"
        out.append(f"P's TIOCSWINSZ {where}: {call(fcntl.ioctl, slave if mode == 'slave' else master, termios.TIOCSWINSZ, size)}")
        kit.pause(0.3)
        out.append(f"SIGWINCH that T had received 0.3 s later: {count()}")
        if mode == "same":
            out.append(f"P's TIOCSWINSZ on the master again, the same size: {call(fcntl.ioctl, master, termios.TIOCSWINSZ, size)}")
            kit.pause(0.3)
            out.append(f"SIGWINCH that T had received 0.3 s after that: {count()}")
        out.append(f"P's SIGWINCH to T with kill: {call(os.kill, t, signal.SIGWINCH)}")
        kit.pause(0.3)
        out.append(f"SIGWINCH that T had received 0.3 s after that: {count()}")
        out.append(f"P's SIGWINCH to T's group with kill: {call(os.kill, -t, signal.SIGWINCH)}")
        kit.pause(0.3)
        out.append(f"SIGWINCH that T had received 0.3 s after that: {count()}")
    os.close(cmd_w), os.close(ucmd_w)
    out.append(f"P's wait for T, P having closed the pipe T reads: {kit.reap(t, 3.0)}")
    os.close(ans_r), os.close(uans_r), os.close(master)
    if mode == "slave":
        os.close(slave)
    return out


def winch_case(setid, mode="master"):
    def f():
        if setid and not ROOT:
            return ["not run here: the top process is not root"]
        if ROOT and UID == 0:
            return ["not run here: the top process is root and was given no other user id for P"]
        place = setid_place() if setid else tempfile.mkdtemp(prefix="refuse-")
        if place is None:
            return ["not run here: no directory on a file system that honours set-id bits"]
        try:
            os.chmod(place, 0o755)
            exe = os.path.join(place, "winch")
            if os.path.exists(WINCH_BUILT):
                shutil.copy2(WINCH_BUILT, exe)
            elif not os.path.exists(WINCH_SOURCE):
                return ["not run here: neither c/winch.c nor a build of it is here"]
            else:
                try:
                    r = subprocess.run(["cc", "-O2", "-o", exe, WINCH_SOURCE], capture_output=True, text=True, timeout=120)
                except (OSError, subprocess.TimeoutExpired) as e:
                    return [f"not run here: c/winch.c could not be built ({e.__class__.__name__})"]
                if r.returncode != 0:
                    return [f"not run here: c/winch.c could not be built ({(r.stderr.strip().splitlines() or ['cc failed'])[0][:200]})"]
            plain = None
            if mode == "member":
                plain = os.path.join(place, "winch-plain")
                shutil.copy2(exe, plain)
                os.chmod(plain, 0o755)
            if setid:
                os.chown(exe, 0, 0)
                os.chmod(exe, 0o4755)
            else:
                os.chmod(exe, 0o755)
            rep_r, rep_w = os.pipe()
            p = os.fork()
            if p == 0:
                try:
                    os.close(rep_r)
                    if ROOT:
                        take_ids()
                    os.write(rep_w, "\n".join(winch_watch(exe, mode, plain)).encode())
                except Exception as e:
                    os.write(rep_w, f"\nP: {e.__class__.__name__} {e}".encode())
                finally:
                    os._exit(0)
            os.close(rep_w)
            text, end = b"", time.monotonic() + 20
            while time.monotonic() < end and select.select([rep_r], [], [], max(0.0, end - time.monotonic()))[0]:
                more = os.read(rep_r, 65536)
                if not more:
                    break
                text += more
            os.close(rep_r)
            if kit._wait(p, 3.0) is None:
                kit.end_all([p])                      # not reaped yet: the number is still P's
                kit._wait(p, 2.0)
            lines = text.decode().split("\n")
            tpid = int(lines[0][2:]) if lines and lines[0].startswith("T ") and lines[0][2:].isdigit() else None
            if tpid and kit.ps_state(tpid) != "gone" and not kit.ps_state(tpid).startswith("Z"):
                try:
                    os.kill(tpid, signal.SIGKILL)     # left by a P that did not end it: its number is still T's while it is not reaped
                except OSError:
                    pass
            out = [x for x in lines[1:] if x] or ["P: no report within 20 s"]
            return [f"the copy T execs: {'set-user-id root, on a file system not mounted nosuid' if setid else 'not set-user-id'}"] + out
        finally:
            shutil.rmtree(place, ignore_errors=True)
    return f


def setid_child(kind="uid-root"):
    if not ROOT:
        return ["not run here: the top process is not root"]
    if UID == 0:
        return ["not run here: the top process is root and was given no other user id for P"]
    argv = sleeper()
    place = None
    for base in ("/tmp", "/var/tmp", os.path.dirname(os.path.abspath(__file__))):
        try:
            if os.statvfs(base).f_flag & os.ST_NOSUID:
                continue
            place = tempfile.mkdtemp(prefix="refuse-", dir=base)
            break
        except OSError:
            continue
    if place is None:
        return ["not run here: no directory on a file system that honours set-id bits"]
    try:
        os.chmod(place, 0o755)
        copy = os.path.join(place, os.path.basename(argv[0]))
        shutil.copy2(argv[0], copy)
        owner, mode = {"uid-root": ((0, 0), 0o4755), "gid-root": ((0, 0), 0o2755), "uid-other": ((OTHER, OTHER), 0o4755)}[kind]
        os.chown(copy, *owner)
        os.chmod(copy, mode)
        rep_r, rep_w = os.pipe()
        p = os.fork()
        if p == 0:
            try:
                os.close(rep_r)
                take_ids()
                os.write(rep_w, "\n".join(watcher([copy] + argv[1:], kind == "gid-root")).encode())
            except Exception as e:
                os.write(rep_w, f"\nP: {e.__class__.__name__} {e}".encode())
            finally:
                os._exit(0)
        os.close(rep_w)
        text, end = b"", time.monotonic() + 20
        while time.monotonic() < end and select.select([rep_r], [], [], max(0.0, end - time.monotonic()))[0]:
            more = os.read(rep_r, 65536)
            if not more:
                break
            text += more
        os.close(rep_r)
        if kit._wait(p, 3.0) is None:
            kit.end_all([p])                          # not reaped yet: the number is still P's
            kit._wait(p, 2.0)
        lines = text.decode().split("\n")
        tpid = int(lines[0][2:]) if lines and lines[0].startswith("T ") and lines[0][2:].isdigit() else None
        if tpid and kit.ps_state(tpid) != "gone":
            try:
                if os.getpgid(tpid) == os.getpgrp():  # T, left by a P that did not end it, is in this process's group
                    os.kill(tpid, signal.SIGKILL)
            except OSError:
                pass
        out = [x for x in lines[1:] if x] or ["P: no report within 20 s"]
        what = {"uid-root": "set-user-id root", "gid-root": "set-group-id, group 0", "uid-other": "set-user-id OTHER"}[kind]
        return [f"the set-id copy: {os.path.basename(argv[0])}, {what}, its file system not mounted nosuid"] + out
    finally:
        shutil.rmtree(place, ignore_errors=True)


runs = sys.argv[1] if len(sys.argv) > 1 else "1"
sys.argv = [sys.argv[0], runs] + sys.argv[3:]         # the second argument is the user id; case names may follow it
kit.main("refuse", [("root-same-session", case(True, False)), ("root-other-session", case(True, True)), ("same-user", case(False, False, True)),
                    ("same-user-no-exec", case(False, False)), ("setid-child", setid_child), ("setid-winch", winch_case(True)),
                    ("same-user-winch", winch_case(False)), ("other-user", case(False, False, change="other")),
                    ("setreuid-real", case(True, False, change="real")), ("setreuid-effective", case(True, False, change="effective")),
                    ("setgid-child", lambda: setid_child("gid-root")), ("setuid-other-child", lambda: setid_child("uid-other")),
                    ("setid-winch-slave", winch_case(True, "slave")), ("setid-winch-same", winch_case(True, "same")),
                    ("setid-winch-member", winch_case(True, "member"))])
