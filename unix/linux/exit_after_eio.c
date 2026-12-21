/* Linux: a reader waits after EIO with EPOLLIN|EPOLLET on the pty master and on a pidfd of the session's leader L, which
 * lives and holds no slave. What wakes it when L exits, and has it every byte then?
 *
 *   exit_after_eio CYCLES
 *
 * quiet: L exits having opened nothing. O waits 0.2 s on the master alone, then on the pidfd.
 * writes: L opens /dev/tty, writes 5 bytes and exits at once. O waits for the pidfd alone, then reads to EIO; it reads
 * again 20 ms later, which finds bytes the first read missed. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif

static int drain(int m, int *bytes)
{
    char b[4096]; ssize_t r;
    for (;;) { r = read(m, b, sizeof b); if (r > 0) { *bytes += (int)r; continue; } if (r < 0 && errno == EINTR) continue; return r == 0 ? 0 : errno; }
}

int main(int argc, char **argv)
{
    int cycles = argc > 1 ? atoi(argv[1]) : 200;
    struct utsname u; uname(&u); printf("kernel %s %s\n", u.release, u.machine);
    for (int w = 0; w < 2; w++) {
        int master_woke = 0, pidfd_woke = 0, eio = 0, full = 0, late = 0, other = 0;
        for (int n = 0; n < cycles; n++) {
            int m = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC), go[2], up[2]; char name[64], c = 0;
            if (m < 0 || grantpt(m) || unlockpt(m) || pipe(go) || pipe(up)) return 1;
            ptsname_r(m, name, sizeof name);
            pid_t l = fork();
            if (l == 0) {
                close(m); close(go[1]); setsid(); signal(SIGHUP, SIG_IGN);
                int s = open(name, O_RDWR); if (s < 0 || ioctl(s, TIOCSCTTY, 0) < 0) _exit(3);
                struct termios t; tcgetattr(s, &t); t.c_oflag &= ~OPOST; tcsetattr(s, TCSANOW, &t); close(s);
                if (write(up[1], "r", 1) != 1 || read(go[0], &c, 1) != 1) _exit(4);
                if (w) { int d = open("/dev/tty", O_WRONLY); if (d < 0 || write(d, "hello", 5) != 5) _exit(5); }
                _exit(0);
            }
            if (read(up[0], &c, 1) != 1) return 1;
            int pf = (int)syscall(SYS_pidfd_open, l, 0), em = epoll_create1(0), ep = epoll_create1(0), bytes = 0;
            if (pf < 0) { printf("pidfd_open: %s\n", strerror(errno)); return 1; }
            struct epoll_event e = {.events = EPOLLIN | EPOLLET}, got;
            epoll_ctl(em, EPOLL_CTL_ADD, m, &e); e.events = EPOLLIN; epoll_ctl(ep, EPOLL_CTL_ADD, pf, &e);
            epoll_wait(em, &got, 1, 0);
            if (drain(m, &bytes) != EIO) other++;
            while (epoll_wait(em, &got, 1, 0) == 1) (void)drain(m, &bytes);
            if (write(go[1], "x", 1) != 1) return 1;
            if (!w && epoll_wait(em, &got, 1, 200) == 1) master_woke++;
            if (epoll_wait(ep, &got, 1, 2000) == 1) pidfd_woke++;
            bytes = 0;
            if (drain(m, &bytes) == EIO) eio++;
            if (bytes == 5) full++;
            if (w) { int more = 0; usleep(20000); (void)drain(m, &more); if (more) late++; }
            int st; waitpid(l, &st, 0); if (!WIFEXITED(st) || WEXITSTATUS(st)) other++;
            close(m); close(pf); close(em); close(ep); close(go[0]); close(go[1]); close(up[0]); close(up[1]);
        }
        if (!w) printf("quiet: %d exits: an event on the master within 0.2 s in %d; the pidfd ready in %d; the read then EIO in %d; other %d\n", cycles, master_woke, pidfd_woke, eio, other);
        else printf("writes: %d exits: the pidfd ready in %d; the read then: 5 bytes in %d, EIO after them in %d; bytes only later in %d; other %d\n", cycles, pidfd_woke, full, eio, late, other);
    }
    return 0;
}
