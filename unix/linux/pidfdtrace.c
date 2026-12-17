/* A pidfd for a child that a process traces (Linux): what the child's parent sees through the pidfd and through
 * waitid while the tracer has not yet asked for the child's stop and, later, for the child's end.
 * usage: pidfdtrace CASE RUN        CASE: traceme, attached, tracer-ends
 *
 * O is the owner, the top process, and C's parent. O opens a pidfd for C once C is ready: in traceme after C's
 * PTRACE_TRACEME, in the other two before any tracing. C counts SIGUSR2.
 * O's calls at each step, in the order of the items: C as /proc shows it; poll of the pidfd for POLLIN; waitid on
 * the pidfd and waitid on C's number, each with WEXITED, WSTOPPED, WNOHANG and WNOWAIT, which reap nothing.
 *
 * traceme      C calls ptrace(PTRACE_TRACEME): its tracer is O, its parent. O sends it SIGUSR2 and makes its calls;
 *              lets it run with the signal (PTRACE_CONT); sends it SIGKILL and makes its calls; reaps it through
 *              the pidfd.
 * attached     D is another child of O. C has allowed any process to trace it (prctl PR_SET_PTRACER with
 *              PR_SET_PTRACER_ANY). D calls ptrace(PTRACE_ATTACH) on C, waits for the stop and lets C run
 *              (PTRACE_CONT). O sends C SIGUSR2 and makes its calls while D has not waited for that stop; D then
 *              waits for it and lets C run with the signal. O sends C SIGKILL and makes its calls while D has not
 *              waited for C; D then waits for C, and O makes its calls again and reaps C through the pidfd.
 * tracer-ends  the same up to O's calls after its SIGKILL of C. Then O kills D (SIGKILL) and reaps it, D never
 *              having waited for C, and makes its calls on C again.
 *
 * At the end O sends SIGKILL to its children that it has not reaped, and to no other process: a reaped child's
 * number may be another process's by then. */
#include "common.h"
#include <sys/ptrace.h>
#ifndef P_PIDFD
#define P_PIDFD 3
#endif
#ifndef PR_SET_PTRACER
#define PR_SET_PTRACER 0x59616d61
#endif
#ifndef PR_SET_PTRACER_ANY
#define PR_SET_PTRACER_ANY ((unsigned long)-1)
#endif

static int pidfd_open_(pid_t pid, unsigned flags) { return (int)syscall(SYS_pidfd_open, pid, flags); }

static const char *signame(int s)
{
	static char b[4][24];
	static int k;
	if (s == SIGUSR2) return "SIGUSR2";
	if (s == SIGSTOP) return "SIGSTOP";
	if (s == SIGKILL) return "SIGKILL";
	if (s == SIGTRAP) return "SIGTRAP";
	k = (k + 1) & 3;
	snprintf(b[k], sizeof b[k], "signal %d", s);
	return b[k];
}

static const char *poll_text(int fd)
{
	struct pollfd p = { fd, POLLIN, 0 };
	return poll(&p, 1, 0) < 0 ? en(errno) : poll_names(p.revents);
}

/* waitid with WEXITED, WSTOPPED and WNOHANG and the flags in more: what it returns and what it says of C */
static const char *waitid_text(idtype_t type, id_t id, int more, pid_t C)
{
	static char b[4][96];
	static int k;
	char *o = b[k = (k + 1) & 3];
	siginfo_t si;
	memset(&si, 0, sizeof si);
	if (waitid(type, id, &si, WEXITED | WSTOPPED | WNOHANG | more) != 0) return en(errno);
	if (si.si_pid == 0) return "returns 0 and names no process";
	const char *who = si.si_pid == C ? "C" : "another process";
	if (si.si_code == CLD_EXITED) snprintf(o, sizeof b[0], "returns 0 and names %s, exited %d", who, si.si_status);
	else if (si.si_code == CLD_KILLED || si.si_code == CLD_DUMPED) snprintf(o, sizeof b[0], "returns 0 and names %s, killed by %s", who, signame(si.si_status));
	else if (si.si_code == CLD_STOPPED) snprintf(o, sizeof b[0], "returns 0 and names %s, stopped by %s", who, signame(si.si_status));
	else if (si.si_code == CLD_TRAPPED) snprintf(o, sizeof b[0], "returns 0 and names %s, stopped for its tracer by %s", who, signame(si.si_status));
	else snprintf(o, sizeof b[0], "returns 0 and names %s, with code %d", who, si.si_code);
	return o;
}

