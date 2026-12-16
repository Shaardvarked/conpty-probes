/* What posix_spawn's attributes and file actions give the new process on Darwin.
 *
 *   spawn RUNS
 *
 * Each case starts this program again as "spawn child", which reports what it finds on descriptor 3. A child that
 * leads a session and has a terminal on descriptor 0 then calls ioctl(TIOCSCTTY) on it. The child looks at its
 * descriptor 0 before it opens /dev/tty. The runner starts this program in a session that has no controlling
 * terminal, with /dev/null as descriptor 0.
 *
 * Where posix_spawn fails, the line says whether the call set the caller's pid variable (it held 0 before), what
 * waitpid(-1, WNOHANG) says right after the call, and whether the system then lists a child of the caller
 * (proc_listpids, PROC_PPID_ONLY).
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
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
        ptsname_r(master, slave, sizeof slave);
        fcntl(master, F_SETFD, FD_CLOEXEC);
        posix_spawn_file_actions_addopen(&acts, 0, slave, O_RDWR | ((what & 4) ? O_NOCTTY : 0), 0);
    }
    if (what & 1) flags |= POSIX_SPAWN_SETSID;
    if (what & 8) {
        flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
        posix_spawn_file_actions_addinherit_np(&acts, 10);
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
    if (err == 0) err = posix_spawn(&pid, (what & 64) ? "/nonexistent/spawn-probe" : self, &acts, &attr, argv, environ);
    close(report[1]);
    if (err == 0) {
        ssize_t n = read(report[0], text, sizeof text - 1);
        if (n > 0 && text[n - 1] == '\n') text[n - 1] = 0;
        waitpid(pid, &status, 0);
        printf("%s run %d: posix_spawn: ok; %s; the child's end: %s %d\n", name, run, text[0] ? text : "the child reported nothing",
               WIFEXITED(status) ? "exited" : "killed by signal", WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
    } else {
        int st, pids[64], listed = 0, r = waitpid(-1, &st, WNOHANG), e = errno;
        memset(pids, 0, sizeof pids);
        if (proc_listpids(PROC_PPID_ONLY, (uint32_t)getpid(), pids, sizeof pids) > 0)
            for (int i = 0; i < 64; i++)
                listed += pids[i] != 0;
        printf("%s run %d: posix_spawn: %s; the call set the caller's pid variable: %s; waitpid for any child right after: %s; "
               "the system listed a child of the caller then: %s\n",
               name, run, en(err), pid != 0 ? "yes" : "no", r < 0 ? en(e) : r == 0 ? "there are children, none of them has exited" : "it returned a child",
               listed ? "yes" : "no");
        for (int i = 0; i < 2000 && waitpid(-1, &st, WNOHANG) >= 0; i++)      /* until there is none (at most 0.2 s) */
            usleep(100);
    }
    fflush(stdout);
    close(report[0]);
    if (master >= 0) close(master);
    posix_spawn_file_actions_destroy(&acts);
    posix_spawnattr_destroy(&attr);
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
    return 0;
}
