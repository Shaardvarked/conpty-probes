/* What macOS answers to the calls a session's anchor makes on macOS: how it finds the processes that still hold a
 * pty's slave, what a sandbox refuses it, what becomes of a traced child that the anchor started (under this
 * program's own debugger and under lldb), and how the session keeps its terminal and its output once the anchor has
 * let go of its own descriptors.
 *
 *   anchor RUNS [CASE...]
 *
 * Each case runs RUNS times and prints one line a run. Run as root, the cases are named with "-root" after them,
 * and other-user runs too (it needs root). O is this program. Every pty is made with posix_openpt, grantpt,
 * unlockpt and an open of ptsname's path with O_NOCTTY; O keeps the master, non-blocking. "The slave's device" is
 * the st_rdev an fstat of the slave gives; "/dev/tty's device" the st_rdev of a stat of /dev/tty. Every fork's result
 * is checked: a failed one is printed ("fork of X") and the case ends there. At a case's end a process is signalled
 * only if this program has not reaped it and its start time (pbi_start_tvsec and _tvusec of its full record) is
 * still the one it had when it was started. An errno printed is the one the call named left, read before any other
 * call.
 *
 * A process's descriptors are asked as the anchor asks them: proc_pidinfo PROC_PIDLISTFDS, first with no buffer
 * (the estimate) and then with one, then proc_pidfdinfo PROC_PIDFDVNODEINFO for each vnode, whose vst_rdev (32 bits)
 * is compared with the slave's device and with /dev/tty's. "The list refused" is an estimate or a list that returned
 * 0 or less with an errno; one that returned 0 with no errno is "an empty list". "Not described" counts the
 * descriptors whose description was refused (EBADF, a descriptor closed in between, is not counted). "The scan" is
 * the anchor's: every process proc_listpids PROC_UID_ONLY gives for O's effective user but O itself, asked so; the
 * ones found holding the slave are named. "The scan's unknowns" says whether any list the scan asked was refused
 * (ESRCH, a process gone, is not counted) or any descriptor not described: "none" when neither. "Listed by
 * PROC_TTY_ONLY" is proc_listpids PROC_TTY_ONLY with the slave's device. A process's parent is pbsi_ppid of
 * libproc's short record (PROC_PIDT_SHORTBSDINFO, asked with 1, which finds a zombie too), named O, D, process 1,
 * debugserver (by proc_name) or another process; a state follows where the record gives one: a zombie
 * (pbsi_status SZOMB), stopped (SSTOP) or in its exit (PROC_FLAG_INEXIT in pbsi_flags). A process's "record" is the
 * same short record's state: running, stopped, in its exit or a zombie. "O's wait for X" is waitpid(X, WNOHANG);
 * "O's waitid for any child" is waitid(P_ALL, WEXITED | WNOHANG | WNOWAIT), the anchor's look for an ended child,
 * which reaps nothing. An exit watch is a kqueue EVFILT_PROC filter with NOTE_EXIT alone; it is read with a zero
 * timeout (or the time an item names): "the note" is an event for that process with NOTE_EXIT, "no note" no event.
 *
 * slave-fd       H, a child of O, holds a slave descriptor; the slave is no process's controlling terminal.
 * ctty-fd        L, a child of O, calls setsid and TIOCSCTTY on the slave and keeps that descriptor.
 * devtty-only    L as in ctty-fd opens /dev/tty (O_RDWR, O_NOCTTY, O_NONBLOCK, O_CLOEXEC) and closes the slave;
 *                no process has a slave descriptor. Then L writes "abc" on /dev/tty.
 * ctty-no-fd     L as in ctty-fd closes the slave and opens nothing; then it opens /dev/tty.
 * left-session   L as in ctty-fd forks H, which calls setsid (leaving L's session) and keeps the slave; L closes its
 *                own descriptor.
 * in-flight      S, a child of O, sends its slave descriptor to O over a socketpair (SCM_RIGHTS), closes it and
 *                exits; O has not received it. Then O receives it and writes "abc" on it.
 * fileport       H, a child of O, makes a fileport of its slave descriptor (fileport_makeport) and closes the
 *                descriptor; then proc_pidinfo PROC_PIDLISTFILEPORTS lists H's fileports and proc_pidfileportinfo
 *                PROC_PIDFILEPORTVNODEPATHINFO describes each. Then H makes a descriptor of it again
 *                (fileport_makefd) and writes "abc" on it.
 * fileport-session
 *                L as in ctty-fd forks H, in L's session and group, which ignores SIGHUP, makes a fileport of its
 *                slave descriptor and closes the descriptor; L closes its own. No process has a slave descriptor or
 *                /dev/tty open; H's fileport holds the slave. O asks as in fileport. Then L, the session leader, is
 *                told to exit; 0.3 s later O asks again, and H makes a descriptor of its fileport and writes "abc".
 * other-user     (as root) H, a child of O, calls setsid and TIOCSCTTY on the slave and keeps it, then calls
 *                setgroups with no groups, setgid and setuid with nobody's ids. R, another child of O, stays root
 *                and waits. Q, a child of O, calls setgroups with no groups, setgid and setuid with the ids of the
 *                user sudo ran for (SUDO_UID; the user "runner" without one) and gives its own real, effective and
 *                saved ids (from its full record) and its getgroups count; it is a child of root with those ids,
 *                not a login. Q asks of H what the anchor would ask: the lists, H's descriptors, its short record
 *                and its full record (PROC_PIDTBSDINFO with 0), an exit watch, the null signal and the scan; and
 *                watches R's exit. Then O tells H and R to exit and reaps them, and Q reads its two watches, waiting
 *                up to 1 s on each.
 * lists          Z, a child of O, exits; once its short record says it is a zombie, O asks its descriptors (the
 *                estimate, the list, and the list as the scan reads it) and its full record. E, another child,
 *                closes every descriptor it has and stops itself (SIGSTOP); once O's wait (WUNTRACED) sees it
 *                stopped, O asks its descriptors the same way.
 * scan-cost      The scan alone, with no pty held: of the processes it listed, how many lists the system refused
 *                (and with which errors), how many answered ESRCH and how many were empty; of the vnode descriptors
 *                listed, how many it refused to describe; and how long it took.
 * sandbox-signal, sandbox-listpids, sandbox-pidinfo, sandbox-pidfdinfo
 *                O runs this program under /usr/bin/sandbox-exec with the profile "(version 1)(allow default)" and
 *                one rule: (deny signal (target children)), (deny process-info-listpids),
 *                (deny process-info-pidinfo) and (deny process-info-pidfdinfo), with /dev/null as its standard
 *                input. In sandbox-signal Q (this program, inside) forks C, which leads a group of its own, and C
 *                forks G in that group; each of Q, C and G counts the handlers that ran in it for SIGUSR1, SIGCONT
 *                and SIGHUP. Q signals C (null, SIGUSR1, SIGHUP, SIGCONT: to C alone), C's group (SIGUSR1, null),
 *                G, its own parent and itself; C signals G with the null signal. In the other three Q makes a pty
 *                and forks C, which calls setsid and TIOCSCTTY on the slave and keeps it; Q asks the process lists
 *                (PROC_TTY_ONLY with the slave's device among them), C's records, descriptors and path, its own
 *                descriptors, and the null signal to C. Each call's answer is its return value and errno as libproc
 *                gives them (a list's and a record's value is a count of bytes; proc_listchildpids' a count of
 *                processes), but a value that is not the same on every machine (the length of the list of all
 *                processes or of the user's, the length of a path) is given as "more than 0".
 * traceme-detach
 *                T is O's child; D, a process this program starts through a child that exits at once (so D is not
 *                O's child), signed with the debugger entitlement, attaches to T (PT_ATTACH), waits for its stop and
 *                continues it. Then T calls ptrace(PT_TRACE_ME). Then D sends T SIGSTOP, waits for the stop and
 *                calls PT_DETACH (addr 1, data 0), and nothing more (no Mach call); then D exits, then O sends T
 *                SIGCONT, then T exits 7. O watches T's exit (registered before the attach) and asks T's parent,
 *                its own list of children (PROC_PPID_ONLY), its waitid, its wait and the null signal at the steps
 *                the items name.
 * traceme-ends   As traceme-detach up to T's PT_TRACE_ME; then T exits 7 while D holds it, D does not wait, and O
 *                kills D (SIGKILL). O asks as above.
 * ends-under-debugger
 *                As traceme-ends, without T's PT_TRACE_ME.
 * lldb-traceme-detach, lldb-traceme-ends, lldb-ends
 *                As the three above, with lldb as the debugger: /usr/bin/lldb --batch --no-lldbinit -p T, started
 *                as D is (not O's child; its debugserver is what holds T), its output read as it comes. lldb
 *                attaches and runs "process continue"; once T's parent is no longer O and T runs, O asks. Then T
 *                calls PT_TRACE_ME (not in lldb-ends). In lldb-traceme-detach T then stops itself (SIGSTOP), and
 *                lldb runs "process detach", then sleeps 2 s and ends; in the other two T exits 7 and lldb, its
 *                "process continue" over, ends. lldb's words are what its output says of the detach or of T's
 *                end; "lldb" is whether it is gone within 15 s.
 * handoff-kept   L calls setsid and TIOCSCTTY on the slave, ignores SIGTTOU, opens /dev/tty as devtty-only does and
 *                keeps it, forks T into a group of its own and makes it the foreground group, and closes its own
 *                slave descriptor. T writes "tail." on the slave, closes it, timing that close, and exits. Then L
 *                asks TIOCOUTQ through /dev/tty and quiets the terminal through it as the anchor does (tcsetattr:
 *                ECHO, ECHONL, ISIG and IEXTEN off in c_lflag, IMAXBEL and IXOFF off in c_iflag), O writes "x\n" on the
 *                master, L asks TIOCOUTQ again, and L, told to exit, says so on a pipe and calls _exit. 0.3 s after
 *                O told it, O reads that word, L's record and its wait for L, and then reads the master; were the
 *                "x" echoed, a read would say "with an x".
 * handoff-none   The same, but L opens no /dev/tty and asks nothing.
 * handoff-opened As handoff-none, but L opens /dev/tty and closes it at once, before it forks T.
 * handoff-t-opened
 *                As handoff-none, but T opens /dev/tty and closes it at once, before it writes.
 * handoff-exit-open
 *                As handoff-none, but T exits with its slave descriptor open (it does not close it).
 * shell-bash, shell-sh, shell-zsh, shell-dash, shell-echo
 *                As handoff-none, but T runs /bin/bash, /bin/sh, /bin/zsh or /bin/dash with -c 'printf tail.', or
 *                /bin/echo -n tail., with the slave as its standard input, output and error and no other slave
 *                descriptor.
 * shell-bash-sandboxed, shell-bash-no-tty
 *                As shell-bash, but T runs /bin/bash through /usr/bin/sandbox-exec, with the profile
 *                "(version 1)(allow default)" alone, or with (deny file-read* file-write* (literal "/dev/tty"))
 *                added. */
#include <sys/types.h>
#include <sys/event.h>
#include <sys/fileport.h>
#include <sys/ioctl.h>
#include <sys/proc.h>
#include <sys/proc_info.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach/mach.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static char line[16384];
static int root;
static const char *self_path;

static const char *ename(int e)
{
    static char other[8][24];
    static int next;
    switch (e) {
    case 0: return "0";
    case EPERM: return "EPERM";
    case ENOENT: return "ENOENT";
    case ESRCH: return "ESRCH";
    case EINTR: return "EINTR";
    case EIO: return "EIO";
    case ENXIO: return "ENXIO";
    case EBADF: return "EBADF";
    case ECHILD: return "ECHILD";
    case EDEADLK: return "EDEADLK";
    case ENOMEM: return "ENOMEM";
    case EACCES: return "EACCES";
    case EBUSY: return "EBUSY";
    case EINVAL: return "EINVAL";
    case ENOTTY: return "ENOTTY";
    case EAGAIN: return "EAGAIN";
    case ENOTSUP: return "ENOTSUP";
    case EOPNOTSUPP: return "EOPNOTSUPP";
    case EPIPE: return "EPIPE";
    }
    char *b = other[next++ % 8];
    snprintf(b, sizeof other[0], "errno %d", e);
    return b;
}

