/* Threads in a session's processes: a leader whose main thread ends while another thread lives on, threads blocked in
 * read on the slave when the master closes, a stop of a process with threads, and which thread runs a handler for a
 * signal from the terminal.
 *
 *   O is the probe's top process; it holds the master (non-blocking) and is in no session with the terminal. L leads
 *   a new session with the slave as its controlling terminal (setsid, then TIOCSCTTY on an open of the slave). Every
 *   child reports to O through a pipe, one line at a time.
 *
 * Cases (one line each, in this order, for every run):
 *   leader-main-exits  L has a child D in L's group (the foreground group) that records SIGHUP, and a thread T that waits on a pipe from
 *                      O. L's main thread calls pthread_exit. 0.3 s later: ps for L, waitpid(L, WNOHANG), kill(L, 0),
 *                      tcgetsid on the master, the master's poll and read, and what D recorded. Then O tells T to
 *                      end (T returns: the process's last thread); 0.3 s later L's wait status, the master's poll
 *                      and read, and what D recorded.
 *   readers-hangup     L, which records SIGHUP, has two threads R1 and R2 blocked in read on its slave descriptor
 *                      (blocking). O closes the master; 0.5 s later what each read returned and what L recorded.
 *   stopped-threads    L's child F is in a group of its own, the terminal's foreground group; F's main thread and
 *                      its threads W1 and W2 each add to a counter of their own every millisecond (memory shared
 *                      with O). TIOCSIG SIGTSTP. Whether each counter moved in the
 *                      0.3 s before, while F is stopped, and after O's SIGCONT to F's group (F sets SIGTSTP and
 *                      SIGCONT to their default actions first); ps for F while it is
 *                      stopped; what L's waitpid for F with WUNTRACED and WCONTINUED gave.
 *   signal-main-blocks F as in stopped-threads, with a handler for SIGINT that records which thread ran it (main, W1
 *                      or W2, by a tag each thread sets for itself as it starts); F's main thread blocks SIGINT,
 *                      W1 and W2 do not. TIOCSIG SIGINT; 0.3 s later the thread that ran it.
 *   signal-none-block  the same, no thread blocking SIGINT.
 * In stopped-threads and the signal cases F tells O it is ready once its handler, its threads and its mask are set,
 * and O waits for that. In leader-main-exits on Darwin, libproc's record of L is given too (proc_pidinfo:
 * PROC_PIDTBSDINFO's pbi_status, PROC_PIDTASKINFO's pti_threadnum). A pthread_create that fails is given as a result.
 * A "read" of the master is one read of up to 64 bytes; "poll" is poll with a zero timeout for POLLIN.
 * usage: threads [RUNS] [case ...] */
#if defined(__linux__)
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <sys/proc_info.h>
#endif

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

static char line[16384];
static int rep[2];                      /* children's reports to O */

static const char *en(int e)
{
	static char buf[32];
	switch (e) {
	case EIO: return "EIO";
	case EAGAIN: return "EAGAIN";
	case EINTR: return "EINTR";
	case EPERM: return "EPERM";
	case ESRCH: return "ESRCH";
	case EBADF: return "EBADF";
	case ENXIO: return "ENXIO";
	case ECHILD: return "ECHILD";
	case EINVAL: return "EINVAL";
	case ENOTTY: return "ENOTTY";
	default: snprintf(buf, sizeof buf, "errno %d", e); return buf;
	}
}

