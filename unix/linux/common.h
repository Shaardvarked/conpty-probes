/* Shared pieces of the Linux C probes. Every process of a probe writes short records, "<microseconds> <role>
 * <text>", to one pipe; the owner (the top process) reads them back and prints one line for the case:
 * "case run N: item; item; ...", an item being "what: result". Handlers write a record for each signal as they
 * run, so a signal is counted once for each run of its handler; two signals of one kind that are pending
 * together reach a process as one. */
#define _GNU_SOURCE
#pragma GCC diagnostic ignored "-Wunused-function"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int rep_w = -1;          /* the records' pipe, write end */
static int rep_r = -1;          /* its read end (owner only) */
static const char *role = "O";
static struct timespec t0;

static long now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (t.tv_sec - t0.tv_sec) * 1000000L + (t.tv_nsec - t0.tv_nsec) / 1000;
}

static int fmt_int(char *p, long v)
{
	char tmp[24];
	int n = 0, len = 0;
	if (v < 0) { p[len++] = '-'; v = -v; }
	do { tmp[n++] = '0' + (v % 10); v /= 10; } while (v);
	while (n) p[len++] = tmp[--n];
	return len;
}

/* async-signal-safe record */
static void rec(const char *what)
{
	char buf[256];
	int len = 0, e = errno;
	len += fmt_int(buf + len, now_us());
	buf[len++] = ' ';
	size_t rl = strlen(role); memcpy(buf + len, role, rl); len += rl;
	buf[len++] = ' ';
	size_t wl = strlen(what);
	if (wl > 200) wl = 200;
	memcpy(buf + len, what, wl); len += wl;
	buf[len++] = '\n';
	if (rep_w >= 0) { ssize_t r = write(rep_w, buf, len); (void)r; }
	errno = e;
}

static void recf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void recf(const char *fmt, ...)
{
	char b[220];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	rec(b);
}

static volatile sig_atomic_t got_usr1, got_term;
static void h_hup(int s) { (void)s; rec("sig SIGHUP"); }
static void h_cont(int s) { (void)s; rec("sig SIGCONT"); }
static void h_usr1(int s) { (void)s; got_usr1 = 1; }
static void h_usr2(int s) { (void)s; rec("sig SIGUSR2"); }
static void h_term(int s) { (void)s; got_term = 1; }

static void set_handler(int sig, void (*fn)(int))
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = fn;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;
	sigaction(sig, &sa, NULL);
}

/* Waits for the flag that the handler of sig sets, with sig blocked except while waiting, so that a signal
 * arriving between the test and the wait is not lost. Other signals' handlers run meanwhile. */
static void wait_flag(int sig, volatile sig_atomic_t *flag)
{
	sigset_t m, old;
	sigemptyset(&m);
	sigaddset(&m, sig);
	sigprocmask(SIG_BLOCK, &m, &old);
	while (!*flag) sigsuspend(&old);
	*flag = 0;
	sigprocmask(SIG_SETMASK, &old, NULL);
}

static void idle(void) { for (;;) pause(); }

static const char *en(int e)
{
	static char b[4][24];
	static int k;
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 32))
	const char *n = strerrorname_np(e);
	if (n) return n;
#else                                   /* musl and older glibc: the names these probes meet */
	static const struct { int e; const char *n; } t[] = { { EPERM, "EPERM" }, { ENOENT, "ENOENT" }, { ESRCH, "ESRCH" },
		{ EINTR, "EINTR" }, { EIO, "EIO" }, { ENXIO, "ENXIO" }, { EBADF, "EBADF" }, { ECHILD, "ECHILD" }, { EAGAIN, "EAGAIN" },
		{ ENOMEM, "ENOMEM" }, { EACCES, "EACCES" }, { EFAULT, "EFAULT" }, { EBUSY, "EBUSY" }, { EEXIST, "EEXIST" },
		{ ENODEV, "ENODEV" }, { EINVAL, "EINVAL" }, { ENOTTY, "ENOTTY" }, { EPIPE, "EPIPE" }, { ENOSYS, "ENOSYS" },
		{ EOPNOTSUPP, "EOPNOTSUPP" }, { EPROTONOSUPPORT, "EPROTONOSUPPORT" }, { ECONNREFUSED, "ECONNREFUSED" } };
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
		if (t[i].e == e) return t[i].n;
#endif
	k = (k + 1) & 3;
	snprintf(b[k], sizeof b[k], "errno %d", e);
	return b[k];
}

/* a call's result in words: "0" (or the value) when it did not fail, else the errno's name */
static const char *res(long v)
{
	static char b[4][24];
	static int k;
	if (v < 0) return en(errno);
	k = (k + 1) & 3;
	snprintf(b[k], sizeof b[k], "%ld", v);
	return b[k];
}

