/* More of what macOS answers to the calls a session's anchor makes (the eighth batch): libproc's records of a target
 * whose main thread has ended or whose exit waits on the terminal, another user's fileports, and how soon a shell's
 * background job lets go of the slave once the shell has exited. darwin/anchor.c is included for its helpers (its
 * main is renamed and not called); none of its cases runs here.
 *
 *   anchor_more RUNS [CASE...]
 *
 * Each case runs RUNS times and prints one line a run. Run as root, the cases are named with "-root" after them, and
 * other-user-fileport runs too (it needs root). O is this program; ptys are made as anchor.c makes them, and a
 * process's descriptors are asked as it asks them. A process's records are libproc's: the short record
 * (PROC_PIDT_SHORTBSDINFO, asked with 1, which finds a zombie too) and the full record (PROC_PIDTBSDINFO), each given
 * as its status (pbsi_status, pbi_status: SIDL, SRUN, SSLEEP, SSTOP, SZOMB) and whether PROC_FLAG_INEXIT is set in
 * its flags (pbsi_flags, pbi_flags); its threads are pti_threadnum of PROC_PIDTASKINFO. An exit watch is a kqueue
 * EVFILT_PROC NOTE_EXIT on the process, registered as soon as O knows its number; "the note" means it came.
 *
 * thread-exits   T, O's child, starts a second thread, which waits on a pipe. O asks T's records. Then T's main thread
 *                calls pthread_exit; 0.3 s later O asks T's records, waitpid (WNOHANG), the null signal and its exit
 *                watch. Then O lets the second thread go, which calls _exit(7); 0.3 s later O asks the same again.
 * exit-waits     L calls setsid and TIOCSCTTY on the slave, ignores SIGTTOU, opens /dev/tty (O_RDWR, O_NOCTTY,
 *                O_NONBLOCK, O_CLOEXEC) and keeps it, forks T into a group of its own, makes it the foreground group
 *                and closes its own slave descriptor (as anchor.c's handoff-kept, but T closes its copy of L's /dev/tty
 *                descriptor, as a program L had exec'd would not have it). T writes "tail." on the slave and exits
 *                without closing it (its exit closes it), and L reaps it. Then L is told to exit; 0.3 s later, the master not read, O asks L's
 *                records, waitpid and its exit watch on L. Then O reads the master, and L's reap is timed after it.
 * last-close-waits
 *                The same, but L opens no /dev/tty (as handoff-none): the close of the slave in T's exit is the
 *                slave's last. 0.2 s after L tells T to write and exit, O asks T's records and its exit watch on T;
 *                then L says how long T took from its go to its reap, and T's wait status. (anchor.c's handoff-none
 *                has T close the slave itself before its exit.)
 * other-user-fileport
 *                (as root) H takes the ids of nobody, makes a fileport of its slave descriptor (fileport_makeport)
 *                and closes the descriptor. Q, O's child with the ids of the user sudo ran for (SUDO_UID; the user
 *                "runner" without one), asks H's fileports (proc_pidinfo PROC_PIDLISTFILEPORTS) and describes each
 *                (proc_pidfileportinfo PROC_PIDFILEPORTVNODEPATHINFO), and H's descriptors; then O, root, asks the
 *                same.
 * bgjob-dash, bgjob-bash, bgjob-sh, bgjob-zsh
 *                Five sessions a run, each on a new pty. L as in exit-waits, keeping /dev/tty; T runs /bin/dash,
 *                /bin/bash, /bin/sh or /bin/zsh with -c 'sleep 1 </dev/null >/dev/null 2>&1 & exit 0' (PATH
 *                /usr/bin:/bin) and the slave as its standard input, output and error. When L has reaped T, it lists
 *                T's group (proc_listpids PROC_PGRP_ONLY), where the background job is, and asks the job's
 *                descriptors again and again, with no pause, until the job no longer holds the slave (2 s at most).
 *                The line gives in how many sessions the job held the slave at T's reap, and the median over those
 *                of the time from T's reap until it let go, as a range (under 1 ms, 1 to 5 ms, 5 to 20 ms, 20 to 100
 *                ms, over 100 ms); a line beginning "#" gives that median in milliseconds. */
