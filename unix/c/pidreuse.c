/* Can a new process be given a number that no process has any more, but that
 * is still the id of a process group or of a session?
 *
 *   group case  : G leads a group; P is G's child in that group. G exits and
 *                 is reaped; P lives. G's number is then a group id only.
 *   session case: S leads a session; Q is S's child with a group of its own.
 *                 S exits and is reaped; Q lives. S's number is then a
 *                 session id only.
 *   free case   : X exits and is reaped; nothing holds its number.
 *
 * Sweep: the owner forks children one at a time (each exits at once and is
 * reaped) and notes each time a child is given a target's number. While the
 * members live, the free case's number is the control: the sweep goes on until
 * that number was given twice, the forks number 1.9 times the largest process
 * number, and each other number was given or passed twice (a pass: one child's
 * number is on one side of the target's and the next child's on the other;
 * a system that does not hand numbers out in ascending order passes a target
 * every few forks). After the members ended it goes on until each number was
 * given. The sweep is made only when the largest process number is at most
 * 1000000, and it stops after 4 times that many forks or after 1500 seconds.
 * Linux, as root: also "next": /proc/sys/kernel/ns_last_pid is set to the
 * target's number less one and one child is forked; and clone3 with set_tid
 * naming the target's number.
 * Then P and Q are ended and reaped, and everything is done again.
 * Linux gives out no number below 300 a second time, so on Linux the probe
 * first forks until a child's number is 400 or more.
 * usage: pidreuse [MAX_FORKS [SECONDS]] */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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

struct target { const char *what; pid_t pid; int passes, got, other; long first; };

