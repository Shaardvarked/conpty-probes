#!/usr/bin/env python3
"""What each call answers on a descriptor of a terminal whose session leader has exited.

A session leader takes the slave as its controlling terminal and exits; its
child, which caught SIGHUP, then tries each call on the slave descriptor it
inherited and on descriptor 0 (the same open file, dup'd)."""
import errno, fcntl, os, select, signal, struct, sys, termios, time

def name(e):
    return errno.errorcode.get(e, str(e))

def attempt(label, fn):
    try:
        r = fn()
        return "%s -> %r" % (label, r)
    except OSError as e:
        return "%s -> %s" % (label, name(e.errno))
    except termios.error as e:
        return "%s -> %s" % (label, name(e.args[0]))

def kernel():
    u = os.uname()
    tags = [p[5:].split("/")[0] for p in u.version.replace(";", " ").split() if p.startswith("root:xnu")]
    return " ".join([u.sysname, u.release, u.machine] + tags)


def main():
    master, slave = os.openpty()
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(master); os.close(r)
        os.setsid()
        fcntl.ioctl(slave, termios.TIOCSCTTY, 0)
        if os.fork() == 0:
            signal.signal(signal.SIGHUP, lambda s, f: None)
            os.dup2(slave, 0)
            time.sleep(0.6)          # the leader exits at 0.3 s
            out = []
            for fd in (slave, 0):
                out.append("fd %d:" % fd)
                out.append("  " + attempt("fstat", lambda: oct(os.fstat(fd).st_mode)))
                out.append("  " + attempt("isatty", lambda: os.isatty(fd)))
                out.append("  " + attempt("ioctl TIOCGPGRP", lambda: struct.unpack("i", fcntl.ioctl(fd, termios.TIOCGPGRP, b"\0\0\0\0"))[0]))
                out.append("  " + attempt("tcgetpgrp", lambda: os.tcgetpgrp(fd)))
                out.append("  " + attempt("tcgetattr", lambda: len(termios.tcgetattr(fd))))
                out.append("  " + attempt("fcntl F_GETFL", lambda: fcntl.fcntl(fd, fcntl.F_GETFL)))
                out.append("  " + attempt("fcntl F_SETFL O_NONBLOCK", lambda: fcntl.fcntl(fd, fcntl.F_SETFL, os.O_NONBLOCK)))
                out.append("  " + attempt("select", lambda: [len(x) for x in select.select([fd], [fd], [fd], 0)]))
                out.append("  " + attempt("read", lambda: os.read(fd, 16)))
                out.append("  " + attempt("write", lambda: os.write(fd, b"x")))
            out.append(attempt("open /dev/tty", lambda: os.open("/dev/tty", os.O_RDWR)))
            os.write(w, ("\n".join(out) + "\n").encode())
            os._exit(0)
        time.sleep(0.3)
        os._exit(0)
    os.close(slave); os.close(w)
    os.waitpid(pid, 0)
    data = b""
    while True:
        chunk = os.read(r, 65536)
        if not chunk:
            break
        data += chunk
    print("== holder_calls", kernel())
    print(data.decode(), end="")

main()
