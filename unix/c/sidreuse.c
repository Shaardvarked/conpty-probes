/* A new process is given the number of a session's leader that has exited, while a process of that session lives.
 * Can it start a session of its own, and what do getsid and getpgid then answer about the old session's process?
 * No terminal.
 *
 *   O (owner) is the probe's top process. S, O's child, calls setsid() and so leads a new session. Q is S's child,
 *   in a process group of its own (setpgid(0, 0)), so that no group has S's number once S is gone. S exits and O
 *   reaps it; Q lives.
 *   O then forks children one at a time. A child whose own number is not S's exits at once and is reaped. A child
 *   whose own number is S's is N: it says what getsid(0) and getpgid(0) answer, calls setsid(), says what that
 *   returned and what getsid(0) and getpgid(0) answer afterwards, and then waits. While N waits, Q and O are asked;
 *   then N is told to exit, O reaps it, and Q is asked once more.
 *
 * The probe prints one line for each run: "leader-number run N: item; item; ...". A returned number is printed as
 * whose it is: "S's number" (which is N's own number too), "Q's number", "O's session's number", "O's group's
 * number" ("the number of O's session and of O's group" where the two are one number), 0 as "0", any other as
 * "another number"; a failed call as its errno's name. After each run a line that begins with "#" gives the number
 * of forks made.
 * The forks stop when a child was given S's number, or after 8 times the bound the probe takes for process
 * numbers, or after 1500 seconds; the bound is /proc/sys/kernel/pid_max on Linux, kern.pid_max on FreeBSD, 30000 on
 * NetBSD, 999999 on DragonFly and 99999 elsewhere. No sweep is made where the bound is above 1000000.
 * Q and N end when O closes the pipes it asks them through, or by themselves after 2400 s; O sends no signal but 0.
 * usage: sidreuse [RUNS [MAX_FORKS [SECONDS]]] */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __FreeBSD__
#include <sys/sysctl.h>
#endif

static pid_t S, Q, osid, opgid;

static const char *ename(int e)
{
	static char b[4][16];
	static int k;
	switch (e) {
	case ESRCH: return "ESRCH";
	case EPERM: return "EPERM";
	case EINVAL: return "EINVAL";
	case EACCES: return "EACCES";
	case ECHILD: return "ECHILD";
	}
	k = (k + 1) & 3;
	snprintf(b[k], sizeof b[k], "errno %d", e);
	return b[k];
}

/* A returned process number, as whose it is. */
static const char *who(long v)
{
	if (v == -1) return ename(errno);
	if (v == 0) return "0";
	if (v == S) return "S's number";
	if (v == Q) return "Q's number";
	if (v == osid && v == opgid) return "the number of O's session and of O's group";
	if (v == osid) return "O's session's number";
	if (v == opgid) return "O's group's number";
	return "another number";
}

static long seconds(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long)t.tv_sec;
}

static long bound(void)
{
#ifdef __linux__
	long v = 0;
	FILE *f = fopen("/proc/sys/kernel/pid_max", "r");
	if (f) { if (fscanf(f, "%ld", &v) != 1) v = 0; fclose(f); }
	return v;
#elif defined(__FreeBSD__)
	int v = 0;
	size_t len = sizeof v;
	if (sysctlbyname("kern.pid_max", &v, &len, NULL, 0) == 0 && v > 0) return v;
	return 99999;
#elif defined(__NetBSD__)
	return 30000;
#elif defined(__DragonFly__)
	return 999999;
#else
	return 99999;
#endif
}

/* Q's part: for each byte O sends, one line with what getsid(0) and getpgid(0) answer. */
static void q_part(int cmd, int rep)
{
	char c, line[200], a[64], b[64];
	alarm(2400);
	while (read(cmd, &c, 1) == 1) {
		int n;
		snprintf(a, sizeof a, "%s", who(getsid(0)));
		snprintf(b, sizeof b, "%s", who(getpgid(0)));
		n = snprintf(line, sizeof line, "%s|%s\n", a, b);
		if (write(rep, line, (size_t)n) != n) break;
	}
	_exit(0);
}

