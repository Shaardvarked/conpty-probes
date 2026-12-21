/* Linux: the session's leader lives and holds no slave descriptor, and the master has read EIO. What do write(2) and
 * poll(2) on the master say then, and does a later open of /dev/tty read what was written meanwhile? Then the same after
 * the leader's exit.
 *
 *   write_after_eio
 *
 * The slave is in raw mode. The master is filled until write(2) takes nothing more, or 1 MiB. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
static void look(const char *when, int m)
{
    struct pollfd p = {m, POLLOUT, 0};
    poll(&p, 1, 0);
    printf("%s: poll OUT=%d HUP=%d ERR=%d\n", when, !!(p.revents & POLLOUT), !!(p.revents & POLLHUP), !!(p.revents & POLLERR));
}
static long fill(int m)
{
    char block[1024];
    long total = 0;
    memset(block, 'x', sizeof(block));
    for (;;)
    {
        ssize_t n = write(m, block, sizeof(block));
        if (n > 0 && (total += n) < 1 << 20) continue;
        printf("  wrote %ld, then %s\n", total, n > 0 ? "stopped here" : n == 0 ? "0" : strerror(errno));
        return total;
    }
}
int main(void)
{
    int m, s, go[2], done[2];
    char b[4096];
    struct termios raw;
    struct utsname u;
    uname(&u);
    printf("kernel %s %s\n", u.release, u.machine);
    m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0 || grantpt(m) != 0 || unlockpt(m) != 0 || (s = open(ptsname(m), O_RDWR | O_NOCTTY)) < 0) { perror("pty"); return 1; }
    setvbuf(stdout, NULL, _IONBF, 0);
    tcgetattr(s, &raw); cfmakeraw(&raw); tcsetattr(s, TCSANOW, &raw);
    pipe(go); pipe(done);
    pid_t leader = fork();
    if (leader == 0)
    {
        close(m); setsid(); ioctl(s, TIOCSCTTY, 0); close(s);
        write(done[1], "c", 1);
        read(go[0], b, 1);
        int t = open("/dev/tty", O_RDWR);
        write(done[1], "o", 1);
        read(go[0], b, 1);
        long got = 0; ssize_t n;
        struct pollfd in = {t, POLLIN, 0};
        while (poll(&in, 1, 200) > 0 && (n = read(t, b, sizeof(b))) > 0) got += n;
        write(done[1], &got, sizeof(got));
        read(go[0], b, 1);
        _exit(0);
    }
    close(s);
    fcntl(m, F_SETFL, O_NONBLOCK);
    read(done[0], b, 1);
    ssize_t n = read(m, b, sizeof(b));
    printf("after the leader let go: read %zd %s\n", n, n < 0 ? strerror(errno) : "");
    look("no slave open, empty", m);
    long wrote = fill(m);
    look("no slave open, full", m);
    write(go[1], "g", 1); read(done[0], b, 1);
    look("/dev/tty open, still full", m);
    write(go[1], "g", 1);
    long got = 0; read(done[0], &got, sizeof(got));
    printf("the later opener read %ld of %ld\n", got, wrote);
    look("/dev/tty open, read empty", m);
    n = write(m, "y", 1);
    printf("write now: %zd\n", n);
    write(go[1], "g", 1); waitpid(leader, NULL, 0);
    look("leader exited", m);
    n = write(m, "y", 1);
    printf("write after the exit: %zd %s\n", n, n < 0 ? strerror(errno) : "");
    return 0;
}
