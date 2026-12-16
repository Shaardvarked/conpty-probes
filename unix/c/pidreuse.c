/* Can a new process be given a number that no process has any more, but that is still the number of a process
 * group, or was the number of a session's leader?
 *
 *   group case  : G leads a group; P is G's child in that group. G exits and is reaped; P lives.
 *   session case: S leads a session; Q is S's child, in a group of its own. S exits and is reaped; Q lives.
 *   free case   : X exits and is reaped; nothing holds its number. It is the control.
 *
 * The probe prints three lines, each "case run N: item; item; ...":
 *   set-up         what kill, getpgid and getsid say of the three numbers and of P and Q before the sweep.
 *   members-alive  the sweep while P and Q live.
 *   members-ended  the sweep after P and Q were told to exit and had exited.
 * and after each sweep a line that begins with "#" and holds its counts.
 *
 * A sweep: the owner forks children one at a time (each exits at once and is reaped) and notes each time a child
 * is given one of the three numbers. A sweep is made only where the bound the probe takes for process numbers is
 * at most 1000000. While the members live it goes on until all of this holds: the free number was given at least
 * twice (five times where the children's numbers do not ascend); the forks number at least 1.9 times the bound;
 * and, where the numbers ascend, each of the other two numbers was given or passed twice (a pass: one child's
 * number is below the target's and the next child's above it, or the numbers wrapped around past it). After the
 * members ended it goes on until both numbers were given. Either sweep stops at 8 times the bound in forks or
 * after 1500 seconds. "Do not ascend" means that more than one child in fifty had a smaller number than the
 * child before it.
 * After the first sweep (and on Linux as root after the calls named below) the owner asks P and Q for one byte
 * each over their pipes; they are ended by closing those pipes, never by a signal, and the owner sends no signal
 * but 0.
 * Linux, as root: also, for each number, /proc/sys/kernel/ns_last_pid is set to the number less one and one child
 * is forked; and clone3 is called with set_tid naming the number (a struct of 80 bytes, the first size that has
 * set_tid). Linux gives out no number below 300 a second time, so on Linux the probe first forks until a child's
 * number is 400 or more.
 * usage: pidreuse [RUN [MAX_FORKS [SECONDS]]] */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif
#ifdef __FreeBSD__
#include <sys/sysctl.h>
#endif

struct target { const char *what; pid_t pid; int passes, got; long first; };

static const char *ename(int e)
{
	static char b[4][16];
	static int k;
	switch (e) {
	case ESRCH: return "ESRCH";
	case EPERM: return "EPERM";
	case EEXIST: return "EEXIST";
	case EINVAL: return "EINVAL";
	case E2BIG: return "E2BIG";
	case ENOSYS: return "ENOSYS";
	case EACCES: return "EACCES";
	case ENOENT: return "ENOENT";
	case EAGAIN: return "EAGAIN";
	case EBUSY: return "EBUSY";
	case EROFS: return "EROFS";
	}
	k = (k + 1) & 3;
	snprintf(b[k], sizeof b[k], "errno %d", e);
	return b[k];
}

static const char *kill0(pid_t target)
{
	return kill(target, 0) == 0 ? "0" : ename(errno);
}

static long seconds(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long)t.tv_sec;
}

static long bound(const char **how)
{
#ifdef __linux__
	long v = 0;
	FILE *f = fopen("/proc/sys/kernel/pid_max", "r");
	if (f) { if (fscanf(f, "%ld", &v) != 1) v = 0; fclose(f); }
	*how = "/proc/sys/kernel/pid_max";
	return v;
#elif defined(__FreeBSD__)
	int v = 0;
	size_t len = sizeof v;
	if (sysctlbyname("kern.pid_max", &v, &len, NULL, 0) == 0 && v > 0) { *how = "sysctl kern.pid_max"; return v; }
	*how = "a constant in the probe";
	return 99999;
#elif defined(__NetBSD__)
	*how = "a constant in the probe";
	return 30000;
#elif defined(__DragonFly__)
	*how = "a constant in the probe";
	return 999999;
#else
	*how = "a constant in the probe";
	return 99999;
#endif
}

