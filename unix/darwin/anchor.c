/* What macOS answers to the calls a session's anchor makes on macOS: how it finds the processes that still hold a
 * pty's slave, what a sandbox refuses it, what becomes of a traced child that the anchor started, and how the
 * session keeps its terminal and its output once the anchor has let go of its own descriptors.
 *
 *   anchor RUNS [CASE...]
 *
 * Each case runs RUNS times and prints one line a run. Run as root, the cases are named with "-root" after them,
 * and other-user runs too (it needs root). O is this program. Every pty is made with posix_openpt, grantpt,
 * unlockpt and an open of ptsname's path with O_NOCTTY; O keeps the master, non-blocking. "The slave's device" is
 * the st_rdev an fstat of the slave gives; "/dev/tty's device" the st_rdev of a stat of /dev/tty.
 *
 * A process's descriptors are asked as the anchor asks them: proc_pidinfo PROC_PIDLISTFDS, then proc_pidfdinfo
 * PROC_PIDFDVNODEINFO for each vnode, whose vst_rdev (32 bits) is compared with the slave's device and with
 * /dev/tty's; "not described" counts the descriptors whose information was refused (EBADF, a descriptor closed in
 * between, is not counted). "The scan" is the anchor's: every process proc_listpids PROC_UID_ONLY gives for O's
 * effective user but O itself, asked so, and the ones found holding the slave are named. "Listed by PROC_TTY_ONLY"
 * is proc_listpids PROC_TTY_ONLY with the slave's device. A process's parent is pbsi_ppid of libproc's short record
 * (PROC_PIDT_SHORTBSDINFO, asked with 1, which finds a zombie too).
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
 * fileport       H makes a fileport of its slave descriptor (fileport_makeport) and closes the descriptor; then
 *                proc_pidinfo PROC_PIDLISTFILEPORTS lists H's fileports and proc_pidfileportinfo
 *                PROC_PIDFILEPORTVNODEPATHINFO describes each. Then H makes a descriptor of it again
 *                (fileport_makefd) and writes "abc" on it.
 * A process's state is given where it is a zombie or stopped (pbsi_status SZOMB, SSTOP).
 * other-user     (as root) H calls setsid and TIOCSCTTY on the slave and keeps it, then takes the ids of nobody; Q, a
 *                child of O, takes the ids of the user sudo ran for (SUDO_UID; the user "runner" without one) and
 *                asks of H what the anchor would ask.
 * scan-cost      The scan alone, with no pty held: of the processes and vnode descriptors it saw, how many the
 *                system refused to list or describe (and with which errors), how many lists answered ESRCH, and how
 *                long it took.
 * sandbox-signal, sandbox-listpids, sandbox-pidinfo, sandbox-pidfdinfo
 *                O runs this program under /usr/bin/sandbox-exec with the profile "(version 1)(allow default)" and
 *                one rule: (deny signal (target children)), (deny process-info-listpids),
 *                (deny process-info-pidinfo) and (deny process-info-pidfdinfo). Inside, Q (this program) forks C,
 *                which leads a group of its own, and C forks G. With signals denied Q signals C, C's group, G, its
 *                own parent and itself, and C signals G; C counts the handlers that ran. Otherwise Q asks the lists,
 *                records and descriptors of C and of itself. Each call's answer is its return value and errno.
 * traceme-detach
 *                T is O's child; D, another child of O (this program, signed with the debugger entitlement), attaches
 *                to T (PT_ATTACH), waits for its stop and continues it. Then T calls ptrace(PT_TRACE_ME). Then D
 *                detaches as a debugger does (SIGSTOP to T, a wait for the stop, PT_DETACH), then D exits, then O
 *                sends T SIGCONT, then T exits 7. O asks T's parent, its own list of children (PROC_PPID_ONLY), waitpid for T (WNOHANG) and
 *                the null signal at each step, and watches T's exit with kqueue (NOTE_EXIT, registered before the
 *                attach).
 * traceme-ends   As traceme-detach up to T's PT_TRACE_ME; then T exits 7 while D holds it, D does not wait, and O
 *                kills D (SIGKILL) and reaps it. O asks as above.
 * ends-under-debugger
 *                As traceme-ends, without T's PT_TRACE_ME.
 * handoff-kept   L calls setsid and TIOCSCTTY on the slave, ignores SIGTTOU, opens /dev/tty as devtty-only does and
 *                keeps it, forks T into a group of its own and makes it the foreground group, and closes its own
 *                slave descriptor. T writes "tail." on the slave, closes it (its close is the slave's last; the
 *                wait on the terminal, where there is one, is in that close) and then exits. Then L
 *                asks TIOCOUTQ through /dev/tty and quiets the terminal through it as the anchor does (tcsetattr:
 *                ECHO, ECHONL, ISIG and IEXTEN off in c_lflag, IMAXBEL and IXOFF off in c_iflag), O writes "x\n" on the
 *                master, L asks TIOCOUTQ again, and L exits. O reads the master only after that.
 * handoff-none   The same, but L opens no /dev/tty and asks nothing; it exits after T.
 * shell-bash, shell-sh, shell-zsh, shell-dash, shell-echo
 *                As handoff-none, but T runs /bin/bash, /bin/sh, /bin/zsh or /bin/dash with -c 'printf tail.', or
 *                /bin/echo -n tail., with the slave as its standard input, output and error; the program exits with
 *                the slave open, so there its exit makes the slave's last close. */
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
    }
    char *b = other[next++ % 8];
    snprintf(b, sizeof other[0], "errno %d", e);
    return b;
}

