/* What a posix_spawn that fails does to the caller's SIGCHLD and to its children, on Darwin.
 *
 *   spawn_fail RUNS
 *
 * One case for each way of failing, and one that makes no call at all:
 *
 * none            no call to posix_spawn (what the three steps give without one)
 * missing         the path names no file
 * not-executable  the path names a file of mode 0644
 * not-a-program   the path names a file of mode 0755 that is no program and does not begin with "#!"
 * too-big         two arguments of 1 MB each
 * bad-action      /usr/bin/true, with a file action that opens a path naming no file
 * setsid-pgroup   /usr/bin/true, with POSIX_SPAWN_SETSID and POSIX_SPAWN_SETPGROUP
 * nproc           /usr/bin/true, with the soft RLIMIT_NPROC set to 1 for the call (the caller is not root)
 *
 * Each case has three steps, and the caller has a handler for SIGCHLD that counts:
 *
 * 1. 50 times, with no child and SIGCHLD blocked: one call; does waitpid(-1, WNOHANG) say at once that there are
 *    children, and does the system list a child of the caller (proc_listpids, PROC_PPID_ONLY); waitpid is asked
 *    again every 100 microseconds until it says ECHILD (at most 2 s); is SIGCHLD pending then. After the 50: how
 *    many descriptors are open compared with before.
 * 2. 100 times: SIGCHLD blocked, a sibling is forked and exits 5 at once; when waitid (WNOWAIT) first shows that
 *    it has exited, is SIGCHLD pending, and is it within 0.1 s; then three calls; when the sibling is the one
 *    child the system lists (at most 0.5 s) and 2 ms more have passed, is SIGCHLD still pending; SIGCHLD is
 *    unblocked, did the handler run; waitpid (WNOHANG) for the sibling.
 * 3. 100 times: SIGCHLD not blocked, a sibling is forked that exits 6 after 300 microseconds, and the caller makes
 *    calls one after another until the handler has run (at most half a second); then waitpid (WNOHANG).
 */
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static volatile sig_atomic_t chld;
static char dir[256], plain[300], junk[300];
static char *big;
static struct rlimit nproc_low, nproc_high;

static void on_chld(int n) { (void)n; chld++; }

static const char *en(int e)
{
    static char other[4][32];
    static int at;
    switch (e) {
    case 0: return "ok";
    case -1: return "ok, and a child was made";
    case -2: return "not called";
    case EPERM: return "EPERM";
    case ENOENT: return "ENOENT";
    case EINTR: return "EINTR";
    case E2BIG: return "E2BIG";
    case ENOEXEC: return "ENOEXEC";
    case EBADF: return "EBADF";
    case ECHILD: return "ECHILD";
    case EAGAIN: return "EAGAIN";
    case ENOMEM: return "ENOMEM";
    case EACCES: return "EACCES";
    case EINVAL: return "EINVAL";
    case ENFILE: return "ENFILE";
    case EMFILE: return "EMFILE";
    }
    at = (at + 1) % 4;
    snprintf(other[at], sizeof other[at], "errno %d", e);
    return other[at];
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* One call. Its result, or -1 when it made a child (which is reaped here), or -2 for the case that makes none. */
static int call(int mode)
{
    char *plainv[] = {"true", NULL}, *bigv[] = {"true", big, big, NULL};
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    pid_t pid = -1;
    int r, st;

    switch (mode) {
    case 0: return -2;
    case 1: r = posix_spawn(&pid, "/nonexistent/program", NULL, NULL, plainv, environ); break;
    case 2: r = posix_spawn(&pid, plain, NULL, NULL, plainv, environ); break;
    case 3: r = posix_spawn(&pid, junk, NULL, NULL, plainv, environ); break;
    case 4: r = posix_spawn(&pid, "/usr/bin/true", NULL, NULL, bigv, environ); break;
    case 5:
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 5, "/nonexistent/file", O_RDONLY, 0);
        r = posix_spawn(&pid, "/usr/bin/true", &fa, NULL, plainv, environ);
        posix_spawn_file_actions_destroy(&fa);
        break;
    case 6:
        posix_spawnattr_init(&at);
        posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETPGROUP);
        posix_spawnattr_setpgroup(&at, 0);
        r = posix_spawn(&pid, "/usr/bin/true", NULL, &at, plainv, environ);
        posix_spawnattr_destroy(&at);
        break;
    default:
        setrlimit(RLIMIT_NPROC, &nproc_low);
        r = posix_spawn(&pid, "/usr/bin/true", NULL, NULL, plainv, environ);
        setrlimit(RLIMIT_NPROC, &nproc_high);
    }
    if (r == 0) {
        waitpid(pid, &st, 0);
        return -1;
    }
    return r;
}