static long forks, descents;
static const char *why;

/* control >= 0: t[control] is the number nothing holds (the first sweep). control < 0: the second sweep. */
static void sweep(struct target *t, int n, int control, long max_forks, long pmax, long limit)
{
	pid_t prev = 0;
	long start = seconds(), failed = 0;
	forks = descents = 0;
	for (int i = 0; i < n; i++) { t[i].passes = t[i].got = 0; t[i].first = 0; }
	why = "the limit of forks was reached";
	while (forks < max_forks) {
		int open_targets = 0, ascending;
		pid_t c = fork();
		if (c == 0) _exit(0);
		if (c < 0) {
			if (++failed > 20000 || seconds() - start >= limit) { why = "fork kept failing"; break; }
			usleep(1000);
			continue;
		}
		forks++;
		while (waitpid(c, NULL, 0) < 0 && errno == EINTR) ;
		if (prev && c < prev) descents++;
		ascending = descents * 50 <= forks;
		for (int i = 0; i < n; i++) {
			if (c == t[i].pid) {
				if (!t[i].got++) t[i].first = forks;
			} else if (prev && ((prev < t[i].pid && c > t[i].pid) || (c < prev && (prev < t[i].pid || c > t[i].pid))))
				t[i].passes++;
			if (control < 0) open_targets += !t[i].got;
			else if (i == control) open_targets += t[i].got < (ascending ? 2 : 5);
			else open_targets += ascending && !t[i].got && t[i].passes < 2;
		}
		if (control >= 0 && forks * 10 < pmax * 19) open_targets++;
		prev = c;
		if (!open_targets) { why = control >= 0 ? "its aim was met" : "both numbers had been given"; break; }
		if ((forks & 1023) == 0 && seconds() - start >= limit) { why = "the limit of time was reached"; break; }
	}
}

static void sweep_items(struct target *t, int n)
{
	int ascending = descents * 50 <= forks;
	printf("the sweep ended because: %s; the numbers of the sweep's children: %s", why, ascending ? "ascend, with wrap-arounds" : "do not ascend");
	for (int i = 0; i < n; i++)
		printf("; %s given to a new process: %s", t[i].what, t[i].got ? "yes" : "no");
}

static void sweep_counts(const char *name, const char *run, struct target *t, int n)
{
	printf("# %s run %s counts: forks %ld, children with a smaller number than the one before %ld", name, run, forks, descents);
	for (int i = 0; i < n; i++) {
		printf("; %s given %d times", t[i].what, t[i].got);
		if (t[i].got) printf(" (first at fork %ld)", t[i].first);
		printf(", passed %d times", t[i].passes);
	}
	printf("\n");
}

#ifdef __linux__
static void next_and_clone3(struct target *t, int n)
{
	for (int i = 0; i < n; i++) {
		char b[32];
		int fd = open("/proc/sys/kernel/ns_last_pid", O_WRONLY);
		if (fd < 0) { printf("; ns_last_pid set to one less than %s, then one fork: not done, the file did not open (%s)", t[i].what, ename(errno)); continue; }
		int len = snprintf(b, sizeof b, "%d", (int)t[i].pid - 1);
		ssize_t w = write(fd, b, len);
		int e = errno;
		close(fd);
		if (w != len) { printf("; ns_last_pid set to one less than %s, then one fork: not done, the write failed (%s)", t[i].what, ename(e)); continue; }
		pid_t c = fork();
		e = errno;
		if (c == 0) _exit(0);
		if (c > 0) while (waitpid(c, NULL, 0) < 0 && errno == EINTR) ;
		printf("; ns_last_pid set to one less than %s, then one fork: %s", t[i].what,
		       c < 0 ? ename(e) : c == t[i].pid ? "the child was given the number" : c > t[i].pid ? "the child was given a higher number" : "the child was given a lower number");
	}
	for (int i = 0; i < n; i++) {
		struct { unsigned long long flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size; } a;
		pid_t want = t[i].pid;
		memset(&a, 0, sizeof a);
		a.exit_signal = SIGCHLD;
		a.set_tid = (unsigned long long)(unsigned long)&want;
		a.set_tid_size = 1;
		long r = syscall(435 /* clone3 */, &a, sizeof a);
		int e = errno;
		if (r == 0) _exit(0);
		if (r > 0) while (waitpid((pid_t)r, NULL, 0) < 0 && errno == EINTR) ;
		printf("; clone3 with set_tid naming %s: %s", t[i].what, r > 0 ? ((pid_t)r == want ? "made a process with it" : "made a process with another number") : ename(e));
	}
}
#endif

