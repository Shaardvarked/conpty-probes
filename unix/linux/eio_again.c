/* Linux: after a pty master has read EIO (the slave's last descriptor closed) while the session's leader lives, how does
 * a reader hear the bytes of a later open of /dev/tty, and is it left asleep until then?
 *
 *   eio_again CYCLES
 *
 * L leads a session with the slave as its controlling terminal and closes every descriptor of it. O holds the master,
 * non-blocking, in an epoll set. First with EPOLLIN alone (level-triggered): how often epoll_wait returns in 0.1 s after
 * the EIO. Then with EPOLLIN|EPOLLET: after the change's own event and one read, how often it returns in 0.3 s with
 * nothing happening. Then CYCLES times each: L opens /dev/tty, writes 5 bytes and closes it (burst); or holds it open 2 ms
 * after the write (held). O waits up to 1 s for an event, reads until EAGAIN or EIO, and goes on until it has the 5
 * bytes and EIO again. Last, L opens, writes and exits at once: whether the bytes are read after its reap. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static long us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000L + t.tv_nsec / 1000; }
static int cmd[2], rep[2], m, ep;

static void leader(const char *name)
{
    close(m); setsid();
    int s = open(name, O_RDWR);
    if (s < 0 || ioctl(s, TIOCSCTTY, 0) < 0) _exit(3);
    struct termios t; tcgetattr(s, &t); t.c_oflag &= ~OPOST; tcsetattr(s, TCSANOW, &t);
    signal(SIGHUP, SIG_IGN);
    close(s);
    char c = 'r';
    if (write(rep[1], &c, 1) != 1) _exit(4);
    while (read(cmd[0], &c, 1) == 1) {
        int d = open("/dev/tty", O_WRONLY);
        long at = us();
        if (d < 0 || write(d, "hello", 5) != 5) _exit(5);
        if (c == 'x') _exit(0);
        if (c == 'h') usleep(2000);
        close(d);
        if (write(rep[1], &at, sizeof at) != sizeof at) _exit(6);
    }
    _exit(0);
}

static int waits(int ms_total, int mask)     /* how often epoll_wait returns with an event in ms_total */
{
    struct epoll_event e; int n = 0; long end = us() + ms_total * 1000L;
    for (;;) { long left = (end - us()) / 1000; if (left <= 0) return n; if (epoll_wait(ep, &e, 1, (int)left) == 1 && (e.events & (unsigned)mask)) n++; }
}

static int drain(int *bytes)                 /* reads until it cannot; the errno that ended it, 0 for end of file */
{
    char b[4096]; ssize_t r;
    while ((r = read(m, b, sizeof b)) > 0) *bytes += (int)r;
    return r == 0 ? 0 : errno;
}

static int cmp(const void *a, const void *b) { long x = *(const long *)a, y = *(const long *)b; return (x > y) - (x < y); }

int main(int argc, char **argv)
{
    int cycles = argc > 1 ? atoi(argv[1]) : 1000, status, got = 0;
    struct utsname u; uname(&u); printf("kernel %s %s\n", u.release, u.machine);
    m = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (m < 0 || grantpt(m) || unlockpt(m) || pipe(cmd) || pipe(rep)) { perror("set-up"); return 1; }
    char name[64]; ptsname_r(m, name, sizeof name);
    pid_t l = fork();
    if (l == 0) leader(name);
    char c; if (read(rep[0], &c, 1) != 1) return 1;
    int e = drain(&got); printf("the master's read after the last close, L living: %s, %d bytes\n", strerror(e), got);
    ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN};
    epoll_ctl(ep, EPOLL_CTL_ADD, m, &ev);
    printf("EPOLLIN alone: epoll_wait returned %d times in 0.1 s with nothing to read\n", waits(100, ~0));
    ev.events = EPOLLIN | EPOLLET; epoll_ctl(ep, EPOLL_CTL_MOD, m, &ev);
    int first = waits(20, ~0); got = 0; e = drain(&got);
    printf("EPOLLIN|EPOLLET: %d event at the change, read: %s; then %d events in 0.3 s\n", first, strerror(e), waits(300, ~0));
    long *lat = malloc(sizeof(long) * (size_t)cycles);
    for (int k = 0; k < 2; k++) {
        char how = k ? 'h' : 'b'; int heard = 0, whole = 0, back = 0, events = 0, unheard = 0;
        for (int i = 0; i < cycles; i++) {
            int bytes = 0, end = EAGAIN; long when = 0, at;
            if (write(cmd[1], &how, 1) != 1) return 1;
            while (bytes < 5 || end != EIO) {
                struct epoll_event got_ev; int r = epoll_wait(ep, &got_ev, 1, 1000);
                if (r != 1) { unheard++; break; }
                events++;
                if (!when) when = us();
                end = drain(&bytes);
            }
            if (read(rep[0], &at, sizeof at) != sizeof at) return 1;
            if (when) lat[heard++] = when - at;
            whole += bytes == 5; back += end == EIO;
        }
        qsort(lat, (size_t)heard, sizeof *lat, cmp);
        printf("%s: %d cycles: 5 bytes read in %d, EIO again in %d, a wait of 1 s with no event in %d; %d events; open to event: middle %ld us, largest %ld us\n",
               k ? "held 2 ms" : "burst", cycles, whole, back, unheard, events, heard ? lat[heard / 2] : -1, heard ? lat[heard - 1] : -1);
    }
    c = 'x'; if (write(cmd[1], &c, 1) != 1) return 1;
    waitpid(l, &status, 0); got = 0; e = drain(&got);
    printf("L opens, writes 5 bytes and exits (status %d); the master's reads after its reap: %d bytes, then %s\n", WEXITSTATUS(status), got, strerror(e));
    return 0;
}