static void item(const char *fmt, ...)
{
	char buf[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	if (line[0]) strncat(line, "; ", sizeof line - strlen(line) - 1);
	strncat(line, buf, sizeof line - strlen(line) - 1);
}

static void msleep(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
		;
}

static void say(const char *s)            /* a child's report: async-signal-safe */
{
	ssize_t r = write(rep[1], s, strlen(s));
	(void)r;
}

static char store[8192];                 /* report lines read and not yet taken */

/* Adds to the store what comes on the report pipe within ms milliseconds (until 50 ms pass with nothing more). */
static void pull(long ms)
{
	struct pollfd p = { rep[0], POLLIN, 0 };
	while (poll(&p, 1, (int)ms) > 0) {
		size_t have = strlen(store);
		if (have >= sizeof store - 1) break;
		ssize_t r = read(rep[0], store + have, sizeof store - 1 - have);
		if (r <= 0) break;
		store[have + (size_t)r] = 0;
		ms = 50;
	}
}

/* Every whole line in the store after pulling for ms milliseconds, joined with ", "; "nothing" if none. */
static void reports(char *out, size_t n, long ms)
{
	pull(ms);
	out[0] = 0;
	char *s = store, *nl;
	while ((nl = strchr(s, '\n'))) {
		*nl = 0;
		if (out[0]) strncat(out, ", ", n - strlen(out) - 1);
		strncat(out, s, n - strlen(out) - 1);
		s = nl + 1;
	}
	memmove(store, s, strlen(s) + 1);
	if (!out[0]) snprintf(out, n, "nothing");
}

/* The first whole line in the store that begins with prefix, waiting up to ms milliseconds for it; the line is taken
 * out of the store and the rest of it put in out. Lines before it stay. */
static int wait_for(const char *prefix, char *out, size_t n, long ms)
{
	for (long left = ms; ; left -= 50) {
		char *s = store, *nl;
		while ((nl = strchr(s, '\n'))) {
			if (strncmp(s, prefix, strlen(prefix)) == 0) {
				*nl = 0;
				snprintf(out, n, "%s", s + strlen(prefix));
				memmove(s, nl + 1, strlen(nl + 1) + 1);
				return 1;
			}
			s = nl + 1;
		}
		if (left <= 0) return 0;
		pull(50);
	}
}

/* ps's state for pid, without the marks of a raised or lowered priority. /bin/ps is run directly (no shell: the
 * initramfs of a kernel booted in QEMU has none). "gone" where ps printed nothing and the process is not there
 * (kill(pid, 0): ESRCH). Where ps printed nothing, or failed, for a process that is there: what it printed and its exit
 * status, and on Linux the state in /proc/PID/stat. */
static const char *ps_state(pid_t pid)
{
	static char buf[400];
	char out[200] = "", num[32];
	int fds[2], st = -1;
	snprintf(num, sizeof num, "%ld", (long)pid);
	if (pipe(fds) == 0) {
		pid_t c = fork();
		if (c == 0) {
			dup2(fds[1], 1);
			dup2(fds[1], 2);
			close(fds[0]);
			close(fds[1]);
			execl("/bin/ps", "ps", "-o", "stat=", "-p", num, (char *)NULL);
			_exit(127);
		}
		close(fds[1]);
		size_t n = 0;
		ssize_t r;
		char chunk[200];
		while ((r = read(fds[0], chunk, sizeof chunk)) > 0)
			for (ssize_t i = 0; i < r && n + 1 < sizeof out; i++) out[n++] = chunk[i] == '\n' ? ' ' : chunk[i];
		out[n] = 0;
		while (n && out[n - 1] == ' ') out[--n] = 0;
		close(fds[0]);
		if (c > 0)
			while (waitpid(c, &st, 0) < 0 && errno == EINTR) {}
	}
	int ok = st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
	if (ok && out[0] && !strchr(out, ':')) {
		char *w = buf;
		for (char *r = out; *r && *r != '/'; r++)
			if (*r != '<' && *r != 'N' && *r != ' ') *w++ = *r;
		*w = 0;
		if (buf[0]) return buf;
	}
	if (kill(pid, 0) != 0 && errno == ESRCH && !out[0]) return "gone";
	int len = snprintf(buf, sizeof buf, "ps printed %s%s%s (exit status %d), the process being there", out[0] ? "\"" : "nothing",
	                   out, out[0] ? "\"" : "", st != -1 && WIFEXITED(st) ? WEXITSTATUS(st) : -1);
#ifdef __linux__
	char path[64], stat[512];
	snprintf(path, sizeof path, "/proc/%ld/stat", (long)pid);
	FILE *s = fopen(path, "r");
	if (s && fgets(stat, sizeof stat, s)) {
		char *close_paren = strrchr(stat, ')');
		if (close_paren && close_paren[1] == ' ' && close_paren[2])
			snprintf(buf + len, sizeof buf - len, "; the state in /proc/PID/stat: %c", close_paren[2]);
	}
	if (s) fclose(s);
#else
	(void)len;
#endif
	return buf;
}

static const char *status_text(int st)
{
	static char buf[64];
	if (WIFEXITED(st)) snprintf(buf, sizeof buf, "exited %d", WEXITSTATUS(st));
	else if (WIFSIGNALED(st)) snprintf(buf, sizeof buf, "killed by signal %d", WTERMSIG(st));
	else if (WIFSTOPPED(st)) snprintf(buf, sizeof buf, "stopped by signal %d", WSTOPSIG(st));
#ifdef WIFCONTINUED
	else if (WIFCONTINUED(st)) snprintf(buf, sizeof buf, "continued");
#endif
	else snprintf(buf, sizeof buf, "status 0x%x", st);
	return buf;
}

/* L's wait status, waiting up to ms milliseconds; then SIGKILL. */
static const char *reap(pid_t pid, long ms)
{
	static char buf[96];
	int st;
	for (long t = 0; t < ms; t += 5) {
		pid_t r = waitpid(pid, &st, WNOHANG);
		if (r == pid) { snprintf(buf, sizeof buf, "%s", status_text(st)); return buf; }
		if (r < 0) { snprintf(buf, sizeof buf, "%s", en(errno)); return buf; }
		msleep(5);
	}
	kill(pid, SIGKILL);
	waitpid(pid, &st, 0);
	snprintf(buf, sizeof buf, "not ended after %ld ms; killed by the probe", ms);
	return buf;
}

static void look(int m, const char *when)
{
	struct pollfd p = { m, POLLIN, 0 };
	int r = poll(&p, 1, 0);
	char ev[64] = "";
	if (r > 0) {
		if (p.revents & POLLIN) strcat(ev, "POLLIN|");
		if (p.revents & POLLHUP) strcat(ev, "POLLHUP|");
		if (p.revents & POLLERR) strcat(ev, "POLLERR|");
		if (ev[0]) ev[strlen(ev) - 1] = 0;
	}
	item("the master's poll %s: %s", when, r < 0 ? en(errno) : r == 0 ? "nothing" : ev[0] ? ev : "other bits");
	char buf[64];
	ssize_t n = read(m, buf, sizeof buf);
	if (n > 0) item("the master's read %s: %zd bytes", when, n);
	else if (n == 0) item("the master's read %s: end of file (0 bytes)", when);
	else item("the master's read %s: %s", when, en(errno));
}

static int open_master(char *name, size_t n)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) < 0 || unlockpt(m) < 0) return -1;
	snprintf(name, n, "%s", ptsname(m));
	fcntl(m, F_SETFL, fcntl(m, F_GETFL) | O_NONBLOCK);
	return m;
}

