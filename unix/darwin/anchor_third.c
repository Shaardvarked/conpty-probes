/* A third set of what a session's anchor meets on macOS (the tenth batch): how long a target takes from the signal that
 * ends it to its reap, on an idle machine and with every CPU kept busy, against the 200 ms the anchor gives a target
 * still in its exit; when a process that watches its parent's exit hears of it while the parent runs under lldb; and
 * what a scan of every process's fileports costs and finds. darwin/anchor.c is included for its helpers (its main is
 * renamed and not called); none of its cases runs here.
 *
 *   anchor_third RUNS [CASE...]
 *   anchor_third --owner DIR       (P of the owner cases, started by this program or by lldb; not a case)
 *
 * Each case runs RUNS times and prints one line a run. Run as root, the cases are named with "-root" after them. O is
 * this program; a pty is made as anchor.c makes it. A time printed is CLOCK_MONOTONIC's, in seconds, which every
 * process of the machine shares. An exit watch is a kqueue EVFILT_PROC filter with NOTE_EXIT alone; "the note" is
 * its event. A process's parent and record are anchor.c's (libproc's short record).
 *
 * exit-plain-hup, exit-plain-kill, exit-threads-hup, exit-threads-kill, exit-memory-hup, exit-memory-kill,
 * exit-output-hup, exit-output-kill, and each of these with "-loaded" after it
 *                L, O's child, calls setsid and TIOCSCTTY on the slave, ignores SIGTTOU and opens /dev/tty (O_RDWR,
 *                O_NOCTTY, O_NONBLOCK, O_CLOEXEC) and keeps it and its slave descriptor, as an anchor keeps its
 *                session's terminal. Then, ten times a run, it forks T with the slave as its standard input, output
 *                and error, in a group of its own that L makes the foreground group. T sets itself up and tells L:
 *                plain does nothing more; threads starts 32 threads that wait in pause(); memory allocates 256 MiB
 *                and writes a byte to each 4 KiB of it; output writes 512 bytes on the slave, which no one reads (O
 *                empties the master before each T). Then T waits in pause(). 20 ms after T's word, L sends T's group
 *                SIGHUP and then SIGCONT (hup: the anchor's hangup) or SIGKILL (kill), and from the first signal on,
 *                looks every millisecond (nanosleep of 1 ms) at the group (kill(-T, 0)) and at T (waitpid(T,
 *                WNOHANG)) until it has reaped T, for 5 s at most (then SIGKILL and a wait). The anchor answers a
 *                signal that fails on a target not yet reaped by waiting up to 200 ms for the reap (pty_exec_support.c
 *                KILL_EXIT_GRACE_MS); the group answers EPERM while its last member is in its exit. The line gives
 *                over the ten: how many were reaped more than 0.1 s and more than 0.2 s after the signal, the longest
 *                and the median of those times, how many had the group answer EPERM before the reap, the longest time
 *                from the first such answer to the reap and how many of those were over 0.2 s, the longest gap
 *                between two of L's looks, and T's wait status. With "-loaded", O starts two processes for each
 *                logical CPU (hw.logicalcpu) that never sleep (a loop that adds to a counter), 0.3 s before L
 *                starts, and ends them after the run; their priority is not changed.
 * owner-plain, owner-lldb-launch, owner-lldb-launch-killed, owner-lldb-stopped, owner-lldb-debugserver-killed,
 * owner-lldb-attach
 *                P, this program run with --owner and a directory of O's, forks A and keeps the write end of a pipe
 *                whose read end A has: as an owner and its anchor, which watches it. A registers an exit watch on P,
 *                then looks every millisecond at its watch (zero timeout) and at its pipe (poll, zero timeout) and
 *                writes, in the directory, the time it first sees the note and the time it first reads the pipe's
 *                end, for 60 s at most, then its parent's number. P waits for O's word (a file), writes the time and
 *                exits with _exit(7) or, in owner-lldb-launch-killed, sends itself SIGKILL. In owner-plain, P is O's
 *                child (fork and exec), and O waits 0.5 s after P's exit before it reaps it. In the owner-lldb cases
 *                but owner-lldb-attach, lldb launches P: /usr/bin/lldb --batch --no-lldbinit -o run -- P's path
 *                --owner DIR, its standard input /dev/null, its output read by O, started through a child of O that
 *                exits at once (so lldb is not O's child). P's parent is then debugserver. In owner-lldb-stopped O
 *                sends debugserver SIGSTOP before P's exit and SIGCONT 0.5 s after it; in
 *                owner-lldb-debugserver-killed, SIGSTOP before and SIGKILL 0.5 s after. In owner-lldb-attach P is O's
 *                child and lldb attaches to it (-p P -o "process continue") before O's word. XNU's reap_child_locked
 *                (bsd/kern/kern_exit.c) posts a traced process's NOTE_EXIT at its reap, again for its first parent
 *                where it gives the process back, and not at its exit; these cases measure when A hears.
 * fileport-scan  H, O's child, makes a fileport of its slave descriptor (fileport_makeport) and closes the descriptor.
 *                O runs the anchor's descriptor scan (anchor.c's scan) and times it; then a scan of fileports over
 *                the same processes (proc_listpids PROC_UID_ONLY for O's effective user, O left out): for each,
 *                proc_pidinfo PROC_PIDLISTFILEPORTS with no buffer (the estimate) and then with one, and for each
 *                fileport on a vnode proc_pidfileportinfo PROC_PIDFILEPORTVNODEPATHINFO, whose vst_rdev is compared
 *                with the slave's device. A list that returns 0 with no errno has no fileports. The line gives the
 *                counts, the errors, whether it found H and how long it took. */