#define main anchor_main
#include "anchor.c"
#undef main

#include <pthread.h>

static const char *status_name(int s)
{
    static char other[4][16];
    static int next;
    switch (s) {
    case SIDL: return "SIDL";
    case SRUN: return "SRUN";
    case SSLEEP: return "SSLEEP";
    case SSTOP: return "SSTOP";
    case SZOMB: return "SZOMB";
    }
    char *o = other[next++ % 4];
    snprintf(o, sizeof other[0], "status %d", s);
    return o;
}

/* Adds who's short record, full record and threads, each item named "<who>'s ... <when>". */
static void records(const char *who, const char *when, pid_t pid)
{
    char what[160];
    struct proc_bsdshortinfo sb;
    errno = 0;
    int r = proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 1, &sb, (int)sizeof sb);
    snprintf(what, sizeof what, "%s's short record %s", who, when);
    if (r == (int)sizeof sb) add(what, "%s, INEXIT %s", status_name((int)sb.pbsi_status), (sb.pbsi_flags & PROC_FLAG_INEXIT) ? "set" : "clear");
    else add(what, "none, %d and %s", r, ename(errno));
    struct proc_bsdinfo bi;
    errno = 0;
    r = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, (int)sizeof bi);
    snprintf(what, sizeof what, "%s's full record %s", who, when);
    if (r == (int)sizeof bi) add(what, "%s, INEXIT %s", status_name((int)bi.pbi_status), (bi.pbi_flags & PROC_FLAG_INEXIT) ? "set" : "clear");
    else add(what, "none, %d and %s", r, ename(errno));
    struct proc_taskinfo ti;
    errno = 0;
    r = proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, (int)sizeof ti);
    snprintf(what, sizeof what, "%s's threads %s", who, when);
    if (r == (int)sizeof ti) add(what, "%d", ti.pti_threadnum);
    else add(what, "none, %d and %s", r, ename(errno));
}

