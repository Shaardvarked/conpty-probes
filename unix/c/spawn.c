/* What posix_spawn's attributes and file actions give the new process: darwin/spawn.c for every system. An attribute
 * or file action the system's headers do not define is named as such and the case is not run.
 *
 *   spawn RUNS
 *
 * Each case starts this program again as "spawn child", which reports what it finds on descriptor 3. A child that
 * leads a session and has a terminal on descriptor 0 then calls ioctl(TIOCSCTTY) on it. The child looks at its
 * descriptor 0 before it opens /dev/tty. The runner starts this program in a session that has no controlling
 * terminal, with /dev/null as descriptor 0.
 *
 * Where posix_spawn fails, the line says whether the call set the caller's pid variable (it held 0 before), whether
 * the system then lists a child of the caller (Linux: /proc; Darwin: proc_listchildpids), what waitpid(-1, WNOHANG)
 * says right after that, and then what waitpid(-1, WNOHANG), asked every 0.1 ms for 0.2 s at most, gives first that
 * is not "none has exited": a child (its status, and how long after the call) or ECHILD. Every case's child before
 * it has been waited for, so a child here is the failed call's own. An error of posix_spawnattr_setflags is given
 * as such, not as posix_spawn's.
 *
 * setsid-open         POSIX_SPAWN_SETSID, and a file action that opens a pseudo-terminal's slave as descriptor 0
 * setsid-open-noctty  the same, the open with O_NOCTTY
 * cloexec-default     POSIX_SPAWN_CLOEXEC_DEFAULT; the parent holds descriptors 9 and 10 without close-on-exec, and
 *                     names 10 with posix_spawn_file_actions_addinherit_np
 * plain               no attribute: the same descriptors, and the parent's signal state (SIGUSR1 blocked, SIGUSR2
 *                     ignored, a handler for SIGTERM)
 * sigmask-sigdef      POSIX_SPAWN_SETSIGMASK with an empty mask and POSIX_SPAWN_SETSIGDEF naming SIGUSR2
 * pgroup              POSIX_SPAWN_SETPGROUP with group 0
 * setsid-pgroup       POSIX_SPAWN_SETSID and POSIX_SPAWN_SETPGROUP with group 0
 * missing             the path names no file
 * tcsetpgrp           (glibc 2.35 and later) a helper that leads a session with the slave as its controlling terminal
 *                     spawns with POSIX_SPAWN_SETPGROUP (group 0), the slave as descriptor 0, and
 *                     posix_spawn_file_actions_addtcsetpgrp_np naming descriptor 0
 */
#if defined(__linux__)
#define _GNU_SOURCE
#endif
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#endif

extern char **environ;
static char self[4096];

static const char *en(int e)
{
    static char other[4][32];
    static int at;
    switch (e) {
    case 0: return "ok";
    case EPERM: return "EPERM";
    case ENOENT: return "ENOENT";
    case EBADF: return "EBADF";
    case EINVAL: return "EINVAL";
    case ENXIO: return "ENXIO";
    case ENOTTY: return "ENOTTY";
    case EACCES: return "EACCES";
    case EIO: return "EIO";
    case ECHILD: return "ECHILD";
    }
    at = (at + 1) % 4;
    snprintf(other[at], sizeof other[at], "errno %d", e);
    return other[at];
}

static const char *held(int fd) { return fcntl(fd, F_GETFD) >= 0 ? "open" : "closed"; }