/* a member: answers each byte on cmd with a byte on rep, and exits when cmd is closed */
static void member(int cmd, int rep)
{
	char c;
	while (read(cmd, &c, 1) == 1)
		if (write(rep, "a", 1) != 1) break;
	_exit(0);
}

static const char *ping(int cmd, int rep)
{
	char c;
	struct pollfd p = { rep, POLLIN, 0 };
	if (write(cmd, "a", 1) != 1) return "no (its pipe is closed)";
	if (poll(&p, 1, 3000) <= 0) return "no answer in 3 s";
	return read(rep, &c, 1) == 1 ? "yes" : "no (its pipe is closed)";
}

static int ping_fd[4] = { -1, -1, -1, -1 };     /* P's command and reply pipes, then Q's */

static void all(const char *name, const char *run, struct target *t, int n, int control, long max_forks, long pmax, long limit, const char *extra)
{
	int swept = pmax > 0 && pmax <= 1000000;
	printf("%s run %s: %s", name, run, extra);
	if (swept) {
		sweep(t, n, control, max_forks, pmax, limit);
		sweep_items(t, n);
	} else printf("the sweep: not made, the bound is above 1000000");
	if (control >= 0) {
		printf("; P answers on its pipe after that: %s", ping(ping_fd[0], ping_fd[1]));
		printf("; Q answers on its pipe after that: %s", ping(ping_fd[2], ping_fd[3]));
	}
#ifdef __linux__
	if (geteuid() == 0) next_and_clone3(t, n);
#endif
	printf("\n");
	if (swept) sweep_counts(name, run, t, n);
}

static int ended(int rep)
{
	char c;
	struct pollfd p = { rep, POLLIN, 0 };
	return poll(&p, 1, 5000) > 0 && read(rep, &c, 1) == 0;
}