static void add(const char *what, const char *fmt, ...)
{
    char value[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(value, sizeof value, fmt, ap);
    va_end(ap);
    size_t n = strlen(line);
    snprintf(line + n, sizeof line - n, "%s%s: %s", n ? "; " : "", what, value);
}

static void emit(const char *name, int run)
{
    printf("%s%s run %d: %s\n", name, root ? "-root" : "", run, line);
    fflush(stdout);
    line[0] = 0;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void nap(int ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {
    }
}

static const char *rc_e(int r, int e)                /* "ok", or the errno e of a call that returned -1 */
{
    return r == 0 ? "ok" : ename(e);
}

static __attribute__((unused)) const char *rc(int r)     /* the same, errno read here: for anchor_more.c, which includes this file */
{
    return rc_e(r, errno);
}

#define RC(call) ({ errno = 0; int r_ = (call); int e_ = errno; rc_e(r_, e_); })

/* One byte, or an int, through a pipe. */
static void tell(int fd, char c)
{
    while (write(fd, &c, 1) < 0 && errno == EINTR) {
    }
}

static int hear(int fd, int ms)                      /* the byte, -1 after ms with nothing, -2 at the end */
{
    struct pollfd p = {fd, POLLIN, 0};
    int r;
    while ((r = poll(&p, 1, ms)) < 0 && errno == EINTR) {
    }
    if (r == 0) return -1;
    char c;
    ssize_t n;
    while ((n = read(fd, &c, 1)) < 0 && errno == EINTR) {
    }
    return n == 1 ? (unsigned char)c : -2;
}

static void tell_int(int fd, int v)
{
    while (write(fd, &v, sizeof v) < 0 && errno == EINTR) {
    }
}

static int hear_int(int fd, int ms, int *v)
{
    struct pollfd p = {fd, POLLIN, 0};
    int r;
    while ((r = poll(&p, 1, ms)) < 0 && errno == EINTR) {
    }
    if (r <= 0) return -1;
    ssize_t n;
    while ((n = read(fd, v, sizeof *v)) < 0 && errno == EINTR) {
    }
    return n == (ssize_t)sizeof *v ? 0 : -1;
}

static void tell_text(int fd, const char *s)         /* a text that ends in a newline */
{
    size_t n = strlen(s);
    while (n > 0) {
        ssize_t w = write(fd, s, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        s += w;
        n -= (size_t)w;
    }
    while (write(fd, "\n", 1) < 0 && errno == EINTR) {
    }
}

static int hear_text(int fd, int ms, char *buf, size_t size)
{
    size_t n = 0;
    double end = now() + ms / 1000.0;
    while (n + 1 < size) {
        int left = (int)((end - now()) * 1000);
        if (left <= 0) break;
        int c = hear(fd, left);
        if (c < 0) break;
        if (c == '\n') {
            buf[n] = 0;
            return 0;
        }
        buf[n++] = (char)c;
    }
    buf[n] = 0;
    return -1;
}

static int open_pair(int *m, int *s, dev_t *slave)
{
    *m = posix_openpt(O_RDWR | O_NOCTTY);
    if (*m < 0) return -1;
    if (grantpt(*m) != 0 || unlockpt(*m) != 0) return -1;
    char *name = ptsname(*m);
    if (!name) return -1;
    *s = open(name, O_RDWR | O_NOCTTY);
    if (*s < 0) return -1;
    struct stat st;
    if (fstat(*s, &st) != 0) return -1;
    *slave = st.st_rdev;
    fcntl(*m, F_SETFL, fcntl(*m, F_GETFL) | O_NONBLOCK);
    fcntl(*m, F_SETFD, FD_CLOEXEC);
    return 0;
}

static dev_t tty_device(void)
{
    struct stat st;
    return stat("/dev/tty", &st) == 0 ? st.st_rdev : 0;
}

static const char *pollwords(short r)
{
    static char b[4][64];
    static int next;
    char *o = b[next++ % 4];
    o[0] = 0;
    if (r & POLLIN) strcat(o, "POLLIN|");
    if (r & POLLOUT) strcat(o, "POLLOUT|");
    if (r & POLLHUP) strcat(o, "POLLHUP|");
    if (r & POLLERR) strcat(o, "POLLERR|");
    if (r & POLLNVAL) strcat(o, "POLLNVAL|");
    size_t n = strlen(o);
    if (n == 0) return "nothing";
    o[n - 1] = 0;
    return o;
}

static const char *master_poll(int m)
{
    struct pollfd p = {m, POLLIN, 0};
    int r = poll(&p, 1, 0);
    return r < 0 ? ename(errno) : pollwords(r == 0 ? 0 : p.revents);
}

static const char *master_read(int m)
{
    static char b[4][96];
    static int next;
    char *o = b[next++ % 4];
    char data[4096];
    ssize_t n = read(m, data, sizeof data);
    if (n < 0) snprintf(o, sizeof b[0], "%s", ename(errno));
    else if (n == 0) snprintf(o, sizeof b[0], "end of file");
    else {
        int x = memchr(data, 'x', (size_t)n) != NULL;
        snprintf(o, sizeof b[0], "%zd bytes%s", n, x ? ", with an x" : "");
    }
    return o;
}

/* ---------------------------------------------------------------- the processes this program started */

/* A process is known by its number and its start time; one this program reaped, or whose number now names a process
 * started at another time, is not signalled. */
struct started {
    pid_t pid;
    uint64_t sec, usec;
    int reaped;
};
static struct started started[64];
static int nstarted;

static int start_time(pid_t pid, uint64_t *sec, uint64_t *usec)
{
    struct proc_bsdinfo bi;
    if (pid <= 0 || proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, (int)sizeof bi) != (int)sizeof bi) return -1;
    *sec = bi.pbi_start_tvsec;
    *usec = bi.pbi_start_tvusec;
    return 0;
}

static void track(pid_t pid)
{
    if (pid <= 0 || nstarted >= 64) return;
    struct started *s = &started[nstarted++];
    s->pid = pid;
    s->reaped = 0;
    if (start_time(pid, &s->sec, &s->usec) != 0) s->sec = s->usec = 0;
}

static struct started *find_started(pid_t pid)
{
    for (int i = nstarted - 1; i >= 0; i--)
        if (started[i].pid == pid) return &started[i];
    return NULL;
}

static void mark_reaped(pid_t pid)
{
    struct started *s = find_started(pid);
    if (s) s->reaped = 1;
}

/* SIGKILL to a process this program started, unless it was reaped or its number now names another process. */
static void end_started(pid_t pid)
{
    struct started *s = find_started(pid);
    if (!s || s->reaped || s->sec == 0) return;
    uint64_t sec, usec;
    if (start_time(pid, &sec, &usec) != 0 || sec != s->sec || usec != s->usec) return;
    kill(pid, SIGKILL);
}

/* Whether a fork failed: then the case's line says so. */
static int fork_failed(pid_t p, const char *who)
{
    if (p >= 0) {
        if (p > 0) track(p);
        return 0;
    }
    char what[64];
    snprintf(what, sizeof what, "fork of %s", who);
    add(what, "%s", ename(errno));
    return 1;
}

static void reap(pid_t pid)                          /* a child of this program, waited for up to 3 s, then killed */
{
    if (pid <= 0) return;
    for (int i = 0; i < 300; i++) {
        int st;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            mark_reaped(pid);
            return;
        }
        if (r < 0) return;
        nap(10);
    }
    kill(pid, SIGKILL);                              /* still this program's child, not reaped: its number is its own */
    if (waitpid(pid, NULL, 0) == pid) mark_reaped(pid);
}

static void quit_child(void)                         /* a child's end: no atexit handlers, no stdio flush */
{
    _exit(0);
}

static const char *wait_nohang(pid_t pid)
{
    static char b[4][48];
    static int next;
    char *o = b[next++ % 4];
    int st;
    pid_t r = waitpid(pid, &st, WNOHANG);
    if (r < 0) return ename(errno);
    if (r == 0) return "nothing to report";
    mark_reaped(pid);
    if (WIFEXITED(st)) snprintf(o, sizeof b[0], "exited %d", WEXITSTATUS(st));
    else if (WIFSIGNALED(st)) snprintf(o, sizeof b[0], "killed by signal %d", WTERMSIG(st));
    else if (WIFSTOPPED(st)) snprintf(o, sizeof b[0], "stopped by signal %d", WSTOPSIG(st));
    else snprintf(o, sizeof b[0], "status %d", st);
    return o;
}

static const char *waitid_any(pid_t t)               /* the anchor's look for an ended child: reaps nothing */
{
    siginfo_t info;
    memset(&info, 0, sizeof info);
    errno = 0;
    if (waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT) != 0) return ename(errno);
    if (info.si_pid == 0) return "nothing to report";
    return info.si_pid == t ? "T's end" : "another child's end";
}

/* The note of an exit watch, read with a timeout of ms. */
static const char *exit_note(int kq, pid_t pid, int ms)
{
    struct kevent ev;
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    int n;
    do {
        errno = 0;
        n = kevent(kq, NULL, 0, &ev, 1, &t);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return ename(errno);
    if (n == 0) return "no note";
    if (ev.flags & EV_ERROR) return ename((int)ev.data);
    if ((pid_t)ev.ident == pid && (ev.fflags & NOTE_EXIT)) return "the note";
    return "another event";
}

static const char *watch_exit(int kq, pid_t pid)
{
    struct kevent ch;
    EV_SET(&ch, (uintptr_t)pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    return RC(kevent(kq, &ch, 1, NULL, 0, NULL));
}

/* ---------------------------------------------------------------- records */

static const char *state_words(const struct proc_bsdshortinfo *sb)
{
    if (sb->pbsi_status == SZOMB) return "a zombie";
    if (sb->pbsi_status == SSTOP) return "stopped";
    if (sb->pbsi_flags & PROC_FLAG_INEXIT) return "in its exit";
    return NULL;
}

static const char *record_of(pid_t pid)              /* running, stopped, in its exit, a zombie; or no record */
{
    static char b[4][48];
    static int next;
    char *o = b[next++ % 4];
    struct proc_bsdshortinfo sb;
    errno = 0;
    if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 1, &sb, (int)sizeof sb) != (int)sizeof sb) {
        snprintf(o, sizeof b[0], "no record, %s", ename(errno));
        return o;
    }
    const char *s = state_words(&sb);
    return s ? s : "running";
}

static const char *parent_of(pid_t t, pid_t o, pid_t d)
{
    static char b[4][64];
    static int next;
    char *x = b[next++ % 4];
    struct proc_bsdshortinfo sb;
    errno = 0;
    int r = proc_pidinfo(t, PROC_PIDT_SHORTBSDINFO, 1, &sb, (int)sizeof sb);
    if (r != (int)sizeof sb) {
        snprintf(x, sizeof b[0], "no record, %s", ename(errno));
        return x;
    }
    const char *s = state_words(&sb);
    char state[24] = "";
    if (s) snprintf(state, sizeof state, " (%s)", s);
    char name[2 * MAXCOMLEN + 1] = "";
    if (sb.pbsi_ppid == (uint32_t)o) snprintf(x, sizeof b[0], "O%s", state);
    else if (d > 0 && sb.pbsi_ppid == (uint32_t)d) snprintf(x, sizeof b[0], "D%s", state);
    else if (sb.pbsi_ppid == 1) snprintf(x, sizeof b[0], "process 1%s", state);
    else if (proc_name((int)sb.pbsi_ppid, name, sizeof name) > 0 && !strcmp(name, "debugserver"))
        snprintf(x, sizeof b[0], "debugserver%s", state);
    else snprintf(x, sizeof b[0], "another process%s", state);
    return x;
}

/* Waits up to ms for pid to have no record (ESRCH): "gone", or what its record still says. */
static const char *gone_within(pid_t pid, int ms)
{
    double end = now() + ms / 1000.0;
    struct proc_bsdshortinfo sb;
    while (now() < end) {
        errno = 0;
        if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 1, &sb, (int)sizeof sb) != (int)sizeof sb && errno == ESRCH)
            return "gone";
        nap(5);
    }
    static char b[96];
    snprintf(b, sizeof b, "still there after %d ms (%s)", ms, record_of(pid));
    return b;
}

/* ---------------------------------------------------------------- holders */

/* What a process's descriptors say of the slave, as the anchor asks. */
struct holding {
    int err;          /* the estimate or the list refused: its errno (or -1 for a negative value with no errno) */
    int empty;        /* the estimate or the list returned 0 with no errno */
    int listed, on_slave, on_tty, refused, vnodes;
    int refused_errno[4];   /* the errnos of the refused descriptions, the first four kinds */
};

static void note_errno(struct holding *h, int e)
{
    for (int i = 0; i < 4; i++) {
        if (h->refused_errno[i] == e) return;
        if (h->refused_errno[i] == 0) {
            h->refused_errno[i] = e ? e : -1;
            return;
        }
    }
}