static void looks(const char *when, int fd, pid_t C)
{
	item("%s, C as /proc shows it: %s", when, proc_text(C));
	item("%s, poll of the pidfd for POLLIN: %s", when, poll_text(fd));
	item("%s, O's waitid on the pidfd: %s", when, waitid_text(P_PIDFD, (id_t)fd, WNOWAIT, C));
	item("%s, O's waitid on C's number: %s", when, waitid_text(P_PID, (id_t)C, WNOWAIT, C));
}

/* waits until /proc shows C in a state whose name starts with one of the two words, for up to 2 s */
static void until_state(pid_t C, const char *a, const char *b)
{
	for (int i = 0; i < 400; i++) {
		const char *s = proc_text(C);
		if (!strncmp(s, a, strlen(a)) || (b && !strncmp(s, b, strlen(b)))) return;
		msleep(5);
	}
}

static pid_t start_c(int traceme)
{
	pid_t C = fork();
	if (C == 0) {
		role = "C";
		close(rep_r);
		set_handler(SIGUSR2, h_usr2);
		if (traceme) recf("traceme %s", ptrace(PTRACE_TRACEME, 0, 0, 0) == 0 ? "ok" : en(errno));
		else recf("allow %s", prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0) == 0 ? "ok" : en(errno));
		rec("ready");
		idle();
	}
	track(C);
	return C;
}

/* the children of O's that have not been reaped: waitid with WNOWAIT reaps nothing, and gives ECHILD for a number
 * that is no longer a child of O's (a zombie is still one) */
static void cleanup_ours(pid_t *pids, int n)
{
	pid_t keep[4];
	int k = 0;
	for (int i = 0; i < n && k < 4; i++) {
		siginfo_t si;
		if (pids[i] > 1 && waitid(P_PID, (id_t)pids[i], &si, WEXITED | WSTOPPED | WCONTINUED | WNOHANG | WNOWAIT) == 0) keep[k++] = pids[i];
	}
	cleanup(keep, k);
}

static int traceme(const char *run)
{
	pid_t C = start_c(1);
	if (!said("C", "ready", 0, 4000)) { item("C did not get ready"); pid_t a[] = { C }; cleanup(a, 1); finish("traceme", run); return 1; }
	item("C's ptrace(PTRACE_TRACEME): %s", or_none(said("C", "traceme ", 0, 0)));
	int fd = pidfd_open_(C, 0);
	item("pidfd_open for C: %s", fd < 0 ? en(errno) : "opens");
	if (fd < 0) { pid_t a[] = { C }; cleanup(a, 1); finish("traceme", run); return 1; }
	looks("C running", fd, C);
	long t = now_us();
	kill(C, SIGUSR2);
	until_state(C, "tracing stop", "stopped");
	pump(300);
	item("handlers that ran in C in the 0.3 s after O's SIGUSR2: %s", sigs("C", t - 1000, now_us()));
	looks("after O's SIGUSR2", fd, C);
	t = now_us();
	item("O's PTRACE_CONT for C with SIGUSR2: %s", ptrace(PTRACE_CONT, C, 0, SIGUSR2) == 0 ? "ok" : en(errno));
	pump(300);
	item("handlers that ran in C in the 0.3 s after it: %s", sigs("C", t - 1000, now_us()));
	kill(C, SIGKILL);
	until_state(C, "zombie", "gone");
	looks("after O's SIGKILL", fd, C);
	item("O's waitid on the pidfd without WNOWAIT, which reaps: %s", waitid_text(P_PIDFD, (id_t)fd, 0, C));
	untrack(C);
	item("after that, C as /proc shows its number: %s", proc_text(C));
	close(fd);
	cleanup(NULL, 0);
	finish("traceme", run);
	return 0;
}

/* D: one call for each letter it reads, and a record of what the call gave */
static void tracer(int cmd, pid_t C)
{
	char c;
	role = "D";
	close(rep_r);
	while (read(cmd, &c, 1) == 1) {
		int st = 0;
		pid_t w = 0;
		if (c == 'a') recf("attach %s", ptrace(PTRACE_ATTACH, C, 0, 0) == 0 ? "ok" : en(errno));
		else if (c == 'c') recf("cont %s", ptrace(PTRACE_CONT, C, 0, 0) == 0 ? "ok" : en(errno));
		else if (c == 'u') recf("contsig %s", ptrace(PTRACE_CONT, C, 0, SIGUSR2) == 0 ? "ok" : en(errno));
		else if (c == 'w') {
			for (int i = 0; i < 400 && (w = waitpid(C, &st, WNOHANG | __WALL)) == 0; i++) msleep(5);
			if (w == 0) rec("wait nothing to report in 2 s");
			else if (w < 0) recf("wait %s", en(errno));
			else if (WIFSTOPPED(st)) recf("wait stopped by %s", signame(WSTOPSIG(st)));
			else if (WIFSIGNALED(st)) recf("wait killed by %s", signame(WTERMSIG(st)));
			else if (WIFEXITED(st)) recf("wait exited %d", WEXITSTATUS(st));
			else recf("wait status 0x%x", st);
		}
	}
	_exit(0);
}