static const char *poll_names(int ev)
{
	static char b[96];
	static const struct { int bit; const char *n; } t[] = { { POLLIN, "POLLIN" }, { POLLPRI, "POLLPRI" }, { POLLOUT, "POLLOUT" },
		{ POLLERR, "POLLERR" }, { POLLHUP, "POLLHUP" }, { POLLNVAL, "POLLNVAL" } };
	b[0] = 0;
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
		if (ev & t[i].bit) { if (b[0]) strcat(b, "|"); strcat(b, t[i].n); }
	return b[0] ? b : "nothing";
}

/* ---- the owner's side ---- */

struct record { long us; char role[4]; char what[208]; };
static struct record recs[2048];
static int nrecs;
static char acc[32768];
static size_t accn;

static void parse_acc(void)
{
	char *nl;
	while ((nl = memchr(acc, '\n', accn))) {
		size_t l = nl - acc;
		if (nrecs < (int)(sizeof recs / sizeof recs[0])) {
			struct record *r = &recs[nrecs];
			char *sp1 = memchr(acc, ' ', l), *sp2 = sp1 ? memchr(sp1 + 1, ' ', l - (sp1 + 1 - acc)) : NULL;
			if (sp1 && sp2) {
				size_t rl = sp2 - sp1 - 1, wl = l - (sp2 + 1 - acc);
				r->us = atol(acc);
				if (rl > 3) rl = 3;
				memcpy(r->role, sp1 + 1, rl); r->role[rl] = 0;
				if (wl > sizeof r->what - 1) wl = sizeof r->what - 1;
				memcpy(r->what, sp2 + 1, wl); r->what[wl] = 0;
				nrecs++;
			}
		}
		memmove(acc, nl + 1, accn - l - 1);
		accn -= l + 1;
	}
}

/* reads the records' pipe for ms milliseconds (0: what is there now) */
static void pump(int ms)
{
	long end = now_us() + ms * 1000L;
	for (;;) {
		long left = (end - now_us()) / 1000;
		if (left < 0) left = 0;
		struct pollfd p = { .fd = rep_r, .events = POLLIN };
		if (poll(&p, 1, (int)left) > 0) {
			ssize_t n = read(rep_r, acc + accn, sizeof acc - accn);
			if (n > 0) { accn += n; parse_acc(); }
		} else if (left == 0) break;
		if (now_us() >= end) {
			struct pollfd q = { .fd = rep_r, .events = POLLIN };
			if (poll(&q, 1, 0) <= 0) break;
		}
	}
}

/* the text after prefix of role's first record at or after since that starts with prefix; waits up to ms for it */
static const char *said(const char *who, const char *prefix, long since, int ms)
{
	long end = now_us() + ms * 1000L;
	for (;;) {
		pump(0);
		for (int i = 0; i < nrecs; i++)
			if (recs[i].us >= since && !strcmp(recs[i].role, who) && !strncmp(recs[i].what, prefix, strlen(prefix)))
				return recs[i].what + strlen(prefix);
		if (now_us() >= end) return NULL;
		pump(10);
	}
}

static const char *or_none(const char *s) { return s ? s : "no answer"; }

/* "SIGHUP once, SIGCONT once" or "no signal": the handlers of role that ran from `from` to `to` */
static const char *sigs(const char *who, long from, long to)
{
	static char b[8][96];
	static int k;
	static const char *names[] = { "SIGHUP", "SIGCONT", "SIGUSR2" };
	char *o = b[k = (k + 1) & 7];
	o[0] = 0;
	pump(0);
	for (size_t s = 0; s < sizeof names / sizeof names[0]; s++) {
		int n = 0;
		for (int i = 0; i < nrecs; i++)
			if (recs[i].us >= from && recs[i].us < to && !strcmp(recs[i].role, who) && !strncmp(recs[i].what, "sig ", 4) && !strcmp(recs[i].what + 4, names[s]))
				n++;
		if (n) {
			char one[40];
			if (n == 1) snprintf(one, sizeof one, "%s once", names[s]);
			else if (n == 2) snprintf(one, sizeof one, "%s twice", names[s]);
			else snprintf(one, sizeof one, "%s %d times", names[s], n);
			if (o[0]) strcat(o, ", ");
			strcat(o, one);
		}
	}
	return o[0] ? o : "no signal";
}

static char line[32768];
static size_t linen;

static void item(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void item(const char *fmt, ...)
{
	va_list ap;
	if (linen && linen < sizeof line - 3) { memcpy(line + linen, "; ", 2); linen += 2; }
	va_start(ap, fmt);
	int n = vsnprintf(line + linen, sizeof line - linen, fmt, ap);
	va_end(ap);
	if (n > 0) linen += (size_t)n < sizeof line - linen ? (size_t)n : sizeof line - linen - 1;
}

static void finish(const char *name, const char *run)
{
	printf("%s run %s: %s\n", name, run, line);
	fflush(stdout);
}

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };
	while (nanosleep(&ts, &ts) && errno == EINTR) ;
}

