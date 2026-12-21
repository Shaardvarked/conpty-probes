/* Linux: does the null signal to the terminal's foreground group tell an empty group from one with a member, where
 * TIOCSIG answers 0 for both? O holds the master; L leads the session; C, in a group of its own, is the foreground
 * group's only member. The member lives, or is a zombie L has not reaped, or has been reaped. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#ifndef TIOCSIG
#define TIOCSIG _IOW('T', 0x36, int)
#endif
static const char *ans(int r) { return r == 0 ? "0" : strerrorname_np(errno); }
int main(void)
{
    const char *states[] = {"a living member", "a zombie alone", "no member"};
    for (int s = 0; s < 3; s++) {
        int m = posix_openpt(O_RDWR | O_NOCTTY), up[2], down[2]; char name[64], c;
        if (m < 0 || grantpt(m) || unlockpt(m) || pipe(up) || pipe(down)) return 1;
        ptsname_r(m, name, sizeof name);
        pid_t l = fork();
        if (l == 0) {
            close(m); setsid(); signal(SIGTTOU, SIG_IGN); signal(SIGHUP, SIG_IGN);
            int t = open(name, O_RDWR); ioctl(t, TIOCSCTTY, 0);
            pid_t k = fork();
            if (k == 0) { setpgid(0, 0); signal(SIGINT, SIG_IGN); signal(SIGTERM, SIG_IGN); if (s == 0) pause(); usleep(50000); _exit(0); }
            setpgid(k, k); tcsetpgrp(t, k);
            siginfo_t i; if (s == 1) waitid(P_PID, (id_t)k, &i, WEXITED | WNOWAIT);
            if (s == 2) waitpid(k, NULL, 0);
            if (s == 0) usleep(50000);
            if (write(up[1], "r", 1) != 1 || read(down[0], &c, 1) != 1) _exit(1);
            if (s == 0) kill(k, SIGKILL);
            _exit(0);
        }
        if (read(up[0], &c, 1) != 1) return 1;
        pid_t g = tcgetpgrp(m); int sig = SIGINT;
        printf("%-16s tcgetpgrp names %s; kill(-g, 0): %s; ", states[s], g > 0 && g != l ? "C's group" : "another", ans(kill(-g, 0)));
        printf("TIOCSIG SIGINT: %s; ", ans(ioctl(m, TIOCSIG, sig))); printf("kill(-g, SIGTERM): %s\n", ans(kill(-g, SIGTERM)));
        if (write(down[1], "x", 1) != 1) return 1;
        waitpid(l, NULL, 0); close(m);
    }
    return 0;
}