static void add(const char *what, const char *fmt, ...)
{
    char value[1024];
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

static const char *rc(int r)                         /* "ok", or the errno of a call that returned -1 */
{
    return r == 0 ? "ok" : ename(errno);
}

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
    if (poll(&p, 1, ms) <= 0) return -1;
    return read(fd, v, sizeof *v) == (ssize_t)sizeof *v ? 0 : -1;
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

/* What a process's descriptors say of the slave, as the anchor asks. */
struct holding {
    int err;          /* the list refused: its errno (or -1 for 0 with no errno) */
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
    if (estimate <= 0) {
        h->err = errno ? errno : -1;
        return;
    }
    size_t room = (size_t)estimate + 32 * sizeof(struct proc_fdinfo);
    struct proc_fdinfo *fds = malloc(room);
    errno = 0;
    int bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, (int)room);
    if (bytes <= 0) {
        h->err = errno ? errno : -1;
        free(fds);
        return;
    }
    h->listed = bytes / (int)sizeof *fds;
    for (int i = 0; i < h->listed; i++) {
        if (fds[i].proc_fdtype != PROX_FDTYPE_VNODE) continue;
        h->vnodes++;
        struct vnode_fdinfo v;
        errno = 0;
        if (proc_pidfdinfo(pid, fds[i].proc_fd, PROC_PIDFDVNODEINFO, &v, (int)sizeof v) != (int)sizeof v) {
            if (errno != EBADF) {
                h->refused++;
                note_errno(h, errno);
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
    if (h.err) snprintf(o, sizeof b[0], "the list refused, %s", h.err < 0 ? "0 bytes and no errno" : ename(h.err));
    else snprintf(o, sizeof b[0], "%d on the slave, %d on /dev/tty, %d not described", h.on_slave, h.on_tty, h.refused);
    return o;
}

static int list_pids(uint32_t type, uint32_t info, pid_t *pids, int room, int *err)
{
    errno = 0;
    int bytes = proc_listpids(type, info, pids, room * (int)sizeof(pid_t));
    *err = errno;
    if (bytes < 0 || (bytes == 0 && errno != 0)) return -1;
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

/* The anchor's scan: the processes of this user that hold the slave. Names those of `names` it finds and counts
 * the rest. */
static const char *scan(dev_t slave, dev_t tty, const pid_t *who, const char *const *names, int nwho)
{
    static pid_t pids[16384];
    static char b[2][256];
    static int next;
    char *o = b[next++ % 2];
    int err;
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

static const char *parent_of(pid_t t, pid_t o, pid_t d)
{
    static char b[4][48];
    static int next;
    struct proc_bsdshortinfo sb;
    errno = 0;
    int r = proc_pidinfo(t, PROC_PIDT_SHORTBSDINFO, 1, &sb, (int)sizeof sb);
    if (r != (int)sizeof sb) {
        char *x = b[next++ % 4];
        snprintf(x, sizeof b[0], "no record, %s", ename(errno));
        return x;
    }
    const char *state = sb.pbsi_status == SZOMB ? " (a zombie)" : sb.pbsi_status == SSTOP ? " (stopped)" : "";
    char *x = b[next++ % 4];
    if (sb.pbsi_ppid == (uint32_t)o) snprintf(x, sizeof b[0], "O%s", state);
    else if (d > 0 && sb.pbsi_ppid == (uint32_t)d) snprintf(x, sizeof b[0], "D%s", state);
    else if (sb.pbsi_ppid == 1) snprintf(x, sizeof b[0], "process 1%s", state);
    else snprintf(x, sizeof b[0], "another process%s", state);
    return x;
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
    if (WIFEXITED(st)) snprintf(o, sizeof b[0], "exited %d", WEXITSTATUS(st));
    else if (WIFSIGNALED(st)) snprintf(o, sizeof b[0], "killed by signal %d", WTERMSIG(st));
    else if (WIFSTOPPED(st)) snprintf(o, sizeof b[0], "stopped by signal %d", WSTOPSIG(st));
    else snprintf(o, sizeof b[0], "status %d", st);
    return o;
}

static void reap(pid_t pid)
{
    if (pid <= 0) return;
    for (int i = 0; i < 300; i++) {
        int st;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r != 0) return;
        nap(10);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

static void quit_child(void)                         /* a child's end: no atexit handlers, no stdio flush */
{
    _exit(0);
}

/* ---------------------------------------------------------------- holders */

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
    hear(ready[0], 5000);
    add("H listed by PROC_UID_ONLY", "%s", listed(PROC_UID_ONLY, (uint32_t)geteuid(), h));
    add("H listed by PROC_TTY_ONLY", "%s", listed(PROC_TTY_ONLY, (uint32_t)slave, h));
    add("H's descriptors", "%s", holding_text(h, slave, tty));
    const char *names[] = {"H"};
    add("the scan", "%s", scan(slave, tty, &h, names, 1));
    tell(go[1], 'x');
    reap(h);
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
        int r = ioctl(s, TIOCSCTTY, 0);
        snprintf(msg, sizeof msg, "%s", rc(r));
        pid_t h = -1;
        int t = -1;
        if (mode == 1) {
            t = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
            size_t n = strlen(msg);
            snprintf(msg + n, sizeof msg - n, ";%s", t >= 0 ? "opens" : ename(errno));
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
                tell_int(hp[1], sr < 0 ? -errno : getpid());
                hear(go[0], 20000);
                quit_child();
            }
            close(hp[1]);
            int v = 0;
            hear_int(hp[0], 5000, &v);
            close(s);
            size_t n = strlen(msg);
            snprintf(msg + n, sizeof msg - n, ";%s;%d", v < 0 ? ename(-v) : "ok", v > 0 ? v : 0);
        }
        tell_text(info[1], msg);
        int c;
        while ((c = hear(go[0], 20000)) == 'w') {
            if (mode == 1) {
                ssize_t w = write(t, "abc", 3);
                tell_text(info[1], w < 0 ? ename(errno) : (w == 3 ? "writes 3" : "a short write"));
            } else if (mode == 2) {
                int u = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK);
                tell_text(info[1], u >= 0 ? "opens" : ename(errno));
            }
        }
        if (h > 0) reap(h);
        quit_child();
    }
    close(s);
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
    add("the scan", "%s", scan(slave, tty, who, names, mode == 3 ? 2 : 1));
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
    close(go[1]);
    reap(l);
    close(m);
    close(ready[0]); close(ready[1]); close(go[0]); close(info[0]); close(info[1]);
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
        ssize_t r = sendmsg(sp[1], &msg, 0);
        close(s);
        tell_text(info[1], r == 1 ? "ok" : ename(errno));
        quit_child();
    }
    close(s);
    close(sp[1]);
    char got[64] = "";
    hear_text(info[0], 5000, got, sizeof got);
    add("S's sendmsg", "%s", got[0] ? got : "(no answer)");
    int st;
    waitpid(sender, &st, 0);
    add("S", "exited");
    add("O's descriptors", "%s", holding_text(getpid(), slave, tty));
    add("the scan", "%s", scan(slave, tty, NULL, NULL, 0));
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
    ssize_t r = recvmsg(sp[0], &msg, 0);
    int fd = -1;
    struct cmsghdr *c = r == 1 ? CMSG_FIRSTHDR(&msg) : NULL;
    if (c && c->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(c), sizeof(int));
    add("O's recvmsg", "%s", fd >= 0 ? "a descriptor" : (r < 0 ? ename(errno) : "no descriptor"));
    if (fd >= 0) {
        struct stat fs;
        add("its device", "%s", fstat(fd, &fs) == 0 ? (fs.st_rdev == slave ? "the slave's" : "another") : ename(errno));
        ssize_t w = write(fd, "abc", 3);
        add("a write of 3 bytes on it", "%s", w < 0 ? ename(errno) : (w == 3 ? "writes 3" : "a short write"));
        nap(50);
        add("the master's read then", "%s", master_read(m));
        close(fd);
    }
    close(sp[0]);
    close(info[0]); close(info[1]);
    close(m);
    emit("in-flight", run);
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
        fileport_t port = MACH_PORT_NULL;
        int r = fileport_makeport(s, &port);
        tell_text(info[1], r == 0 ? "ok" : ename(errno));
        close(s);
        tell(info[1], 'r');
        int c;
        while ((c = hear(go[0], 20000)) == 'w') {
            int fd = fileport_makefd(port);
            if (fd < 0) {
                tell_text(info[1], ename(errno));
                continue;
            }
            ssize_t w = write(fd, "abc", 3);
            tell_text(info[1], w < 0 ? ename(errno) : (w == 3 ? "writes 3" : "a short write"));
            close(fd);
        }
        quit_child();
    }
    close(s);
    char got[64] = "";
    hear_text(info[0], 5000, got, sizeof got);
    add("H's fileport_makeport", "%s", got[0] ? got : "(no answer)");
    hear(info[0], 5000);
    add("H's descriptors", "%s", holding_text(h, slave, tty));
    const char *names[] = {"H"};
    add("the scan", "%s", scan(slave, tty, &h, names, 1));
    struct proc_fileportinfo ports[64];
    errno = 0;
    int bytes = proc_pidinfo(h, PROC_PIDLISTFILEPORTS, 0, ports, (int)sizeof ports);
    if (bytes <= 0) add("H's fileports, listed", "%d bytes, %s", bytes, ename(errno));
    else {
        int n = bytes / (int)sizeof ports[0], on = 0, refused = 0;
        for (int i = 0; i < n; i++) {
            if (ports[i].proc_fdtype != PROX_FDTYPE_VNODE) continue;
            struct vnode_fdinfowithpath v;
            errno = 0;
            if (proc_pidfileportinfo(h, ports[i].proc_fileport, PROC_PIDFILEPORTVNODEPATHINFO, &v, (int)sizeof v) != (int)sizeof v) {
                refused++;
                continue;
            }
            if (S_ISCHR(v.pvip.vip_vi.vi_stat.vst_mode) && v.pvip.vip_vi.vi_stat.vst_rdev == (uint32_t)slave) on++;
        }
        add("H's fileports, listed", "%d", n);
        add("of those on the slave, as PROC_PIDFILEPORTVNODEPATHINFO gives them", "%d (%d not described)", on, refused);
    }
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
    close(go[0]); close(go[1]); close(info[0]); close(info[1]);
    close(m);
    emit("fileport", run);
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
    int ready[2], go[2], info[2];
    pipe(ready);
    pipe(go);
    pipe(info);
    pid_t h = fork();
    if (h == 0) {
        close(m);
        setsid();
        int r = ioctl(s, TIOCSCTTY, 0);
        struct passwd *pw = getpwnam("nobody");
        setgroups(0, NULL);
        int g = setgid(pw ? pw->pw_gid : (gid_t)-2), u = setuid(pw ? pw->pw_uid : (uid_t)-2);
        tell(ready[1], r == 0 && g == 0 && u == 0 ? 'r' : 'e');
        hear(go[0], 20000);
        quit_child();
    }
    close(s);
    add("H's TIOCSCTTY and its change to nobody", "%s", hear(ready[0], 5000) == 'r' ? "ok" : "failed");
    uid_t user = sudo_user();
    pid_t q = fork();
    if (q == 0) {
        struct passwd *pw = getpwuid(user);
        setgroups(0, NULL);
        if (setgid(pw ? pw->pw_gid : 20) != 0 || setuid(user) != 0) {
            tell_text(info[1], "Q could not take the user's ids");
            quit_child();
        }
        char out[2048];
        snprintf(out, sizeof out, "H listed by PROC_UID_ONLY for Q's user: %s; H listed by PROC_TTY_ONLY: %s; H's descriptors, asked by Q: %s",
                 listed(PROC_UID_ONLY, (uint32_t)user, h), listed(PROC_TTY_ONLY, (uint32_t)slave, h), holding_text(h, slave, tty));
        struct proc_bsdshortinfo sb;
        errno = 0;
        int r = proc_pidinfo(h, PROC_PIDT_SHORTBSDINFO, 1, &sb, (int)sizeof sb);
        size_t n = strlen(out);
        snprintf(out + n, sizeof out - n, "; H's short record, asked by Q: %s", r == (int)sizeof sb ? "given" : ename(errno));
        struct proc_bsdinfo bi;
        errno = 0;
        r = proc_pidinfo(h, PROC_PIDTBSDINFO, 0, &bi, (int)sizeof bi);
        n = strlen(out);
        snprintf(out + n, sizeof out - n, "; H's full record, asked by Q: %s", r == (int)sizeof bi ? "given" : ename(errno));
        int kq = kqueue();
        struct kevent ch;
        EV_SET(&ch, (uintptr_t)h, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
        r = kevent(kq, &ch, 1, NULL, 0, NULL);
        n = strlen(out);
        snprintf(out + n, sizeof out - n, "; Q's kqueue exit watch on H: %s", rc(r));
        r = kill(h, 0);
        n = strlen(out);
        snprintf(out + n, sizeof out - n, "; Q's null signal to H: %s", rc(r));
        const char *names[] = {"H"};
        n = strlen(out);
        snprintf(out + n, sizeof out - n, "; Q's scan: %s", scan(slave, tty, &h, names, 1));
        tell_text(info[1], out);
        quit_child();
    }
    char got[2048] = "";
    hear_text(info[0], 10000, got, sizeof got);
    size_t n = strlen(line);
    snprintf(line + n, sizeof line - n, "%s%s", n ? "; " : "", got[0] ? got : "Q: (no answer)");
    reap(q);
    add("H's descriptors, asked by root", "%s", holding_text(h, slave, tty));
    tell(go[1], 'x');
    reap(h);
    close(ready[0]); close(ready[1]); close(go[0]); close(go[1]); close(info[0]); close(info[1]);
    close(m);
    emit("other-user", run);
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
    int procs = 0, listed_fds = 0, vnodes = 0, refused_lists = 0, refused_fds = 0, gone = 0;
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
        listed_fds += h.listed;
        vnodes += h.vnodes;
        refused_fds += h.refused;
        for (int k = 0; k < 4 && h.refused_errno[k]; k++) note_errno(&all, h.refused_errno[k]);
    }
    char kinds[96] = "";
    for (int k = 0; k < 4 && all.refused_errno[k]; k++) {
        size_t len = strlen(kinds);
        snprintf(kinds + len, sizeof kinds - len, "%s%s", len ? ", " : "", all.refused_errno[k] < 0 ? "0 bytes and no errno" : ename(all.refused_errno[k]));
    }
    double took = now() - t0;
    (void)listed_fds;
    add("processes whose descriptors the system refused to list, of those listed", "%d of %d", refused_lists, procs);
    add("processes whose list of descriptors answered ESRCH, of those listed", "%d of %d", gone, procs);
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

static const char *callrc(int r)                     /* a libproc call: its return value and errno */
{
    static char b[8][48];
    static int next;
    char *o = b[next++ % 8];
    snprintf(o, sizeof b[0], "returns %d, %s", r, ename(errno));
    return o;
}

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
        close(gpipe[0]);
        close(ginfo[1]);
        int r = kill(g, 0);
        char out[512];
        snprintf(out, sizeof out, "%s;%d", rc(r), (int)g);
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
    char got[256] = "";
    hear_text(info[0], 5000, got, sizeof got);
    char *semi = strchr(got, ';');
    pid_t g = semi ? (pid_t)atoi(semi + 1) : 0;
    if (semi) *semi = 0;
    add("Q's null signal to C", "%s", rc(kill(c, 0)));
    add("Q's SIGUSR1 to C", "%s", rc(kill(c, SIGUSR1)));
    add("Q's SIGUSR1 to C's group", "%s", rc(kill(-c, SIGUSR1)));
    add("Q's null signal to C's group", "%s", rc(kill(-c, 0)));
    add("Q's SIGHUP to C", "%s", rc(kill(c, SIGHUP)));
    add("Q's SIGCONT to C", "%s", rc(kill(c, SIGCONT)));
    add("Q's null signal to G, its grandchild", "%s", g > 0 ? rc(kill(g, 0)) : "(no number)");
    add("Q's null signal to its parent", "%s", rc(kill(getppid(), 0)));
    add("Q's null signal to itself", "%s", rc(kill(getpid(), 0)));
    got_usr1 = 0;
    int r = kill(getpid(), SIGUSR1);
    nap(20);
    add("Q's SIGUSR1 to itself", "%s, its handler ran %d times", rc(r), (int)got_usr1);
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
    pid_t w = waitpid(c, &st, 0);
    add("Q's wait for C", "%s", w < 0 ? ename(errno) : (WIFEXITED(st) ? "exited" : "another end"));
    emit("sandbox-signal", run);
}