/* a process as /proc shows it: "stopped, pending SIGHUP", "sleeping, nothing pending", or "gone" */
static const char *proc_text(pid_t pid)
{
	static char b[4][120];
	static int k;
	char path[64], ln[256], state[40] = "?";
	unsigned long long pend = 0;
	char *o = b[k = (k + 1) & 3];
	snprintf(path, sizeof path, "/proc/%d/status", pid);
	FILE *f = fopen(path, "re");
	if (!f) return "gone";
	while (fgets(ln, sizeof ln, f)) {
		if (!strncmp(ln, "State:", 6)) {
			char *a = strchr(ln, '('), *z = a ? strchr(a, ')') : NULL;
			if (a && z) { *z = 0; snprintf(state, sizeof state, "%s", a + 1); }
		} else if (!strncmp(ln, "SigPnd:", 7) || !strncmp(ln, "ShdPnd:", 7))
			pend |= strtoull(ln + 7, NULL, 16);
	}
	fclose(f);
	snprintf(o, sizeof b[0], "%s, ", state);
	if (!pend) strcat(o, "nothing pending");
	else {
		strcat(o, "pending");
		for (int s = 1; s <= 64; s++)
			if (pend >> (s - 1) & 1) {
				char one[24];
				if (s == SIGHUP) snprintf(one, sizeof one, " SIGHUP");
				else if (s == SIGCONT) snprintf(one, sizeof one, " SIGCONT");
				else snprintf(one, sizeof one, " signal %d", s);
				strcat(o, one);
			}
	}
	return o;
}

static const char *status_text(int st)
{
	static char b[4][64];
	static int k;
	char *o = b[k = (k + 1) & 3];
	if (WIFEXITED(st)) snprintf(o, sizeof b[0], "exited %d", WEXITSTATUS(st));
	else if (WIFSIGNALED(st)) snprintf(o, sizeof b[0], "killed by %s", WTERMSIG(st) == SIGHUP ? "SIGHUP" : WTERMSIG(st) == SIGKILL ? "SIGKILL" : strsignal(WTERMSIG(st)));
	else snprintf(o, sizeof b[0], "status 0x%x", st);
	return o;
}

/* the owner's own child: its wait status in words, waiting up to ms; "not ended" when it has not */
static const char *reap_text(pid_t pid, int ms)
{
	long end = now_us() + ms * 1000L;
	for (;;) {
		int st;
		pid_t w = waitpid(pid, &st, WNOHANG);
		if (w == pid) return status_text(st);
		if (w < 0) return "not a child of the owner";
		if (now_us() >= end) return "not ended";
		msleep(2);
	}
}

static volatile pid_t kill_list[16];
static volatile int nkill;
static void track(pid_t p) { if (p > 1 && nkill < 16) kill_list[nkill++] = p; }
static void untrack(pid_t p) { for (int i = 0; i < nkill; i++) if (kill_list[i] == p) kill_list[i] = 0; }

static void h_alarm(int s)
{
	(void)s;
	for (int i = 0; i < nkill; i++) if (kill_list[i] > 1) kill(kill_list[i], SIGKILL);
	static const char msg[] = "FAILSAFE: the probe's alarm fired and the processes it tracked were killed\n";
	ssize_t r = write(1, msg, sizeof msg - 1); (void)r;
	_exit(3);
}

static void owner_init(void)
{
	int p[2];
	setvbuf(stdout, NULL, _IOLBF, 0);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	if (prctl(PR_SET_CHILD_SUBREAPER, 1) != 0) { perror("subreaper"); exit(2); }
	if (setpgid(0, 0) != 0) { perror("setpgid owner"); }
	if (pipe2(p, O_CLOEXEC) != 0) { perror("pipe"); exit(2); }
	rep_r = p[0]; rep_w = p[1];
	set_handler(SIGALRM, h_alarm);
	alarm(30); /* failsafe; alarms are not inherited across fork */
}

/* the owner: SIGKILL each listed process that has not been reaped, then reap every descendant */
static void cleanup(pid_t *pids, int n)
{
	for (int i = 0; i < n; i++)
		if (pids[i] > 1) kill(pids[i], SIGKILL);
	for (int tries = 0; tries < 300; tries++) {
		int st;
		pid_t w = waitpid(-1, &st, WNOHANG);
		if (w < 0 && errno == ECHILD) { nkill = 0; return; }
		if (w > 0) untrack(w);
		if (w <= 0) msleep(10);
	}
	item("the owner's cleanup: children not all reaped");
}