static int exit_watch(pid_t pid)                    /* a kqueue with the watch, or -1 with errno */
{
    int kq = kqueue();
    if (kq < 0) return -1;
    struct kevent ch;
    EV_SET(&ch, (uintptr_t)pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    if (kevent(kq, &ch, 1, NULL, 0, NULL) != 0) {
        int e = errno;
        close(kq);
        errno = e;
        return -1;
    }
    return kq;
}

static const char *watch_note(int kq)               /* what the watch holds now, without waiting */
{
    static char b[4][48];
    static int next;
    if (kq < 0) return "no watch";
    struct kevent ev;
    struct timespec zero = {0, 0};
    int n = kevent(kq, NULL, 0, &ev, 1, &zero);
    if (n < 0) return ename(errno);
    if (n == 0) return "no note";
    char *o = b[next++ % 4];
    if (ev.flags & EV_ERROR) snprintf(o, sizeof b[0], "an error event, %s", ename((int)ev.data));
    else snprintf(o, sizeof b[0], "%s", (ev.fflags & NOTE_EXIT) ? "the note" : "another event");
    return o;
}

static int reaped(const char *w)                    /* wait_nohang's answer: has the child gone (or was it never ours)? */
{
    return strcmp(w, "nothing to report") != 0;
}

/* ---------------------------------------------------------------- a target whose main thread has ended */

static int second_hold = -1;

static void *second_thread(void *arg)
{
    (void)arg;
    char c;
    while (read(second_hold, &c, 1) < 0 && errno == EINTR) {
    }
    _exit(7);
    return NULL;
}

static void case_thread_exits(int run)
{
    int go[2], info[2], hold[2];
    pipe(go);
    pipe(info);
    pipe(hold);
    pid_t t = fork();
    if (t == 0) {
        close(go[1]);
        close(info[0]);
        close(hold[1]);
        second_hold = hold[0];
        pthread_t th;
        int r = pthread_create(&th, NULL, second_thread, NULL);
        tell(info[1], r == 0 ? 'r' : 'e');
        hear(go[0], 20000);
        pthread_exit(NULL);
    }
    close(go[0]);
    close(info[1]);
    close(hold[0]);
    int kq = exit_watch(t);
    add("O's exit watch on T", "%s", kq >= 0 ? "ok" : ename(errno));
    add("T's second thread", "%s", hear(info[0], 5000) == 'r' ? "started" : "not started");
    nap(100);
    records("T", "with both threads running", t);
    tell(go[1], 'x');
    nap(300);
    records("T", "0.3 s after its main thread's pthread_exit", t);
    const char *w = wait_nohang(t);
    int gone = reaped(w);
    add("waitpid for T then", "%s", w);
    add("the null signal to T then", "%s", gone ? "not sent (reaped)" : rc(kill(t, 0)));
    add("O's exit watch then", "%s", watch_note(kq));
    tell(hold[1], 'x');
    nap(300);
    if (!gone) {
        records("T", "0.3 s after its second thread was let go", t);
        w = wait_nohang(t);
        gone = reaped(w);
        add("waitpid for T after that", "%s", w);
    }
    add("O's exit watch after that", "%s", watch_note(kq));
    if (!gone) {
        kill(t, SIGKILL);
        reap(t);
    }
    if (kq >= 0) close(kq);
    close(go[1]); close(info[0]); close(hold[1]);
    emit("thread-exits", run);
}

/* ---------------------------------------------------------------- an exit that waits on the terminal */

static void case_exit_waits(int run, int kept)     /* kept: exit-waits (L keeps /dev/tty); else last-close-waits */
{
    const char *name = kept ? "exit-waits" : "last-close-waits";
    int m, s;
    dev_t slave;
    if (open_pair(&m, &s, &slave) != 0) {
        add("the pty", "%s", ename(errno));
        emit(name, run);
        return;
    }
    int go[2], info[2];
    pipe(go);
    pipe(info);
    pid_t l = fork();
    if (l == 0) {
        close(m);
        close(info[0]);
        close(go[1]);
        setsid();
        ioctl(s, TIOCSCTTY, 0);
        signal(SIGTTOU, SIG_IGN);
        int tty = kept ? open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC) : -1;
        int tgo[2];
        pipe(tgo);
        pid_t t = fork();
        if (t == 0) {
            close(tgo[1]);
            close(go[0]);
            close(info[1]);
            if (tty >= 0) close(tty);
            setpgid(0, 0);
            hear(tgo[0], 10000);
            ssize_t w = write(s, "tail.", 5);
            _exit(w == 5 ? 0 : 1);                 /* the slave's close is left to the exit */
        }
        close(tgo[0]);
        setpgid(t, t);
        int fg = tcsetpgrp(s, t);
        close(s);                                  /* the anchor lets go of its own copy */
        tell_int(info[1], fg == 0 ? (int)t : -1);
        hear(go[0], 10000);                        /* g: T may go */
        double t0 = now();
        tell(tgo[1], 'g');
        close(tgo[1]);
        tell(info[1], 'k');
        int st;
        waitpid(t, &st, 0);
        char out[128];
        snprintf(out, sizeof out, "%.3f s;%s", now() - t0,
                 WIFEXITED(st) ? (WEXITSTATUS(st) == 0 ? "exited 0" : "exited non-zero") : "killed");
        tell_text(info[1], out);
        hear(go[0], 10000);                        /* x: exit */
        _exit(0);                                  /* the anchor's exit: the session leader's */
    }
    close(s);
    close(info[1]);
    close(go[0]);
    int kl = exit_watch(l);
    int tv = -1;
    int lgone = 0;
    if (hear_int(info[0], 10000, &tv) != 0 || tv <= 0) {
        add("L's set-up", "%s", "failed (no T, or its tcsetpgrp refused)");
    } else {
        pid_t t = (pid_t)tv;
        int kt = kept ? -1 : exit_watch(t);
        if (!kept) add("O's exit watch on T", "%s", kt >= 0 ? "ok" : ename(errno));
        tell(go[1], 'g');
        hear(info[0], 5000);                       /* k: L has told T to go */
        if (!kept) {
            nap(200);
            records("T", "0.2 s after it was told to write and exit", t);
            add("O's exit watch on T then", "%s", watch_note(kt));
        }
        char got[128] = "";
        hear_text(info[0], 10000, got, sizeof got);
        char *semi = strchr(got, ';');
        if (semi) *semi++ = 0;
        add("T's exit, from L's go to its reap", "%s", got[0] ? got : "(no answer)");
        add("T's wait status", "%s", semi ? semi : "(no answer)");
        if (kt >= 0) {
            add("O's exit watch on T after its reap", "%s", watch_note(kt));
            close(kt);
        }
        tell(go[1], 'x');
        if (kept) {
            nap(300);
            records("L", "0.3 s after it was told to exit, the master not read", l);
            const char *w = wait_nohang(l);
            lgone = reaped(w);
            add("waitpid for L then", "%s", w);
            add("O's exit watch on L then", "%s", watch_note(kl));
            add("the master's read", "%s", master_read(m));
            if (!lgone) {
                double t1 = now();
                while (now() - t1 < 2.0 && !(lgone = reaped(w = wait_nohang(l)))) nap(2);
                add("L after that read", "%s in %.3f s", w, now() - t1);
            }
        } else {
            add("the master's read", "%s", master_read(m));
        }
    }
    if (!lgone) {
        tell(go[1], 'x');
        reap(l);
    }
    if (kl >= 0) close(kl);
    close(go[1]); close(info[0]);
    close(m);
    emit(name, run);
}

