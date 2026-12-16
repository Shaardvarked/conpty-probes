/* What a posix_spawn that fails does to the caller's SIGCHLD and to its children, on Darwin.
 *
 *   spawn_fail RUNS [threads]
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
 * Each case has four steps. The caller has one thread and a handler for SIGCHLD that counts:
 *
 * 1. 50 times, with no child and SIGCHLD blocked: one call; what waitpid(-1, WNOHANG) says at once (ECHILD, or
 *    that there are children, or a child's number), and whether the system lists a child of the caller
 *    (proc_listpids, PROC_PPID_ONLY). Where waitpid said there are children it is asked again every 100
 *    microseconds until it says ECHILD (at most 2 s). Then: is SIGCHLD pending (one that is, is taken with sigwait
 *    before the next call). After the 50: how many descriptors are open compared with before.
 * 2. 100 times, a SIGCHLD that is already pending: SIGCHLD blocked, a sibling is forked and exits 5 at once; when
 *    waitid (WNOWAIT) first shows that it has exited, is SIGCHLD pending, and is it within 0.1 s; then three calls;
 *    when the sibling is the one child the system lists (at most 0.5 s) and 2 ms more have passed, is SIGCHLD still
 *    pending; SIGCHLD is unblocked, did the handler run; waitpid (WNOHANG) for the sibling.
 * 3. 100 times, a SIGCHLD that comes during the calls: SIGCHLD not blocked, a sibling is forked that exits 6 after
 *    2 ms, and the caller makes calls one after another until the handler has run (at most half a second); how
 *    many calls it made before that; then waitpid (WNOHANG).
 * 4. 10 times, the steps of the program that libuv's pull request 3257 gives for the loss of SIGCHLD
 *    (mach-sigchld-bug.c): SIGCHLD not blocked, posix_spawn of /bin/sh -c "exit 12", then 1,000 calls one after
 *    another; had sh exited when the calls ended (waitid, WNOWAIT), had the handler run by then, did it run within
 *    2 s more, and waitpid (WNOHANG) for sh. That program makes its 1,000 calls with a path that names no file,
 *    which is the case "missing" here.
 *
 * With the word threads the cases are named none-threads, missing-threads and so on, and each has one step of its
 * own instead of the four. The caller has two threads. SIGCHLD is blocked in both of them; the handler can run on
 * the first thread alone, and only while that thread is in sigsuspend, where it waits at most 4 s. Each time,
 * posix_spawn of /bin/sh -c "exit 12" is made on the first thread, and then the second thread is started and makes
 * 1,000 calls one after another.
 *
 * a. 10 times, the first thread waits in sigsuspend while the second makes its calls: did the handler run, had
 *    the calls ended when it ran, and waitpid (WNOHANG) for sh.
 * b. 10 times, the first thread waits for the second to end before anything else: had sh exited by then (waitid,
 *    WNOWAIT), was SIGCHLD pending; then it waits in sigsuspend: did the handler run, and waitpid (WNOHANG) for sh.
 *
 * Not here: posix_spawnp.
 */
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <pthread.h>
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

static volatile sig_atomic_t alrm;

static void on_chld(int n) { (void)n; chld++; }
static void on_alrm(int n) { (void)n; alrm++; }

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
    static char text[4][256];
    static int at;
    char *t = text[at = (at + 1) % 4];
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

/* waitpid for any child, without waiting. 0: ECHILD; 1: there are children and none has exited; 2: it returned a child; -1: another error. */
static int any_child(void)
{
    int st, r = waitpid(-1, &st, WNOHANG);
    return r < 0 ? (errno == ECHILD ? 0 : -1) : r == 0 ? 1 : 2;
}

