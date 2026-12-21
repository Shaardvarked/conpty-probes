/* FreeBSD, OpenBSD, NetBSD, DragonFly: what the owner of a pty's master learns of the terminal's foreground group when
 * the group has a living member, a zombie alone, or no member: tcgetpgrp on the master, the null signal and SIGINT to the
 * group, TIOCSIG, and the processes that one sysctl lists for the group, each with its state.
 *
 *   fgzombie_bsd
 *
 * O holds the master; L leads the session; C, in a group of its own, is the foreground group's only member. */
#include <sys/param.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#if defined(__FreeBSD__)
#include <sys/user.h>
#elif defined(__DragonFly__)
#include <sys/kinfo.h>
#include <sys/proc_common.h>
#endif
#include <sys/ioctl.h>
#include <sys/proc.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static const char *ans(int r) { return r == 0 ? "0" : errno == EPERM ? "EPERM" : errno == ESRCH ? "ESRCH" : strerror(errno); }

/* The group's processes by one sysctl: how many, and each one's state as the kernel gives it. */
static void list(pid_t g)
{
#if defined(__FreeBSD__) || defined(__DragonFly__)
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PGRP, (int)g};
    static struct kinfo_proc p[32];
#elif defined(__OpenBSD__)
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PGRP, (int)g, (int)sizeof(struct kinfo_proc), 32};
    static struct kinfo_proc p[32];
#else
    int mib[] = {CTL_KERN, KERN_PROC2, KERN_PROC_PGRP, (int)g, (int)sizeof(struct kinfo_proc2), 32};
    static struct kinfo_proc2 p[32];
#endif
    size_t size = sizeof(p);
    if (sysctl(mib, (u_int)(sizeof(mib) / sizeof(mib[0])), p, &size, NULL, 0) != 0) { printf("the list: %s\n", strerror(errno)); return; }
    int n = (int)(size / sizeof(p[0]));
    printf("the list has %d", n);
    for (int i = 0; i < n; i++) {
#if defined(__FreeBSD__)
        printf(" [%s, in exit %s]", p[i].ki_stat == SZOMB ? "zombie" : "not a zombie", (p[i].ki_flag & P_WEXIT) ? "yes" : "no");
#elif defined(__DragonFly__)
        printf(" [%s, in exit %s]", p[i].kp_stat == SZOMB ? "zombie" : "not a zombie", (p[i].kp_flags & P_WEXIT) ? "yes" : "no");
#elif defined(__OpenBSD__)
        printf(" [%s, state %d, in exit %s]", (p[i].p_psflags & PS_ZOMBIE) ? "zombie" : "not a zombie", (int)p[i].p_stat, (p[i].p_psflags & PS_EXITING) ? "yes" : "no");
#else
        printf(" [%s, state %d]", p[i].p_realstat == SZOMB ? "zombie" : "not a zombie", (int)p[i].p_realstat);
#endif
    }
    printf("\n");
}

int main(void)
{
    const char *states[] = {"a living member", "a zombie alone", "no member"};
    struct utsname u; uname(&u); printf("kernel %s %s %s\n", u.sysname, u.release, u.machine);
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int s = 0; s < 3; s++) {
        int m = posix_openpt(O_RDWR | O_NOCTTY), up[2], down[2]; char c, name[128];
        if (m < 0 || grantpt(m) || unlockpt(m) || pipe(up) || pipe(down)) { perror("pty"); return 1; }
        snprintf(name, sizeof name, "%s", ptsname(m));
        pid_t l = fork();
        if (l == 0) {
            setsid(); signal(SIGTTOU, SIG_IGN); signal(SIGHUP, SIG_IGN);
            int t = open(name, O_RDWR); if (t < 0 || ioctl(t, TIOCSCTTY, 0) != 0) _exit(2);
            close(m);
            pid_t k = fork();
            if (k == 0) {
                setpgid(0, 0); signal(SIGINT, SIG_IGN); signal(SIGTERM, SIG_IGN); signal(SIGTTOU, SIG_IGN);
                if (s == 0) for (;;) pause();
                usleep(50000); _exit(0);
            }
            setpgid(k, k); if (tcsetpgrp(t, k) != 0) _exit(3);
            siginfo_t i; if (s == 1 && waitid(P_PID, (id_t)k, &i, WEXITED | WNOWAIT) != 0) _exit(4);
            if (s == 2) waitpid(k, NULL, 0);
            if (s == 0) usleep(50000);
            if (write(up[1], &k, sizeof k) != sizeof k || read(down[0], &c, 1) != 1) _exit(5);
            if (s == 0) kill(k, SIGKILL);
            _exit(0);
        }
        pid_t k = 0; close(up[1]);
        if (read(up[0], &k, sizeof k) != sizeof k) { int w = 0; waitpid(l, &w, 0); printf("%s: L ended, status %d\n", states[s], WEXITSTATUS(w)); return 1; }
        pid_t g = tcgetpgrp(m); int sig = SIGINT;
        printf("%-16s tcgetpgrp %s; ", states[s], g == k ? "names C's group" : g < 0 ? strerror(errno) : g == 0 ? "0" : g == 100000 ? "100000" : "another number");
        printf("kill(-C, 0): %s; kill(-C, SIGINT): %s; ", ans(kill(-k, 0)), ans(kill(-k, SIGINT)));
        if (g > 0 && g != k) printf("kill(-that, 0): %s; ", ans(kill(-g, 0)));
        printf("TIOCSIG SIGINT: %s; ", ans(
#if defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__) || defined(__FreeBSD__)
            ioctl(m, TIOCSIG, sig)
#endif
        ));
        list(k);
        if (write(down[1], "x", 1) != 1) return 1;
        waitpid(l, NULL, 0); close(m); close(up[0]); close(down[0]); close(down[1]);
    }
    return 0;
}
