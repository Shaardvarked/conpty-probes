/* What Darwin answers at three ceilings, and after room is made again.
 *
 *   ceilings RUNS [pty]
 *
 * pty-table    the system's table of pseudo-terminals (sysctl kern.tty.ptmx_max). Masters are opened with
 *              posix_openpt until it fails. The table is one for the whole system, so this case runs only when the
 *              word "pty" is given; the masters are held for as short a time as the steps take.
 * descriptors  a child process whose soft RLIMIT_NOFILE is 64 opens /dev/null, without O_CLOEXEC, until open fails,
 *              and then tries posix_openpt, pipe, openpty and posix_spawn with the table full, with one descriptor
 *              free, and with two free; then closes them all and tries again. A program started by posix_spawn
 *              then has the same limit of 64 and every one of those descriptors, unless
 *              POSIX_SPAWN_CLOEXEC_DEFAULT is given.
 * descriptors-cloexec
 *              the same, the descriptors that fill the table opened with O_CLOEXEC: a program started by
 *              posix_spawn has the limit of 64 and none of them.
 * processes    a child process (not root) sets its soft RLIMIT_NPROC to 1 and tries fork and posix_spawn, then
 *              puts the limit back and tries again.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <util.h>

extern char **environ;
static char line[8192];

static const char *en(int e)
{
    static char other[4][32];
    static int at;
    switch (e) {
    case 0: return "ok";
    case EPERM: return "EPERM";
    case ENOENT: return "ENOENT";
    case EIO: return "EIO";
    case ENXIO: return "ENXIO";
    case EBADF: return "EBADF";
    case ECHILD: return "ECHILD";
    case EAGAIN: return "EAGAIN";
    case ENOMEM: return "ENOMEM";
    case EACCES: return "EACCES";
    case EBUSY: return "EBUSY";
    case EINVAL: return "EINVAL";
    case ENFILE: return "ENFILE";
    case EMFILE: return "EMFILE";
    case ENOSPC: return "ENOSPC";
    }
    at = (at + 1) % 4;
    snprintf(other[at], sizeof other[at], "errno %d", e);
    return other[at];
}

static void add(const char *what, const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(line);
    snprintf(line + n, sizeof line - n, "%s%s: ", line[n - 1] == ' ' ? "" : "; ", what);
    n = strlen(line);
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - n, fmt, ap);
    va_end(ap);
}

static void begin(const char *name, int run) { snprintf(line, sizeof line, "%s run %d: ", name, run); }

static void end(void)
{
    size_t n = strlen(line);
    line[n] = '\n';
    write(1, line, n + 1);
}

static int ttys(void)
{
    DIR *d = opendir("/dev");
    struct dirent *e;
    int n = 0;
    if (!d)
        return -1;
    while ((e = readdir(d)))
        n += strncmp(e->d_name, "ttys", 4) == 0 && e->d_name[4] >= '0' && e->d_name[4] <= '9';
    closedir(d);
    return n;
}

static const char *status(int st)
{
    static char text[64];
    if (WIFEXITED(st))
        snprintf(text, sizeof text, "exited %d", WEXITSTATUS(st));
    else
        snprintf(text, sizeof text, "killed by signal %d", WTERMSIG(st));
    return text;
}

/* posix_spawn of /usr/bin/true: its result, and the child's end when there is a child. */
static const char *spawned(posix_spawn_file_actions_t *fa, posix_spawnattr_t *at)
{
    static char text[96];
    char *argv[] = {"true", NULL};
    pid_t pid = -1;
    int st, r = posix_spawn(&pid, "/usr/bin/true", fa, at, argv, environ);
    if (r)
        return en(r);
    waitpid(pid, &st, 0);
    snprintf(text, sizeof text, "ok, and the child %s", status(st));
    return text;
}

static const char *anychild(void)
{
    int st, r = waitpid(-1, &st, WNOHANG);
    return r < 0 ? en(errno) : r == 0 ? "children, none of them exited" : "a child";
}