static int take_terminal(const char *name)
{
	setsid();
	int s = open(name, O_RDWR | O_NOCTTY);
	if (s >= 0) ioctl(s, TIOCSCTTY, 0);
	return s;
}

static int tiocsig(int m, int sig)
{
#ifdef __OpenBSD__
	return ioctl(m, TIOCSIG, &sig);
#else
	return ioctl(m, TIOCSIG, sig);
#endif
}

#ifdef __APPLE__
/* libproc's record of a process: its status as PROC_PIDTBSDINFO gives it, and its threads as PROC_PIDTASKINFO counts them */
static const char *libproc_text(pid_t pid)
{
	static char buf[200];
	static const char *names[] = { "0", "SIDL", "SRUN", "SSLEEP", "SSTOP", "SZOMB" };
	struct proc_bsdinfo bi;
	struct proc_taskinfo ti;
	int n = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, sizeof bi);
	int e = errno;
	char a[80], b[80];
	if (n == (int)sizeof bi) snprintf(a, sizeof a, "pbi_status %s", bi.pbi_status < 6 ? names[bi.pbi_status] : "out of range");
	else snprintf(a, sizeof a, "PROC_PIDTBSDINFO gave %d bytes (%s)", n, n <= 0 ? en(e) : "short");
	n = proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof ti);
	e = errno;
	if (n == (int)sizeof ti) snprintf(b, sizeof b, "pti_threadnum %d", ti.pti_threadnum);
	else snprintf(b, sizeof b, "PROC_PIDTASKINFO gave %d bytes (%s)", n, n <= 0 ? en(e) : "short");
	snprintf(buf, sizeof buf, "%s, %s", a, b);
	return buf;
}
#endif