/* ---------------------------------------------------------------- another user's fileports */

static const char *fileports_text(pid_t h, dev_t slave)
{
    static char b[4][160];
    static int next;
    char *o = b[next++ % 4];
    struct proc_fileportinfo ports[64];
    errno = 0;
    int bytes = proc_pidinfo(h, PROC_PIDLISTFILEPORTS, 0, ports, (int)sizeof ports);
    if (bytes <= 0) {
        snprintf(o, sizeof b[0], "none listed, %d and %s", bytes, ename(errno));
        return o;
    }
    int n = bytes / (int)sizeof ports[0], on = 0, refused = 0, first = 0;
    for (int i = 0; i < n; i++) {
        if (ports[i].proc_fdtype != PROX_FDTYPE_VNODE) continue;
        struct vnode_fdinfowithpath v;
        errno = 0;
        if (proc_pidfileportinfo(h, ports[i].proc_fileport, PROC_PIDFILEPORTVNODEPATHINFO, &v, (int)sizeof v) != (int)sizeof v) {
            if (!refused++) first = errno;
            continue;
        }
        if (S_ISCHR(v.pvip.vip_vi.vi_stat.vst_mode) && v.pvip.vip_vi.vi_stat.vst_rdev == (uint32_t)slave) on++;
    }
    if (refused) snprintf(o, sizeof b[0], "%d listed, %d of them on the slave, %d not described (%s)", n, on, refused, ename(first));
    else snprintf(o, sizeof b[0], "%d listed, %d of them on the slave, 0 not described", n, on);
    return o;
}