static void pty_table(int run)
{
    static int fds[4096];
    struct rlimit lim;
    size_t len;
    int max = -1, n = 0, e, fd, fd2, before, at, m, s;
    char *name;

    begin("pty-table", run);
    len = sizeof max;
    if (sysctlbyname("kern.tty.ptmx_max", &max, &len, NULL, 0))
        max = -1;
    add("kern.tty.ptmx_max", "%d", max);
    getrlimit(RLIMIT_NOFILE, &lim);
    add("the soft RLIMIT_NOFILE the case began with", "%llu", (unsigned long long)lim.rlim_cur);
    if (lim.rlim_cur < 4200) {
        lim.rlim_cur = lim.rlim_max < 4200 ? lim.rlim_max : 4200;
        add("raised to 4200 for the case", "%s", setrlimit(RLIMIT_NOFILE, &lim) < 0 ? en(errno) : "ok");
    }
    before = ttys();
    for (;;) {
        fd = posix_openpt(O_RDWR | O_NOCTTY);
        if (fd < 0)
            break;
        fds[n++] = fd;
        if (n == 4096)
            break;
    }
    e = errno;
    if (n == 4096) {
        add("posix_openpt", "4096 masters were opened and none failed");
    } else if (n == 0) {
        add("posix_openpt failed at the first call", "%s", en(e));
    } else {
        at = ttys();
        add("posix_openpt failed", "%s", en(e));
        add("masters this process held then", n == max ? "kern.tty.ptmx_max of them" : "%d", n);
        add("terminals named ttys in /dev then, more than before", at - before == n ? "as many as the masters" : "%d", at - before);
        fd = open("/dev/ptmx", O_RDWR | O_NOCTTY);
        add("open of /dev/ptmx then", "%s", fd < 0 ? en(errno) : "ok");
        if (fd >= 0)
            close(fd);
        m = s = -1;
        add("openpty then", "%s", openpty(&m, &s, NULL, NULL, NULL) < 0 ? en(errno) : "ok");
        if (m >= 0) {
            close(m);
            close(s);
        }
        m = fds[n - 1];
        add("grantpt on the last master", "%s", grantpt(m) < 0 ? en(errno) : "ok");
        add("unlockpt on it", "%s", unlockpt(m) < 0 ? en(errno) : "ok");
        name = ptsname(m);
        s = name ? open(name, O_RDWR | O_NOCTTY) : -1;
        add("open of its slave", "%s", !name ? "no name" : s < 0 ? en(errno) : "ok");
        if (s >= 0)
            close(s);
        close(fds[--n]);
        fd = posix_openpt(O_RDWR | O_NOCTTY);
        add("one master closed, posix_openpt", "%s", fd < 0 ? en(errno) : "ok");
        fd2 = posix_openpt(O_RDWR | O_NOCTTY);
        add("and once more", "%s", fd2 < 0 ? en(errno) : "ok");
        if (fd >= 0)
            close(fd);
        if (fd2 >= 0)
            close(fd2);
    }
    while (n > 0)
        close(fds[--n]);
    fd = posix_openpt(O_RDWR | O_NOCTTY);
    add("all masters closed, posix_openpt", "%s", fd < 0 ? en(errno) : "ok");
    if (fd >= 0)
        close(fd);
    at = ttys();
    add("terminals named ttys in /dev at the end", at == before ? "as many as before" : "%+d", at - before);
    end();
}

static int fill_flag;          /* O_CLOEXEC or 0: how the descriptors that fill the table are opened */

static int nullfd(void) { return open("/dev/null", O_RDONLY | fill_flag); }

/* How many more descriptors can be opened now (they are closed again). */
static const char *room(void)
{
    static char text[32];
    int got[8], n = 0;
    while (n < 8 && (got[n] = nullfd()) >= 0)
        n++;
    for (int i = 0; i < n; i++)
        close(got[i]);
    snprintf(text, sizeof text, n == 0 ? "none" : n == 8 ? "8 or more" : "%d", n);
    return text;
}