/* ---- leader-main-exits */

static int go_t[2];

static void on_hup_d(int n) { (void)n; say("D SIGHUP\n"); }
static void on_hup_l(int n) { (void)n; say("L SIGHUP\n"); }

static void *t_waits(void *a)
{
	char c;
	(void)a;
	ssize_t r = read(go_t[0], &c, 1);
	(void)r;
	return NULL;                            /* the process's last thread: the process ends, status 0 */
}

static void leader_main_exits(int m, const char *name)
{
	pipe(go_t);
	pid_t l = fork();
	if (l == 0) {
		close(m);
		close(go_t[1]);
		int s = take_terminal(name);
		pid_t d = fork();
		if (d == 0) {
			signal(SIGHUP, on_hup_d);           /* D stays in L's group, the foreground group */
			char b[32];
			snprintf(b, sizeof b, "D %ld\n", (long)getpid());
			say(b);
			for (;;) pause();
		}
		(void)s;
		pthread_t t;
		int e = pthread_create(&t, NULL, t_waits, NULL);
		if (e) {
			char b[64];
			snprintf(b, sizeof b, "L ready, but pthread_create gave %s\n", en(e));
			say(b);
			_exit(1);
		}
		say("L ready\n");
		pthread_exit(NULL);
	}
	close(go_t[0]);
	char got[256], dpid[32];
	if (!wait_for("D ", dpid, sizeof dpid, 5000) || !wait_for("L ready", got, sizeof got, 5000)) {
		item("the processes did not get ready");
		kill(l, SIGKILL);
		reap(l, 2000);
		close(go_t[1]);
		return;
	}
	pid_t d = (pid_t)atol(dpid);
	if (got[0]) {                             /* pthread_create failed: L said so and exited */
		item("L's thread: %s", got + 2);
		item("L's wait status: %s", reap(l, 3000));
		close(go_t[1]);
		kill(d, SIGKILL);
		return;
	}
	msleep(300);
	item("ps for L 0.3 s after its main thread's pthread_exit: %s", ps_state(l));
#ifdef __APPLE__
	item("libproc's record of L then: %s", libproc_text(l));
#endif
	int st;
	pid_t w = waitpid(l, &st, WNOHANG);
	item("waitpid(L, WNOHANG) then: %s", w == 0 ? "nothing to report" : w < 0 ? en(errno) : status_text(st));
	item("kill(L, 0) then: %s", kill(l, 0) == 0 ? "0" : en(errno));
	pid_t sid = tcgetsid(m);
	item("tcgetsid on the master then: %s", sid == l ? "L's number" : sid < 0 ? en(errno) : "another number");
	look(m, "then");
	reports(got, sizeof got, 100);
	item("what D recorded by then: %s", got);
	if (w == l) {
		close(go_t[1]);
		kill(d, SIGKILL);
		return;
	}
	ssize_t r = write(go_t[1], "x", 1);
	(void)r;
	msleep(300);
	item("L's wait status after T's end: %s", reap(l, 3000));
	look(m, "0.3 s after T's end");
	reports(got, sizeof got, 100);
	item("what D recorded by then: %s", got);
	close(go_t[1]);
	kill(d, SIGKILL);
}

/* ---- readers-hangup */

static int slave_fd;

