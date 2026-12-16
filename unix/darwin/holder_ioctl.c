/* On a revoked terminal's descriptor: the raw ioctl against libc's wrappers. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>
static void nothing(int s) { (void)s; }
int main(void) {
    int master, slave, p[2];
    if (openpty(&master, &slave, NULL, NULL, NULL) || pipe(p)) return 1;
    pid_t leader = fork();
    if (leader == 0) {
        close(master); close(p[0]);
        setsid();
        ioctl(slave, TIOCSCTTY, 0);
        if (fork() == 0) {
            signal(SIGHUP, nothing);
            usleep(600000);
            char out[1024]; int n = 0, v = 0; struct termios t; struct stat st; struct winsize ws;
            errno = 0; int r = ioctl(slave, TIOCGPGRP, &v);
            n += snprintf(out + n, sizeof out - n, "ioctl(TIOCGPGRP) = %d %s\n", r, r ? strerror(errno) : "");
            errno = 0; pid_t g = tcgetpgrp(slave);
            n += snprintf(out + n, sizeof out - n, "tcgetpgrp = %d %s\n", (int)g, g < 0 ? strerror(errno) : "");
            errno = 0; r = ioctl(slave, TIOCGETA, &t);
            n += snprintf(out + n, sizeof out - n, "ioctl(TIOCGETA) = %d %s\n", r, r ? strerror(errno) : "");
            errno = 0; r = tcgetattr(slave, &t);
            n += snprintf(out + n, sizeof out - n, "tcgetattr = %d %s\n", r, r ? strerror(errno) : "");
            errno = 0; r = ioctl(slave, TIOCGWINSZ, &ws);
            n += snprintf(out + n, sizeof out - n, "ioctl(TIOCGWINSZ) = %d %s\n", r, r ? strerror(errno) : "");
            errno = 0; r = fstat(slave, &st);
            n += snprintf(out + n, sizeof out - n, "fstat = %d %s\n", r, r ? strerror(errno) : "");
            errno = 0; r = isatty(slave);
            n += snprintf(out + n, sizeof out - n, "isatty = %d %s\n", r, r ? "" : strerror(errno));
            write(p[1], out, n);
            _exit(0);
        }
        usleep(300000);
        _exit(0);
    }
    close(slave); close(p[1]);
    waitpid(leader, NULL, 0);
    char buf[2048]; ssize_t k;
    while ((k = read(p[0], buf, sizeof buf)) > 0) fwrite(buf, 1, k, stdout);
    return 0;
}