static void descriptors(int run)
{
    static int fill[256];
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    struct rlimit lim;
    int n = 0, fd, m, s, p[2], r;
    char *name;

    begin(fill_flag ? "descriptors-cloexec" : "descriptors", run);
    getrlimit(RLIMIT_NOFILE, &lim);
    lim.rlim_cur = 64;
    add("soft RLIMIT_NOFILE set to 64", "%s", setrlimit(RLIMIT_NOFILE, &lim) < 0 ? en(errno) : "ok");
    while (n < 256 && (fd = nullfd()) >= 0)
        fill[n++] = fd;
    add(fill_flag ? "open of /dev/null with O_CLOEXEC, the table full" : "open of /dev/null without O_CLOEXEC, the table full", "%s", n == 256 ? "256 were opened and none failed" : en(errno));
    add("descriptors the case opened to fill it", "%d", n);
    if (n < 2) {
        end();
        return;
    }
    fd = posix_openpt(O_RDWR | O_NOCTTY);
    add("posix_openpt, the table full", "%s", fd < 0 ? en(errno) : "ok");
    add("pipe, the table full", "%s", pipe(p) < 0 ? en(errno) : "ok");
    add("openpty, the table full", "%s", openpty(&m, &s, NULL, NULL, NULL) < 0 ? en(errno) : "ok");
    add("posix_spawn of /usr/bin/true, the table full", "%s", spawned(NULL, NULL));
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 3, "/dev/null", O_RDONLY, 0);
    add("posix_spawn, the table full, with a file action that opens /dev/null as descriptor 3", "%s", spawned(&fa, NULL));
    add("waitpid for any child right after that", "%s", anychild());
    posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT);
    add("posix_spawn, the table full, with that open action and POSIX_SPAWN_CLOEXEC_DEFAULT", "%s", spawned(&fa, &at));
    add("waitpid for any child right after that one", "%s", anychild());
    posix_spawn_file_actions_destroy(&fa);
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, 0, 3);
    add("posix_spawn, the table full, with a file action that makes descriptor 3 a copy of descriptor 0", "%s", spawned(&fa, NULL));
    add("posix_spawn, the table full, with that copy action and POSIX_SPAWN_CLOEXEC_DEFAULT", "%s", spawned(&fa, &at));
    add("posix_spawn, the table full, with POSIX_SPAWN_CLOEXEC_DEFAULT and no file action", "%s", spawned(NULL, &at));
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    for (r = 0; r < 2000 && waitpid(-1, &s, WNOHANG) >= 0; r++)      /* until there is no child (at most 0.2 s) */
        usleep(100);
    add("waitpid for any child after all six", "%s", anychild());
    add("descriptors free then", "%s", room());

    close(fill[--n]);
    m = posix_openpt(O_RDWR | O_NOCTTY);
    add("one descriptor free, posix_openpt", "%s", m < 0 ? en(errno) : "ok");
    if (m >= 0) {
        add("grantpt on that master", "%s", grantpt(m) < 0 ? en(errno) : "ok");
        add("unlockpt on it", "%s", unlockpt(m) < 0 ? en(errno) : "ok");
        name = ptsname(m);
        s = name ? open(name, O_RDWR | O_NOCTTY) : -1;
        add("open of its slave, no descriptor free", "%s", !name ? "no name" : s < 0 ? en(errno) : "ok");
        if (s >= 0)
            close(s);
        close(m);
    }
    r = pipe(p);
    add("one descriptor free, pipe", "%s", r < 0 ? en(errno) : "ok");
    if (r == 0) {
        close(p[0]);
        close(p[1]);
    }
    add("descriptors free after that pipe", "%s", room());
    m = s = -1;
    r = openpty(&m, &s, NULL, NULL, NULL);
    add("one descriptor free, openpty", "%s", r < 0 ? en(errno) : "ok");
    if (r == 0) {
        close(m);
        close(s);
    }
    add("descriptors free after that openpty", "%s", room());

    close(fill[--n]);
    m = s = -1;
    add("two descriptors free, openpty", "%s", openpty(&m, &s, NULL, NULL, NULL) < 0 ? en(errno) : "ok");
    if (m >= 0) {
        close(m);
        close(s);
    }
    r = pipe(p);
    add("two descriptors free, pipe", "%s", r < 0 ? en(errno) : "ok");
    if (r == 0) {
        close(p[0]);
        close(p[1]);
    }
    add("descriptors free after those two", "%s", room());

    while (n > 0)
        close(fill[--n]);
    fd = posix_openpt(O_RDWR | O_NOCTTY);
    add("all closed, posix_openpt", "%s", fd < 0 ? en(errno) : "ok");
    if (fd >= 0)
        close(fd);
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 3, "/dev/null", O_RDONLY, 0);
    add("all closed, posix_spawn with the file action that opens /dev/null as descriptor 3", "%s", spawned(&fa, NULL));
    posix_spawn_file_actions_destroy(&fa);
    end();
}