#define main anchor_main
#include "anchor.c"
#undef main

#include <dirent.h>
#include <limits.h>
#include <pthread.h>
#include <sys/sysctl.h>

static char self_abs[PATH_MAX];

/* ---------------------------------------------------------------- the load */

static int logical_cpus(void)
{
    int n = 0;
    size_t len = sizeof n;
    if (sysctlbyname("hw.logicalcpu", &n, &len, NULL, 0) != 0 || n <= 0) n = 1;
    return n;
}

static void spinner(pid_t parent)
{
    volatile unsigned long x = 0;
    for (;;)
        if ((++x & 0xffffffUL) == 0 && getppid() != parent) _exit(0);
}

static int start_load(pid_t *spin, int room)
{
    int n = 2 * logical_cpus(), k = 0;
    if (n > room) n = room;
    pid_t o = getpid();
    for (int i = 0; i < n; i++) {
        pid_t p = fork();
        if (p == 0) spinner(o);
        if (p < 0) break;
        spin[k++] = p;                               /* not tracked: ended below while still O's unreaped children */
    }
    return k;
}

static void stop_load(const pid_t *spin, int n)    /* O's children, not reaped: their numbers are their own */
{
    for (int i = 0; i < n; i++) kill(spin[i], SIGKILL);
    for (int i = 0; i < n; i++) waitpid(spin[i], NULL, 0);
}

/* ---------------------------------------------------------------- exits */

enum { TARGETS = 10 };
static const char *const VARIANTS[] = {"plain", "threads", "memory", "output"};

static void *idle_thread(void *a)
{
    (void)a;
    for (;;) pause();
    return NULL;
}

static void exit_target(int variant, int ready)
{
    char word = 'r';
    if (variant == 1) {
        for (int i = 0; i < 32; i++) {
            pthread_t th;
            if (pthread_create(&th, NULL, idle_thread, NULL) != 0) word = 'f';
        }
    } else if (variant == 2) {
        size_t n = (size_t)256 << 20;
        volatile char *p = malloc(n);
        if (!p) word = 'f';
        else
            for (size_t i = 0; i < n; i += 4096) p[i] = 1;
    } else if (variant == 3) {
        char b[512];
        memset(b, 'y', sizeof b);
        if (write(1, b, sizeof b) != (ssize_t)sizeof b) word = 'f';
    }
    tell(ready, word);
    for (;;) pause();
}