static const char *ename(int e)
{
	static char b[16];
	switch (e) {
	case 0: return "-";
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
	snprintf(b, sizeof b, "errno %d", e);
	return b;
}

static long pid_max(void)
{
#ifdef __linux__
	long v = 0;
	FILE *f = fopen("/proc/sys/kernel/pid_max", "r");
	if (f) { if (fscanf(f, "%ld", &v) != 1) v = 0; fclose(f); }
	return v;
#elif defined(__NetBSD__)
	return 30000;
#elif defined(__DragonFly__)
	return 999999;
#else
	return 99999;
#endif
}

/* forks until the sweep's aim is met, or max_forks forks, or limit seconds; returns the number of forks.
 * control >= 0: t[control] is the number nothing holds; the aim is that it was given twice, that the forks number
 * 1.9 * pmax, and that each other target was given or passed twice. control < 0: that each target was given. */
static long sweep(struct target *t, int n, int control, long max_forks, long pmax, long limit, const char **why)
{
	pid_t prev = 0;
	long forks = 0;
	time_t start = time(NULL);
	for (int i = 0; i < n; i++) { t[i].passes = t[i].got = t[i].other = 0; t[i].first = 0; }
	*why = "the limit of forks";
	while (forks < max_forks) {
		int open_targets = 0;
		pid_t c = fork();
		if (c == 0) _exit(0);
		if (c < 0) { usleep(1000); continue; }
		forks++;
		while (waitpid(c, NULL, 0) < 0 && errno == EINTR) ;
		for (int i = 0; i < n; i++) {
			if (c == t[i].pid) {
				if (!t[i].got++) t[i].first = forks;
			} else if (!t[i].got && prev && ((prev < t[i].pid && c > t[i].pid) || (c < prev && (prev < t[i].pid || c > t[i].pid)))) {
				t[i].passes++;
				if (kill(t[i].pid, 0) == 0 || errno == EPERM) t[i].other++;
			}
			if (control < 0) open_targets += !t[i].got;
			else if (i == control) open_targets += t[i].got < 2;
			else open_targets += !t[i].got && t[i].passes < 2;
		}
		if (control >= 0 && forks * 10 < pmax * 19) open_targets++;
		prev = c;
		if (!open_targets) { *why = control >= 0 ? "the free number was given twice" : "each number was given"; break; }
		if ((forks & 1023) == 0 && time(NULL) - start >= limit) { *why = "the limit of time"; break; }
	}
	return forks;
}

static void report_sweep(struct target *t, int n, long forks, const char *why)
{
	printf("   sweep: %ld forks (ended: %s)\n", forks, why);
	for (int i = 0; i < n; i++) {
		printf("   sweep: %s number: given to a child of the sweep: %s; passed %d time(s) without that; a process had it at a pass: %d; given %d time(s)",
		       t[i].what, t[i].got ? "yes" : "no", t[i].passes, t[i].other, t[i].got);
		if (t[i].got) printf(", first at fork %ld", t[i].first);
		printf("\n");
	}
}

#ifdef __linux__
static void next_and_clone3(struct target *t, int n)
{
	for (int i = 0; i < n; i++) {
		char b[32];
		int fd = open("/proc/sys/kernel/ns_last_pid", O_WRONLY);
		if (fd < 0) { printf("   next: %s number: ns_last_pid not opened: %s\n", t[i].what, ename(errno)); continue; }
		int len = snprintf(b, sizeof b, "%d", (int)t[i].pid - 1);
		ssize_t w = write(fd, b, len);
		int e = errno;
		close(fd);
		if (w != len) { printf("   next: %s number: ns_last_pid not written: %s\n", t[i].what, ename(e)); continue; }
		pid_t c = fork();
		if (c == 0) _exit(0);
		if (c > 0) while (waitpid(c, NULL, 0) < 0 && errno == EINTR) ;
		printf("   next: %s number: the child forked next was given it: %s (its number less the target's: %d)\n",
		       t[i].what, c == t[i].pid ? "yes" : "no", (int)(c - t[i].pid));
	}
	for (int i = 0; i < n; i++) {
		struct { unsigned long long flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup; } a;
		pid_t want = t[i].pid;
		memset(&a, 0, sizeof a);
		a.exit_signal = SIGCHLD;
		a.set_tid = (unsigned long long)(unsigned long)&want;
		a.set_tid_size = 1;
		long r = syscall(435 /* clone3 */, &a, sizeof a);
		int e = errno;
		if (r == 0) _exit(0);
		if (r > 0) while (waitpid((pid_t)r, NULL, 0) < 0 && errno == EINTR) ;
		printf("   clone3 set_tid: %s number: %s\n", t[i].what, r > 0 ? ((pid_t)r == want ? "made a process with it" : "made a process with another number") : ename(e));
	}
}
#endif

static void all(struct target *t, int n, int control, long max_forks, long pmax, long limit)
{
	if (pmax > 0 && pmax <= 1000000) {
		const char *why;
		long forks = sweep(t, n, control, max_forks, pmax, limit, &why);
		report_sweep(t, n, forks, why);
	} else printf("   sweep: not made (largest process number %ld)\n", pmax);
#ifdef __linux__
	next_and_clone3(t, n);
#endif
}

int main(int argc, char **argv)
{
	long pmax = pid_max();
	long max_forks = argc > 1 ? atol(argv[1]) : pmax * 4;
	long limit = argc > 2 ? atol(argv[2]) : 1500;
	int pg[2], ps[2], hold[2];
	pid_t P = 0, Q = 0;
	char c;

	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("== pidreuse probe, owner pid %d, euid %d, largest process number %ld\n", (int)getpid(), (int)geteuid(), pmax);
	if (pipe(pg) || pipe(ps) || pipe(hold)) { perror("pipe"); return 2; }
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
		setpgid(0, 0);
		pid_t p = fork();
		if (p == 0) { close(hold[1]); close(pg[1]); close(ps[1]); if (read(hold[0], &c, 1) < 0) _exit(1); _exit(0); }
		if (write(pg[1], &p, sizeof p) != sizeof p) _exit(1);
		_exit(0);
	}
	while (waitpid(G, NULL, 0) < 0 && errno == EINTR) ;
	if (read(pg[0], &P, sizeof P) != sizeof P) { printf("   group case: set-up failed\n"); return 1; }
	/* session case */
	pid_t S = fork();
	if (S == 0) {
		setsid();
		pid_t q = fork();
		if (q == 0) { setpgid(0, 0); close(hold[1]); close(pg[1]); close(ps[1]); if (read(hold[0], &c, 1) < 0) _exit(1); _exit(0); }
		setpgid(q, q);
		usleep(100000);
		if (write(ps[1], &q, sizeof q) != sizeof q) _exit(1);
		_exit(0);
	}
	while (waitpid(S, NULL, 0) < 0 && errno == EINTR) ;
	if (read(ps[0], &Q, sizeof Q) != sizeof Q) { printf("   session case: set-up failed\n"); return 1; }
	/* free case */
	pid_t X = fork();
	if (X == 0) _exit(0);
	while (waitpid(X, NULL, 0) < 0 && errno == EINTR) ;

	int r = kill(G, 0), e = errno;
	printf("   group case: leader reaped; kill(leader's number, 0): %s; the member's group is the leader's number: %d; kill(-(leader's number), 0): %s\n",
	       r == 0 ? "0" : ename(e), getpgid(P) == G, kill(-G, 0) == 0 ? "0" : ename(errno));
	r = kill(S, 0); e = errno;
	printf("   session case: leader reaped; kill(leader's number, 0): %s; the member's session is the leader's number: %d; the member's group is its own number: %d; kill(-(leader's number), 0): %s\n",
	       r == 0 ? "0" : ename(e), getsid(Q) == S, getpgid(Q) == Q, kill(-S, 0) == 0 ? "0" : ename(errno));
	printf("   free case: reaped; kill(its number, 0): %s\n", kill(X, 0) == 0 ? "0" : ename(errno));

	struct target t[3] = { { "group case", G, 0, 0, 0, 0 }, { "session case", S, 0, 0, 0, 0 }, { "free case", X, 0, 0, 0, 0 } };
	printf("   -- while the members live:\n");
	all(t, 3, 2, max_forks, pmax, limit);

	close(hold[1]);                    /* both members read end of file and exit */
	kill(P, SIGKILL); kill(Q, SIGKILL); /* in case one is not ours to reap */
	for (int i = 0; i < 200; i++) {
		if (kill(P, 0) < 0 && errno == ESRCH && kill(Q, 0) < 0 && errno == ESRCH) break;
		while (waitpid(-1, NULL, WNOHANG) > 0) ;
		usleep(10000);
	}
	printf("   -- after the members ended: kill(group member, 0): %s; kill(session member, 0): %s\n",
	       kill(P, 0) == 0 ? "0" : ename(errno), kill(Q, 0) == 0 ? "0" : ename(errno));
	all(t, 2, -1, max_forks, pmax, limit);
	printf("== done\n");
	return 0;
}