static void inside_records(int run, const char *name)
{
    int go[2];
    pipe(go);
    pid_t c = fork();
    if (c == 0) {
        close(go[1]);
        hear(go[0], 20000);
        quit_child();
    }
    close(go[0]);
    static pid_t pids[16384];
    int n;
    errno = 0;
    n = proc_listpids(PROC_PPID_ONLY, (uint32_t)getpid(), pids, (int)sizeof pids);
    int has = 0;
    for (int i = 0; n > 0 && i < n / (int)sizeof(pid_t); i++) has |= pids[i] == c;
    add("proc_listpids PROC_PPID_ONLY", "%s%s", callrc(n), has ? ", lists C" : "");
    errno = 0;
    add("proc_listpids PROC_UID_ONLY", "%s", callrc(proc_listpids(PROC_UID_ONLY, (uint32_t)geteuid(), pids, (int)sizeof pids) > 0 ? 1 : 0));
    errno = 0;
    add("proc_listpids PROC_ALL_PIDS", "%s", callrc(proc_listpids(PROC_ALL_PIDS, 0, pids, (int)sizeof pids) > 0 ? 1 : 0));
    errno = 0;
    add("proc_listchildpids", "%s", callrc(proc_listchildpids(getpid(), pids, (int)sizeof pids)));
    struct proc_bsdshortinfo sb;
    errno = 0;
    add("C's short record", "%s", callrc(proc_pidinfo(c, PROC_PIDT_SHORTBSDINFO, 1, &sb, (int)sizeof sb)));
    struct proc_bsdinfo bi;
    errno = 0;
    add("C's full record", "%s", callrc(proc_pidinfo(c, PROC_PIDTBSDINFO, 0, &bi, (int)sizeof bi)));
    static struct proc_fdinfo fds[512];
    errno = 0;
    add("C's descriptors (PROC_PIDLISTFDS)", "%s", callrc(proc_pidinfo(c, PROC_PIDLISTFDS, 0, fds, (int)sizeof fds) > 0 ? 1 : 0));
    errno = 0;
    int own = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, fds, (int)sizeof fds);
    add("Q's own descriptors (PROC_PIDLISTFDS)", "%s", callrc(own > 0 ? 1 : own));
    struct vnode_fdinfo v;
    int vfd = -1;
    for (int i = 0; own > 0 && i < own / (int)sizeof fds[0]; i++)
        if (fds[i].proc_fdtype == PROX_FDTYPE_VNODE) {
            vfd = fds[i].proc_fd;
            break;
        }
    errno = 0;
    add("Q's own vnode descriptor (PROC_PIDFDVNODEINFO)", "%s",
        vfd >= 0 ? callrc(proc_pidfdinfo(getpid(), vfd, PROC_PIDFDVNODEINFO, &v, (int)sizeof v) == (int)sizeof v ? 1 : 0) : "no vnode descriptor listed");
    errno = 0;
    add("C's vnode descriptor 0, /dev/null (PROC_PIDFDVNODEINFO)", "%s", callrc(proc_pidfdinfo(c, 0, PROC_PIDFDVNODEINFO, &v, (int)sizeof v) == (int)sizeof v ? 1 : 0));
    char path[PROC_PIDPATHINFO_MAXSIZE];
    errno = 0;
    add("C's path (proc_pidpath)", "%s", callrc(proc_pidpath(c, path, sizeof path) > 0 ? 1 : 0));
    add("the null signal to C", "%s", rc(kill(c, 0)));
    tell(go[1], 'x');
    close(go[1]);
    reap(c);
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
    waitpid(p, &st, 0);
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
    int r = ptrace(PT_ATTACH, t, 0, 0);
    char out[256];
    snprintf(out, sizeof out, "%s", rc(r));
    if (r == 0) {
        int st;
        pid_t w = waitpid(t, &st, 0);
        size_t n = strlen(out);
        if (w < 0) snprintf(out + n, sizeof out - n, ";%s", ename(errno));
        else if (WIFSTOPPED(st)) snprintf(out + n, sizeof out - n, ";stopped by signal %d", WSTOPSIG(st));
        else snprintf(out + n, sizeof out - n, ";status %d", st);
        r = ptrace(PT_CONTINUE, t, (caddr_t)1, 0);
        n = strlen(out);
        snprintf(out + n, sizeof out - n, ";%s", rc(r));
    }
    tell_text(ready, out);
    int c;
    while ((c = hear(go, 30000)) >= 0) {
        if (c == 'd') {                               /* as a debugger detaches: stop it, wait for the stop, detach */
            char o2[128];
            int k = kill(t, SIGSTOP), st = 0;
            pid_t w = k == 0 ? waitpid(t, &st, 0) : -1;
            const char *stop = k != 0 ? ename(errno) : w < 0 ? ename(errno) : WIFSTOPPED(st) ? "stopped" : "another status";
            snprintf(o2, sizeof o2, "%s;%s", stop, rc(ptrace(PT_DETACH, t, (caddr_t)1, 0)));
            tell_text(ready, o2);
        } else if (c == 'x')
            break;
    }
    quit_child();
}