struct seen { int n, v[8]; };

static void note(struct seen *s, int r)
{
    for (int i = 0; i < s->n; i++)
        if (s->v[i] == r)
            return;
    if (s->n < 8)
        s->v[s->n++] = r;
}

static const char *said(const struct seen *s)
{
    static char text[2][256];
    static int at;
    char *t = text[at = !at];
    t[0] = 0;
    for (int i = 0; i < s->n; i++)
        snprintf(t + strlen(t), 256 - strlen(t), "%s%s", i ? " and " : "", en(s->v[i]));
    return s->n ? t : "no call was made";
}

static int open_count(void)
{
    int n = 0;
    for (int fd = 0; fd < 1024; fd++)
        n += fcntl(fd, F_GETFD) >= 0;
    return n;
}

static int pending(void)
{
    sigset_t set;
    sigpending(&set);
    return sigismember(&set, SIGCHLD);
}

/* How many children the system lists for this process. */
static int listed(void)
{
    int pids[256], n, got = 0;
    memset(pids, 0, sizeof pids);
    n = proc_listpids(PROC_PPID_ONLY, (uint32_t)getpid(), pids, sizeof pids);
    for (int i = 0; i < 256 && n > 0; i++)
        got += pids[i] != 0;
    return got;
}

static int any_child(void)
{
    int st, r = waitpid(-1, &st, WNOHANG);
    return r < 0 ? (errno == ECHILD ? 0 : -1) : 1;      /* 1: waitpid says there are children */
}