int main(int argc, char **argv)
{
	const char *run = argc > 1 ? argv[1] : "1", *how;
	long pmax = bound(&how);
	long max_forks = argc > 2 ? atol(argv[2]) : pmax * 8;
	long limit = argc > 3 ? atol(argv[3]) : 1500;
	int pg[2], ps[2], cp[2], rp[2], cq[2], rq[2];
	pid_t P = 0, Q = 0;
	char extra[200];

	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	printf("== pidreuse\n");
	if (pipe(pg) || pipe(ps) || pipe(cp) || pipe(rp) || pipe(cq) || pipe(rq)) { printf("set-up run %s: no pipes: %s\n", run, ename(errno)); return 2; }
#ifdef __linux__
	prctl(PR_SET_CHILD_SUBREAPER, 1);
	for (int i = 0; i < 2000; i++) {
		pid_t b = fork();
		if (b == 0) _exit(0);
		if (b < 0) break;
		while (waitpid(b, NULL, 0) < 0 && errno == EINTR) ;
		if (b >= 400) break;
	}
#endif
	/* group case */
	pid_t G = fork();
	if (G == 0) {
		if (setpgid(0, 0) != 0) _exit(2);
		pid_t p = fork();
		if (p == 0) { close(cp[1]); close(rp[0]); close(cq[0]); close(cq[1]); close(rq[0]); close(rq[1]); close(pg[1]); close(ps[1]); member(cp[0], rp[1]); }
		if (p < 0 || write(pg[1], &p, sizeof p) != sizeof p) _exit(1);
		_exit(0);
	}
	if (G > 0) while (waitpid(G, NULL, 0) < 0 && errno == EINTR) ;
	if (G < 0 || read(pg[0], &P, sizeof P) != sizeof P) { printf("set-up run %s: the group case could not be set up\n", run); return 1; }
	/* session case */
	pid_t S = fork();
	if (S == 0) {
		if (setsid() < 0) _exit(2);
		pid_t q = fork();
		if (q == 0) { setpgid(0, 0); close(cq[1]); close(rq[0]); close(cp[0]); close(cp[1]); close(rp[0]); close(rp[1]); close(pg[1]); close(ps[1]); member(cq[0], rq[1]); }
		if (q < 0) _exit(1);
		setpgid(q, q);
		usleep(100000);
		if (write(ps[1], &q, sizeof q) != sizeof q) _exit(1);
		_exit(0);
	}
	if (S > 0) while (waitpid(S, NULL, 0) < 0 && errno == EINTR) ;
	if (S < 0 || read(ps[0], &Q, sizeof Q) != sizeof Q) { printf("set-up run %s: the session case could not be set up\n", run); close(cp[1]); return 1; }
	close(cp[0]); close(rp[1]); close(cq[0]); close(rq[1]);
	/* free case */
	pid_t X = fork();
	if (X == 0) _exit(0);
	if (X > 0) while (waitpid(X, NULL, 0) < 0 && errno == EINTR) ;

	printf("set-up run %s: the probe runs as root: %s; the bound it takes for process numbers: %ld, from %s", run, geteuid() == 0 ? "yes" : "no", pmax, how);
	printf("; group case, G reaped and P alive, kill(G's number, 0): %s", kill0(G));
	{ pid_t v = getpgid(P); printf("; getpgid(P): %s", v == G ? "G's number" : v < 0 ? ename(errno) : "another number"); }
	printf("; kill(-(G's number), 0): %s", kill0(-G));
	printf("; session case, S reaped and Q alive, kill(S's number, 0): %s", kill0(S));
	{ pid_t v = getsid(Q); printf("; getsid(Q): %s", v == S ? "S's number" : v < 0 ? ename(errno) : "another number"); }
	{ pid_t v = getpgid(Q); printf("; getpgid(Q): %s", v == Q ? "Q's own number" : v < 0 ? ename(errno) : "another number"); }
	printf("; kill(-(S's number), 0): %s", kill0(-S));
	printf("; free case, X reaped, kill(X's number, 0): %s\n", kill0(X));

	struct target t[3] = { { "G's number (a group's, the group has a member)", G, 0, 0, 0 }, { "S's number (it led a session that has a member)", S, 0, 0, 0 },
	                       { "X's number (nothing holds it)", X, 0, 0, 0 } };
	ping_fd[0] = cp[1]; ping_fd[1] = rp[0]; ping_fd[2] = cq[1]; ping_fd[3] = rq[0];
	all("members-alive", run, t, 3, 2, max_forks, pmax, limit, "");

	close(cp[1]); close(cq[1]);             /* both members read end of file and exit */
	int pe = ended(rp[0]), qe = ended(rq[0]);
	for (int i = 0; i < 300; i++) {         /* until whoever reaps them has done so */
		if (kill(P, 0) < 0 && errno == ESRCH && kill(Q, 0) < 0 && errno == ESRCH) break;
		while (waitpid(-1, NULL, WNOHANG) > 0) ;
		usleep(10000);
	}
	{
		const char *kp = kill0(P), *kq;
		char a[16];
		snprintf(a, sizeof a, "%s", kp);
		kq = kill0(Q);
		snprintf(extra, sizeof extra, "P and Q closed their pipes when told to exit: %s, %s; kill(P's number, 0) and kill(Q's number, 0) after that: %s, %s; ",
		         pe ? "yes" : "no", qe ? "yes" : "no", a, kq);
	}
	t[0].what = "G's number (a group's until its last member ended)";
	t[1].what = "S's number (it led a session until its last member ended)";
	all("members-ended", run, t, 2, -1, max_forks, pmax, limit, extra);
	return 0;
}