static void ask_holding(pid_t pid, dev_t slave, dev_t tty, struct holding *h)
{
    memset(h, 0, sizeof *h);
    errno = 0;
    int estimate = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
    int e = errno;
    if (estimate <= 0) {
        if (estimate == 0 && e == 0) h->empty = 1;
        else h->err = e ? e : -1;
        return;
    }
    size_t room = (size_t)estimate + 32 * sizeof(struct proc_fdinfo);
    struct proc_fdinfo *fds = malloc(room);
    if (!fds) {
        h->err = ENOMEM;
        return;
    }
    errno = 0;
    int bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, (int)room);
    e = errno;
    if (bytes <= 0) {
        if (bytes == 0 && e == 0) h->empty = 1;
        else h->err = e ? e : -1;
        free(fds);
        return;
    }
    h->listed = bytes / (int)sizeof *fds;
    for (int i = 0; i < h->listed; i++) {
        if (fds[i].proc_fdtype != PROX_FDTYPE_VNODE) continue;
        h->vnodes++;
        struct vnode_fdinfo v;
        errno = 0;
        int r = proc_pidfdinfo(pid, fds[i].proc_fd, PROC_PIDFDVNODEINFO, &v, (int)sizeof v);
        e = errno;
        if (r != (int)sizeof v) {
            if (e != EBADF) {
                h->refused++;
                note_errno(h, e);
            }
            continue;
        }
        if (!S_ISCHR(v.pvi.vi_stat.vst_mode)) continue;
        if (v.pvi.vi_stat.vst_rdev == (uint32_t)slave) h->on_slave++;
        else if (tty && v.pvi.vi_stat.vst_rdev == (uint32_t)tty) h->on_tty++;
    }
    free(fds);
}

static const char *holding_text(pid_t pid, dev_t slave, dev_t tty)
{
    static char b[4][160];
    static int next;
    char *o = b[next++ % 4];
    struct holding h;
    ask_holding(pid, slave, tty, &h);
    if (h.err) snprintf(o, sizeof b[0], "the list refused, %s", h.err < 0 ? "no errno" : ename(h.err));
    else if (h.empty) snprintf(o, sizeof b[0], "an empty list");
    else snprintf(o, sizeof b[0], "%d on the slave, %d on /dev/tty, %d not described", h.on_slave, h.on_tty, h.refused);
    return o;
}

static int list_pids(uint32_t type, uint32_t info, pid_t *pids, int room, int *err)
{
    errno = 0;
    int bytes = proc_listpids(type, info, pids, room * (int)sizeof(pid_t));
    *err = errno;
    if (bytes < 0 || (bytes == 0 && *err != 0)) return -1;
    return bytes / (int)sizeof(pid_t);
}

static const char *listed(uint32_t type, uint32_t info, pid_t pid)
{
    static pid_t pids[16384];
    static char b[4][64];
    static int next;
    char *o = b[next++ % 4];
    int err;
    int n = list_pids(type, info, pids, 16384, &err);
    if (n < 0) {
        snprintf(o, sizeof b[0], "the list refused, %s", ename(err));
        return o;
    }
    for (int i = 0; i < n; i++)
        if (pids[i] == pid) return "listed";
    return "not listed";
}

/* What the last scan could not answer. */
static struct {
    int lists_refused, not_described;
} last_scan;

/* The anchor's scan: the processes of this user that hold the slave. Names those of `names` it finds and counts
 * the rest. */
static const char *scan(dev_t slave, dev_t tty, const pid_t *who, const char *const *names, int nwho)
{
    static pid_t pids[16384];
    static char b[2][256];
    static int next;
    char *o = b[next++ % 2];
    int err;
    memset(&last_scan, 0, sizeof last_scan);
    int n = list_pids(PROC_UID_ONLY, (uint32_t)geteuid(), pids, 16384, &err);
    if (n < 0) {
        snprintf(o, sizeof b[0], "the list refused, %s", ename(err));
        return o;
    }
    char found[200] = "";
    int others = 0;
    for (int i = 0; i < n; i++) {
        if (pids[i] <= 0 || pids[i] == getpid()) continue;
        struct holding h;
        ask_holding(pids[i], slave, tty, &h);
        if (h.err && h.err != ESRCH) last_scan.lists_refused++;
        last_scan.not_described += h.refused;
        if (h.on_slave == 0) continue;
        int k;
        for (k = 0; k < nwho && who[k] != pids[i]; k++) {
        }
        if (k < nwho) {
            size_t len = strlen(found);
            snprintf(found + len, sizeof found - len, "%s%s", len ? ", " : "", names[k]);
        } else
            others++;
    }
    if (!found[0] && !others) return "found no process";
    if (!others) snprintf(o, sizeof b[0], "found %s", found);
    else snprintf(o, sizeof b[0], "found %s%s%d other processes", found, found[0] ? " and " : "", others);
    return o;
}

static const char *scan_unknowns(void)
{
    if (last_scan.lists_refused && last_scan.not_described) return "lists refused, descriptors not described";
    if (last_scan.lists_refused) return "lists refused";
    if (last_scan.not_described) return "descriptors not described";
    return "none";
}

static void add_scan(const char *what, dev_t slave, dev_t tty, const pid_t *who, const char *const *names, int nwho)
{
    add(what, "%s", scan(slave, tty, who, names, nwho));
    char w2[96];
    snprintf(w2, sizeof w2, "%s's unknowns", what);
    add(w2, "%s", scan_unknowns());
}

/* A process's fileports on the slave, as PROC_PIDLISTFILEPORTS and PROC_PIDFILEPORTVNODEPATHINFO give them. */
static const char *slave_fileports(pid_t h, dev_t slave)
{
    static char b[2][96];
    static int next;
    char *o = b[next++ % 2];
    struct proc_fileportinfo ports[64];
    errno = 0;
    int bytes = proc_pidinfo(h, PROC_PIDLISTFILEPORTS, 0, ports, (int)sizeof ports);
    int e = errno;
    if (bytes <= 0) {
        snprintf(o, sizeof b[0], "the list returns %d, %s", bytes, ename(e));
        return o;
    }
    int n = bytes / (int)sizeof ports[0], on = 0, refused = 0, refused_errno = 0;
    for (int i = 0; i < n; i++) {
        if (ports[i].proc_fdtype != PROX_FDTYPE_VNODE) continue;
        struct vnode_fdinfowithpath v;
        errno = 0;
        if (proc_pidfileportinfo(h, ports[i].proc_fileport, PROC_PIDFILEPORTVNODEPATHINFO, &v, (int)sizeof v) != (int)sizeof v) {
            refused++;
            refused_errno = errno;
            continue;
        }
        if (S_ISCHR(v.pvip.vip_vi.vi_stat.vst_mode) && v.pvip.vip_vi.vi_stat.vst_rdev == (uint32_t)slave) on++;
    }
    if (refused) snprintf(o, sizeof b[0], "%d listed, %d on the slave, %d not described (%s)", n, on, refused, ename(refused_errno));
    else snprintf(o, sizeof b[0], "%d listed, %d on the slave, 0 not described", n, on);
    return o;
}

/* A child that holds what it was given until O's byte, after telling O it is ready. */
static void hold_until(int ready, int go, char c)
{
    tell(ready, c);
    hear(go, 20000);
    quit_child();
}

static void case_slave_fd(int run)
{
    int m, s;
    dev_t slave;
    if (open_pair(&m, &s, &slave) != 0) {
        add("the pty", "%s", ename(errno));
        emit("slave-fd", run);
        return;
    }
    dev_t tty = tty_device();
    int ready[2], go[2];
    pipe(ready);
    pipe(go);
    pid_t h = fork();
    if (h == 0) {
        close(m);
        hold_until(ready[1], go[0], 'r');
    }
    close(s);
    if (!fork_failed(h, "H")) {
        hear(ready[0], 5000);
        add("H listed by PROC_UID_ONLY", "%s", listed(PROC_UID_ONLY, (uint32_t)geteuid(), h));
        add("H listed by PROC_TTY_ONLY", "%s", listed(PROC_TTY_ONLY, (uint32_t)slave, h));
        add("H's descriptors", "%s", holding_text(h, slave, tty));
        const char *names[] = {"H"};
        add_scan("the scan", slave, tty, &h, names, 1);
        tell(go[1], 'x');
        reap(h);
    }
    close(m);
    close(ready[0]); close(ready[1]); close(go[0]); close(go[1]);
    emit("slave-fd", run);
}

static void case_ctty(int run, int mode)            /* 0 ctty-fd, 1 devtty-only, 2 ctty-no-fd, 3 left-session */
{
    static const char *const name[] = {"ctty-fd", "devtty-only", "ctty-no-fd", "left-session"};
    int m, s;
    dev_t slave;
    if (open_pair(&m, &s, &slave) != 0) {
        add("the pty", "%s", ename(errno));
        emit(name[mode], run);
        return;
    }
    dev_t tty = tty_device();
    int ready[2], go[2], info[2];
    pipe(ready);
    pipe(go);
    pipe(info);
    pid_t l = fork();
    if (l == 0) {
        close(m);
        close(go[1]);
        close(info[0]);
        close(ready[0]);
        char msg[256];
        setsid();
        errno = 0;
        int r = ioctl(s, TIOCSCTTY, 0);
        snprintf(msg, sizeof msg, "%s", rc_e(r, errno));
        pid_t h = -1;
        int t = -1;
        if (mode == 1) {
            t = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
            int e = errno;
            size_t n = strlen(msg);
            snprintf(msg + n, sizeof msg - n, ";%s", t >= 0 ? "opens" : ename(e));
            close(s);
        } else if (mode == 2) {
            close(s);
        } else if (mode == 3) {
            int hp[2];
            pipe(hp);
            h = fork();
            if (h == 0) {
                close(hp[0]);
                int sr = setsid();
                int e = errno;
                tell_int(hp[1], sr < 0 ? -e : getpid());
                hear(go[0], 20000);
                quit_child();
            }
            int fe = errno;
            close(hp[1]);
            int v = 0;
            if (h < 0) v = -1000 - fe;               /* the fork failed */
            else hear_int(hp[0], 5000, &v);
            close(s);
            size_t n = strlen(msg);
            if (v <= -1000) snprintf(msg + n, sizeof msg - n, ";fork of H failed, %s;0", ename(-1000 - v));
            else snprintf(msg + n, sizeof msg - n, ";%s;%d", v < 0 ? ename(-v) : "ok", v > 0 ? v : 0);
        }
        tell_text(info[1], msg);
        int c;
        while ((c = hear(go[0], 20000)) == 'w') {
            if (mode == 1) {
                errno = 0;
                ssize_t w = write(t, "abc", 3);
                int e = errno;
                tell_text(info[1], w < 0 ? ename(e) : (w == 3 ? "writes 3" : "a short write"));
            } else if (mode == 2) {
                int u = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK);
                int e = errno;
                tell_text(info[1], u >= 0 ? "opens" : ename(e));
            }
        }
        if (h > 0) reap(h);
        quit_child();
    }
    close(s);
    if (fork_failed(l, "L")) goto out;
    char msg[256] = "";
    hear_text(info[0], 5000, msg, sizeof msg);
    char *tok[4] = {0};
    int nt = 0;
    for (char *p = strtok(msg, ";"); p && nt < 4; p = strtok(NULL, ";")) tok[nt++] = p;
    add("L's TIOCSCTTY", "%s", tok[0] ? tok[0] : "(no answer)");
    if (mode == 1) add("L's open of /dev/tty", "%s", tok[1] ? tok[1] : "(no answer)");
    pid_t h = 0;
    if (mode == 3) {
        add("H's setsid", "%s", tok[1] ? tok[1] : "(no answer)");
        h = tok[2] ? (pid_t)atoi(tok[2]) : 0;
    }
    add("L listed by PROC_TTY_ONLY", "%s", listed(PROC_TTY_ONLY, (uint32_t)slave, l));
    add("L's descriptors", "%s", holding_text(l, slave, tty));
    if (mode == 3 && h > 0) {
        add("H listed by PROC_TTY_ONLY", "%s", listed(PROC_TTY_ONLY, (uint32_t)slave, h));
        add("H's descriptors", "%s", holding_text(h, slave, tty));
    }
    pid_t who[2] = {l, h};
    const char *names[] = {"L", "H"};
    add_scan("the scan", slave, tty, who, names, mode == 3 ? 2 : 1);
    add("the master's poll", "%s", master_poll(m));
    if (mode == 1 || mode == 2) {
        tell(go[1], 'w');
        char got[64] = "";
        hear_text(info[0], 5000, got, sizeof got);
        if (mode == 1) {
            add("L's write of 3 bytes on /dev/tty", "%s", got[0] ? got : "(no answer)");
            nap(50);
            add("the master's read then", "%s", master_read(m));
        } else
            add("L's open of /dev/tty then", "%s", got[0] ? got : "(no answer)");
    }
    tell(go[1], 'x');
    reap(l);