static int cmp_dbl(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

/* L: as the description says. Its result goes to O as one text after 'R'; before each T of the output variant it asks
 * O to empty the master ('d') and waits for O's 'k'. */
static void exit_leader(int s, int variant, int sig, int to_o, int from_o)
{
    char res[512];
    setsid();
    if (ioctl(s, TIOCSCTTY, 0) != 0) {
        snprintf(res, sizeof res, "TIOCSCTTY %s", ename(errno));
        tell(to_o, 'R');
        tell_text(to_o, res);
        quit_child();
    }
    signal(SIGTTOU, SIG_IGN);
    int tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    double reaped[TARGETS], eperm_longest = 0, gap = 0;
    int nreaped = 0, setup_failed = 0, sig_failed = 0, sig_errno = 0, over1 = 0, over2 = 0, eperm_seen = 0, eperm_over2 = 0,
        stuck = 0, forks_failed = 0, fork_errno = 0, status_first = -1, status_differs = 0;
    for (int i = 0; i < TARGETS; i++) {
        if (variant == 3) {
            tell(to_o, 'd');
            hear(from_o, 5000);
        }
        int rp[2];
        if (pipe(rp) != 0) {
            forks_failed++;
            fork_errno = errno;
            break;
        }
        pid_t t = fork();
        if (t == 0) {
            close(rp[0]);
            setpgid(0, 0);
            dup2(s, 0);
            dup2(s, 1);
            dup2(s, 2);
            if (s > 2) close(s);
            if (tty >= 0) close(tty);
            close(to_o);
            close(from_o);
            signal(SIGTTOU, SIG_DFL);
            exit_target(variant, rp[1]);
        }
        close(rp[1]);
        if (t < 0) {
            forks_failed++;
            fork_errno = errno;
            close(rp[0]);
            break;
        }
        setpgid(t, t);
        tcsetpgrp(s, t);
        int c = hear(rp[0], 30000);
        close(rp[0]);
        if (c != 'r') setup_failed++;
        nap(20);
        double t0 = now();
        errno = 0;
        int r = kill(-t, sig);
        int e = errno;
        if (sig == SIGHUP) kill(-t, SIGCONT);
        if (r != 0) {
            sig_failed++;
            if (!sig_errno) sig_errno = e;
        }
        double last = t0, first_eperm = -1, took = -1;
        int st = 0;
        while (now() - t0 < 5.0) {
            double tl = now();
            if (tl - last > gap) gap = tl - last;
            last = tl;
            errno = 0;
            int g = kill(-t, 0);
            int ge = errno;
            if (g != 0 && ge == EPERM && first_eperm < 0) first_eperm = tl;
            pid_t w = waitpid(t, &st, WNOHANG);
            if (w == t) {
                took = now() - t0;
                break;
            }
            nap(1);
        }
        if (took < 0) {
            stuck++;
            kill(t, SIGKILL);
            waitpid(t, &st, 0);
            continue;
        }
        reaped[nreaped++] = took;
        if (took > 0.1) over1++;
        if (took > 0.2) over2++;
        if (first_eperm >= 0) {
            eperm_seen++;
            double w = t0 + took - first_eperm;
            if (w > eperm_longest) eperm_longest = w;
            if (w > 0.2) eperm_over2++;
        }
        if (status_first < 0) status_first = st;
        else if (st != status_first) status_differs = 1;
    }
    double longest = 0, median = 0;
    if (nreaped) {
        qsort(reaped, (size_t)nreaped, sizeof reaped[0], cmp_dbl);
        longest = reaped[nreaped - 1];
        median = nreaped % 2 ? reaped[nreaped / 2] : (reaped[nreaped / 2 - 1] + reaped[nreaped / 2]) / 2;
    }
    char status[64];
    if (status_first < 0) snprintf(status, sizeof status, "none");
    else if (status_differs) snprintf(status, sizeof status, "not the same in every target");
    else if (WIFSIGNALED(status_first)) snprintf(status, sizeof status, "killed by signal %d", WTERMSIG(status_first));
    else if (WIFEXITED(status_first)) snprintf(status, sizeof status, "exited %d", WEXITSTATUS(status_first));
    else snprintf(status, sizeof status, "status %d", status_first);
    snprintf(res, sizeof res, "ok %d %d %d %d %d %d %.6f %.6f %d %.6f %d %.6f %d %d %d %s", nreaped, setup_failed, sig_failed, sig_errno,
             over1, over2, longest, median, eperm_seen, eperm_longest, eperm_over2, gap, stuck, forks_failed, fork_errno, status);
    tell(to_o, 'R');
    tell_text(to_o, res);
    quit_child();
}

static void empty_master(int m)
{
    char b[4096];
    while (read(m, b, sizeof b) > 0) {
    }
}

static void case_exit(int run, int variant, int sig, int loaded)
{
    char name[48];
    snprintf(name, sizeof name, "exit-%s-%s%s", VARIANTS[variant], sig == SIGHUP ? "hup" : "kill", loaded ? "-loaded" : "");
    pid_t spin[256];
    int nspin = 0;
    int m = -1, s = -1;
    pid_t l = 0;
    int to_o[2] = {-1, -1}, from_o[2] = {-1, -1};
    if (loaded) {
        nspin = start_load(spin, 256);
        add("the load", "%d processes that never sleep, on %d logical CPUs", nspin, logical_cpus());
        nap(300);
    } else
        add("the load", "none");
    dev_t slave;
    if (open_pair(&m, &s, &slave) != 0) {
        add("the pty", "%s", ename(errno));
        goto out;
    }
    pipe(to_o);
    pipe(from_o);
    l = fork();
    if (l == 0) {
        close(m);
        close(to_o[0]);
        close(from_o[1]);
        exit_leader(s, variant, sig, to_o[1], from_o[0]);
    }
    close(s);
    s = -1;
    close(to_o[1]);
    to_o[1] = -1;
    close(from_o[0]);
    from_o[0] = -1;
    if (fork_failed(l, "L")) goto out;
    {
        char res[512] = "";
        int got = 0;
        double end = now() + 600;
        while (now() < end) {
            int c = hear(to_o[0], 1000);
            if (c == 'd') {
                empty_master(m);
                tell(from_o[1], 'k');
            } else if (c == 'R') {
                got = hear_text(to_o[0], 10000, res, sizeof res) == 0;
                break;
            } else if (c == -2)
                break;
        }
        empty_master(m);
        int nreaped, setup_failed, sig_failed, sig_errno, over1, over2, eperm_seen, eperm_over2, stuck, forks_failed, fork_errno, used = 0;
        double longest, median, eperm_longest, gap;
        if (!got || sscanf(res, "ok %d %d %d %d %d %d %lf %lf %d %lf %d %lf %d %d %d %n", &nreaped, &setup_failed, &sig_failed, &sig_errno, &over1,
                           &over2, &longest, &median, &eperm_seen, &eperm_longest, &eperm_over2, &gap, &stuck, &forks_failed, &fork_errno,
                           &used) < 15) {
            add("L", "%s", got ? res : "no answer");
            goto out;
        }
        if (forks_failed) add("fork of T", "%s, after %d targets", ename(fork_errno), nreaped + stuck);
        if (variant == 1 || variant == 2 || variant == 3) add("targets whose set-up failed", "%d of %d", setup_failed, TARGETS);
        add("targets whose group's signal failed", "%d of %d", sig_failed, TARGETS);
        if (sig_failed) add("the error of the first", "%s", ename(sig_errno));
        add("targets reaped more than 0.1 s after the signal", "%d of %d", over1, TARGETS);
        add("targets reaped more than 0.2 s after the signal", "%d of %d", over2, TARGETS);
        if (nreaped) {
            add("the longest time from the signal to the reap", "%.3f s", longest);
            add("the median time from the signal to the reap", "%.3f s", median);
        }
        add("targets whose group answered EPERM before their reap", "%d of %d", eperm_seen, TARGETS);
        if (eperm_seen) {
            add("the longest time from the group's first EPERM to the reap", "%.3f s", eperm_longest);
            add("targets whose group answered EPERM for more than 0.2 s before their reap", "%d of %d", eperm_over2, TARGETS);
        }
        add("the longest gap between two of L's looks", "%.3f s", gap);
        add("targets not reaped 5 s after the signal", "%d of %d", stuck, TARGETS);
        add("T's wait status", "%s", res + used);
    }
out:
    if (l > 0) reap(l);
    if (nspin) stop_load(spin, nspin);
    if (m >= 0) close(m);
    if (s >= 0) close(s);
    for (int i = 0; i < 2; i++) {
        if (to_o[i] >= 0) close(to_o[i]);
        if (from_o[i] >= 0) close(from_o[i]);
    }
    emit(name, run);
}

/* ---------------------------------------------------------------- an owner and its watcher */

static int put_file(const char *dir, const char *name, const char *text)
{
    char tmp[PATH_MAX], path[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s/.%s.%d", dir, name, (int)getpid());
    snprintf(path, sizeof path, "%s/%s", dir, name);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    size_t n = strlen(text);
    ssize_t w = write(fd, text, n);
    close(fd);
    if (w != (ssize_t)n) return -1;
    return rename(tmp, path);
}

static int get_file(const char *dir, const char *name, char *buf, size_t size)
{
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, size - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    return 0;
}

static int wait_file(const char *dir, const char *name, int ms, char *buf, size_t size)
{
    double end = now() + ms / 1000.0;
    do {
        if (get_file(dir, name, buf, size) == 0) return 0;
        nap(2);
    } while (now() < end);
    buf[0] = 0;
    return -1;
}

static void stamp(const char *dir, const char *name)
{
    char t[48];
    snprintf(t, sizeof t, "%.6f", now());
    put_file(dir, name, t);
}

/* A: P's watcher. */
static void watcher_role(const char *dir, pid_t p, int rd)
{
    int kq = kqueue();
    put_file(dir, "a.watch", kq < 0 ? ename(errno) : watch_exit(kq, p));
    put_file(dir, "a.ready", "ready");
    int eof = 0, note = 0;
    double end = now() + 60;
    while ((!eof || !note) && now() < end) {
        if (!eof) {
            struct pollfd q = {rd, POLLIN, 0};
            if (poll(&q, 1, 0) > 0) {
                char c;
                ssize_t n = read(rd, &c, 1);
                if (n == 0) {
                    eof = 1;
                    stamp(dir, "a.eof");
                }
            }
        }
        if (!note && kq >= 0) {
            const char *x = exit_note(kq, p, 0);
            if (!strcmp(x, "the note")) {
                note = 1;
                stamp(dir, "a.note");
            } else if (strcmp(x, "no note")) {
                note = 1;
                put_file(dir, "a.note", x);
            }
        }
        nap(1);
    }
    char b[32];
    snprintf(b, sizeof b, "%d", (int)getppid());
    put_file(dir, "a.parent", b);
    quit_child();
}

/* P: the owner. */
static int owner_role(const char *dir)
{
    int pp[2];
    if (pipe(pp) != 0) {
        put_file(dir, "p.ready", "pipe failed");
        _exit(3);
    }
    pid_t me = getpid();
    pid_t a = fork();
    if (a == 0) {
        close(pp[1]);
        watcher_role(dir, me, pp[0]);
    }
    close(pp[0]);
    char buf[256];
    if (a < 0) {
        snprintf(buf, sizeof buf, "fork of A %s", ename(errno));
        put_file(dir, "p.ready", buf);
        _exit(3);
    }
    if (wait_file(dir, "a.ready", 10000, buf, sizeof buf) != 0) {
        put_file(dir, "p.ready", "A not ready");
        _exit(3);
    }
    snprintf(buf, sizeof buf, "%d %d %d", (int)me, (int)getppid(), (int)a);
    put_file(dir, "p.ready", buf);
    if (wait_file(dir, "go", 120000, buf, sizeof buf) != 0) _exit(4);
    stamp(dir, "p.exit");
    if (!strcmp(buf, "kill")) kill(me, SIGKILL);
    _exit(7);
}

static const char *const OWNERS[] = {"owner-plain", "owner-lldb-launch", "owner-lldb-launch-killed", "owner-lldb-stopped",
                                     "owner-lldb-debugserver-killed", "owner-lldb-attach"};

/* lldb with args, through a child of O that exits at once; its output's read end, non-blocking, in *outfd. lldb's
 * number, or 0 or -errno when it could not be started. */
static pid_t lldb_start(char *const *args, int *outfd)
{
    int lout[2], lpid[2];
    *outfd = -1;
    if (pipe(lout) != 0) return -errno;
    if (pipe(lpid) != 0) {
        int e = errno;
        close(lout[0]);
        close(lout[1]);
        return -e;
    }
    pid_t mid = fork();
    if (mid == 0) {
        close(lpid[0]);
        close(lout[0]);
        pid_t ll = fork();
        if (ll == 0) {
            int nul = open("/dev/null", O_RDONLY);
            dup2(nul, 0);
            dup2(lout[1], 1);
            dup2(lout[1], 2);
            close(lout[1]);
            close(lpid[1]);
            execv(LLDB, args);
            _exit(127);
        }
        tell_int(lpid[1], ll < 0 ? -errno : (int)ll);
        _exit(0);
    }
    close(lout[1]);
    close(lpid[1]);
    if (mid < 0) {
        int e = errno;
        close(lout[0]);
        close(lpid[0]);
        return -e;
    }
    track(mid);
    int v = 0;
    if (hear_int(lpid[0], 5000, &v) != 0) v = 0;
    reap(mid);
    close(lpid[0]);
    fcntl(lout[0], F_SETFL, fcntl(lout[0], F_GETFL) | O_NONBLOCK);
    *outfd = lout[0];
    if (v > 0) track((pid_t)v);
    return (pid_t)v;
}

static const char *lldb_exit_words(const char *out)
{
    static char b[96];
    const char *x = strstr(out, "exited with status = ");
    if (!x) return strstr(out, "error:") ? "an error" : "not in its output";
    size_t n = strcspn(x, "\r\n");
    if (n > sizeof b - 1) n = sizeof b - 1;
    memcpy(b, x, n);
    b[n] = 0;
    return b;
}

/* "A's X": the time after P's exit that a stamp gives, or that there is none. */
static const char *after(const char *dir, const char *name, double from, const char *none)
{
    static char b[4][96];
    static int next;
    char *o = b[next++ % 4];
    char t[64];
    if (get_file(dir, name, t, sizeof t) != 0) return none;
    char *end;
    double v = strtod(t, &end);
    if (end == t) snprintf(o, sizeof b[0], "%s", t);
    else if (from <= 0) snprintf(o, sizeof b[0], "came (P's exit time not had)");
    else snprintf(o, sizeof b[0], "%.3f s after P's exit", v - from);
    return o;
}

static const char *parent_word(pid_t pp, pid_t o)
{
    static char b[2][48];
    static int next;
    char *x = b[next++ % 2];
    char name[2 * MAXCOMLEN + 1] = "";
    if (pp == o) return "O";
    if (pp == 1) return "process 1";
    if (proc_name((int)pp, name, sizeof name) > 0) snprintf(x, sizeof b[0], "%s", !strcmp(name, "debugserver") ? "debugserver" : "another process");
    else snprintf(x, sizeof b[0], "another process (gone)");
    return x;
}

static void cleanup_dir(const char *dir)
{
    char path[PATH_MAX];
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            unlink(path);
        }
        closedir(d);
    }
    rmdir(dir);
}