/* mode: 0 traceme-detach, 1 traceme-ends, 2 ends-under-debugger */
static void case_debugger(int run, int mode)
{
    static const char *const names[] = {"traceme-detach", "traceme-ends", "ends-under-debugger"};
    const char *name = names[mode];
    int tgo[2], tinfo[2], dgo[2], dinfo[2];
    pipe(tgo);
    pipe(tinfo);
    pipe(dgo);
    pipe(dinfo);
    pid_t o = getpid();
    pid_t t = fork();
    if (t == 0) {
        close(tgo[1]);
        int c;
        while ((c = hear(tgo[0], 30000)) >= 0) {
            if (c == 't') tell_text(tinfo[1], rc(ptrace(PT_TRACE_ME, 0, 0, 0)));
            else if (c == 'x') _exit(7);
        }
        _exit(9);
    }
    int kq = kqueue();
    struct kevent ch;
    EV_SET(&ch, (uintptr_t)t, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    add("O's exit watch on T", "%s", rc(kevent(kq, &ch, 1, NULL, 0, NULL)));
    pid_t d = fork();
    if (d == 0) {
        close(dgo[1]);
        debugger(t, dinfo[1], dgo[0]);
    }
    char got[256] = "";
    hear_text(dinfo[0], 10000, got, sizeof got);
    char *tok[3] = {0};
    int nt = 0;
    for (char *p = strtok(got, ";"); p && nt < 3; p = strtok(NULL, ";")) tok[nt++] = p;
    add("D's PT_ATTACH", "%s", tok[0] ? tok[0] : "(no answer)");
    add("D's wait", "%s", tok[1] ? tok[1] : "not asked");
    add("D's PT_CONTINUE", "%s", tok[2] ? tok[2] : "not asked");
    nap(100);
    add("T's parent while D holds it", "%s", parent_of(t, o, d));
    add("O's list of its children", "%s", listed(PROC_PPID_ONLY, (uint32_t)o, t));
    struct timespec zero = {0, 0};
    struct kevent ev;
    if (mode <= 1) {
        tell(tgo[1], 't');
        got[0] = 0;
        hear_text(tinfo[0], 5000, got, sizeof got);
        add("T's PT_TRACE_ME", "%s", got[0] ? got : "(no answer)");
        nap(100);
        add("T's parent then", "%s", parent_of(t, o, d));
        add("O's list of its children then", "%s", listed(PROC_PPID_ONLY, (uint32_t)o, t));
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
        add("T's parent after the detach", "%s", parent_of(t, o, d));
        add("O's list of its children after the detach", "%s", listed(PROC_PPID_ONLY, (uint32_t)o, t));
        add("O's wait for T after the detach", "%s", wait_nohang(t));
        add("O's null signal to T after the detach", "%s", rc(kill(t, 0)));
        tell(dgo[1], 'x');
        reap(d);
        nap(200);
        add("T's parent after D's end", "%s", parent_of(t, o, -1));
        add("O's list of its children after D's end", "%s", listed(PROC_PPID_ONLY, (uint32_t)o, t));
        add("O's wait for T after D's end", "%s", wait_nohang(t));
        add("O's SIGCONT to T", "%s", rc(kill(t, SIGCONT)));
        nap(100);
        add("T then", "%s", parent_of(t, o, -1));
        tell(tgo[1], 'x');
        nap(500);
        add("O's exit watch 0.5 s after T was told to exit", "%s", kevent(kq, NULL, 0, &ev, 1, &zero) == 1 ? "the note" : "no note");
        add("T 0.5 s after it was told to exit", "%s", parent_of(t, o, -1));
        add("O's wait for T then", "%s", wait_nohang(t));
    } else {
        tell(tgo[1], 'x');
        nap(300);
        add("T 0.3 s after it was told to exit, D holding it", "%s", parent_of(t, o, d));
        add("O's wait for T then", "%s", wait_nohang(t));
        add("O's exit watch then", "%s", kevent(kq, NULL, 0, &ev, 1, &zero) == 1 ? "the note" : "no note");
        kill(d, SIGKILL);
        int st;
        waitpid(d, &st, 0);
        add("D", "killed and reaped by O");
        nap(300);
        add("T 0.3 s after D's end", "%s", parent_of(t, o, -1));
        add("O's list of its children after D's end", "%s", listed(PROC_PPID_ONLY, (uint32_t)o, t));
        add("O's wait for T after D's end", "%s", wait_nohang(t));
        add("O's exit watch after D's end", "%s", kevent(kq, NULL, 0, &ev, 1, &zero) == 1 ? "the note" : "no note");
    }
    close(kq);
    kill(t, SIGKILL);
    reap(t);
    kill(d, SIGKILL);
    reap(d);
    close(tgo[0]); close(tgo[1]); close(tinfo[0]); close(tinfo[1]);
    close(dgo[0]); close(dgo[1]); close(dinfo[0]); close(dinfo[1]);
    emit(name, run);
}

/* ---------------------------------------------------------------- the terminal's end */

static const char *const SHELLS[][2] = {{"bash", "/bin/bash"}, {"sh", "/bin/sh"}, {"zsh", "/bin/zsh"}, {"dash", "/bin/dash"}, {"echo", "/bin/echo"}};

/* mode: 0 handoff-kept, 1 handoff-none, 2.. a shell of SHELLS (mode - 2) */
static void case_handoff(int run, int mode)
{
    char name[32];
    if (mode == 0) snprintf(name, sizeof name, "handoff-kept");
    else if (mode == 1) snprintf(name, sizeof name, "handoff-none");
    else snprintf(name, sizeof name, "shell-%s", SHELLS[mode - 2][0]);
    if (mode >= 2 && access(SHELLS[mode - 2][1], X_OK) != 0) {
        printf("%s%s run %d: not run here: %s is not there\n", name, root ? "-root" : "", run, SHELLS[mode - 2][1]);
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
        if (mode == 0) tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        int tgo[2];
        pipe(tgo);
        pid_t t = fork();
        if (t == 0) {
            close(tgo[1]);
            setpgid(0, 0);
            hear(tgo[0], 10000);
            if (mode >= 2) {
                dup2(s, 0);
                dup2(s, 1);
                dup2(s, 2);
                if (s > 2) close(s);
                if (mode - 2 == 4) execl(SHELLS[4][1], "echo", "-n", "tail.", (char *)NULL);
                else execl(SHELLS[mode - 2][1], SHELLS[mode - 2][0], "-c", "printf tail.", (char *)NULL);
                _exit(127);
            }
            ssize_t w = write(s, "tail.", 5);
            close(s);
            _exit(w == 5 ? 0 : 1);
        }
        close(tgo[0]);
        setpgid(t, t);
        int fg = tcsetpgrp(s, t);
        close(s);                                  /* the anchor lets go of its own copy */
        char out[512];
        snprintf(out, sizeof out, "%s;%s", mode == 0 ? (tty >= 0 ? "opens" : ename(errno)) : "-", rc(fg));
        double t0 = now();
        tell(tgo[1], 'g');
        close(tgo[1]);
        int st;
        waitpid(t, &st, 0);
        size_t n = strlen(out);
        snprintf(out + n, sizeof out - n, ";%.3f s;%s", now() - t0,
                 WIFEXITED(st) ? (WEXITSTATUS(st) == 0 ? "exited 0" : "exited non-zero") : "killed");
        if (mode == 0) {
            int q = -1;
            char v[32];
            if (ioctl(tty, TIOCOUTQ, &q) == 0) snprintf(v, sizeof v, "%d", q);
            else snprintf(v, sizeof v, "%s", ename(errno));
            n = strlen(out);
            snprintf(out + n, sizeof out - n, ";%s", v);
            struct termios mode_now;
            int r = tcgetattr(tty, &mode_now);
            if (r == 0) {
                mode_now.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ISIG | IEXTEN);
                mode_now.c_iflag &= ~(tcflag_t)(IMAXBEL | IXOFF);
                r = tcsetattr(tty, TCSANOW, &mode_now);
            }
            n = strlen(out);
            snprintf(out + n, sizeof out - n, ";%s", rc(r));
        }
        tell_text(info[1], out);
        if (mode == 0 && hear(go[0], 10000) == 'q') {
            int q = -1;
            char v[32];
            if (ioctl(tty, TIOCOUTQ, &q) == 0) snprintf(v, sizeof v, "%d", q);
            else snprintf(v, sizeof v, "%s", ename(errno));
            tell_text(info[1], v);
        }
        hear(go[0], 10000);
        _exit(0);                                    /* the anchor's exit: the session leader's */
    }
    close(s);
    close(info[1]);
    char got[512] = "";
    hear_text(info[0], 10000, got, sizeof got);
    char *tok[6] = {0};
    int nt = 0;
    for (char *p = strtok(got, ";"); p && nt < 6; p = strtok(NULL, ";")) tok[nt++] = p;
    if (mode == 0) add("L's open of /dev/tty", "%s", tok[0] ? tok[0] : "(no answer)");
    add("L's tcsetpgrp for T", "%s", tok[1] ? tok[1] : "(no answer)");
    add("T's exit, from L's go to its reap", "%s", tok[2] ? tok[2] : "(no answer)");
    add("T's wait status", "%s", tok[3] ? tok[3] : "(no answer)");
    if (mode == 0) {
        add("L's TIOCOUTQ through /dev/tty then", "%s", tok[4] ? tok[4] : "(no answer)");
        add("L's tcsetattr through /dev/tty, quieting the terminal", "%s", tok[5] ? tok[5] : "(no answer)");
    }
    add("the master's poll then", "%s", master_poll(m));
    if (mode == 0) {
        ssize_t w = write(m, "x\n", 2);
        add("O's write of x and a newline on the master", "%s", w == 2 ? "writes 2" : ename(errno));
        nap(100);
        tell(go[1], 'q');
        char v[64] = "";
        hear_text(info[0], 5000, v, sizeof v);
        add("L's TIOCOUTQ through /dev/tty after it", "%s", v[0] ? v : "(no answer)");
    }
    tell(go[1], 'x');
    nap(300);
    const char *at = wait_nohang(l);
    int reaped = strcmp(at, "nothing to report") != 0;
    add("L, 0.3 s after it was told to exit", "%s", at);
    add("the master's read", "%s", master_read(m));
    if (!reaped) {
        double t0 = now();
        const char *w = "nothing to report";
        while (now() - t0 < 2.0 && strcmp(w = wait_nohang(l), "nothing to report") == 0) nap(2);
        add("L after that read", "%s in %.3f s", w, now() - t0);
    }
    add("the master's read after L's end", "%s", master_read(m));
    kill(l, SIGKILL);
    reap(l);
    close(go[0]); close(go[1]); close(info[0]);
    close(m);
    emit(name, run);
}