out:
    close(m);
    close(ready[0]); close(ready[1]); close(go[0]); close(go[1]); close(info[0]); close(info[1]);
    emit(name[mode], run);
}

static void case_in_flight(int run)
{
    int m, s;
    dev_t slave;
    if (open_pair(&m, &s, &slave) != 0) {
        add("the pty", "%s", ename(errno));
        emit("in-flight", run);
        return;
    }
    dev_t tty = tty_device();
    int sp[2], info[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sp);
    pipe(info);
    pid_t sender = fork();
    if (sender == 0) {
        close(m);
        close(sp[0]);
        char byte = 'f';
        struct iovec iov = {&byte, 1};
        char control[CMSG_SPACE(sizeof(int))];
        memset(control, 0, sizeof control);
        struct msghdr msg = {0};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &s, sizeof(int));
        errno = 0;
        ssize_t r = sendmsg(sp[1], &msg, 0);
        int e = errno;
        close(s);
        tell_text(info[1], r == 1 ? "ok" : ename(e));
        quit_child();
    }
    close(s);
    close(sp[1]);
    if (fork_failed(sender, "S")) goto out;
    char got[64] = "";
    hear_text(info[0], 5000, got, sizeof got);
    add("S's sendmsg", "%s", got[0] ? got : "(no answer)");
    int st;
    if (waitpid(sender, &st, 0) == sender) mark_reaped(sender);
    add("S", "exited");
    add("O's descriptors", "%s", holding_text(getpid(), slave, tty));
    add_scan("the scan", slave, tty, NULL, NULL, 0);
    add("the master's poll", "%s", master_poll(m));
    add("the master's read", "%s", master_read(m));
    char byte;
    struct iovec iov = {&byte, 1};
    char control[CMSG_SPACE(sizeof(int))];
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    errno = 0;
    ssize_t r = recvmsg(sp[0], &msg, 0);
    int e = errno;
    int fd = -1;
    struct cmsghdr *c = r == 1 ? CMSG_FIRSTHDR(&msg) : NULL;
    if (c && c->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(c), sizeof(int));
    add("O's recvmsg", "%s", fd >= 0 ? "a descriptor" : (r < 0 ? ename(e) : "no descriptor"));
    if (fd >= 0) {
        struct stat fs;
        errno = 0;
        int fr = fstat(fd, &fs);
        e = errno;
        add("its device", "%s", fr == 0 ? (fs.st_rdev == slave ? "the slave's" : "another") : ename(e));
        errno = 0;
        ssize_t w = write(fd, "abc", 3);
        e = errno;
        add("a write of 3 bytes on it", "%s", w < 0 ? ename(e) : (w == 3 ? "writes 3" : "a short write"));
        nap(50);
        add("the master's read then", "%s", master_read(m));
        close(fd);
    }
out:
    close(sp[0]);
    close(info[0]); close(info[1]);
    close(m);
    emit("in-flight", run);
}

/* A child holding a fileport of its slave descriptor: makes it, closes the descriptor, says so, and at each 'w'
 * makes a descriptor of it and writes "abc". */
static void fileport_holder(int s, int go, int info, int ignore_hup)
{
    if (ignore_hup) signal(SIGHUP, SIG_IGN);
    fileport_t port = MACH_PORT_NULL;
    errno = 0;
    int r = fileport_makeport(s, &port);
    int e = errno;
    close(s);
    tell_text(info, r == 0 ? "ok" : ename(e));
    int c;
    while ((c = hear(go, 20000)) == 'w') {
        errno = 0;
        int fd = fileport_makefd(port);
        e = errno;
        if (fd < 0) {
            char t[64];
            snprintf(t, sizeof t, "fileport_makefd %s", ename(e));
            tell_text(info, t);
            continue;
        }
        errno = 0;
        ssize_t w = write(fd, "abc", 3);
        e = errno;
        tell_text(info, w < 0 ? ename(e) : (w == 3 ? "writes 3" : "a short write"));
        close(fd);
    }
    quit_child();
}

static void case_fileport(int run)
{
    int m, s;
    dev_t slave;
    if (open_pair(&m, &s, &slave) != 0) {
        add("the pty", "%s", ename(errno));
        emit("fileport", run);
        return;
    }
    dev_t tty = tty_device();
    int go[2], info[2];
    pipe(go);
    pipe(info);
    pid_t h = fork();
    if (h == 0) {
        close(m);
        fileport_holder(s, go[0], info[1], 0);
    }
    close(s);
    if (fork_failed(h, "H")) goto out;
    char got[64] = "";
    hear_text(info[0], 5000, got, sizeof got);
    add("H's fileport_makeport", "%s", got[0] ? got : "(no answer)");
    add("H's descriptors", "%s", holding_text(h, slave, tty));
    const char *names[] = {"H"};
    add_scan("the scan", slave, tty, &h, names, 1);
    add("H's fileports", "%s", slave_fileports(h, slave));
    add("the master's poll", "%s", master_poll(m));
    add("the master's read", "%s", master_read(m));
    tell(go[1], 'w');
    got[0] = 0;
    hear_text(info[0], 5000, got, sizeof got);
    add("H's fileport_makefd, then a write of 3 bytes", "%s", got[0] ? got : "(no answer)");
    nap(50);
    add("the master's read then", "%s", master_read(m));
    tell(go[1], 'x');
    reap(h);
out:
    close(go[0]); close(go[1]); close(info[0]); close(info[1]);
    close(m);
    emit("fileport", run);
}

static void case_fileport_session(int run)
{
    int m, s;
    dev_t slave;
    if (open_pair(&m, &s, &slave) != 0) {
        add("the pty", "%s", ename(errno));
        emit("fileport-session", run);
        return;
    }
    dev_t tty = tty_device();
    int go[2], info[2], hgo[2], hinfo[2];
    pipe(go);
    pipe(info);
    pipe(hgo);
    pipe(hinfo);
    pid_t h = 0;
    pid_t l = fork();
    if (l == 0) {
        close(m);
        close(go[1]);
        close(info[0]);
        setsid();
        errno = 0;
        int r = ioctl(s, TIOCSCTTY, 0);
        int e = errno;
        pid_t hh = fork();
        if (hh == 0) {
            close(go[0]);
            close(info[1]);
            close(hgo[1]);
            close(hinfo[0]);
            fileport_holder(s, hgo[0], hinfo[1], 1);
        }
        int fe = errno;
        close(s);
        char msg[128];
        if (hh < 0) snprintf(msg, sizeof msg, "%s;fork of H failed, %s", rc_e(r, e), ename(fe));
        else snprintf(msg, sizeof msg, "%s;%d", rc_e(r, e), (int)hh);
        tell_text(info[1], msg);
        hear(go[0], 20000);
        _exit(0);                                    /* the session leader's exit */
    }
    close(s);
    close(hgo[0]);
    close(hinfo[1]);
    if (fork_failed(l, "L")) goto out;
    char msg[128] = "";
    hear_text(info[0], 5000, msg, sizeof msg);
    char *semi = strchr(msg, ';');
    if (semi) *semi = 0;
    add("L's TIOCSCTTY", "%s", msg[0] ? msg : "(no answer)");
    if (!semi || !isdigit((unsigned char)semi[1])) {
        add("H", "%s", semi ? semi + 1 : "(no answer)");
        tell(go[1], 'x');
        reap(l);
        goto out;
    }
    h = (pid_t)atoi(semi + 1);
    track(h);                                        /* not O's child: L's */
    char got[96] = "";
    hear_text(hinfo[0], 5000, got, sizeof got);
    add("H's fileport_makeport", "%s", got[0] ? got : "(no answer)");
    add("L listed by PROC_TTY_ONLY", "%s", listed(PROC_TTY_ONLY, (uint32_t)slave, l));
    add("H listed by PROC_TTY_ONLY", "%s", listed(PROC_TTY_ONLY, (uint32_t)slave, h));
    add("L's descriptors", "%s", holding_text(l, slave, tty));
    add("H's descriptors", "%s", holding_text(h, slave, tty));
    pid_t who[2] = {l, h};
    const char *names[] = {"L", "H"};
    add_scan("the scan", slave, tty, who, names, 2);
    add("H's fileports", "%s", slave_fileports(h, slave));
    add("the master's poll", "%s", master_poll(m));
    tell(go[1], 'x');
    nap(300);
    add("O's wait for L, 0.3 s after L was told to exit", "%s", wait_nohang(l));
    add("the master's poll then", "%s", master_poll(m));
    add("H listed by PROC_TTY_ONLY then", "%s", listed(PROC_TTY_ONLY, (uint32_t)slave, h));
    add("H's fileports then", "%s", slave_fileports(h, slave));
    add("H's record then", "%s", record_of(h));
    tell(hgo[1], 'w');
    got[0] = 0;
    hear_text(hinfo[0], 5000, got, sizeof got);
    add("H's fileport_makefd, then a write of 3 bytes", "%s", got[0] ? got : "(no answer)");
    nap(50);
    add("the master's read then", "%s", master_read(m));
    tell(hgo[1], 'x');
    nap(50);
    reap(l);
    end_started(h);
out:
    close(go[0]); close(go[1]); close(info[0]); close(info[1]);
    close(hgo[1]); close(hinfo[0]);
    close(m);
    emit("fileport-session", run);
}

static uid_t sudo_user(void)
{
    const char *u = getenv("SUDO_UID");
    if (u && atoi(u) > 0) return (uid_t)atoi(u);
    struct passwd *pw = getpwnam("runner");
    return pw ? pw->pw_uid : 501;
}