static void case_owner(int run, int mode)
{
    const char *name = OWNERS[mode];
    int lldb_case = mode >= 1;
    if (lldb_case && access(LLDB, X_OK) != 0) {
        printf("%s%s run %d: not run here: %s is not there\n", name, root ? "-root" : "", run, LLDB);
        fflush(stdout);
        return;
    }
    char dir[] = "/tmp/anchor3.XXXXXX";
    if (!mkdtemp(dir)) {
        add("mkdtemp", "%s", ename(errno));
        emit(name, run);
        return;
    }
    pid_t o = getpid(), p = 0, a = 0, l = 0, ds = 0;
    int lo = -1;
    static char out[65536];
    size_t outn = 0;
    out[0] = 0;
    char buf[256];
    double pexit = 0;
    if (mode == 0 || mode == 5) {                    /* P is O's child */
        p = fork();
        if (p == 0) {
            execl(self_abs, self_abs, "--owner", dir, (char *)NULL);
            _exit(127);
        }
        if (fork_failed(p, "P")) goto out;
    } else {
        char *args[] = {"lldb", "--batch", "--no-lldbinit", "-o", "run", "--", self_abs, "--owner", dir, NULL};
        l = lldb_start(args, &lo);
        if (l <= 0) {
            add("lldb's start", "%s", l < 0 ? ename((int)-l) : "(no answer)");
            goto out;
        }
    }
    {
        double end = now() + 30;
        int ok = 0;
        while (now() < end) {
            if (lo >= 0) drain(lo, out, sizeof out, &outn);
            if (get_file(dir, "p.ready", buf, sizeof buf) == 0) {
                ok = 1;
                break;
            }
            nap(5);
        }
        if (!ok) {
            add("P's start", "not seen in 30 s");
            if (lo >= 0) add("lldb's words", "%s", lldb_exit_words(out));
            goto out;
        }
        int pid = 0, ppid = 0, apid = 0;
        if (sscanf(buf, "%d %d %d", &pid, &ppid, &apid) != 3) {
            add("P's start", "%s", buf);
            goto out;
        }
        if (mode != 0 && mode != 5) {
            p = (pid_t)pid;
            track(p);
        }
        a = (pid_t)apid;
        track(a);
        add("P's parent", "%s", parent_word((pid_t)ppid, o));
        if (lldb_case && mode != 5) {
            char nm[2 * MAXCOMLEN + 1] = "";
            if (proc_name(ppid, nm, sizeof nm) > 0 && !strcmp(nm, "debugserver")) ds = (pid_t)ppid;
        }
    }
    get_file(dir, "a.watch", buf, sizeof buf);
    add("A's exit watch on P", "%s", buf[0] ? buf : "(no answer)");
    if (mode == 5) {                                 /* lldb attaches to P, O's child */
        char pstr[16];
        snprintf(pstr, sizeof pstr, "%d", (int)p);
        char *args[] = {"lldb", "--batch", "--no-lldbinit", "-p", pstr, "-o", "process continue", NULL};
        l = lldb_start(args, &lo);
        if (l <= 0) {
            add("lldb's start", "%s", l < 0 ? ename((int)-l) : "(no answer)");
            goto out;
        }
        double end = now() + 30;
        int attached = 0;
        while (now() < end) {
            drain(lo, out, sizeof out, &outn);
            struct proc_bsdshortinfo sb;
            if (proc_pidinfo(p, PROC_PIDT_SHORTBSDINFO, 1, &sb, (int)sizeof sb) == (int)sizeof sb && sb.pbsi_ppid != (uint32_t)o &&
                sb.pbsi_status != SSTOP && sb.pbsi_status != SZOMB) {
                attached = 1;
                break;
            }
            nap(10);
        }
        if (!attached) {
            add("lldb's attach", "not seen in 30 s");
            add("lldb's words", "%s", lldb_exit_words(out));
            goto out;
        }
        add("lldb's attach", "P's parent %s, P running", parent_of(p, o, -1));
        nap(100);
    }
    if (mode == 3 || mode == 4) {
        if (!ds) {
            add("debugserver", "not P's parent");
            goto out;
        }
        add("O's SIGSTOP to debugserver", "%s", RC(kill(ds, SIGSTOP)));
        nap(100);
        add("debugserver then", "%s", record_of(ds));
    }
    put_file(dir, "go", mode == 2 ? "kill" : "exit");
    if (wait_file(dir, "p.exit", 10000, buf, sizeof buf) == 0) pexit = strtod(buf, NULL);
    nap(500);
    if (lo >= 0) drain(lo, out, sizeof out, &outn);
    add("A's note 0.5 s after P's exit", "%s", after(dir, "a.note", pexit, "none yet"));
    add("the end of A's pipe 0.5 s after P's exit", "%s", after(dir, "a.eof", pexit, "not yet"));
    add("P 0.5 s after its exit", "%s", parent_of(p, o, -1));
    if (mode == 0 || mode == 5) add("O's wait for P then", "%s", wait_nohang(p));
    if (mode == 3) {
        double t = now();
        add("O's SIGCONT to debugserver", "%s", RC(kill(ds, SIGCONT)));
        if (wait_file(dir, "a.note", 3000, buf, sizeof buf) == 0) {
            double v = strtod(buf, NULL);
            add("A's note after debugserver's SIGCONT", "%.3f s after the SIGCONT", v - t);
        } else
            add("A's note after debugserver's SIGCONT", "none in 3 s");
    } else if (mode == 4) {
        double t = now();
        add("O's SIGKILL to debugserver", "%s", RC(kill(ds, SIGKILL)));
        if (wait_file(dir, "a.note", 3000, buf, sizeof buf) == 0) {
            double v = strtod(buf, NULL);
            add("A's note after debugserver's SIGKILL", "%.3f s after the SIGKILL", v - t);
        } else
            add("A's note after debugserver's SIGKILL", "none in 3 s");
        add("P 3 s after debugserver's SIGKILL", "%s", record_of(p));
    } else {
        wait_file(dir, "a.note", 3000, buf, sizeof buf);
        add("A's note", "%s", after(dir, "a.note", pexit, "none in 3.5 s"));
    }
    if (mode == 5) add("O's wait for P at the end", "%s", wait_nohang(p));
    add("the end of A's pipe", "%s", after(dir, "a.eof", pexit, "none"));
    if (l > 0) {
        add("lldb", "%s", gone_within(l, 15000));
        drain(lo, out, sizeof out, &outn);
        add("lldb's words on P's end", "%s", lldb_exit_words(out));
    }
    if (wait_file(dir, "a.parent", 3000, buf, sizeof buf) == 0) add("A's parent at its end", "%s", parent_word((pid_t)atoi(buf), o));
    else add("A's parent at its end", "%s", "A not ended in 3 s");
out:
    if (ds > 0) kill(ds, SIGCONT);
    if (get_file(dir, "go", buf, sizeof buf) != 0) put_file(dir, "go", "exit");
    nap(50);
    if (p > 0) {
        end_started(p);
        if (mode == 0 || mode == 5) reap(p);
    }
    if (a > 0) end_started(a);
    if (l > 0) end_started(l);
    if (lo >= 0) close(lo);
    cleanup_dir(dir);
    emit(name, run);
}