static void case_other_user_fileport(int run)
{
    int m, s;
    dev_t slave;
    if (open_pair(&m, &s, &slave) != 0) {
        add("the pty", "%s", ename(errno));
        emit("other-user-fileport", run);
        return;
    }
    dev_t tty = tty_device();
    int ready[2], go[2], info[2];
    pipe(ready);
    pipe(go);
    pipe(info);
    pid_t h = fork();
    if (h == 0) {
        close(m);
        close(ready[0]);
        close(go[1]);
        struct passwd *pw = getpwnam("nobody");
        setgroups(0, NULL);
        int g = setgid(pw ? pw->pw_gid : (gid_t)-2), u = setuid(pw ? pw->pw_uid : (uid_t)-2);
        fileport_t port = MACH_PORT_NULL;
        int r = fileport_makeport(s, &port);
        close(s);
        tell(ready[1], g == 0 && u == 0 && r == 0 ? 'r' : 'e');
        hear(go[0], 20000);
        quit_child();
    }
    close(s);
    close(ready[1]);
    add("H's change to nobody, its fileport_makeport and its close", "%s", hear(ready[0], 5000) == 'r' ? "ok" : "failed");
    uid_t user = sudo_user();
    pid_t q = fork();
    if (q == 0) {
        struct passwd *pw = getpwuid(user);
        setgroups(0, NULL);
        if (setgid(pw ? pw->pw_gid : 20) != 0 || setuid(user) != 0) {
            tell_text(info[1], "Q could not take the user's ids");
            quit_child();
        }
        char out[512];
        snprintf(out, sizeof out, "H's fileports, asked by Q: %s; H's descriptors, asked by Q: %s", fileports_text(h, slave),
                 holding_text(h, slave, tty));
        tell_text(info[1], out);
        quit_child();
    }
    char got[512] = "";
    hear_text(info[0], 10000, got, sizeof got);
    size_t n = strlen(line);
    snprintf(line + n, sizeof line - n, "%s%s", n ? "; " : "", got[0] ? got : "Q: (no answer)");
    reap(q);
    add("H's fileports, asked by root", "%s", fileports_text(h, slave));
    add("H's descriptors, asked by root", "%s", holding_text(h, slave, tty));
    add("the master's poll", "%s", master_poll(m));
    tell(go[1], 'x');
    reap(h);
    close(ready[0]); close(go[0]); close(go[1]); close(info[0]); close(info[1]);
    close(m);
    emit("other-user-fileport", run);
}

/* ---------------------------------------------------------------- a shell's background job */

static const char *const BGSHELLS[][2] = {{"dash", "/bin/dash"}, {"bash", "/bin/bash"}, {"sh", "/bin/sh"}, {"zsh", "/bin/zsh"}};

/* One session: 1 and *ms when the job held the slave at T's reap, 0 when it did not, 2 when it still held it 2 s
 * later, -1 when T's group had no other process at T's reap, -2 when the session could not be set up. */