static void *reader(void *a)
{
	char buf[64], out[96];
	ssize_t n = read(slave_fd, buf, sizeof buf);
	if (n > 0) snprintf(out, sizeof out, "%s's read: %zd bytes\n", (char *)a, n);
	else if (n == 0) snprintf(out, sizeof out, "%s's read: end of file (0 bytes)\n", (char *)a);
	else snprintf(out, sizeof out, "%s's read: %s\n", (char *)a, en(errno));
	say(out);
	return NULL;
}

static void readers_hangup(int *mp, const char *name)
{
	int m = *mp;
	pid_t l = fork();
	if (l == 0) {
		close(m);
		signal(SIGHUP, on_hup_l);
		slave_fd = take_terminal(name);
		pthread_t r1, r2;
		pthread_create(&r1, NULL, reader, "R1");
		pthread_create(&r2, NULL, reader, "R2");
		say("L ready\n");
		pthread_join(r1, NULL);
		pthread_join(r2, NULL);
		for (;;) pause();
	}
	char got[512];
	if (!wait_for("L ready", got, sizeof got, 5000)) {
		item("L did not get ready");
		kill(l, SIGKILL);
		reap(l, 2000);
		return;
	}
	msleep(200);
	item("ps for L with R1 and R2 in read: %s", ps_state(l));
	item("the master's close: %s", close(m) == 0 ? "succeeds" : en(errno));
	*mp = -1;
	reports(got, sizeof got, 500);
	item("in the 0.5 s after it: %s", got);
	kill(l, SIGKILL);
	reap(l, 2000);
}

/* ---- stopped-threads, signal-* */

static volatile long *counts;           /* shared with O: F's main thread, W1, W2 */
static __thread int tag;                /* each thread's own: 0 main, 1 W1, 2 W2 */

static void *counter(void *a)
{
	long i = (long)a;
	tag = (int)i;
	for (;;) {
		counts[i]++;
		msleep(1);
	}
	return NULL;
}

static void on_int(int n)
{
	(void)n;
	say(tag == 1 ? "SIGINT ran in W1\n" : tag == 2 ? "SIGINT ran in W2\n" : "SIGINT ran in the main thread\n");
}

/* L leads the session; F, its child, leads a group of its own, the foreground group. mode 0: counters; 1: main
 * blocks SIGINT; 2: no thread blocks it. */
static pid_t start_f(int m, const char *name, int mode, pid_t *fp)
{
	pid_t l = fork();
	if (l == 0) {
		close(m);
		int s = take_terminal(name);
		pid_t f = fork();
		if (f == 0) {
			setpgid(0, 0);
			signal(SIGTSTP, SIG_DFL);           /* whatever the harness's own disposition was */
			signal(SIGCONT, SIG_DFL);
			tag = 0;
			if (mode) {
				struct sigaction sa;
				memset(&sa, 0, sizeof sa);
				sa.sa_handler = on_int;
				sigaction(SIGINT, &sa, NULL);
			}
			pthread_t w1, w2;
			int e1 = pthread_create(&w1, NULL, counter, (void *)1L);
			int e2 = pthread_create(&w2, NULL, counter, (void *)2L);
			if (mode == 1) {
				sigset_t set;
				sigemptyset(&set);
				sigaddset(&set, SIGINT);
				pthread_sigmask(SIG_BLOCK, &set, NULL);
			}
			char rb[96];
			if (e1 || e2) snprintf(rb, sizeof rb, "ready F, but pthread_create gave %s and %s\n", e1 ? en(e1) : "0", e2 ? en(e2) : "0");
			else snprintf(rb, sizeof rb, "ready F\n");
			say(rb);
			for (;;) {
				counts[0]++;
				msleep(1);
			}
		}
		setpgid(f, f);
		tcsetpgrp(s, f);
		char b[48];
		snprintf(b, sizeof b, "F %ld\n", (long)f);
		say(b);
		for (;;) {
			int st;
			pid_t r = waitpid(f, &st, WUNTRACED
#ifdef WCONTINUED
			                  | WCONTINUED
#endif
			);
			if (r < 0 && errno == EINTR) continue;
			if (r < 0) _exit(0);
			snprintf(b, sizeof b, "L's wait: %s\n", status_text(st));
			say(b);
			if (WIFEXITED(st) || WIFSIGNALED(st)) _exit(0);
		}
	}
	char got[64], ready[96];
	if (!wait_for("F ", got, sizeof got, 5000)) return -l;
	*fp = (pid_t)atol(got);
	if (!wait_for("ready F", ready, sizeof ready, 5000)) { item("F did not say it was ready"); return -l; }
	if (ready[0]) item("F's threads: %s", ready + 2);
	return l;
}