static void one(const char *name, int run, int mode)
{
    struct seen first = {0}, third = {0}, fourth = {0};
    sigset_t block, old;
    char fds[64];
    int st, before, r, sig;
    int has = 0, got = 0, lists = 0, gone_fast = 0, gone = 0, pend_gone = 0;
    int at_exit = 0, was = 0, alone = 0, still = 0, ran = 0, reaped = 0, forks_failed = 0;
    int ran3 = 0, reaped3 = 0, one_call = 0, five_calls = 0;
    int made4 = 0, exited4 = 0, ran_by_end4 = 0, ran4 = 0, reaped4 = 0;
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
        lists += listed() > 0;
        got += c == 2;
        if (c == 1) {
            has++;
            t0 = now();
            end = t0 + 2;
            while (c == 1 && now() < end) {
                usleep(100);
                c = any_child();
            }
            gone += c == 0;
            gone_fast += c == 0 && now() - t0 < 0.01;
        }
        if (pending()) {
            pend_gone++;
            sigwait(&block, &sig);
        }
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
        int calls = 0;
        chld = 0;
        pid = fork();
        if (pid == 0) {
            usleep(2000);
            _exit(6);
        }
        if (pid < 0) {
            forks_failed++;
            continue;
        }
        end = now() + 0.5;
        while (!chld && now() < end) {
            r = call(mode);
            if (r == -2) {
                usleep(50);
            } else {
                note(&third, r);
                calls += !chld;         /* a call that ended before the handler ran */
            }
        }
        one_call += calls >= 1;
        five_calls += calls >= 5;
        ran3 += chld > 0;
        r = waitpid(pid, &st, WNOHANG);
        if (r == pid && WIFEXITED(st) && WEXITSTATUS(st) == 6)
            reaped3++;
        else if (r == 0)
            waitpid(pid, &st, 0);
    }

    /* 4 */
    for (int i = 0; i < 10; i++) {
        char *shv[] = {"sh", "-c", "exit 12", NULL};
        siginfo_t si;
        double end;
        chld = 0;
        if (posix_spawn(&pid, "/bin/sh", NULL, NULL, shv, NULL))
            continue;
        made4++;
        for (int k = 0; k < 1000; k++) {
            r = call(mode);
            if (r == -2)
                usleep(100);
            else
                note(&fourth, r);
        }
        ran_by_end4 += chld > 0;
        memset(&si, 0, sizeof si);
        waitid(P_PID, pid, &si, WEXITED | WNOHANG | WNOWAIT);
        exited4 += si.si_pid == pid;
        end = now() + 2;
        while (!chld && now() < end)
            usleep(1000);
        ran4 += chld > 0;
        r = waitpid(pid, &st, WNOHANG);
        if (r == pid && WIFEXITED(st) && WEXITSTATUS(st) == 12)
            reaped4++;
        else if (r == 0) {
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
        }
    }

    printf("%s run %d: posix_spawn: %s; with no child, right after a call, waitpid for any child said there are children: %d of 50; "
           "waitpid returned a child then: %d of 50; the system listed a child of the caller then: %d of 50; "
           "where waitpid had said there are children, it said ECHILD within 10 ms: %d of %d; and within 2 s: %d of %d; "
           "SIGCHLD pending after a call and its child: %d of 50; descriptors open after the 50 calls: %s; "
           "a sibling has exited, SIGCHLD blocked, SIGCHLD pending when waitid first showed the exit: %d of 100; pending within 0.1 s, before the calls: %d of 100; "
           "after three calls, the sibling was the caller's one listed child within 0.5 s: %d of 100; SIGCHLD still pending then: %d of 100; "
           "the handler ran when SIGCHLD was unblocked: %d of 100; the sibling was reaped then: %d of 100; "
           "posix_spawn while a sibling exits: %s; a sibling exits 2 ms after its fork, SIGCHLD not blocked, at least one call ended before the handler ran: %d of 100; "
           "at least five calls did: %d of 100; the handler ran: %d of 100; that sibling was reaped then: %d of 100; forks of a sibling that failed: %d; "
           "posix_spawn of /bin/sh -c \"exit 12\" succeeded: %d of 10; the 1,000 calls after it: %s; sh had exited when the calls ended: %d of %d; "
           "the handler had run when the calls ended: %d of %d; the handler ran within 2 s more: %d of %d; sh was reaped then with exit 12: %d of %d\n",
           name, run, said(&first), has, got, lists, gone_fast, has, gone, has, pend_gone, fds, at_exit, was, alone, still, ran, reaped,
           said(&third), one_call, five_calls, ran3, reaped3, forks_failed,
           made4, said(&fourth), exited4, made4, ran_by_end4, made4, ran4, made4, reaped4, made4);
    fflush(stdout);
}

struct work { int mode; struct seen seen; volatile int done; };

static void *worker(void *p)
{
    struct work *w = p;
    for (int k = 0; k < 1000; k++) {
        int r = call(w->mode);
        if (r == -2)
            usleep(100);
        else
            note(&w->seen, r);
    }
    w->done = 1;
    return NULL;
}