static void case_other_user(int run)
{
    int m, s;
    dev_t slave;
    if (open_pair(&m, &s, &slave) != 0) {
        add("the pty", "%s", ename(errno));
        emit("other-user", run);
        return;
    }
    dev_t tty = tty_device();
    int ready[2], go[2], info[2], qgo[2], rgo[2];
    pipe(ready);
    pipe(go);
    pipe(info);
    pipe(qgo);
    pipe(rgo);
    pid_t h = 0, r = 0, q = 0;
    h = fork();
    if (h == 0) {
        close(m);
        setsid();
        errno = 0;
        int t = ioctl(s, TIOCSCTTY, 0);
        int te = errno;
        struct passwd *pw = getpwnam("nobody");
        errno = 0;
        int sg = setgroups(0, NULL);
        int sge = errno;
        errno = 0;
        int g = setgid(pw ? pw->pw_gid : (gid_t)-2);
        int ge = errno;
        errno = 0;
        int u = setuid(pw ? pw->pw_uid : (uid_t)-2);
        int ue = errno;
        char out[160];
        snprintf(out, sizeof out, "%s;%s, %s, %s", rc_e(t, te), rc_e(sg, sge), rc_e(g, ge), rc_e(u, ue));
        tell_text(ready[1], out);
        hear(go[0], 20000);
        quit_child();
    }
    close(s);
    if (fork_failed(h, "H")) goto out;
    char hr[160] = "";
    hear_text(ready[0], 5000, hr, sizeof hr);
    char *semi = strchr(hr, ';');
    if (semi) *semi = 0;
    add("H's TIOCSCTTY", "%s", hr[0] ? hr : "(no answer)");
    add("H's setgroups, setgid and setuid to nobody", "%s", semi ? semi + 1 : "(no answer)");
    r = fork();
    if (r == 0) {
        close(m);
        hear(rgo[0], 20000);
        quit_child();
    }
    if (fork_failed(r, "R")) goto out;
    uid_t user = sudo_user();
    q = fork();
    if (q == 0) {
        struct passwd *pw = getpwuid(user);
        gid_t gid = pw ? pw->pw_gid : 20;
        errno = 0;
        int sg = setgroups(0, NULL);
        int sge = errno;
        errno = 0;
        int g = setgid(gid);
        int ge = errno;
        errno = 0;
        int u = setuid(user);
        int ue = errno;
        char out[4096];
        snprintf(out, sizeof out, "Q's setgroups, setgid and setuid to the user: %s, %s, %s", rc_e(sg, sge), rc_e(g, ge), rc_e(u, ue));
        size_t n = strlen(out);
        if (g != 0 || u != 0) {
            tell_text(info[1], out);
            quit_child();
        }
        struct proc_bsdinfo me;
        errno = 0;
        int mr = proc_pidinfo(getpid(), PROC_PIDTBSDINFO, 0, &me, (int)sizeof me);
        int me_e = errno;
        if (mr != (int)sizeof me) snprintf(out + n, sizeof out - n, "; Q's ids: its full record %s", ename(me_e));
        else if (me.pbi_ruid == user && me.pbi_uid == user && me.pbi_svuid == user && me.pbi_rgid == gid && me.pbi_gid == gid &&
                 me.pbi_svgid == gid)
            snprintf(out + n, sizeof out - n, "; Q's real, effective and saved user and group ids: the user's");
        else
            snprintf(out + n, sizeof out - n, "; Q's real, effective and saved user and group ids: not all the user's");
        n = strlen(out);
        errno = 0;
        int ng = getgroups(0, NULL);
        int nge = errno;
        if (ng < 0) snprintf(out + n, sizeof out - n, "; Q's getgroups: %s", ename(nge));
        else snprintf(out + n, sizeof out - n, "; Q's getgroups: %d", ng);
        n = strlen(out);
        snprintf(out + n, sizeof out - n, "; H listed by PROC_UID_ONLY for Q's user: %s; H listed by PROC_TTY_ONLY: %s; H's descriptors, asked by Q: %s",
                 listed(PROC_UID_ONLY, (uint32_t)user, h), listed(PROC_TTY_ONLY, (uint32_t)slave, h), holding_text(h, slave, tty));
        struct proc_bsdshortinfo sb;
        errno = 0;
        int k = proc_pidinfo(h, PROC_PIDT_SHORTBSDINFO, 1, &sb, (int)sizeof sb);
        int ke = errno;
        n = strlen(out);
        snprintf(out + n, sizeof out - n, "; H's short record, asked by Q: %s", k == (int)sizeof sb ? "given" : ename(ke));
        struct proc_bsdinfo bi;
        errno = 0;
        k = proc_pidinfo(h, PROC_PIDTBSDINFO, 0, &bi, (int)sizeof bi);
        ke = errno;
        n = strlen(out);
        snprintf(out + n, sizeof out - n, "; H's full record, asked by Q: %s", k == (int)sizeof bi ? "given" : ename(ke));
        int kqh = kqueue(), kqr = kqueue();
        n = strlen(out);
        snprintf(out + n, sizeof out - n, "; Q's exit watch on H: %s", watch_exit(kqh, h));
        n = strlen(out);
        snprintf(out + n, sizeof out - n, "; Q's exit watch on R, a process of root's: %s", watch_exit(kqr, r));
        n = strlen(out);
        snprintf(out + n, sizeof out - n, "; Q's null signal to H: %s", RC(kill(h, 0)));
        const char *names[] = {"H"};
        n = strlen(out);
        const char *found = scan(slave, tty, &h, names, 1);
        snprintf(out + n, sizeof out - n, "; Q's scan: %s; Q's scan's unknowns: %s", found, scan_unknowns());
        tell_text(info[1], out);
        hear(qgo[0], 20000);                         /* H and R have exited */
        char after[256];
        const char *nh = exit_note(kqh, h, 1000);
        const char *nr = exit_note(kqr, r, 1000);
        snprintf(after, sizeof after, "Q's watch on H after H's exit, within 1 s: %s; Q's watch on R after R's exit, within 1 s: %s", nh, nr);
        tell_text(info[1], after);
        quit_child();
    }
    if (fork_failed(q, "Q")) goto out;
    char got[4096] = "";
    hear_text(info[0], 10000, got, sizeof got);
    size_t n = strlen(line);
    snprintf(line + n, sizeof line - n, "%s%s", n ? "; " : "", got[0] ? got : "Q: (no answer)");
    add("H's descriptors, asked by root", "%s", holding_text(h, slave, tty));
    tell(go[1], 'x');
    tell(rgo[1], 'x');
    reap(h);
    reap(r);
    tell(qgo[1], 'c');
    got[0] = 0;
    hear_text(info[0], 5000, got, sizeof got);
    n = strlen(line);
    snprintf(line + n, sizeof line - n, "; %s", got[0] ? got : "Q's watches after the exits: (no answer)");
    reap(q);
out:
    tell(go[1], 'x');
    tell(rgo[1], 'x');
    reap(h);
    reap(r);
    reap(q);
    close(ready[0]); close(ready[1]); close(go[0]); close(go[1]); close(info[0]); close(info[1]);
    close(qgo[0]); close(qgo[1]); close(rgo[0]); close(rgo[1]);
    close(m);
    emit("other-user", run);
}

/* The estimate, the list and the scan's reading of a process's descriptors. */
static void add_lists(const char *who, pid_t pid)
{
    char what[96];
    static struct proc_fdinfo fds[1024];
    errno = 0;
    int r = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
    int e = errno;
    snprintf(what, sizeof what, "%s's estimate (PROC_PIDLISTFDS, no buffer)", who);
    add(what, "returns %d, %s", r, ename(e));
    errno = 0;
    r = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, (int)sizeof fds);
    e = errno;
    snprintf(what, sizeof what, "%s's list (PROC_PIDLISTFDS)", who);
    add(what, "returns %d, %s", r, ename(e));
    snprintf(what, sizeof what, "%s's descriptors, as the scan reads them", who);
    add(what, "%s", holding_text(pid, 0, 0));
}

static void case_lists(int run)
{
    pid_t z = fork();
    if (z == 0) _exit(3);
    if (fork_failed(z, "Z")) goto out;
    {
        double end = now() + 1.0;
        while (now() < end && strcmp(record_of(z), "a zombie") != 0) nap(2);
        add("Z's record", "%s", record_of(z));
        add_lists("Z", z);
        struct proc_bsdinfo bi;
        errno = 0;
        int r = proc_pidinfo(z, PROC_PIDTBSDINFO, 0, &bi, (int)sizeof bi);
        int e = errno;
        add("Z's full record (PROC_PIDTBSDINFO)", "returns %d, %s", r, ename(e));
        reap(z);
    }
    pid_t ep = fork();
    if (ep == 0) {
        int top = getdtablesize();
        for (int fd = 0; fd < top; fd++) close(fd);
        kill(getpid(), SIGSTOP);
        for (;;) pause();
    }
    if (fork_failed(ep, "E")) goto out;
    {
        int st = 0;
        pid_t w = 0;
        int we = 0;
        double end = now() + 2.0;
        while (now() < end && (w = waitpid(ep, &st, WNOHANG | WUNTRACED)) == 0) nap(2);
        we = errno;
        add("O's wait for E", "%s", w == ep && WIFSTOPPED(st) ? "stopped" : (w < 0 ? ename(we) : "not stopped in 2 s"));
        add_lists("E", ep);
        kill(ep, SIGKILL);                           /* this program's child, not reaped: its number is its own */
        reap(ep);
    }
out:
    emit("lists", run);
}

static void case_scan_cost(int run)
{
    static pid_t pids[16384];
    int err;
    double t0 = now();
    int n = list_pids(PROC_UID_ONLY, (uint32_t)geteuid(), pids, 16384, &err);
    if (n < 0) {
        add("the list", "refused, %s", ename(err));
        emit("scan-cost", run);
        return;
    }
    int procs = 0, vnodes = 0, refused_lists = 0, refused_fds = 0, gone = 0, empty = 0;
    struct holding all;
    memset(&all, 0, sizeof all);
    for (int i = 0; i < n; i++) {
        if (pids[i] <= 0 || pids[i] == getpid()) continue;
        procs++;
        struct holding h;
        ask_holding(pids[i], 0, 0, &h);
        if (h.err) {
            if (h.err == ESRCH) gone++;
            else {
                refused_lists++;
                note_errno(&all, h.err);
            }
            continue;
        }
        if (h.empty) empty++;
        vnodes += h.vnodes;
        refused_fds += h.refused;
        for (int k = 0; k < 4 && h.refused_errno[k]; k++) note_errno(&all, h.refused_errno[k]);
    }
    char kinds[96] = "";
    for (int k = 0; k < 4 && all.refused_errno[k]; k++) {
        size_t len = strlen(kinds);
        snprintf(kinds + len, sizeof kinds - len, "%s%s", len ? ", " : "", all.refused_errno[k] < 0 ? "no errno" : ename(all.refused_errno[k]));
    }
    double took = now() - t0;
    add("processes whose descriptors the system refused to list, of those listed", "%d of %d", refused_lists, procs);
    add("processes whose list of descriptors answered ESRCH, of those listed", "%d of %d", gone, procs);
    add("processes whose list of descriptors was empty, of those listed", "%d of %d", empty, procs);
    add("vnode descriptors the system refused to describe, of those listed", "%d of %d", refused_fds, vnodes);
    add("the errors of those refusals", "%s", kinds[0] ? kinds : "none");
    add("the scan took", "%.3f s", took);
    emit("scan-cost", run);
}

/* ---------------------------------------------------------------- sandbox */

static volatile sig_atomic_t got_usr1, got_cont, got_hup;
static void on_usr1(int s) { (void)s; got_usr1++; }
static void on_cont(int s) { (void)s; got_cont++; }
static void on_hup(int s) { (void)s; got_hup++; }

static void handlers(void)
{
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_handler = on_usr1;
    sigaction(SIGUSR1, &a, NULL);
    a.sa_handler = on_cont;
    sigaction(SIGCONT, &a, NULL);
    a.sa_handler = on_hup;
    sigaction(SIGHUP, &a, NULL);
}

static const char *callrc(int r, int e)              /* a libproc call: its return value and errno */
{
    static char b[16][48];
    static int next;
    char *o = b[next++ % 16];
    snprintf(o, sizeof b[0], "returns %d, %s", r, ename(e));
    return o;
}

static const char *callrc_varies(int r, int e)       /* the same, a value above 0 given as "more than 0" */
{
    static char b[8][48];
    static int next;
    if (r <= 0) return callrc(r, e);
    char *o = b[next++ % 8];
    snprintf(o, sizeof b[0], "returns more than 0, %s", ename(e));
    return o;
}

#define CALL(var, ev, call) do { errno = 0; var = (call); ev = errno; } while (0)

static void inside_signal(int run)
{
    int go[2], info[2], gpipe[2], ginfo[2];
    pipe(go);
    pipe(info);
    handlers();
    pid_t c = fork();
    if (c == 0) {
        close(go[1]);
        setpgid(0, 0);
        pipe(gpipe);
        pipe(ginfo);
        pid_t g = fork();
        if (g == 0) {                                 /* G, in C's group, counts as C does */
            close(gpipe[1]);
            close(ginfo[0]);
            hear(gpipe[0], 20000);
            char counts[128];
            snprintf(counts, sizeof counts, "SIGUSR1 %d, SIGCONT %d, SIGHUP %d", (int)got_usr1, (int)got_cont, (int)got_hup);
            tell_text(ginfo[1], counts);
            quit_child();
        }
        char out[512];
        if (g < 0) {
            snprintf(out, sizeof out, "fork of G failed, %s;0", ename(errno));
            tell_text(info[1], out);
            quit_child();
        }
        close(gpipe[0]);
        close(ginfo[1]);
        snprintf(out, sizeof out, "%s;%d", RC(kill(g, 0)), (int)g);
        tell_text(info[1], out);
        hear(go[0], 20000);                           /* Q's byte: the signals have been sent */
        nap(100);
        close(gpipe[1]);
        char gcounts[128] = "";
        hear_text(ginfo[0], 5000, gcounts, sizeof gcounts);
        snprintf(out, sizeof out, "SIGUSR1 %d, SIGCONT %d, SIGHUP %d;%s", (int)got_usr1, (int)got_cont, (int)got_hup,
                 gcounts[0] ? gcounts : "(no answer)");
        tell_text(info[1], out);
        reap(g);
        quit_child();
    }
    close(go[0]);
    if (fork_failed(c, "C")) {
        close(go[1]); close(info[0]); close(info[1]);
        emit("sandbox-signal", run);
        return;
    }
    char got[256] = "";
    hear_text(info[0], 5000, got, sizeof got);
    char *semi = strchr(got, ';');
    pid_t g = semi ? (pid_t)atoi(semi + 1) : 0;
    if (semi) *semi = 0;
    add("Q's null signal to C", "%s", RC(kill(c, 0)));
    add("Q's SIGUSR1 to C", "%s", RC(kill(c, SIGUSR1)));
    add("Q's SIGUSR1 to C's group", "%s", RC(kill(-c, SIGUSR1)));
    add("Q's null signal to C's group", "%s", RC(kill(-c, 0)));
    add("Q's SIGHUP to C", "%s", RC(kill(c, SIGHUP)));
    add("Q's SIGCONT to C", "%s", RC(kill(c, SIGCONT)));
    add("Q's null signal to G, its grandchild", "%s", g > 0 ? RC(kill(g, 0)) : "(no number)");
    add("Q's null signal to its parent", "%s", RC(kill(getppid(), 0)));
    add("Q's null signal to itself", "%s", RC(kill(getpid(), 0)));
    got_usr1 = 0;
    const char *self = RC(kill(getpid(), SIGUSR1));
    nap(20);
    add("Q's SIGUSR1 to itself", "%s, its handler ran %d times", self, (int)got_usr1);
    add("C's null signal to G, its child", "%s", got[0] ? got : "(no answer)");
    tell(go[1], 'x');
    got[0] = 0;
    hear_text(info[0], 5000, got, sizeof got);
    semi = strchr(got, ';');
    if (semi) *semi = 0;
    add("handlers that ran in C", "%s", got[0] ? got : "(no answer)");
    add("handlers that ran in G", "%s", semi ? semi + 1 : "(no answer)");
    close(go[1]);
    int st;
    errno = 0;
    pid_t w = waitpid(c, &st, 0);
    int we = errno;
    if (w == c) mark_reaped(c);
    add("Q's wait for C", "%s", w < 0 ? ename(we) : (WIFEXITED(st) ? "exited" : "another end"));
    close(info[0]); close(info[1]);
    emit("sandbox-signal", run);
}