static void one(const char *name, int run, int mode)
{
    struct seen first = {0}, third = {0};
    sigset_t block, old;
    char fds[64];
    int st, before, r;
    int has = 0, lists = 0, gone_fast = 0, gone = 0, pend_gone = 0;
    int at_exit = 0, was = 0, alone = 0, still = 0, ran = 0, reaped = 0, ran3 = 0, reaped3 = 0, forks_failed = 0;
    pid_t pid;

    sigemptyset(&block);
    sigaddset(&block, SIGCHLD);

    /* 1 */
    sigprocmask(SIG_BLOCK, &block, &old);
    before = open_count();
    for (int i = 0; i < 50; i++) {
        double t0, end;
        int c;
        note(&first, call(mode));
        c = any_child();
        has += c == 1;
        lists += listed() > 0;
        t0 = now();
        end = t0 + 2;
        while (c == 1 && now() < end) {
            usleep(100);
            c = any_child();
        }
        gone += c == 0;
        gone_fast += c == 0 && now() - t0 < 0.01;
        pend_gone += pending();
    }
    r = open_count() - before;
    if (r)
        snprintf(fds, sizeof fds, "%+d", r);
    else
        snprintf(fds, sizeof fds, "as many as before");
    sigprocmask(SIG_SETMASK, &old, NULL);

    /* 2 */
    for (int i = 0; i < 100; i++) {
        siginfo_t si;
        double end = now() + 2;
        sigprocmask(SIG_BLOCK, &block, &old);
        chld = 0;
        pid = fork();
        if (pid == 0)
            _exit(5);
        if (pid < 0) {
            forks_failed++;
            sigprocmask(SIG_SETMASK, &old, NULL);
            continue;
        }
        for (;;) {
            memset(&si, 0, sizeof si);
            waitid(P_PID, pid, &si, WEXITED | WNOHANG | WNOWAIT);
            if (si.si_pid == pid || now() > end)
                break;
            usleep(100);
        }
        at_exit += pending();
        end = now() + 0.1;
        while (!pending() && now() < end)
            usleep(100);
        was += pending();
        for (int k = 0; k < 3; k++)
            note(&first, call(mode));
        end = now() + 0.5;
        while (listed() > 1 && now() < end)
            usleep(100);
        usleep(2000);
        alone += listed() == 1;
        still += pending();
        sigprocmask(SIG_SETMASK, &old, NULL);
        ran += chld > 0;
        r = waitpid(pid, &st, WNOHANG);
        if (r == pid && WIFEXITED(st) && WEXITSTATUS(st) == 5)
            reaped++;
        else if (r == 0)
            waitpid(pid, &st, 0);
    }

    /* 3 */
    for (int i = 0; i < 100; i++) {
        double end;
        chld = 0;
        pid = fork();
        if (pid == 0) {
            usleep(300);
            _exit(6);
        }
        if (pid < 0) {
            forks_failed++;
            continue;
        }
        end = now() + 0.5;
        while (!chld && now() < end) {
            r = call(mode);
            if (r == -2)
                usleep(50);
            else
                note(&third, r);
        }
        ran3 += chld > 0;
        r = waitpid(pid, &st, WNOHANG);
        if (r == pid && WIFEXITED(st) && WEXITSTATUS(st) == 6)
            reaped3++;
        else if (r == 0)
            waitpid(pid, &st, 0);
    }

    printf("%s run %d: posix_spawn: %s; with no child, right after a call, waitpid for any child said there are children: %d of 50; "
           "the system listed a child of the caller then: %d of 50; waitpid said ECHILD within 10 ms: %d of 50; within 2 s: %d of 50; "
           "SIGCHLD pending once it said ECHILD: %d of 50; descriptors open after the 50 calls: %s; "
           "a sibling has exited, SIGCHLD blocked, SIGCHLD pending when waitid first showed the exit: %d of 100; pending within 0.1 s, before the calls: %d of 100; "
           "after three calls, the sibling was the caller's one listed child within 0.5 s: %d of 100; SIGCHLD still pending then: %d of 100; "
           "the handler ran when SIGCHLD was unblocked: %d of 100; the sibling was reaped then: %d of 100; "
           "posix_spawn while a sibling exits: %s; a sibling exits during the calls, SIGCHLD not blocked, the handler ran: %d of 100; "
           "that sibling was reaped then: %d of 100; forks of a sibling that failed: %d\n",
           name, run, said(&first), has, lists, gone_fast, gone, pend_gone, fds, at_exit, was, alone, still, ran, reaped, said(&third), ran3, reaped3, forks_failed);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    static const char *names[] = {"none", "missing", "not-executable", "not-a-program", "too-big", "bad-action", "setsid-pgroup", "nproc"};
    struct sigaction sa;
    int runs = argc > 1 ? atoi(argv[1]) : 1, fd;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_chld;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa, NULL);
    snprintf(dir, sizeof dir, "/tmp/spawn_fail.XXXXXX");
    if (!mkdtemp(dir))
        return 2;
    snprintf(plain, sizeof plain, "%s/plain", dir);
    snprintf(junk, sizeof junk, "%s/junk", dir);
    fd = open(plain, O_WRONLY | O_CREAT, 0644);
    write(fd, "nothing\n", 8);
    close(fd);
    fd = open(junk, O_WRONLY | O_CREAT, 0755);
    write(fd, "\001\002\003 no program\n", 16);
    close(fd);
    chmod(plain, 0644);
    chmod(junk, 0755);
    big = malloc((1 << 20) + 1);
    memset(big, 'a', 1 << 20);
    big[1 << 20] = 0;

    /* a first setrlimit may lower the hard limit that getrlimit gives; the two limits used here are read after it */
    getrlimit(RLIMIT_NPROC, &nproc_high);
    setrlimit(RLIMIT_NPROC, &nproc_high);
    getrlimit(RLIMIT_NPROC, &nproc_high);
    nproc_low = nproc_high;
    nproc_low.rlim_cur = 1;

    for (int mode = 0; mode < 8; mode++)
        for (int run = 1; run <= runs; run++) {
            if (mode == 7 && geteuid() == 0) {
                printf("%s run %d: not run here: the caller is root\n", names[mode], run);
                continue;
            }
            one(names[mode], run, mode);
        }
    unlink(plain);
    unlink(junk);
    rmdir(dir);
    return 0;
}