/* The first thread waits in sigsuspend, at most 4 s, until the handler for SIGCHLD has run. */
static void suspend_for_chld(const sigset_t *old)
{
    struct itimerval on = {{0, 0}, {4, 0}}, off = {{0, 0}, {0, 0}};
    sigset_t open = *old;
    sigdelset(&open, SIGCHLD);
    sigdelset(&open, SIGALRM);
    alrm = 0;
    setitimer(ITIMER_REAL, &on, NULL);
    while (!chld && !alrm)
        sigsuspend(&open);
    setitimer(ITIMER_REAL, &off, NULL);
}

static void threads(const char *name, int run, int mode)
{
    char *shv[] = {"sh", "-c", "exit 12", NULL};
    struct seen all = {0, {0}};
    sigset_t block, old;
    int made[2] = {0, 0}, ran[2] = {0, 0}, reaped[2] = {0, 0}, during = 0, exited = 0, pend = 0, no_thread = 0, st, r;
    pid_t pid;

    sigemptyset(&block);
    sigaddset(&block, SIGCHLD);
    sigaddset(&block, SIGALRM);
    for (int way = 0; way < 2; way++)
        for (int i = 0; i < 10; i++) {
            struct work w;
            pthread_t th;
            siginfo_t si;
            memset(&w, 0, sizeof w);
            w.mode = mode;
            pthread_sigmask(SIG_BLOCK, &block, &old);       /* the second thread begins with this mask */
            chld = 0;
            if (posix_spawn(&pid, "/bin/sh", NULL, NULL, shv, NULL)) {
                pthread_sigmask(SIG_SETMASK, &old, NULL);
                continue;
            }
            if (pthread_create(&th, NULL, worker, &w)) {
                no_thread++;
                pthread_sigmask(SIG_SETMASK, &old, NULL);
                kill(pid, SIGKILL);
                waitpid(pid, &st, 0);
                continue;
            }
            made[way]++;
            if (way == 0) {
                suspend_for_chld(&old);
                during += chld > 0 && !w.done;
                pthread_join(th, NULL);
            } else {
                pthread_join(th, NULL);
                memset(&si, 0, sizeof si);
                waitid(P_PID, pid, &si, WEXITED | WNOHANG | WNOWAIT);
                exited += si.si_pid == pid;
                pend += pending();
                suspend_for_chld(&old);
            }
            ran[way] += chld > 0;
            pthread_sigmask(SIG_SETMASK, &old, NULL);
            for (int k = 0; k < w.seen.n; k++)
                note(&all, w.seen.v[k]);
            r = waitpid(pid, &st, WNOHANG);
            if (r == pid && WIFEXITED(st) && WEXITSTATUS(st) == 12)
                reaped[way]++;
            else if (r == 0) {
                kill(pid, SIGKILL);
                waitpid(pid, &st, 0);
            }
        }
    printf("%s-threads run %d: posix_spawn on the second thread: %s; threads that could not be started: %d; "
           "the first thread in sigsuspend during the calls, the handler ran within 4 s: %d of %d; it ran before the calls had ended: %d of %d; "
           "sh was reaped then with exit 12: %d of %d; "
           "SIGCHLD blocked until the calls had ended, sh had exited by then: %d of %d; SIGCHLD was pending then: %d of %d; "
           "the first thread then in sigsuspend, the handler ran within 4 s: %d of %d; sh was reaped after that with exit 12: %d of %d\n",
           name, run, said(&all), no_thread, ran[0], made[0], during, made[0], reaped[0], made[0],
           exited, made[1], pend, made[1], ran[1], made[1], reaped[1], made[1]);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    static const char *names[] = {"none", "missing", "not-executable", "not-a-program", "too-big", "bad-action", "setsid-pgroup", "nproc"};
    struct sigaction sa;
    int runs = argc > 1 ? atoi(argv[1]) : 1, with_threads = argc > 2 && !strcmp(argv[2], "threads"), fd;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_chld;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa, NULL);
    sa.sa_handler = on_alrm;
    sigaction(SIGALRM, &sa, NULL);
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
                printf("%s%s run %d: not run here: the caller is root\n", names[mode], with_threads ? "-threads" : "", run);
                continue;
            }
            if (with_threads)
                threads(names[mode], run, mode);
            else
                one(names[mode], run, mode);
        }
    unlink(plain);
    unlink(junk);
    rmdir(dir);
    return 0;
}
