/* macOS: what the owner's signal to the terminal's foreground group answers when the group has a living member, a zombie
 * alone, or none, and what the kernel lists of the group then. O holds the master; L leads the session; C, in a group of
 * its own, is the foreground group's only member. */
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/proc.h>
#include <sys/proc_info.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>
static const char *ans(int r) { return r == 0 ? "0" : errno == EPERM ? "EPERM" : errno == ESRCH ? "ESRCH" : strerror(errno); }
int main(void)
{
    const char *states[] = {"a living member", "a zombie alone", "no member"};
    for (int s = 0; s < 3; s++) {
        int m = posix_openpt(O_RDWR | O_NOCTTY), up[2], down[2]; char c;
        if (m < 0 || grantpt(m) || unlockpt(m) || pipe(up) || pipe(down)) return 1;
        const char *name = ptsname(m);
        pid_t l = fork();
        if (l == 0) {
            setsid(); signal(SIGTTOU, SIG_IGN); signal(SIGHUP, SIG_IGN);
            int t = open(name, O_RDWR); ioctl(t, TIOCSCTTY, 0); close(m);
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
        pid_t g = tcgetpgrp(m), pids[16];
        printf("%-16s tcgetpgrp names %s; kill(-g, 0): %s; ", states[s], g > 0 && g != l ? "C's group" : "another", ans(kill(-g, 0)));
        printf("kill(-g, SIGINT): %s; ", ans(kill(-g, SIGINT)));
        errno = 0; int n = proc_listpids(PROC_PGRP_ONLY, (uint32_t)g, pids, sizeof pids) / (int)sizeof(pid_t), living = 0, ending = 0;
        for (int k = 0; k < n; k++) {
            struct proc_bsdshortinfo r; if (!pids[k] || proc_pidinfo(pids[k], PROC_PIDT_SHORTBSDINFO, 1, &r, sizeof r) <= 0) continue;
            if (r.pbsi_status == SZOMB || (r.pbsi_flags & PROC_FLAG_INEXIT)) ending++; else living++;
        }
        printf("PROC_PGRP_ONLY lists %d living, %d ending or zombie\n", living, ending);
        if (write(down[1], "x", 1) != 1) return 1;
        waitpid(l, NULL, 0); close(m);
    }
    return 0;
}