/* tells D one letter and gives what its record with that prefix says, waiting up to 4 s */
static const char *tell(int cmd, char c, const char *prefix)
{
	long t = now_us();
	if (write(cmd, &c, 1) != 1) return "D could not be told";
	return or_none(said("D", prefix, t, 4000));
}

static int attached(const char *name, const char *run, int tracer_ends)
{
	int p[2];
	pid_t C = start_c(0);
	if (!said("C", "ready", 0, 4000)) { item("C did not get ready"); pid_t a[] = { C }; cleanup(a, 1); finish(name, run); return 1; }
	item("C's prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY): %s", or_none(said("C", "allow ", 0, 0)));
	int fd = pidfd_open_(C, 0);
	item("pidfd_open for C: %s", fd < 0 ? en(errno) : "opens");
	if (fd < 0 || pipe2(p, O_CLOEXEC) != 0) { pid_t a[] = { C }; cleanup(a, 1); finish(name, run); return 1; }
	pid_t D = fork();
	if (D == 0) {
		close(p[1]);
		tracer(p[0], C);
	}
	close(p[0]);
	track(D);
	const char *att = tell(p[1], 'a', "attach ");
	item("D's ptrace(PTRACE_ATTACH) on C: %s", att);
	if (strcmp(att, "ok")) { close(p[1]); close(fd); pid_t a[] = { D, C }; cleanup(a, 2); finish(name, run); return 1; }
	item("D's wait for C after it: %s", tell(p[1], 'w', "wait "));
	item("D's PTRACE_CONT for C with no signal: %s", tell(p[1], 'c', "cont "));
	until_state(C, "sleeping", "running");
	looks("C traced by D and running", fd, C);

	long t = now_us();
	kill(C, SIGUSR2);
	until_state(C, "tracing stop", "stopped");
	pump(300);
	item("handlers that ran in C in the 0.3 s after O's SIGUSR2: %s", sigs("C", t - 1000, now_us()));
	looks("after O's SIGUSR2, D not having waited", fd, C);
	item("D's wait for C then: %s", tell(p[1], 'w', "wait "));
	t = now_us();
	item("D's PTRACE_CONT for C with SIGUSR2: %s", tell(p[1], 'u', "contsig "));
	pump(300);
	item("handlers that ran in C in the 0.3 s after it: %s", sigs("C", t - 1000, now_us()));

	kill(C, SIGKILL);
	until_state(C, "zombie", "gone");
	looks("after O's SIGKILL, D not having waited", fd, C);
	item("O's waitid on the pidfd without WNOWAIT then: %s", waitid_text(P_PIDFD, (id_t)fd, 0, C));
	item("after that, C as /proc shows its number: %s", proc_text(C));
	if (tracer_ends) {
		kill(D, SIGKILL);
		item("O kills D and reaps it: %s", reap_text(D, 2000));
		untrack(D);
		msleep(50);
		looks("after D's end", fd, C);
	} else {
		item("D's wait for C then: %s", tell(p[1], 'w', "wait "));
		msleep(50);
		looks("after D's wait", fd, C);
	}
	item("O's waitid on the pidfd without WNOWAIT, at the end: %s", waitid_text(P_PIDFD, (id_t)fd, 0, C));
	untrack(C);
	item("after that, C as /proc shows its number: %s", proc_text(C));
	item("poll of the pidfd for POLLIN at the end: %s", poll_text(fd));
	close(p[1]);
	close(fd);
	pid_t a[] = { D, C };
	cleanup_ours(a, 2);
	finish(name, run);
	return 0;
}

int main(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "traceme", *run = argc > 2 ? argv[2] : "1";
	owner_init();
	if (!strcmp(what, "traceme")) return traceme(run);
	if (!strcmp(what, "attached")) return attached(what, run, 0);
	if (!strcmp(what, "tracer-ends")) return attached(what, run, 1);
	fprintf(stderr, "unknown case %s: traceme, attached or tracer-ends\n", what);
	return 2;
}