static void inside_records(int run, const char *name)
{
    int m = -1, s = -1;
    dev_t slave = 0;
    errno = 0;
    int pty = open_pair(&m, &s, &slave);
    int pty_e = errno;
    int go[2], ready[2];
    pipe(go);
    pipe(ready);
    pid_t c = fork();
    if (c == 0) {
        close(go[1]);
        close(ready[0]);
        if (pty == 0) {
            close(m);
            setsid();
            errno = 0;
            int r = ioctl(s, TIOCSCTTY, 0);
            int e = errno;
            tell_text(ready[1], rc_e(r, e));
        } else
            tell_text(ready[1], "no pty");
        hear(go[0], 20000);
        quit_child();
    }
    close(go[0]);
    close(ready[1]);
    if (fork_failed(c, "C")) {
        emit(name, run);
        return;
    }
    char got[64] = "";
    hear_text(ready[0], 5000, got, sizeof got);
    if (pty != 0) add("the pty", "%s", ename(pty_e));
    else add("C's TIOCSCTTY", "%s", got[0] ? got : "(no answer)");
    static pid_t pids[16384];
    int n, e;
    CALL(n, e, proc_listpids(PROC_PPID_ONLY, (uint32_t)getpid(), pids, (int)sizeof pids));
    int has = 0;
    for (int i = 0; n > 0 && i < n / (int)sizeof(pid_t); i++) has |= pids[i] == c;
    add("proc_listpids PROC_PPID_ONLY", "%s%s", callrc(n, e), has ? ", lists C" : "");
    CALL(n, e, proc_listpids(PROC_UID_ONLY, (uint32_t)geteuid(), pids, (int)sizeof pids));
    add("proc_listpids PROC_UID_ONLY", "%s", callrc_varies(n, e));
    CALL(n, e, proc_listpids(PROC_ALL_PIDS, 0, pids, (int)sizeof pids));
    add("proc_listpids PROC_ALL_PIDS", "%s", callrc_varies(n, e));
    if (pty == 0) {
        CALL(n, e, proc_listpids(PROC_TTY_ONLY, (uint32_t)slave, pids, (int)sizeof pids));
        has = 0;
        for (int i = 0; n > 0 && i < n / (int)sizeof(pid_t); i++) has |= pids[i] == c;
        add("proc_listpids PROC_TTY_ONLY, C's terminal", "%s%s", callrc(n, e), has ? ", lists C" : "");
    }
    CALL(n, e, proc_listchildpids(getpid(), pids, (int)sizeof pids));
    add("proc_listchildpids", "%s", callrc(n, e));
    struct proc_bsdshortinfo sb;
    CALL(n, e, proc_pidinfo(c, PROC_PIDT_SHORTBSDINFO, 1, &sb, (int)sizeof sb));
    add("C's short record", "%s", callrc(n, e));
    struct proc_bsdinfo bi;
    CALL(n, e, proc_pidinfo(c, PROC_PIDTBSDINFO, 0, &bi, (int)sizeof bi));
    add("C's full record", "%s", callrc(n, e));
    static struct proc_fdinfo fds[512];
    CALL(n, e, proc_pidinfo(c, PROC_PIDLISTFDS, 0, fds, (int)sizeof fds));
    add("C's descriptors (PROC_PIDLISTFDS)", "%s", callrc(n, e));
    CALL(n, e, proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, fds, (int)sizeof fds));
    add("Q's own descriptors (PROC_PIDLISTFDS)", "%s", callrc(n, e));
    struct vnode_fdinfo v;
    CALL(n, e, proc_pidfdinfo(getpid(), 0, PROC_PIDFDVNODEINFO, &v, (int)sizeof v));
    add("Q's own descriptor 0, /dev/null (PROC_PIDFDVNODEINFO)", "%s", callrc(n, e));
    CALL(n, e, proc_pidfdinfo(c, 0, PROC_PIDFDVNODEINFO, &v, (int)sizeof v));
    add("C's descriptor 0, /dev/null (PROC_PIDFDVNODEINFO)", "%s", callrc(n, e));
    if (pty == 0) {                                  /* C's slave descriptor has the number Q's has */
        memset(&v, 0, sizeof v);
        CALL(n, e, proc_pidfdinfo(c, s, PROC_PIDFDVNODEINFO, &v, (int)sizeof v));
        int same = n == (int)sizeof v && S_ISCHR(v.pvi.vi_stat.vst_mode) && v.pvi.vi_stat.vst_rdev == (uint32_t)slave;
        add("C's slave descriptor (PROC_PIDFDVNODEINFO)", "%s%s", callrc(n, e), same ? ", the slave's device" : "");
    }
    char path[PROC_PIDPATHINFO_MAXSIZE];
    CALL(n, e, proc_pidpath(c, path, sizeof path));
    add("C's path (proc_pidpath)", "%s", callrc_varies(n, e));
    add("the null signal to C", "%s", RC(kill(c, 0)));
    tell(go[1], 'x');
    close(go[1]);
    reap(c);
    close(ready[0]);
    if (pty == 0) {
        close(s);
        close(m);
    }
    emit(name, run);
}