static int child(void)
{
    char line[1024];
    sigset_t mask;
    struct sigaction usr2, term;
    pid_t me = getpid(), fg = tcgetpgrp(0);
    int fgerr = errno;
    const char *zero = isatty(0) ? "a terminal" : held(0);     /* before the open below, which could take descriptor 0 */
    int tty = open("/dev/tty", O_RDWR | O_NOCTTY), ttyerr = errno;
    char take[96] = "not asked";
    sigprocmask(SIG_SETMASK, NULL, &mask);
    sigaction(SIGUSR2, NULL, &usr2);
    sigaction(SIGTERM, NULL, &term);
    snprintf(line, sizeof line,
             "its session: %s; its group: %s; descriptor 0: %s; tcgetpgrp on 0: %s; its open of /dev/tty: %s; descriptors 1, 2, 9, 10: %s, %s, %s, %s; "
             "SIGUSR1: %s; SIGUSR2: %s; SIGTERM: %s\n",
             getsid(0) == me ? "its own" : (getsid(0) == getsid(getppid()) ? "its parent's" : "another"),
             getpgrp() == me ? "its own" : (getpgrp() == getpgid(getppid()) ? "its parent's" : "another"),
             zero, fg == me ? "its own group" : (fg > 0 ? "another group" : en(fgerr)), tty >= 0 ? "ok" : en(ttyerr),
             held(1), held(2), held(9), held(10), sigismember(&mask, SIGUSR1) ? "blocked" : "not blocked",
             usr2.sa_handler == SIG_IGN ? "ignored" : (usr2.sa_handler == SIG_DFL ? "default" : "a handler"),
             term.sa_handler == SIG_IGN ? "ignored" : (term.sa_handler == SIG_DFL ? "default" : "a handler"));
    if (tty >= 0)
        close(tty);
    if (strcmp(zero, "a terminal") == 0 && getsid(0) == me) {  /* a session leader with a terminal: can it take it now? */
        int r = ioctl(0, TIOCSCTTY, 0), e = errno;
        pid_t now = tcgetpgrp(0);
        snprintf(take, sizeof take, "%s, and tcgetpgrp on 0 then: %s", r == 0 ? "ok" : en(e), now == me ? "its own group" : (now > 0 ? "another group" : en(errno)));
    }
    snprintf(line + strlen(line) - 1, sizeof line - strlen(line), "; its TIOCSCTTY on 0: %s\n", take);
    (void)!write(3, line, strlen(line));
    return 0;
}

static void on_term(int n) { (void)n; }

/* Linux: whether /proc lists a process whose parent is this one */
static const char *listed_child(void)
{
#if defined(__linux__)
    DIR *d = opendir("/proc");
    int found = 0;
    if (!d) return "not looked at";
    for (struct dirent *e; (e = readdir(d));) {
        char path[64], buf[512];
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        snprintf(path, sizeof path, "/proc/%s/stat", e->d_name);
        FILE *f = fopen(path, "re");
        if (!f) continue;
        if (fgets(buf, sizeof buf, f)) {
            char *p = strrchr(buf, ')');
            int ppid;
            char st;
            if (p && sscanf(p + 2, "%c %d", &st, &ppid) == 2 && ppid == getpid()) found = 1;
        }
        fclose(f);
    }
    closedir(d);
    return found ? "yes" : "no";
#elif defined(__APPLE__)
    pid_t kids[256];
    int n = proc_listchildpids(getpid(), kids, (int)sizeof kids);
    if (n < 0) return "not looked at (proc_listchildpids failed)";
    return n > 0 ? "yes" : "no";
#else
    return "not looked at here";
#endif
}

