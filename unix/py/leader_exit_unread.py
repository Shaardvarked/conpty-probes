#!/usr/bin/env python3
"""Does a session leader's exit wait for unread output when no other process
holds the slave, but a process of the session once opened /dev/tty?

Variants: plain   - the leader never opens /dev/tty
          devtty  - the leader opens /dev/tty and closes it again
In both, the leader writes 1024 bytes the master does not read, and exits.
The parent holds only the master."""
import fcntl, os, sys, termios, time

WINDOW = float(sys.argv[1]) if len(sys.argv) > 1 else 1.5
VARIANTS = sys.argv[2:] or ["plain", "devtty"]

def kernel():
    u = os.uname()
    tags = [p[5:].split("/")[0] for p in u.version.replace(";", " ").split() if p.startswith("root:xnu")]
    return " ".join([u.sysname, u.release, u.machine] + tags)


def run(variant):
    master, slave = os.openpty()
    pid = os.fork()
    if pid == 0:
        os.close(master)
        os.setsid()
        fcntl.ioctl(slave, termios.TIOCSCTTY, 0)
        if variant == "devtty":
            fd = os.open("/dev/tty", os.O_RDWR)
            os.close(fd)
        os.write(slave, b"x" * 1024)
        time.sleep(0.3)              # the parent has closed its slave by now
        os._exit(0)
    os.close(slave)
    time.sleep(0.3)
    t0 = time.monotonic()
    done = None
    while time.monotonic() - t0 < WINDOW:
        p, _ = os.waitpid(pid, os.WNOHANG)
        if p:
            done = time.monotonic() - t0
            break
        time.sleep(0.002)
    if done is not None:
        os.close(master)
        return "exit done %.3f s after it began" % done
    t1 = time.monotonic()
    got = os.read(master, 4096)
    os.waitpid(pid, 0)
    dt = time.monotonic() - t1
    os.close(master)
    return "exit NOT done after %.1f s; one read of the master (%d bytes) and it was reaped in %.3f s" % (WINDOW, len(got), dt)

print("== leader_exit_unread", kernel())
for variant in VARIANTS:
    for i in (1, 2, 3):
        print("%-7s run %d: %s" % (variant, i, run(variant)))
