#!/usr/bin/env python3
"""Does a session leader's exit wait in
ttywait() while the PTY master is open and output is queued but unread?

The parent holds the master.  The child S leads a new session with the slave as
its controlling terminal, fills the output queue with non-blocking writes, and
exits when told.

variant "open-unread": the master stays open and unread; after 1.5 s the parent
  looks (waitpid, ps, kill(-pgid, 0), kill(pid, 0), and the same through the raw
  syscall with posix=0), then reads the master dry, and times the exit's end.
variant "close-first": the parent closes the master before S exits.
variant "no-output":   S queues nothing; the master stays open (control).
In all but "open-unread-noholder" the parent also keeps its own slave descriptor
open, so that S's close of its own is not the slave's last close.

No run can leave S stuck: in "open-unread" the parent drains the master, which
empties the queue that ttywait waits on, and closes it as a second resort.
"""
import ctypes
import errno
import fcntl
import os
import select
import signal
import subprocess
import sys
import termios
import time

if sys.platform == "darwin":
    LIBC = ctypes.CDLL(None, use_errno=True)
    LIBC.syscall.argtypes = [ctypes.c_int]   # the rest are variadic
    LIBC.syscall.restype = ctypes.c_int
SYS_KILL = 37  # Darwin's number; the raw call is made on Darwin only


def raw_kill(pid, sig, posix):
    if sys.platform != "darwin":
        return "n/a"
    ctypes.set_errno(0)
    rc = LIBC.syscall(SYS_KILL, ctypes.c_int(pid), ctypes.c_int(sig), ctypes.c_int(posix))
    return 0 if rc == 0 else errno.errorcode.get(ctypes.get_errno(), str(ctypes.get_errno()))


def libc_kill(pid, sig):
    try:
        os.kill(pid, sig)
        return 0
    except OSError as e:
        return errno.errorcode.get(e.errno, str(e.errno))


def ps_stat(pid):
    r = subprocess.run(["/bin/ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True)
    return r.stdout.strip() or "-"


def child(slave, cmd_r, rep_w, fill):
    signal.signal(signal.SIGHUP, signal.SIG_IGN)  # the master's close must not end S
    os.setsid()
    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)
    n = 0
    if fill:
        fl = fcntl.fcntl(slave, fcntl.F_GETFL)
        fcntl.fcntl(slave, fcntl.F_SETFL, fl | os.O_NONBLOCK)
        while True:
            try:
                n += os.write(slave, b"x" * 256)
            except BlockingIOError:
                break
    os.write(rep_w, b"%d\n" % n)
    os.read(cmd_r, 1)
    os._exit(0)


def wait_end(pid, timeout):
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        got, _ = os.waitpid(pid, os.WNOHANG)
        if got == pid:
            return time.monotonic() - t0
        time.sleep(0.002)
    return None


def drain_master(master):
    fl = fcntl.fcntl(master, fcntl.F_GETFL)
    fcntl.fcntl(master, fcntl.F_SETFL, fl | os.O_NONBLOCK)
    total = 0
    while True:
        try:
            chunk = os.read(master, 65536)
        except BlockingIOError:
            break
        except OSError as e:
            return total, errno.errorcode.get(e.errno)
        if not chunk:
            break
        total += len(chunk)
    return total, None


def run(variant):
    hold = not variant.endswith("-noholder")
    master, slave = os.openpty()
    cmd_r, cmd_w = os.pipe()
    rep_r, rep_w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(master)
        os.close(cmd_w)
        os.close(rep_r)
        child(slave, cmd_r, rep_w, variant != "no-output")
    if not hold:
        os.close(slave)
        slave = None
    os.close(cmd_r)
    os.close(rep_w)
    queued = int(os.read(rep_r, 64).decode().strip())
    out = ["queued %d bytes" % queued]
    if variant == "close-first":
        os.close(master)
        master = None
        out.append("master closed")
        time.sleep(0.2)
    os.write(cmd_w, b"x")
    took = wait_end(pid, 1.5)
    if took is not None:
        out.append("exit done in %.3fs" % took)
    else:
        out.append("exit NOT done after 1.5s (ps %s)" % ps_stat(pid))
        out.append("kill(-pgid,0)=%s kill(pid,0)=%s kill(-pgid,SIGCONT)=%s raw posix=0: kill(-pgid,0)=%s kill(pid,0)=%s"
                   % (libc_kill(-pid, 0), libc_kill(pid, 0), libc_kill(-pid, signal.SIGCONT),
                      raw_kill(-pid, 0, 0), raw_kill(pid, 0, 0)))
        t0 = time.monotonic()
        n, err = drain_master(master)
        took = wait_end(pid, 2.0)
        if took is not None:
            out.append("after reading %d bytes from the master: exit done %.3fs later" % (n, time.monotonic() - t0))
        else:
            out.append("after reading %d bytes: still not done; closing the master" % n)
            os.close(master)
            master = None
            took = wait_end(pid, 3.0)
            out.append("after close: %s" % ("done" if took is not None else "STILL NOT DONE"))
    if master is not None:
        os.close(master)
    if slave is not None:
        try:
            os.write(slave, b"y")
            out.append("parent's slave write after: ok")
        except OSError as e:
            out.append("parent's slave write after: %s" % errno.errorcode.get(e.errno))
        try:
            fcntl.fcntl(slave, fcntl.F_SETFL, fcntl.fcntl(slave, fcntl.F_GETFL) | os.O_NONBLOCK)
            out.append("its fcntl(O_NONBLOCK): ok")
        except OSError as e:
            out.append("its fcntl(O_NONBLOCK): %s" % errno.errorcode.get(e.errno))
        os.close(slave)
    os.close(cmd_w)
    os.close(rep_r)
    return "; ".join(out)


def kernel():
    u = os.uname()
    tags = [p[5:].split("/")[0] for p in u.version.replace(";", " ").split() if p.startswith("root:xnu")]
    return " ".join([u.sysname, u.release, u.machine] + tags)


def main():
    runs = int(sys.argv[1]) if len(sys.argv) > 1 else 3
    print("== exit_waits_output", kernel())
    for variant in ("open-unread-noholder", "no-output", "close-first", "open-unread"):
        for i in range(runs):
            print("%-11s run %d: %s" % (variant, i + 1, run(variant)), flush=True)


main()