static int bg_session(int k, double *ms)
{
    int m, s;
    dev_t slave;
    if (open_pair(&m, &s, &slave) != 0) return -2;
    int info[2];
    pipe(info);
    pid_t l = fork();
    if (l == 0) {
        close(m);
        close(info[0]);
        setsid();
        ioctl(s, TIOCSCTTY, 0);
        signal(SIGTTOU, SIG_IGN);
        int tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        int tgo[2];
        pipe(tgo);
        pid_t t = fork();
        if (t == 0) {
            close(tgo[1]);
            close(info[1]);
            if (tty >= 0) close(tty);
            setpgid(0, 0);
            hear(tgo[0], 10000);
            close(tgo[0]);
            dup2(s, 0);
            dup2(s, 1);
            dup2(s, 2);
            if (s > 2) close(s);
            setenv("PATH", "/usr/bin:/bin", 1);
            execl(BGSHELLS[k][1], BGSHELLS[k][0], "-c", "sleep 1 </dev/null >/dev/null 2>&1 & exit 0", (char *)NULL);
            _exit(127);
        }
        close(tgo[0]);
        setpgid(t, t);
        tcsetpgrp(s, t);
        close(s);
        tell(tgo[1], 'g');
        close(tgo[1]);
        waitpid(t, NULL, 0);
        double t0 = now();
        static pid_t pids[64];
        int err;
        int n = list_pids(PROC_PGRP_ONLY, (uint32_t)t, pids, 64, &err);
        pid_t job = 0;
        for (int i = 0; i < n; i++)
            if (pids[i] > 0 && pids[i] != t) {
                job = pids[i];
                break;
            }
        char out[64];
        if (!job) snprintf(out, sizeof out, "nojob");
        else {
            struct holding h;
            ask_holding(job, slave, 0, &h);
            if (h.err || h.on_slave == 0) snprintf(out, sizeof out, "free");
            else {
                double t1;
                do {
                    ask_holding(job, slave, 0, &h);
                    t1 = now();
                } while (!h.err && h.on_slave > 0 && t1 - t0 < 2.0);
                if (!h.err && h.on_slave > 0) snprintf(out, sizeof out, "late");
                else snprintf(out, sizeof out, "held %.3f", (t1 - t0) * 1000);
            }
        }
        tell_text(info[1], out);
        _exit(0);
    }
    close(s);
    close(info[1]);
    char got[64] = "";
    hear_text(info[0], 10000, got, sizeof got);
    reap(l);
    close(info[0]);
    master_read(m);
    close(m);
    if (!strncmp(got, "held ", 5)) {
        *ms = atof(got + 5);
        return 1;
    }
    return !strcmp(got, "free") ? 0 : !strcmp(got, "late") ? 2 : !strcmp(got, "nojob") ? -1 : -2;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static const char *ms_range(double ms)
{
    return ms < 1 ? "under 1 ms" : ms < 5 ? "1 to 5 ms" : ms < 20 ? "5 to 20 ms" : ms < 100 ? "20 to 100 ms" : "over 100 ms";
}

static void case_bgjob(int run, int k)
{
    char name[32];
    snprintf(name, sizeof name, "bgjob-%s", BGSHELLS[k][0]);
    if (access(BGSHELLS[k][1], X_OK) != 0) {
        printf("%s%s run %d: not run here: %s is not there\n", name, root ? "-root" : "", run, BGSHELLS[k][1]);
        fflush(stdout);
        return;
    }
    enum { SESSIONS = 5 };
    double held[SESSIONS];
    int nheld = 0, free_ = 0, late = 0, nojob = 0, failed = 0;
    for (int i = 0; i < SESSIONS; i++) {
        double ms = 0;
        int r = bg_session(k, &ms);
        if (r == 1) held[nheld++] = ms;
        else if (r == 0) free_++;
        else if (r == 2) late++;
        else if (r == -1) nojob++;
        else failed++;
    }
    add("sessions whose job held the slave at T's reap", "%d of %d", nheld + late, SESSIONS);
    add("sessions whose job had let go of it before T's reap", "%d of %d", free_, SESSIONS);
    add("sessions with no job in T's group at T's reap", "%d of %d", nojob, SESSIONS);
    if (failed) add("sessions that could not be set up", "%d of %d", failed, SESSIONS);
    add("sessions whose job still held the slave 2 s after T's reap", "%d of %d", late, SESSIONS);
    if (nheld) {
        qsort(held, (size_t)nheld, sizeof held[0], cmp_double);
        double med = nheld % 2 ? held[nheld / 2] : (held[nheld / 2 - 1] + held[nheld / 2]) / 2;
        add("the job's letting go of the slave after T's reap, the median of those sessions", "%s", ms_range(med));
        emit(name, run);
        printf("# %s%s run %d medians in ms: the job's letting go after T's reap %.3f\n", name, root ? "-root" : "", run, med);
        fflush(stdout);
        return;
    }
    add("the job's letting go of the slave after T's reap, the median of those sessions", "%s", "no session to measure");
    emit(name, run);
}

/* ---------------------------------------------------------------- main */

static const char *const MORE_CASES[] = {"thread-exits", "exit-waits", "last-close-waits", "other-user-fileport", "bgjob-dash", "bgjob-bash",
                                         "bgjob-sh", "bgjob-zsh"};

static void more_one(const char *c, int run)
{
    if (!strcmp(c, "thread-exits")) case_thread_exits(run);
    else if (!strcmp(c, "exit-waits")) case_exit_waits(run, 1);
    else if (!strcmp(c, "last-close-waits")) case_exit_waits(run, 0);
    else if (!strcmp(c, "other-user-fileport")) {
        if (root) case_other_user_fileport(run);
    } else if (!strncmp(c, "bgjob-", 6)) {
        for (int i = 0; i < 4; i++)
            if (!strcmp(c + 6, BGSHELLS[i][0])) case_bgjob(run, i);
    }
}

int main(int argc, char **argv)
{
    root = geteuid() == 0;
    self_path = argv[0];
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: anchor_more RUNS [CASE...]\n");
        return 2;
    }
    int runs = atoi(argv[1]);
    int ncases = argc > 2 ? argc - 2 : (int)(sizeof MORE_CASES / sizeof MORE_CASES[0]);
    for (int k = 0; k < ncases; k++) {
        const char *c = argc > 2 ? argv[2 + k] : MORE_CASES[k];
        for (int run = 1; run <= runs; run++) more_one(c, run);
    }
    return 0;
}