static void moved(const char *when)
{
	long a[3], b[3];
	for (int i = 0; i < 3; i++) a[i] = counts[i];
	msleep(300);
	for (int i = 0; i < 3; i++) b[i] = counts[i];
	item("the counters in the 0.3 s %s: main %s, W1 %s, W2 %s", when, b[0] != a[0] ? "moved" : "still", b[1] != a[1] ? "moved" : "still",
	     b[2] != a[2] ? "moved" : "still");
}

static void stopped_threads(int m, const char *name)
{
	pid_t f = 0, l = start_f(m, name, 0, &f);
	if (l < 0) {
		item("F did not get ready");
		kill(-l, SIGKILL);
		reap(-l, 2000);
		return;
	}
	msleep(100);
	moved("before");
	item("TIOCSIG SIGTSTP: %s", tiocsig(m, SIGTSTP) == 0 ? "ok" : en(errno));
	msleep(100);
	moved("after it");
	item("ps for F then: %s", ps_state(f));
	item("kill(F's group, SIGCONT): %s", kill(-f, SIGCONT) == 0 ? "ok" : en(errno));
	msleep(100);
	moved("after that");
	char got[256];
	reports(got, sizeof got, 300);
	item("what L's waitpid gave: %s", got);
	kill(f, SIGKILL);
	kill(l, SIGKILL);
	reap(l, 2000);
}

static void signal_thread(int m, const char *name, int mode)
{
	pid_t f = 0, l = start_f(m, name, mode, &f);
	if (l < 0) {
		item("F did not get ready");
		kill(-l, SIGKILL);
		reap(-l, 2000);
		return;
	}
	msleep(200);
	item("TIOCSIG SIGINT: %s", tiocsig(m, SIGINT) == 0 ? "ok" : en(errno));
	char got[256];
	reports(got, sizeof got, 300);
	item("then: %s", got);
	kill(f, SIGKILL);
	kill(l, SIGKILL);
	reap(l, 2000);
}

static const char *CASES[] = { "leader-main-exits", "readers-hangup", "stopped-threads", "signal-main-blocks", "signal-none-block" };

int main(int argc, char **argv)
{
	int runs = argc > 1 ? atoi(argv[1]) : 1;
	struct utsname u;
	uname(&u);
	printf("== threads %s %s %s\n", u.sysname, u.release, u.machine);
	fflush(stdout);
	signal(SIGPIPE, SIG_IGN);
	counts = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	for (size_t c = 0; c < sizeof CASES / sizeof *CASES; c++) {
		int wanted = argc <= 2;
		for (int a = 2; a < argc; a++)
			if (strcmp(argv[a], CASES[c]) == 0) wanted = 1;
		if (!wanted) continue;
		for (int n = 1; n <= runs; n++) {
			char name[128];
			line[0] = 0;
			pipe(rep);
			store[0] = 0;
			int m = open_master(name, sizeof name);
			if (m < 0) item("not run here: posix_openpt, grantpt or unlockpt: %s", en(errno));
			else if (c == 0) leader_main_exits(m, name);
			else if (c == 1) readers_hangup(&m, name);
			else if (c == 2) stopped_threads(m, name);
			else signal_thread(m, name, c == 3 ? 1 : 2);
			if (m >= 0) close(m);
			close(rep[0]);
			close(rep[1]);
			memset((void *)counts, 0, 3 * sizeof(long));
			printf("%s run %d: %s\n", CASES[c], n, line);
			fflush(stdout);
		}
	}
	return 0;
}