/* ---------------------------------------------------------------- a scan of fileports */

static void case_fileport_scan(int run)
{
    static pid_t pids[16384];
    int m, s, go[2], info[2];
    dev_t slave;
    pid_t h = 0;
    if (open_pair(&m, &s, &slave) != 0) {
        add("the pty", "%s", ename(errno));
        emit("fileport-scan", run);
        return;
    }
    pipe(go);
    pipe(info);
    h = fork();
    if (h == 0) {
        close(m);
        close(go[1]);
        close(info[0]);
        fileport_holder(s, go[0], info[1], 0);
    }
    close(s);
    if (fork_failed(h, "H")) goto out;
    {
        char got[64] = "";
        hear_text(info[0], 5000, got, sizeof got);
        add("H's fileport_makeport", "%s", got[0] ? got : "(no answer)");
    }
    {
        const char *const names[] = {"H"};
        double t0 = now();
        const char *d = scan(slave, tty_device(), &h, names, 1);
        double td = now() - t0;
        add("the descriptor scan", "%s", d);
        add("the descriptor scan's unknowns", "%s", scan_unknowns());
        add("the descriptor scan took", "%.3f s", td);
    }
    {
        double t0 = now();
        int err;
        int n = list_pids(PROC_UID_ONLY, (uint32_t)geteuid(), pids, 16384, &err);
        if (n < 0) {
            add("the list of processes", "refused, %s", ename(err));
            goto out;
        }
        int procs = 0, with = 0, none = 0, gone = 0, refused_lists = 0, ports = 0, vnodes = 0, refused = 0, found_h = 0, others = 0;
        struct holding kinds_l, kinds_d;
        memset(&kinds_l, 0, sizeof kinds_l);
        memset(&kinds_d, 0, sizeof kinds_d);
        for (int i = 0; i < n; i++) {
            if (pids[i] <= 0 || pids[i] == getpid()) continue;
            procs++;
            errno = 0;
            int est = proc_pidinfo(pids[i], PROC_PIDLISTFILEPORTS, 0, NULL, 0);
            int e = errno;
            if (est <= 0) {
                if (est == 0 && e == 0) none++;
                else if (e == ESRCH) gone++;
                else {
                    refused_lists++;
                    note_errno(&kinds_l, e);
                }
                continue;
            }
            size_t room = (size_t)est + 32 * sizeof(struct proc_fileportinfo);
            struct proc_fileportinfo *fp = malloc(room);
            if (!fp) continue;
            errno = 0;
            int bytes = proc_pidinfo(pids[i], PROC_PIDLISTFILEPORTS, 0, fp, (int)room);
            e = errno;
            if (bytes <= 0) {
                if (bytes == 0 && e == 0) none++;
                else if (e == ESRCH) gone++;
                else {
                    refused_lists++;
                    note_errno(&kinds_l, e);
                }
                free(fp);
                continue;
            }
            int k = bytes / (int)sizeof *fp;
            with++;
            ports += k;
            for (int j = 0; j < k; j++) {
                if (fp[j].proc_fdtype != PROX_FDTYPE_VNODE) continue;
                vnodes++;
                struct vnode_fdinfowithpath v;
                errno = 0;
                int r = proc_pidfileportinfo(pids[i], fp[j].proc_fileport, PROC_PIDFILEPORTVNODEPATHINFO, &v, (int)sizeof v);
                e = errno;
                if (r != (int)sizeof v) {
                    refused++;
                    note_errno(&kinds_d, e);
                    continue;
                }
                if (S_ISCHR(v.pvip.vip_vi.vi_stat.vst_mode) && v.pvip.vip_vi.vi_stat.vst_rdev == (uint32_t)slave) {
                    if (pids[i] == h) found_h = 1;
                    else others++;
                }
            }
            free(fp);
        }
        double tf = now() - t0;
        char kl[96] = "", kd[96] = "";
        for (int k = 0; k < 4 && kinds_l.refused_errno[k]; k++) {
            size_t len = strlen(kl);
            snprintf(kl + len, sizeof kl - len, "%s%s", len ? ", " : "", kinds_l.refused_errno[k] < 0 ? "no errno" : ename(kinds_l.refused_errno[k]));
        }
        for (int k = 0; k < 4 && kinds_d.refused_errno[k]; k++) {
            size_t len = strlen(kd);
            snprintf(kd + len, sizeof kd - len, "%s%s", len ? ", " : "", kinds_d.refused_errno[k] < 0 ? "no errno" : ename(kinds_d.refused_errno[k]));
        }
        add("processes with fileports, of those listed", "%d of %d", with, procs);
        add("processes with none, of those listed", "%d of %d", none, procs);
        add("processes whose list of fileports answered ESRCH, of those listed", "%d of %d", gone, procs);
        add("processes whose fileports the system refused to list, of those listed", "%d of %d", refused_lists, procs);
        add("the errors of those refusals", "%s", kl[0] ? kl : "none");
        add("fileports on a vnode, of those listed", "%d of %d", vnodes, ports);
        add("fileports on a vnode the system refused to describe, of those", "%d of %d", refused, vnodes);
        add("the errors of those", "%s", kd[0] ? kd : "none");
        add("the fileport scan found H", "%s", found_h ? "yes" : "no");
        add("other processes it found holding the slave through a fileport", "%d", others);
        add("the fileport scan took", "%.3f s", tf);
    }
out:
    tell(go[1], 'x');
    if (h > 0) reap(h);
    close(m);
    close(go[0]);
    close(go[1]);
    close(info[0]);
    close(info[1]);
    emit("fileport-scan", run);
}