static void processes(int run)
{
    struct rlimit was, low, got;
    pid_t pid;
    int st;

    begin("processes", run);
    getrlimit(RLIMIT_NPROC, &was);
    low = was;
    low.rlim_cur = 1;
    add("soft RLIMIT_NPROC set to 1, the hard limit as getrlimit gave it", "%s", setrlimit(RLIMIT_NPROC, &low) < 0 ? en(errno) : "ok");
    getrlimit(RLIMIT_NPROC, &got);
    add("the hard limit that getrlimit gives then", "%s", got.rlim_max == was.rlim_max ? "as before" : got.rlim_max < was.rlim_max ? "lower than before" : "higher than before");
    pid = fork();
    if (pid == 0)
        _exit(0);
    add("fork", "%s", pid < 0 ? en(errno) : "ok");
    if (pid > 0)
        waitpid(pid, &st, 0);
    add("posix_spawn of /usr/bin/true", "%s", spawned(NULL, NULL));
    add("waitpid for any child then", "%s", anychild());
    add("setrlimit with the two limits as they first were", "%s", setrlimit(RLIMIT_NPROC, &was) < 0 ? en(errno) : "ok");
    if (was.rlim_cur > got.rlim_max)
        was.rlim_cur = got.rlim_max;
    was.rlim_max = got.rlim_max;
    add("setrlimit with the soft limit as it was and the hard limit as it is now", "%s", setrlimit(RLIMIT_NPROC, &was) < 0 ? en(errno) : "ok");
    pid = fork();
    if (pid == 0)
        _exit(0);
    add("fork then", "%s", pid < 0 ? en(errno) : "ok");
    if (pid > 0)
        waitpid(pid, &st, 0);
    add("posix_spawn then", "%s", spawned(NULL, NULL));
    end();
}

/* A case runs in a child of its own, which prints the case's line. */
static void in_child(void (*f)(int), const char *name, int run)
{
    int st;
    pid_t pid = fork();
    if (pid == 0) {
        f(run);
        _exit(0);
    }
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st)) {
        snprintf(line, sizeof line, "%s run %d: the case's process: %s", name, run, status(st));
        end();
    }
}

int main(int argc, char **argv)
{
    int runs = argc > 1 ? atoi(argv[1]) : 1, pty = argc > 2 && strcmp(argv[2], "pty") == 0;

    for (int run = 1; run <= runs; run++) {
        if (pty) {
            in_child(pty_table, "pty-table", run);
        } else {
            snprintf(line, sizeof line, "pty-table run %d: not run here: the table is one for the whole system, and the word pty was not given", run);
            end();
        }
    }
    for (int run = 1; run <= runs; run++)
        in_child(descriptors, "descriptors", run);
    fill_flag = O_CLOEXEC;
    for (int run = 1; run <= runs; run++)
        in_child(descriptors, "descriptors-cloexec", run);
    for (int run = 1; run <= runs; run++) {
        if (geteuid() == 0) {
            snprintf(line, sizeof line, "processes run %d: not run here: the caller is root", run);
            end();
        } else {
            in_child(processes, "processes", run);
        }
    }
    return 0;
}