static void case_sandbox(int run, const char *name, const char *rule)
{
    char profile[256];
    snprintf(profile, sizeof profile, "(version 1)(allow default)%s", rule);
    char runword[16];
    snprintf(runword, sizeof runword, "%d", run);
    int out[2];
    pipe(out);
    pid_t p = fork();
    if (p == 0) {
        close(out[0]);
        dup2(out[1], 1);
        close(out[1]);
        int nul = open("/dev/null", O_RDONLY);
        dup2(nul, 0);
        char inner[64];
        snprintf(inner, sizeof inner, "inside-%s", name + strlen("sandbox-"));
        execl("/usr/bin/sandbox-exec", "sandbox-exec", "-p", profile, self_path, "inside", inner, runword, (char *)NULL);
        printf("%s%s run %d: sandbox-exec: %s\n", name, root ? "-root" : "", run, ename(errno));
        fflush(stdout);
        _exit(127);
    }
    close(out[1]);
    if (fork_failed(p, "sandbox-exec")) {
        close(out[0]);
        emit(name, run);
        return;
    }
    char buf[16384];
    size_t n = 0;
    ssize_t r;
    while (n + 1 < sizeof buf && (r = read(out[0], buf + n, sizeof buf - 1 - n)) != 0) {
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        n += (size_t)r;
    }
    buf[n] = 0;
    close(out[0]);
    int st;
    if (waitpid(p, &st, 0) == p) mark_reaped(p);
    if (n > 0) {
        fputs(buf, stdout);
        fflush(stdout);
    } else {
        add("sandbox-exec", "%s", WIFEXITED(st) ? "exited with no line" : "ended by a signal");
        add("its status", "%d", WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
        emit(name, run);
    }
}

/* ---------------------------------------------------------------- debugger */

static void debugger(pid_t t, int ready, int go)
{
    errno = 0;
    int r = ptrace(PT_ATTACH, t, 0, 0);
    int e = errno;
    char out[256];
    snprintf(out, sizeof out, "%s", rc_e(r, e));
    if (r == 0) {
        int st;
        errno = 0;
        pid_t w = waitpid(t, &st, 0);
        e = errno;
        size_t n = strlen(out);
        if (w < 0) snprintf(out + n, sizeof out - n, ";%s", ename(e));
        else if (WIFSTOPPED(st)) snprintf(out + n, sizeof out - n, ";stopped by signal %d", WSTOPSIG(st));
        else snprintf(out + n, sizeof out - n, ";status %d", st);
        n = strlen(out);
        snprintf(out + n, sizeof out - n, ";%s", RC(ptrace(PT_CONTINUE, t, (caddr_t)1, 0)));
    }
    tell_text(ready, out);
    int c;
    while ((c = hear(go, 30000)) >= 0) {
        if (c == 'd') {                               /* SIGSTOP, a wait for the stop, PT_DETACH; nothing more */
            char o2[128];
            const char *stop;
            errno = 0;
            int k = kill(t, SIGSTOP);
            e = errno;
            if (k != 0) stop = ename(e);
            else {
                int st = 0;
                errno = 0;
                pid_t w = waitpid(t, &st, 0);
                e = errno;
                stop = w < 0 ? ename(e) : WIFSTOPPED(st) ? "stopped" : "another status";
            }
            snprintf(o2, sizeof o2, "%s;%s", stop, RC(ptrace(PT_DETACH, t, (caddr_t)1, 0)));
            tell_text(ready, o2);
        } else if (c == 'x')
            break;
    }
    quit_child();
}

/* T, a target that waits for O's bytes: t, PT_TRACE_ME (its answer on info); s, a SIGSTOP to itself; x, exit 7. */
static void target(int go, int info)
{
    int c;
    while ((c = hear(go, 60000)) >= 0) {
        if (c == 't') tell_text(info, RC(ptrace(PT_TRACE_ME, 0, 0, 0)));
        else if (c == 's') kill(getpid(), SIGSTOP);
        else if (c == 'x') _exit(7);
    }
    _exit(9);
}

/* O's view of T at a step: its parent, O's list of children, waitid, wait, and the null signal, each item named
 * with `when`. */
static void view(const char *when, pid_t t, pid_t o, pid_t d, int signal0)
{
    char what[128];
    snprintf(what, sizeof what, "T's parent %s", when);
    add(what, "%s", parent_of(t, o, d));
    snprintf(what, sizeof what, "O's list of its children %s", when);
    add(what, "%s", listed(PROC_PPID_ONLY, (uint32_t)o, t));
    snprintf(what, sizeof what, "O's waitid for any child %s", when);
    add(what, "%s", waitid_any(t));
    snprintf(what, sizeof what, "O's wait for T %s", when);
    add(what, "%s", wait_nohang(t));
    if (signal0) {
        snprintf(what, sizeof what, "O's null signal to T %s", when);
        add(what, "%s", RC(kill(t, 0)));
    }
}

/* mode: 0 traceme-detach, 1 traceme-ends, 2 ends-under-debugger */
static void case_debugger(int run, int mode)
{
    static const char *const names[] = {"traceme-detach", "traceme-ends", "ends-under-debugger"};
    const char *name = names[mode];
    int tgo[2], tinfo[2], dgo[2], dinfo[2], dpid[2];
    pipe(tgo);
    pipe(tinfo);
    pipe(dgo);
    pipe(dinfo);
    pipe(dpid);
    pid_t o = getpid();
    pid_t d = 0;
    int kq = kqueue();
    pid_t t = fork();
    if (t == 0) {
        close(tgo[1]);
        target(tgo[0], tinfo[1]);
    }
    if (fork_failed(t, "T")) goto out;
    add("O's exit watch on T", "%s", watch_exit(kq, t));
    add("O's waitid for any child before the attach", "%s", waitid_any(t));
    pid_t mid = fork();
    if (mid == 0) {                                  /* D's parent, which exits at once */
        close(dpid[0]);
        pid_t dd = fork();
        if (dd == 0) {
            close(dgo[1]);
            debugger(t, dinfo[1], dgo[0]);
        }
        tell_int(dpid[1], dd < 0 ? -errno : (int)dd);
        _exit(0);
    }
    if (fork_failed(mid, "D's parent")) goto out;
    int v = 0;
    if (hear_int(dpid[0], 5000, &v) != 0) v = 0;
    reap(mid);
    if (v <= 0) {
        add("fork of D", "%s", v < 0 ? ename(-v) : "(no answer)");
        goto out;
    }
    d = (pid_t)v;
    track(d);
    char got[256] = "";
    hear_text(dinfo[0], 10000, got, sizeof got);
    char *tok[3] = {0};
    int nt = 0;
    for (char *p = strtok(got, ";"); p && nt < 3; p = strtok(NULL, ";")) tok[nt++] = p;
    add("D's PT_ATTACH", "%s", tok[0] ? tok[0] : "(no answer)");
    add("D's wait", "%s", tok[1] ? tok[1] : "not asked");
    add("D's PT_CONTINUE", "%s", tok[2] ? tok[2] : "not asked");
    nap(100);
    view("while D holds it", t, o, d, 1);
    if (mode <= 1) {
        tell(tgo[1], 't');
        got[0] = 0;
        hear_text(tinfo[0], 5000, got, sizeof got);
        add("T's PT_TRACE_ME", "%s", got[0] ? got : "(no answer)");
        nap(100);
        view("after its PT_TRACE_ME", t, o, d, 1);
    }
    if (mode == 0) {
        tell(dgo[1], 'd');
        got[0] = 0;
        hear_text(dinfo[0], 5000, got, sizeof got);
        char *semi = strchr(got, ';');
        if (semi) *semi = 0;
        add("D's SIGSTOP and wait before it detaches", "%s", got[0] ? got : "(no answer)");
        add("D's PT_DETACH", "%s", semi ? semi + 1 : "(no answer)");
        nap(200);
        view("after the detach", t, o, d, 1);
        tell(dgo[1], 'x');
        add("D, told to exit", "%s", gone_within(d, 2000));
        nap(200);
        view("after D's end", t, o, -1, 0);
        add("O's SIGCONT to T", "%s", RC(kill(t, SIGCONT)));
        nap(100);
        add("T's parent then", "%s", parent_of(t, o, -1));
        tell(tgo[1], 'x');
        nap(500);
        add("O's exit watch 0.5 s after T was told to exit", "%s", exit_note(kq, t, 0));
        add("T 0.5 s after it was told to exit", "%s", parent_of(t, o, -1));
        add("O's waitid for any child then", "%s", waitid_any(t));
        add("O's wait for T then", "%s", wait_nohang(t));
    } else {
        tell(tgo[1], 'x');
        nap(300);
        add("T 0.3 s after it was told to exit, D holding it", "%s", parent_of(t, o, d));
        add("O's list of its children then", "%s", listed(PROC_PPID_ONLY, (uint32_t)o, t));
        add("O's waitid for any child then", "%s", waitid_any(t));
        add("O's wait for T then", "%s", wait_nohang(t));
        add("O's exit watch then", "%s", exit_note(kq, t, 0));
        end_started(d);
        add("D, after O's SIGKILL", "%s", gone_within(d, 2000));
        nap(300);
        add("T 0.3 s after D's end", "%s", parent_of(t, o, -1));
        add("O's list of its children after D's end", "%s", listed(PROC_PPID_ONLY, (uint32_t)o, t));
        add("O's waitid for any child after D's end", "%s", waitid_any(t));
        add("O's exit watch after D's end", "%s", exit_note(kq, t, 0));
        add("O's wait for T after D's end", "%s", wait_nohang(t));
    }
out:
    if (kq >= 0) close(kq);
    tell(tgo[1], 'x');
    if (d > 0) tell(dgo[1], 'x');
    nap(20);
    end_started(t);
    reap(t);
    end_started(d);
    close(tgo[0]); close(tgo[1]); close(tinfo[0]); close(tinfo[1]);
    close(dgo[0]); close(dgo[1]); close(dinfo[0]); close(dinfo[1]); close(dpid[0]); close(dpid[1]);
    emit(name, run);
}

/* ---------------------------------------------------------------- lldb */

static const char LLDB[] = "/usr/bin/lldb";

static void drain(int fd, char *buf, size_t size, size_t *n)
{
    for (;;) {
        if (*n + 1 >= size) {                        /* keep the later half */
            size_t keep = size / 2;
            memmove(buf, buf + *n - keep, keep);
            *n = keep;
        }
        ssize_t r = read(fd, buf + *n, size - 1 - *n);
        if (r <= 0) break;
        *n += (size_t)r;
    }
    buf[*n] = 0;
}

static const char *lldb_says(const char *out, const char *words)
{
    return strstr(out, words) ? words : "not in its output";
}

/* mode: 0 lldb-traceme-detach, 1 lldb-traceme-ends, 2 lldb-ends */
static void case_lldb(int run, int mode)
{
    static const char *const names[] = {"lldb-traceme-detach", "lldb-traceme-ends", "lldb-ends"};
    const char *name = names[mode];
    if (access(LLDB, X_OK) != 0) {
        printf("%s%s run %d: not run here: %s is not there\n", name, root ? "-root" : "", run, LLDB);
        fflush(stdout);
        return;
    }
    int tgo[2], tinfo[2], lout[2], lpid[2];
    pipe(tgo);
    pipe(tinfo);
    pipe(lout);
    pipe(lpid);
    static char out[65536];
    size_t outn = 0;
    out[0] = 0;
    pid_t o = getpid();
    pid_t l = 0;
    const char *lldb_end = "";
    int kq = kqueue();
    pid_t t = fork();
    if (t == 0) {
        close(tgo[1]);
        close(lout[0]);
        close(lout[1]);
        target(tgo[0], tinfo[1]);
    }
    if (fork_failed(t, "T")) goto out;
    add("O's exit watch on T", "%s", watch_exit(kq, t));
    char tp[16];
    snprintf(tp, sizeof tp, "%d", (int)t);
    pid_t mid = fork();
    if (mid == 0) {                                  /* lldb's parent, which exits at once */
        close(lpid[0]);
        pid_t ll = fork();
        if (ll == 0) {
            int nul = open("/dev/null", O_RDONLY);
            dup2(nul, 0);
            dup2(lout[1], 1);
            dup2(lout[1], 2);
            close(lout[0]);
            close(lout[1]);
            close(lpid[1]);
            if (mode == 0)
                execl(LLDB, "lldb", "--batch", "--no-lldbinit", "-p", tp, "-o", "process continue", "-o", "process detach", "-o",
                      "script import time; time.sleep(2)", (char *)NULL);
            else
                execl(LLDB, "lldb", "--batch", "--no-lldbinit", "-p", tp, "-o", "process continue", (char *)NULL);
            _exit(127);
        }
        tell_int(lpid[1], ll < 0 ? -errno : (int)ll);
        _exit(0);
    }
    close(lout[1]);
    lout[1] = -1;
    fcntl(lout[0], F_SETFL, fcntl(lout[0], F_GETFL) | O_NONBLOCK);
    if (fork_failed(mid, "lldb's parent")) goto out;
    {
        int v = 0;
        if (hear_int(lpid[0], 5000, &v) != 0) v = 0;
        reap(mid);
        if (v <= 0) {
            add("fork of lldb", "%s", v < 0 ? ename(-v) : "(no answer)");
            goto out;
        }
        l = (pid_t)v;
        track(l);
    }
    {                                                 /* attached and running: T's parent is not O, T not stopped */
        double end = now() + 30.0;
        int attached = 0, ended = 0;
        while (now() < end) {
            drain(lout[0], out, sizeof out, &outn);
            struct proc_bsdshortinfo lb;
            errno = 0;
            if (proc_pidinfo(l, PROC_PIDT_SHORTBSDINFO, 1, &lb, (int)sizeof lb) != (int)sizeof lb && errno == ESRCH) {
                ended = 1;
                break;
            }
            struct proc_bsdshortinfo sb;
            if (proc_pidinfo(t, PROC_PIDT_SHORTBSDINFO, 1, &sb, (int)sizeof sb) == (int)sizeof sb && sb.pbsi_ppid != (uint32_t)o &&
                sb.pbsi_status != SSTOP && sb.pbsi_status != SZOMB) {
                attached = 1;
                break;
            }
            nap(10);
        }
        if (!attached) {
            add("lldb's attach", "%s", ended ? "lldb ended first" : "not seen in 30 s");
            drain(lout[0], out, sizeof out, &outn);
            add("lldb's words on the attach", "%s", lldb_says(out, "error: attach failed"));
            goto out;
        }
        add("lldb's attach", "T's parent not O, T running");
    }
    nap(100);
    view("while lldb holds it", t, o, -1, 1);
    if (mode <= 1) {
        tell(tgo[1], 't');
        char got[64] = "";
        hear_text(tinfo[0], 5000, got, sizeof got);
        add("T's PT_TRACE_ME", "%s", got[0] ? got : "(no answer)");
        nap(100);
        view("after its PT_TRACE_ME", t, o, -1, 1);
    }
    if (mode == 0) {
        tell(tgo[1], 's');                           /* lldb's "process continue" ends at the stop; then "process detach" */
        nap(700);
        drain(lout[0], out, sizeof out, &outn);
        add("lldb's words on the detach", "%s", lldb_says(out, "detached"));
        view("0.7 s after its SIGSTOP, lldb having detached", t, o, -1, 1);
        lldb_end = gone_within(l, 15000);
        add("lldb", "%s", lldb_end);
        nap(200);
        view("after lldb's end", t, o, -1, 0);
        add("O's SIGCONT to T", "%s", RC(kill(t, SIGCONT)));
        nap(100);
        add("T's parent then", "%s", parent_of(t, o, -1));
        tell(tgo[1], 'x');
        nap(500);
        add("O's exit watch 0.5 s after T was told to exit", "%s", exit_note(kq, t, 0));
        add("T 0.5 s after it was told to exit", "%s", parent_of(t, o, -1));
        add("O's waitid for any child then", "%s", waitid_any(t));
        add("O's wait for T then", "%s", wait_nohang(t));
    } else {
        tell(tgo[1], 'x');
        nap(300);
        drain(lout[0], out, sizeof out, &outn);
        add("lldb's words on T's end", "%s", lldb_says(out, "exited with status = 7"));
        add("T 0.3 s after it was told to exit", "%s", parent_of(t, o, -1));
        add("O's list of its children then", "%s", listed(PROC_PPID_ONLY, (uint32_t)o, t));
        add("O's waitid for any child then", "%s", waitid_any(t));
        add("O's exit watch then", "%s", exit_note(kq, t, 0));
        lldb_end = gone_within(l, 15000);
        add("lldb", "%s", lldb_end);
        nap(300);
        add("T 0.3 s after lldb's end", "%s", parent_of(t, o, -1));
        add("O's list of its children after lldb's end", "%s", listed(PROC_PPID_ONLY, (uint32_t)o, t));
        add("O's waitid for any child after lldb's end", "%s", waitid_any(t));
        add("O's exit watch after lldb's end", "%s", exit_note(kq, t, 0));
        add("O's wait for T after lldb's end", "%s", wait_nohang(t));
    }
out:
    if (kq >= 0) close(kq);
    tell(tgo[1], 'x');
    nap(20);
    end_started(t);
    reap(t);
    end_started(l);
    close(tgo[0]); close(tgo[1]); close(tinfo[0]); close(tinfo[1]);
    close(lpid[0]); close(lpid[1]);
    close(lout[0]);
    if (lout[1] >= 0) close(lout[1]);
    emit(name, run);
}

/* ---------------------------------------------------------------- the terminal's end */

static const char *const SHELLS[][2] = {{"bash", "/bin/bash"}, {"sh", "/bin/sh"}, {"zsh", "/bin/zsh"}, {"dash", "/bin/dash"}, {"echo", "/bin/echo"}};
static const char *const HANDOFFS[] = {"handoff-kept", "handoff-none", "handoff-opened", "handoff-t-opened", "handoff-exit-open"};
enum { KEPT, NONE, OPENED, T_OPENED, EXIT_OPEN, SHELL0 };    /* SHELL0.. the SHELLS; then the two sandboxed bashes */
#define BASH_SANDBOXED (SHELL0 + 5)
#define BASH_NO_TTY (SHELL0 + 6)

/* mode: a HANDOFFS, SHELL0.. a shell of SHELLS, BASH_SANDBOXED, BASH_NO_TTY */
static void case_handoff(int run, int mode)
{
    char name[32];
    int shell = mode >= SHELL0;
    if (mode < SHELL0) snprintf(name, sizeof name, "%s", HANDOFFS[mode]);
    else if (mode == BASH_SANDBOXED) snprintf(name, sizeof name, "shell-bash-sandboxed");
    else if (mode == BASH_NO_TTY) snprintf(name, sizeof name, "shell-bash-no-tty");
    else snprintf(name, sizeof name, "shell-%s", SHELLS[mode - SHELL0][0]);
    const char *prog = !shell ? NULL : mode >= BASH_SANDBOXED ? "/bin/bash" : SHELLS[mode - SHELL0][1];
    if (prog && access(prog, X_OK) != 0) {
        printf("%s%s run %d: not run here: %s is not there\n", name, root ? "-root" : "", run, prog);
        fflush(stdout);
        return;
    }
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
        int tty = -1;
        char opened[32] = "-";
        if (mode == KEPT || mode == OPENED) {
            int u = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
            int e = errno;
            snprintf(opened, sizeof opened, "%s", u >= 0 ? "opens" : ename(e));
            if (mode == KEPT) tty = u;
            else if (u >= 0) close(u);
        }
        int tgo[2], tinfo[2];
        pipe(tgo);
        pipe(tinfo);
        pid_t t = fork();
        if (t == 0) {
            close(tgo[1]);
            close(tinfo[0]);
            setpgid(0, 0);
            hear(tgo[0], 10000);
            if (shell) {
                close(tinfo[1]);
                dup2(s, 0);
                dup2(s, 1);
                dup2(s, 2);
                if (s > 2) close(s);
                if (mode == BASH_SANDBOXED)
                    execl("/usr/bin/sandbox-exec", "sandbox-exec", "-p", "(version 1)(allow default)", "/bin/bash", "-c", "printf tail.", (char *)NULL);
                else if (mode == BASH_NO_TTY)
                    execl("/usr/bin/sandbox-exec", "sandbox-exec", "-p",
                          "(version 1)(allow default)(deny file-read* file-write* (literal \"/dev/tty\"))", "/bin/bash", "-c", "printf tail.",
                          (char *)NULL);
                else if (mode - SHELL0 == 4) execl(prog, "echo", "-n", "tail.", (char *)NULL);
                else execl(prog, SHELLS[mode - SHELL0][0], "-c", "printf tail.", (char *)NULL);
                _exit(127);
            }
            char topen[32] = "-", tclose[32] = "-";
            if (mode == T_OPENED) {
                int u = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK);
                int e = errno;
                snprintf(topen, sizeof topen, "%s", u >= 0 ? "opens" : ename(e));
                if (u >= 0) close(u);
            }
            ssize_t w = write(s, "tail.", 5);
            if (mode != EXIT_OPEN) {
                double c0 = now();
                close(s);
                snprintf(tclose, sizeof tclose, "%.3f s", now() - c0);
            }
            char tsaid[80];
            snprintf(tsaid, sizeof tsaid, "%s;%s", topen, tclose);
            tell_text(tinfo[1], tsaid);
            _exit(w == 5 ? 0 : 1);
        }
        int fe = errno;
        close(tgo[0]);
        close(tinfo[1]);
        if (t < 0) {
            char out[96];
            snprintf(out, sizeof out, "fork of T failed, %s", ename(fe));
            tell_text(info[1], out);
            _exit(0);
        }
        setpgid(t, t);
        errno = 0;
        int fg = tcsetpgrp(s, t);
        int fg_e = errno;
        close(s);                                    /* the anchor lets go of its own copy */
        double t0 = now();
        tell(tgo[1], 'g');
        close(tgo[1]);
        int st;
        waitpid(t, &st, 0);
        double took = now() - t0;
        char tsaid[80] = "";
        hear_text(tinfo[0], 2000, tsaid, sizeof tsaid);
        close(tinfo[0]);
        if (!tsaid[0]) snprintf(tsaid, sizeof tsaid, "-;-");
        /* opened; tcsetpgrp; took; status; T's open; T's close; then (kept) TIOCOUTQ; tcsetattr */
        char out[512];
        snprintf(out, sizeof out, "%s;%s;%.3f s;%s;%s", opened, rc_e(fg, fg_e), took,
                 WIFEXITED(st) ? (WEXITSTATUS(st) == 0 ? "exited 0" : "exited non-zero") : "killed", tsaid);
        if (mode == KEPT) {
            int q = -1;
            char v[32];
            errno = 0;
            if (ioctl(tty, TIOCOUTQ, &q) == 0) snprintf(v, sizeof v, "%d", q);
            else snprintf(v, sizeof v, "%s", ename(errno));
            size_t n = strlen(out);
            snprintf(out + n, sizeof out - n, ";%s", v);
            struct termios mode_now;
            errno = 0;
            int r = tcgetattr(tty, &mode_now);
            int e = errno;
            if (r == 0) {
                mode_now.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ISIG | IEXTEN);
                mode_now.c_iflag &= ~(tcflag_t)(IMAXBEL | IXOFF);
                errno = 0;
                r = tcsetattr(tty, TCSANOW, &mode_now);
                e = errno;
            }
            n = strlen(out);
            snprintf(out + n, sizeof out - n, ";%s", rc_e(r, e));
        }
        tell_text(info[1], out);
        if (mode == KEPT && hear(go[0], 10000) == 'q') {
            int q = -1;
            char v[32];
            errno = 0;
            if (ioctl(tty, TIOCOUTQ, &q) == 0) snprintf(v, sizeof v, "%d", q);
            else snprintf(v, sizeof v, "%s", ename(errno));
            tell_text(info[1], v);
        }
        hear(go[0], 10000);
        tell(info[1], 'e');                          /* its word, just before its exit */
        _exit(0);                                    /* the anchor's exit: the session leader's */
    }
    close(s);
    close(info[1]);
    if (fork_failed(l, "L")) goto out;
    char got[512] = "";
    hear_text(info[0], 10000, got, sizeof got);
    if (!strncmp(got, "fork of T failed", 16)) {
        add("L's fork of T", "%s", got);
        tell(go[1], 'x');
        reap(l);
        goto out;
    }
    char *tok[8] = {0};
    int nt = 0;
    for (char *p = strtok(got, ";"); p && nt < 8; p = strtok(NULL, ";")) tok[nt++] = p;