/* ---------------------------------------------------------------- main */

static const char *const CASES[] = {"slave-fd", "ctty-fd", "devtty-only", "ctty-no-fd", "left-session", "in-flight", "fileport", "other-user",
                                    "scan-cost", "sandbox-signal", "sandbox-listpids", "sandbox-pidinfo", "sandbox-pidfdinfo",
                                    "traceme-detach", "traceme-ends", "ends-under-debugger", "handoff-kept", "handoff-none",
                                    "shell-bash", "shell-sh", "shell-zsh", "shell-dash", "shell-echo"};

static void one(const char *c, int run)
{
    if (!strcmp(c, "slave-fd")) case_slave_fd(run);
    else if (!strcmp(c, "ctty-fd")) case_ctty(run, 0);
    else if (!strcmp(c, "devtty-only")) case_ctty(run, 1);
    else if (!strcmp(c, "ctty-no-fd")) case_ctty(run, 2);
    else if (!strcmp(c, "left-session")) case_ctty(run, 3);
    else if (!strcmp(c, "in-flight")) case_in_flight(run);
    else if (!strcmp(c, "fileport")) case_fileport(run);
    else if (!strcmp(c, "other-user")) {
        if (root) case_other_user(run);
    } else if (!strcmp(c, "scan-cost")) case_scan_cost(run);
    else if (!strcmp(c, "sandbox-signal")) case_sandbox(run, c, "(deny signal (target children))");
    else if (!strcmp(c, "sandbox-listpids")) case_sandbox(run, c, "(deny process-info-listpids)");
    else if (!strcmp(c, "sandbox-pidinfo")) case_sandbox(run, c, "(deny process-info-pidinfo)");
    else if (!strcmp(c, "sandbox-pidfdinfo")) case_sandbox(run, c, "(deny process-info-pidfdinfo)");
    else if (!strcmp(c, "traceme-detach")) case_debugger(run, 0);
    else if (!strcmp(c, "traceme-ends")) case_debugger(run, 1);
    else if (!strcmp(c, "ends-under-debugger")) case_debugger(run, 2);
    else if (!strcmp(c, "handoff-kept")) case_handoff(run, 0);
    else if (!strcmp(c, "handoff-none")) case_handoff(run, 1);
    else if (!strncmp(c, "shell-", 6)) {
        for (int i = 0; i < 5; i++)
            if (!strcmp(c + 6, SHELLS[i][0])) case_handoff(run, 2 + i);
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