/* ---------------------------------------------------------------- main */

static void third_one(const char *c, int run)
{
    nstarted = 0;                                    /* anchor.c's table of started processes holds 64; each case ends its own */
    if (!strncmp(c, "exit-", 5)) {
        for (int v = 0; v < 4; v++) {
            size_t n = strlen(VARIANTS[v]);
            if (strncmp(c + 5, VARIANTS[v], n) || c[5 + n] != '-') continue;
            const char *rest = c + 5 + n + 1;
            int sig = !strncmp(rest, "hup", 3) ? SIGHUP : !strncmp(rest, "kill", 4) ? SIGKILL : 0;
            if (!sig) return;
            const char *tail = rest + (sig == SIGHUP ? 3 : 4);
            if (*tail && strcmp(tail, "-loaded")) return;
            case_exit(run, v, sig, *tail != 0);
            return;
        }
    } else if (!strcmp(c, "fileport-scan"))
        case_fileport_scan(run);
    else
        for (int k = 0; k < 6; k++)
            if (!strcmp(c, OWNERS[k])) case_owner(run, k);
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "--owner")) return owner_role(argv[2]);
    root = geteuid() == 0;
    self_path = argv[0];
    if (!realpath(argv[0], self_abs)) snprintf(self_abs, sizeof self_abs, "%s", argv[0]);
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: anchor_third RUNS [CASE...]\n       anchor_third --owner DIR\n");
        return 2;
    }
    int runs = atoi(argv[1]);
    static const char *cases[64];
    int ncases = 0;
    if (argc > 2)
        for (int k = 2; k < argc && ncases < 64; k++) cases[ncases++] = argv[k];
    else {
        static char names[16][48];
        for (int loaded = 0; loaded < 2; loaded++)
            for (int v = 0; v < 4; v++)
                for (int sg = 0; sg < 2; sg++) {
                    char *b = names[loaded * 8 + v * 2 + sg];
                    snprintf(b, 48, "exit-%s-%s%s", VARIANTS[v], sg ? "kill" : "hup", loaded ? "-loaded" : "");
                    cases[ncases++] = b;
                }
        for (int k = 0; k < 6; k++) cases[ncases++] = OWNERS[k];
        cases[ncases++] = "fileport-scan";
    }
    for (int k = 0; k < ncases; k++)
        for (int run = 1; run <= runs; run++) third_one(cases[k], run);
    return 0;
}
