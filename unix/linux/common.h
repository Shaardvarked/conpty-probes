/* Shared helpers for the Linux probes. Small, async-signal-safe logging
 * through one pipe that the owner (top process) reads and prints. */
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

static int rep_w = -1;          /* report pipe, write end */
static int rep_r = -1;          /* report pipe, read end (owner only) */
static const char *role = "O";  /* O owner, L leader, M member, F fg job, J stopped job, H holder */
static struct timespec t0;

static int fmt_int(char *p, long v)
{
	char tmp[24];
	int n = 0, len = 0;
	if (v < 0) { p[len++] = '-'; v = -v; }
	do { tmp[n++] = '0' + (v % 10); v /= 10; } while (v);
	while (n) p[len++] = tmp[--n];
	return len;
}

/* async-signal-safe record: "t=<ms> <role> <pid> <what>\n" */
static void rec(const char *what)
{
	char buf[256];
	int len = 0, e = errno;
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	long ms = (t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000;
	memcpy(buf + len, "t=", 2); len += 2;
	len += fmt_int(buf + len, ms);
	buf[len++] = ' ';
	size_t rl = strlen(role); memcpy(buf + len, role, rl); len += rl;
	buf[len++] = ' ';
	len += fmt_int(buf + len, getpid());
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
static void h_hup(int s) { (void)s; rec("got SIGHUP"); }
static void h_cont(int s) { (void)s; rec("got SIGCONT"); }
static void h_usr1(int s) { (void)s; got_usr1 = 1; }
static void h_usr2(int s) { (void)s; rec("got SIGUSR2"); }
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

/* owner: what wait_for has read and not yet printed */
static char acc[8192];
static size_t accn = 0;

/* owner: drain the report pipe for ms milliseconds, printing each line */
static void drain(int ms)
{
	struct timespec end, now;
	if (accn) { fwrite(acc, 1, accn, stdout); fflush(stdout); accn = 0; }
	clock_gettime(CLOCK_MONOTONIC, &end);
	end.tv_sec += ms / 1000;
	end.tv_nsec += (long)(ms % 1000) * 1000000;
	if (end.tv_nsec >= 1000000000) { end.tv_sec++; end.tv_nsec -= 1000000000; }
	for (;;) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		long left = (end.tv_sec - now.tv_sec) * 1000 + (end.tv_nsec - now.tv_nsec) / 1000000;
		if (left <= 0) break;
		struct pollfd p = { .fd = rep_r, .events = POLLIN };
		int r = poll(&p, 1, (int)left);
		if (r > 0) {
			char buf[4096];
			ssize_t n = read(rep_r, buf, sizeof buf);
			if (n > 0) { fwrite(buf, 1, n, stdout); fflush(stdout); }
		}
	}
}

/* owner: wait until a line containing needle arrives (or ms passes); prints lines; returns 1 if seen */
static char lastline[512];
static int wait_for(const char *needle, int ms)
{
	struct timespec start, now;
	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		/* scan accumulated complete lines */
		char *nl;
		while ((nl = memchr(acc, '\n', accn))) {
			size_t l = nl - acc + 1;
			fwrite(acc, 1, l, stdout); fflush(stdout);
			int hit = 0;
			if (l < sizeof lastline) { memcpy(lastline, acc, l); lastline[l] = 0; if (strstr(lastline, needle)) hit = 1; }
			memmove(acc, acc + l, accn - l); accn -= l;
			if (hit) return 1;
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		long el = (now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000;
		if (el >= ms) return 0;
		struct pollfd p = { .fd = rep_r, .events = POLLIN };
		if (poll(&p, 1, (int)(ms - el)) > 0) {
			ssize_t n = read(rep_r, acc + accn, sizeof acc - accn);
			if (n > 0) accn += n;
		}
	}
}

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };
	while (nanosleep(&ts, &ts) && errno == EINTR) ;
}

/* owner: print State/SigPnd/ShdPnd of a pid from /proc */
static void proc_state(const char *label, pid_t pid)
{
	char path[64], line[256];
	snprintf(path, sizeof path, "/proc/%d/status", pid);
	FILE *f = fopen(path, "r");
	if (!f) { printf("   [%s pid %d] /proc status: %s\n", label, pid, strerror(errno)); return; }
	printf("   [%s pid %d]", label, pid);
	while (fgets(line, sizeof line, f)) {
		if (!strncmp(line, "State:", 6) || !strncmp(line, "SigPnd:", 7) || !strncmp(line, "ShdPnd:", 7) ||
		    !strncmp(line, "PPid:", 5) || !strncmp(line, "NSpgid:", 7) || !strncmp(line, "NSsid:", 6)) {
			line[strcspn(line, "\n")] = 0;
			for (char *c = line; *c; c++) if (*c == '\t') *c = ' ';
			printf(" | %s", line);
		}
	}
	printf("\n");
	fclose(f);
}

static volatile pid_t kill_list[16];
static volatile int nkill;
static void untrack(pid_t p) { for (int i = 0; i < nkill; i++) if (kill_list[i] == p) kill_list[i] = 0; }

static void describe_status(const char *label, pid_t pid, int st)
{
	untrack(pid); /* reaped: never signal this number again */
	if (WIFEXITED(st)) printf("   reaped %s pid %d: exited %d\n", label, pid, WEXITSTATUS(st));
	else if (WIFSIGNALED(st)) printf("   reaped %s pid %d: killed by signal %d (%s)\n", label, pid, WTERMSIG(st), strsignal(WTERMSIG(st)));
	else printf("   reaped %s pid %d: status 0x%x\n", label, pid, st);
}

/* owner: pids to SIGKILL if the failsafe alarm fires (declared above) */
static void track(pid_t p) { if (p > 1 && nkill < 16) kill_list[nkill++] = p; }
static void h_alarm(int s)
{
	(void)s;
	for (int i = 0; i < nkill; i++) if (kill_list[i] > 1) kill(kill_list[i], SIGKILL);
	static const char msg[] = "   FAILSAFE: alarm fired, tracked pids killed\n";
	ssize_t r = write(1, msg, sizeof msg - 1); (void)r;
	for (int i = 0; i < 100; i++) { int st; if (waitpid(-1, &st, WNOHANG) < 0) break; usleep(10000); }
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
	alarm(20); /* failsafe; alarms are not inherited across fork */
}

/* owner: kill (SIGKILL) each listed pid that is still ours, then reap all descendants */
static void cleanup(pid_t *pids, int n)
{
	for (int i = 0; i < n; i++)
		if (pids[i] > 1) kill(pids[i], SIGKILL);
	for (int tries = 0; tries < 200; tries++) {
		int st;
		pid_t w = waitpid(-1, &st, WNOHANG);
		if (w < 0 && errno == ECHILD) { nkill = 0; return; }
		if (w > 0) untrack(w);
		if (w <= 0) msleep(10);
	}
	printf("   WARNING: children not all reaped\n");
}