/* One spawn; prints the case's line. what: bit 1 SETSID, 2 open slave, 4 O_NOCTTY, 8 CLOEXEC_DEFAULT, 16 SETSIGMASK+SETSIGDEF, 32 SETPGROUP, 64 missing path */
static void one(const char *name, int run, int what)
{
    int report[2], master = -1, status = 0, err;
    char text[1024] = "", slave[256] = "";
    posix_spawnattr_t attr;
    posix_spawn_file_actions_t acts;
    short flags = 0;
    sigset_t none, def;
    pid_t pid = 0;
    char *argv[] = { self, "child", NULL };

    if (pipe(report) != 0) return;
    fcntl(report[0], F_SETFD, FD_CLOEXEC);
    posix_spawnattr_init(&attr);
    posix_spawn_file_actions_init(&acts);
    posix_spawn_file_actions_adddup2(&acts, report[1], 3);
    if (what & 2) {
        master = posix_openpt(O_RDWR | O_NOCTTY);
        grantpt(master);
        unlockpt(master);
        snprintf(slave, sizeof slave, "%s", ptsname(master));
        fcntl(master, F_SETFD, FD_CLOEXEC);
        posix_spawn_file_actions_addopen(&acts, 0, slave, O_RDWR | ((what & 4) ? O_NOCTTY : 0), 0);
    }
    if (what & 1) {
#ifdef POSIX_SPAWN_SETSID
        flags |= POSIX_SPAWN_SETSID;
#else
        printf("%s run %d: not run here: POSIX_SPAWN_SETSID is not defined\n", name, run);
        goto out;
#endif
    }
    if (what & 8) {
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
        flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
        posix_spawn_file_actions_addinherit_np(&acts, 10);
#else
        printf("%s run %d: not run here: POSIX_SPAWN_CLOEXEC_DEFAULT is not defined\n", name, run);
        goto out;
#endif
    }
    if (what & 16) {
        flags |= POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
        sigemptyset(&none);
        sigemptyset(&def);
        sigaddset(&def, SIGUSR2);
        posix_spawnattr_setsigmask(&attr, &none);
        posix_spawnattr_setsigdefault(&attr, &def);
    }
    if (what & 32) {
        flags |= POSIX_SPAWN_SETPGROUP;
        posix_spawnattr_setpgroup(&attr, 0);
    }
    err = posix_spawnattr_setflags(&attr, flags);
    if (err != 0) {
        printf("%s run %d: posix_spawnattr_setflags: %s\n", name, run, en(err));
        goto out;
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    err = posix_spawn(&pid, (what & 64) ? "/nonexistent/spawn-probe" : self, &acts, &attr, argv, environ);
    close(report[1]);
    report[1] = -1;
    if (err == 0) {
        ssize_t n = read(report[0], text, sizeof text - 1);
        if (n > 0 && text[n - 1] == '\n') text[n - 1] = 0;
        waitpid(pid, &status, 0);
        printf("%s run %d: posix_spawn: ok; %s; the child's end: %s %d\n", name, run, text[0] ? text : "the child's report: nothing",
               WIFEXITED(status) ? "exited" : "killed by signal", WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
    } else {
        char listed[96];
        snprintf(listed, sizeof listed, "%s", listed_child());
        int st, r = waitpid(-1, &st, WNOHANG), e = errno;
        char later[160] = "", first[96];
        if (r == 0) {                                     /* a child that has not exited: wait for it a little */
            snprintf(later, sizeof later, "none within 0.2 s");
            for (int i = 0; i < 2000; i++) {
                usleep(100);
                int st2;
                pid_t w = waitpid(-1, &st2, WNOHANG);
                if (w == 0) continue;
                clock_gettime(CLOCK_MONOTONIC, &t1);
                double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
                if (w < 0) snprintf(later, sizeof later, "%s, %.1f ms after the call", en(errno), ms);
                else snprintf(later, sizeof later, "a child, %s %d, %.1f ms after the call%s",
                              WIFEXITED(st2) ? "exited" : "killed by signal", WIFEXITED(st2) ? WEXITSTATUS(st2) : WTERMSIG(st2), ms,
                              pid != 0 && w == pid ? ", the number the call set" : "");
                break;
            }
        }
        if (r > 0) snprintf(first, sizeof first, "it returned a child, %s %d", WIFEXITED(st) ? "exited" : "killed by signal",
                            WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
        printf("%s run %d: posix_spawn: %s; the call set the caller's pid variable: %s; the system listed a child of the caller then: %s; "
               "waitpid for any child right after: %s%s%s\n",
               name, run, en(err), pid != 0 ? "yes" : "no", listed,
               r < 0 ? en(e) : r == 0 ? "there are children, none of them has exited" : first, later[0] ? "; what waitpid gave first after that: " : "", later);
        for (int i = 0; i < 2000 && waitpid(-1, &st, WNOHANG) >= 0; i++)      /* until there is none (at most 0.2 s) */
            usleep(100);
    }
out: __attribute__((unused));
    fflush(stdout);
    close(report[0]);
    close(report[1]);
    if (master >= 0) close(master);
    posix_spawn_file_actions_destroy(&acts);
    posix_spawnattr_destroy(&attr);
}

/* glibc 2.35 and later: posix_spawn_file_actions_addtcsetpgrp_np, from a helper that has the slave as its terminal */
static void tcsetpgrp_case(int run)
{
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 35))
    int out[2];
    if (pipe(out) != 0) return;
    pid_t h = fork();
    if (h == 0) {
        close(out[0]);
        int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC), report[2], status = 0;
        char text[1024] = "", slave[256];
        grantpt(master);
        unlockpt(master);
        snprintf(slave, sizeof slave, "%s", ptsname(master));
        setsid();
        int s = open(slave, O_RDWR);
        ioctl(s, TIOCSCTTY, 0);
        if (pipe(report) != 0) _exit(1);
        posix_spawnattr_t attr;
        posix_spawn_file_actions_t acts;
        posix_spawnattr_init(&attr);
        posix_spawn_file_actions_init(&acts);
        posix_spawn_file_actions_adddup2(&acts, report[1], 3);
        posix_spawn_file_actions_adddup2(&acts, s, 0);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
        posix_spawnattr_setpgroup(&attr, 0);
        int a = posix_spawn_file_actions_addtcsetpgrp_np(&acts, 0);
        pid_t pid = 0;
        char *argv[] = { self, "child", NULL };
        int err = posix_spawn(&pid, self, &acts, &attr, argv, environ);
        close(report[1]);
        char line[1200];
        if (err == 0) {
            ssize_t n = read(report[0], text, sizeof text - 1);
            if (n > 0 && text[n - 1] == '\n') text[n - 1] = 0;
            waitpid(pid, &status, 0);
            pid_t fg = tcgetpgrp(s);
            snprintf(line, sizeof line, "tcsetpgrp run %d: posix_spawn_file_actions_addtcsetpgrp_np: %s; posix_spawn: ok; %s; tcgetpgrp in the helper after the child's end: %s\n",
                     run, en(a), text[0] ? text : "the child reported nothing", fg == getpid() ? "the helper's group" : fg == pid ? "the child's group" : fg > 0 ? "another group" : en(errno));
        } else
            snprintf(line, sizeof line, "tcsetpgrp run %d: posix_spawn_file_actions_addtcsetpgrp_np: %s; posix_spawn: %s\n", run, en(a), en(err));
        (void)!write(out[1], line, strlen(line));
        _exit(0);
    }
    close(out[1]);
    char buf[1400];
    ssize_t n = read(out[0], buf, sizeof buf - 1);
    close(out[0]);
    int st;
    waitpid(h, &st, 0);
    if (n > 0) { buf[n] = 0; fputs(buf, stdout); }
    else printf("tcsetpgrp run %d: the helper reported nothing\n", run);
#else
    printf("tcsetpgrp run %d: not run here: no posix_spawn_file_actions_addtcsetpgrp_np (glibc 2.35 and later)\n", run);
#endif
    fflush(stdout);
}