/* N's part: the calls before, setsid, the calls after; then it waits for O's pipe to close. */
static void n_part(int cmd, int rep)
{
	char c, line[400], a[64], b[64], d[64], e[64], f[64];
	pid_t r;
	int n;
	alarm(2400);
	snprintf(a, sizeof a, "%s", who(getsid(0)));
	snprintf(b, sizeof b, "%s", who(getpgid(0)));
	r = setsid();
	if (r == -1) snprintf(d, sizeof d, "%s", ename(errno));
	else snprintf(d, sizeof d, "%s", r == getpid() ? "returns N's own number" : "returns another number");
	snprintf(e, sizeof e, "%s", who(getsid(0)));
	snprintf(f, sizeof f, "%s", who(getpgid(0)));
	n = snprintf(line, sizeof line, "%s|%s|%s|%s|%s\n", a, b, d, e, f);
	if (write(rep, line, (size_t)n) == n)
		while (read(cmd, &c, 1) == 1) ;
	_exit(0);
}

/* Reads one line (without its newline) within 5 s: 1 when it came. */
static int get_line(int fd, char *out, size_t size)
{
	size_t n = 0;
	long t0 = seconds();
	struct pollfd p = { fd, POLLIN, 0 };
	while (n + 1 < size) {
		char c;
		long left = 5 - (seconds() - t0);
		if (left <= 0 || poll(&p, 1, (int)left * 1000) <= 0 || read(fd, &c, 1) != 1) break;
		if (c == '\n') { out[n] = 0; return 1; }
		out[n++] = c;
	}
	out[n] = 0;
	return 0;
}

/* Splits "a|b|c" in place: the number of fields. */
static int fields(char *s, char **f, int max)
{
	int n = 0;
	f[n++] = s;
	for (; *s && n < max; s++)
		if (*s == '|') { *s = 0; f[n++] = s + 1; }
	return n;
}

static void ask_q(int cmd, int rep, const char *when)
{
	char line[200], *f[2];
	if (write(cmd, "a", 1) != 1 || !get_line(rep, line, sizeof line) || fields(line, f, 2) != 2) {
		printf("; Q getsid(0) %s: no answer in 5 s; Q getpgid(0) %s: no answer in 5 s", when, when);
		return;
	}
	printf("; Q getsid(0) %s: %s; Q getpgid(0) %s: %s", when, f[0], when, f[1]);
}