#define TOK(i) (tok[i] ? tok[i] : "(no answer)")
    if (mode == KEPT) add("L's open of /dev/tty", "%s", TOK(0));
    if (mode == OPENED) add("L's open of /dev/tty, closed at once", "%s", TOK(0));
    add("L's tcsetpgrp for T", "%s", TOK(1));
    if (mode == T_OPENED) add("T's open of /dev/tty, closed at once", "%s", TOK(4));
    if (!shell && mode != EXIT_OPEN) add("T's close of the slave took", "%s", TOK(5));
    add("T's exit, from L's go to its reap", "%s", TOK(2));
    add("T's wait status", "%s", TOK(3));
    if (mode == KEPT) {
        add("L's TIOCOUTQ through /dev/tty then", "%s", TOK(6));
        add("L's tcsetattr through /dev/tty, quieting the terminal", "%s", TOK(7));
    }
#undef TOK
    add("the master's poll then", "%s", master_poll(m));
    if (mode == KEPT) {
        errno = 0;
        ssize_t w = write(m, "x\n", 2);
        int e = errno;
        add("O's write of x and a newline on the master", "%s", w == 2 ? "writes 2" : ename(e));
        nap(100);
        tell(go[1], 'q');
        char v[64] = "";
        hear_text(info[0], 5000, v, sizeof v);
        add("L's TIOCOUTQ through /dev/tty after it", "%s", v[0] ? v : "(no answer)");
    }
    tell(go[1], 'x');
    nap(300);
    add("L's word just before its exit, 0.3 s after it was told to exit", "%s", hear(info[0], 0) == 'e' ? "heard" : "not heard");
    add("L's record then", "%s", record_of(l));
    const char *at = wait_nohang(l);
    int reaped = strcmp(at, "nothing to report") != 0;
    add("O's wait for L then", "%s", at);
    add("the master's read", "%s", master_read(m));
    if (!reaped) {
        double t0 = now();
        const char *w = "nothing to report";
        while (now() - t0 < 2.0 && strcmp(w = wait_nohang(l), "nothing to report") == 0) nap(2);
        add("O's wait for L after that read", "%s in %.3f s", w, now() - t0);
    }
    add("the master's read after L's end", "%s", master_read(m));
    end_started(l);
    reap(l);
out:
    close(go[0]); close(go[1]); close(info[0]);
    close(m);
    emit(name, run);
}

/* ---------------------------------------------------------------- main */

static const char *const CASES[] = {"slave-fd", "ctty-fd", "devtty-only", "ctty-no-fd", "left-session", "in-flight", "fileport", "fileport-session",
                                    "other-user", "lists", "scan-cost", "sandbox-signal", "sandbox-listpids", "sandbox-pidinfo",
                                    "sandbox-pidfdinfo", "traceme-detach", "traceme-ends", "ends-under-debugger", "lldb-traceme-detach",
                                    "lldb-traceme-ends", "lldb-ends", "handoff-kept", "handoff-none", "handoff-opened", "handoff-t-opened",
                                    "handoff-exit-open", "shell-bash", "shell-sh", "shell-zsh", "shell-dash", "shell-echo",
                                    "shell-bash-sandboxed", "shell-bash-no-tty"};

static void one(const char *c, int run)
{
    nstarted = 0;
    if (!strcmp(c, "slave-fd")) case_slave_fd(run);
    else if (!strcmp(c, "ctty-fd")) case_ctty(run, 0);
    else if (!strcmp(c, "devtty-only")) case_ctty(run, 1);
    else if (!strcmp(c, "ctty-no-fd")) case_ctty(run, 2);
    else if (!strcmp(c, "left-session")) case_ctty(run, 3);
    else if (!strcmp(c, "in-flight")) case_in_flight(run);
    else if (!strcmp(c, "fileport")) case_fileport(run);
    else if (!strcmp(c, "fileport-session")) case_fileport_session(run);
    else if (!strcmp(c, "other-user")) {
        if (root) case_other_user(run);
    } else if (!strcmp(c, "lists")) case_lists(run);
    else if (!strcmp(c, "scan-cost")) case_scan_cost(run);
    else if (!strcmp(c, "sandbox-signal")) case_sandbox(run, c, "(deny signal (target children))");
    else if (!strcmp(c, "sandbox-listpids")) case_sandbox(run, c, "(deny process-info-listpids)");
    else if (!strcmp(c, "sandbox-pidinfo")) case_sandbox(run, c, "(deny process-info-pidinfo)");
    else if (!strcmp(c, "sandbox-pidfdinfo")) case_sandbox(run, c, "(deny process-info-pidfdinfo)");
    else if (!strcmp(c, "traceme-detach")) case_debugger(run, 0);
    else if (!strcmp(c, "traceme-ends")) case_debugger(run, 1);
    else if (!strcmp(c, "ends-under-debugger")) case_debugger(run, 2);
    else if (!strcmp(c, "lldb-traceme-detach")) case_lldb(run, 0);
    else if (!strcmp(c, "lldb-traceme-ends")) case_lldb(run, 1);
    else if (!strcmp(c, "lldb-ends")) case_lldb(run, 2);
    else if (!strcmp(c, "shell-bash-sandboxed")) case_handoff(run, BASH_SANDBOXED);
    else if (!strcmp(c, "shell-bash-no-tty")) case_handoff(run, BASH_NO_TTY);
    else if (!strncmp(c, "handoff-", 8)) {
        for (int i = 0; i < SHELL0; i++)
            if (!strcmp(c, HANDOFFS[i])) case_handoff(run, i);
    } else if (!strncmp(c, "shell-", 6)) {
        for (int i = 0; i < 5; i++)
            if (!strcmp(c + 6, SHELLS[i][0])) case_handoff(run, SHELL0 + i);
    }
}

int main(int argc, char **argv)
{
    root = geteuid() == 0;
    self_path = argv[0];
    signal(SIGPIPE, SIG_IGN);
    if (argc >= 4 && !strcmp(argv[1], "inside")) {      /* this program again, under sandbox-exec */
        int run = atoi(argv[3]);
        if (!strcmp(argv[2], "inside-signal")) inside_signal(run);
        else {
            char name[64];
            snprintf(name, sizeof name, "sandbox-%s", argv[2] + strlen("inside-"));
            inside_records(run, name);
        }
        return 0;
    }
    if (argc < 2) {
        fprintf(stderr, "usage: anchor RUNS [CASE...]\n");
        return 2;
    }
    int runs = atoi(argv[1]);
    int ncases = argc > 2 ? argc - 2 : (int)(sizeof CASES / sizeof CASES[0]);
    for (int k = 0; k < ncases; k++) {
        const char *c = argc > 2 ? argv[2 + k] : CASES[k];
        for (int run = 1; run <= runs; run++) one(c, run);
    }
    return 0;
}