int main(int argc, char **argv)
{
    sigset_t block;
    struct sigaction sa;
    int runs, null;
    if (argc >= 2 && strcmp(argv[1], "child") == 0) return child();
    if (!realpath(argv[0], self)) return 2;
    runs = argc >= 2 ? atoi(argv[1]) : 1;
    null = open("/dev/null", O_RDWR);
    dup2(null, 9);
    dup2(null, 10);
    close(null);
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigprocmask(SIG_BLOCK, &block, NULL);
    signal(SIGUSR2, SIG_IGN);
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    printf("== spawn\n");
    for (int r = 1; r <= runs; r++) one("setsid-open", r, 1 | 2);
    for (int r = 1; r <= runs; r++) one("setsid-open-noctty", r, 1 | 2 | 4);
    for (int r = 1; r <= runs; r++) one("cloexec-default", r, 8);
    for (int r = 1; r <= runs; r++) one("plain", r, 0);
    for (int r = 1; r <= runs; r++) one("sigmask-sigdef", r, 16);
    for (int r = 1; r <= runs; r++) one("pgroup", r, 32);
    for (int r = 1; r <= runs; r++) one("setsid-pgroup", r, 1 | 32);
    for (int r = 1; r <= runs; r++) one("missing", r, 64);
    for (int r = 1; r <= runs; r++) tcsetpgrp_case(r);
    return 0;
}