static void one(int run, long max_forks, long limit, long pmax)
{
	int to_s[2], pids[2], cq[2], rq[2], cn[2], rn[2], status = 0;
	long forks = 0, start, failed = 0;
	pid_t N = 0;
	const char *why = "the limit of forks was reached";
	char k[40];

	fflush(stdout);
	if (pipe(to_s) || pipe(pids) || pipe(cq) || pipe(rq) || pipe(cn) || pipe(rn)) { printf("leader-number run %d: no pipes: %s\n", run, ename(errno)); return; }
	S = fork();
	if (S == 0) {
		char c;
		S = getpid();
		close(to_s[1]); close(pids[0]); close(cn[0]); close(cn[1]); close(rn[0]); close(rn[1]);
		if (setsid() < 0) _exit(3);
		Q = fork();
		if (Q == 0) {
			Q = getpid();
			setpgid(0, 0);
			close(to_s[0]); close(pids[1]); close(cq[1]); close(rq[0]);
			q_part(cq[0], rq[1]);
		}
		close(cq[0]); close(cq[1]); close(rq[0]); close(rq[1]);
		if (Q < 0 || write(pids[1], &Q, sizeof Q) != sizeof Q) _exit(4);
		close(pids[1]);
		while (read(to_s[0], &c, 1) < 0 && errno == EINTR) ;
		_exit(0);
	}
	close(to_s[0]); close(pids[1]); close(cq[0]); close(rq[1]);
	if (S < 0 || read(pids[0], &Q, sizeof Q) != sizeof Q) {
		printf("leader-number run %d: S did not report its child\n", run);
		close(to_s[1]);
		if (S > 0) waitpid(S, &status, 0);
		goto out;
	}
	usleep(100 * 1000);                     /* Q has called setpgid by now */
	printf("leader-number run %d: the bound the probe takes for process numbers: %ld", run, pmax);
	ask_q(cq[1], rq[0], "while S lives");
	close(to_s[1]);                         /* S reads end of file and exits */
	to_s[1] = -1;
	if (waitpid(S, &status, 0) == S && WIFEXITED(status)) printf("; S's wait status: exited %d", WEXITSTATUS(status));
	else printf("; S's wait status: status 0x%x", status);
	snprintf(k, sizeof k, "%s", kill(S, 0) == 0 ? "0" : ename(errno));
	printf("; S reaped and Q alive, O kill(S's number, 0): %s", k);
	snprintf(k, sizeof k, "%s", kill(-S, 0) == 0 ? "0" : ename(errno));
	printf("; O kill(-(S's number), 0): %s", k);
	ask_q(cq[1], rq[0], "once S is reaped");

	if (pmax <= 0 || pmax > 1000000) {
		printf("; the forks: not made, the bound is above 1000000");
		goto done;
	}
	start = seconds();
	while (forks < max_forks) {
		pid_t c = fork();
		if (c == 0) {
			if (getpid() != S) _exit(0);
			close(cn[1]); close(rn[0]); close(cq[1]); close(rq[0]);
			n_part(cn[0], rn[1]);
		}
		if (c < 0) {
			if (++failed > 20000 || seconds() - start >= limit) { why = "fork kept failing"; break; }
			usleep(1000);
			continue;
		}
		forks++;
		if (c == S) { N = c; break; }
		while (waitpid(c, NULL, 0) < 0 && errno == EINTR) ;
		if ((forks & 1023) == 0 && seconds() - start >= limit) { why = "the limit of time was reached"; break; }
	}
	if (!N) {
		printf("; a child of O was given S's number while Q lives: no (the forks ended because %s)", why);
		ask_q(cq[1], rq[0], "after the forks");
	} else {
		char line[400], *f[5], a[64], b[64];
		printf("; a child of O was given S's number while Q lives: yes, it is N");
		if (!get_line(rn[0], line, sizeof line) || fields(line, f, 5) != 5) printf("; N's calls: no answer in 5 s");
		else printf("; N getsid(0) before its setsid: %s; N getpgid(0) before its setsid: %s; N's setsid(): %s; N getsid(0) after its setsid: %s; "
		            "N getpgid(0) after its setsid: %s", f[0], f[1], f[2], f[3], f[4]);
		ask_q(cq[1], rq[0], "while N lives after its setsid");
		snprintf(a, sizeof a, "%s", who(getsid(N)));
		snprintf(b, sizeof b, "%s", who(getpgid(N)));
		printf("; O getsid(N) while N lives: %s; O getpgid(N) while N lives: %s", a, b);
		snprintf(a, sizeof a, "%s", who(getsid(Q)));
		snprintf(b, sizeof b, "%s", who(getpgid(Q)));
		printf("; O getsid(Q) while N lives: %s; O getpgid(Q) while N lives: %s", a, b);
		snprintf(k, sizeof k, "%s", kill(-S, 0) == 0 ? "0" : ename(errno));
		printf("; O kill(-(S's number), 0) while N lives: %s", k);
		close(cn[1]);                   /* N reads end of file and exits */
		cn[1] = -1;
		if (waitpid(N, &status, 0) == N && WIFEXITED(status)) printf("; N's wait status: exited %d", WEXITSTATUS(status));
		else printf("; N's wait status: status 0x%x", status);
		ask_q(cq[1], rq[0], "once N is reaped");
	}
done:
	printf("\n# leader-number run %d forks: %ld\n", run, forks);
	fflush(stdout);
out:
	if (to_s[1] >= 0) close(to_s[1]);
	if (cn[1] >= 0) close(cn[1]);
	close(pids[0]); close(cq[1]); close(rq[0]); close(cn[0]); close(rn[0]); close(rn[1]);   /* Q reads end of file and exits */
	usleep(100 * 1000);
	while (waitpid(-1, NULL, WNOHANG) > 0) ;
}

int main(int argc, char **argv)
{
	int runs = argc > 1 ? atoi(argv[1]) : 1, i;
	long pmax = bound();
	long max_forks = argc > 2 ? atol(argv[2]) : pmax * 8;
	long limit = argc > 3 ? atol(argv[3]) : 1500;
	osid = getsid(0);
	opgid = getpgid(0);
	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IOFBF, 1 << 16);
	printf("== sidreuse\n");
	fflush(stdout);
	for (i = 1; i <= runs; i++)
		one(i, max_forks, limit, pmax);
	return 0;
}
