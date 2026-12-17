/* A pidfd over the life of its process (Linux): poll, waitid with P_PIDFD and pidfd_send_signal while the process
 * lives, after it has exited and before it is reaped, and after the reap.
 * usage: pidfdstate CASE RUN        CASE: life, exec, other
 *
 * O is the owner, the top process.
 *
 * life    C is O's child and counts SIGUSR2. O opens a pidfd for it and makes the calls the items name, in the
 *         order of the items: with C alive; after O's SIGKILL, C exited and not reaped (O waits for that with
 *         waitid on C's number, WEXITED and WNOWAIT, which reaps nothing); and after O has reaped C through the
 *         pidfd. "handlers that ran" are those of the 0.2 s after a call.
 * exec    C waits for O's SIGUSR1 and then runs this program again with the word "idle" (execl of /proc/self/exe);
 *         O opened the pidfd before that. O's calls on the pidfd after the exec, a SIGKILL through the pidfd, and
 *         the reap through it.
 * other   G is a child of C and C a child of O, so G is not O's child. O's calls on a pidfd for G while C and G
 *         live, and after O's SIGKILL to G, which C does not reap. */
#include "common.h"
#ifndef P_PIDFD
#define P_PIDFD 3
#endif

static int pidfd_open_(pid_t pid, unsigned flags) { return (int)syscall(SYS_pidfd_open, pid, flags); }
static int pss(int fd, int sig) { return (int)syscall(SYS_pidfd_send_signal, fd, sig, NULL, 0); }

static const char *poll_text(int fd)
{
	struct pollfd p = { fd, POLLIN, 0 };
	return poll(&p, 1, 0) < 0 ? en(errno) : poll_names(p.revents);
}

/* waitid on the pidfd with WEXITED, WNOHANG and the flags in more: what it returns and whom it names */
static const char *waitid_text(int fd, int more, pid_t whom, const char *name)
{
	static char b[4][96];
	static int k;
	char *o = b[k = (k + 1) & 3];
	siginfo_t si;
	memset(&si, 0, sizeof si);
	if (waitid(P_PIDFD, (id_t)fd, &si, WEXITED | WNOHANG | more) != 0) return en(errno);
	if (si.si_pid == 0) return "returns 0 and names no process";
	if (si.si_code == CLD_EXITED) snprintf(o, sizeof b[0], "returns 0 and names %s, exited %d", si.si_pid == whom ? name : "another process", si.si_status);
	else snprintf(o, sizeof b[0], "returns 0 and names %s, %s", si.si_pid == whom ? name : "another process",
	              si.si_code != CLD_KILLED && si.si_code != CLD_DUMPED ? "with another code" : si.si_status == SIGKILL ? "killed by SIGKILL" : "killed by another signal");
	return o;
}

/* blocks until the owner's child has exited, and reaps nothing */
static const char *exited_text(pid_t pid)
{
	siginfo_t si;
	memset(&si, 0, sizeof si);
	if (waitid(P_PID, (id_t)pid, &si, WEXITED | WNOWAIT) != 0) return en(errno);
	return si.si_pid == pid && si.si_code == CLD_KILLED && si.si_status == SIGKILL ? "killed by SIGKILL, not reaped" : "another answer";
}

static const char *open_text(int fd, int e) { return fd < 0 ? en(e) : "opens"; }

static int life(const char *run)
{
	pid_t C = fork();
	if (C == 0) {
		role = "C";
		close(rep_r);
		set_handler(SIGUSR2, h_usr2);
		rec("ready");
		idle();
	}
	track(C);
	if (!said("C", "ready", 0, 4000)) { item("C did not get ready"); pid_t a[] = { C }; cleanup(a, 1); finish("life", run); return 1; }
	int fd = pidfd_open_(C, 0), e = errno;
	item("pidfd_open for C with flags 0: %s", open_text(fd, e));
	int nb = pidfd_open_(C, O_NONBLOCK);
	e = errno;
	item("pidfd_open for C with PIDFD_NONBLOCK: %s", open_text(nb, e));
	if (nb >= 0) close(nb);
	if (fd < 0) { pid_t a[] = { C }; cleanup(a, 1); finish("life", run); return 1; }
	item("the pidfd's close-on-exec flag: %s", fcntl(fd, F_GETFD) & FD_CLOEXEC ? "set" : "clear");
	item("C alive, poll of the pidfd for POLLIN: %s", poll_text(fd));
	item("C alive, waitid on the pidfd with WEXITED, WNOHANG and WNOWAIT: %s", waitid_text(fd, WNOWAIT, C, "C"));
	item("C alive, pidfd_send_signal with signal 0: %s", res(pss(fd, 0)));
	long t = now_us();
	item("C alive, pidfd_send_signal with SIGUSR2: %s", res(pss(fd, SIGUSR2)));
	pump(200);
	item("handlers that ran in C in the 0.2 s after it: %s", sigs("C", t - 1000, now_us()));

	kill(C, SIGKILL);
	item("C after O's SIGKILL, by waitid on its number with WEXITED and WNOWAIT: %s", exited_text(C));
	item("C then, as /proc shows it: %s", proc_text(C));
	item("C exited and not reaped, poll of the pidfd for POLLIN: %s", poll_text(fd));
	item("C exited and not reaped, waitid on the pidfd with WEXITED, WNOHANG and WNOWAIT: %s", waitid_text(fd, WNOWAIT, C, "C"));
	item("C exited and not reaped, pidfd_send_signal with signal 0: %s", res(pss(fd, 0)));
	item("C exited and not reaped, pidfd_send_signal with SIGUSR2: %s", res(pss(fd, SIGUSR2)));
	item("C exited and not reaped, kill(C, 0): %s", res(kill(C, 0)));
	int again = pidfd_open_(C, 0);
	e = errno;
	item("C exited and not reaped, a new pidfd_open for C: %s", open_text(again, e));
	if (again >= 0) close(again);

	item("O's waitid on the pidfd with WEXITED and WNOHANG, which reaps: %s", waitid_text(fd, 0, C, "C"));
	untrack(C);
	item("C reaped, as /proc shows its number: %s", proc_text(C));
	item("C reaped, poll of the pidfd for POLLIN: %s", poll_text(fd));
	item("C reaped, waitid on the pidfd with WEXITED, WNOHANG and WNOWAIT: %s", waitid_text(fd, WNOWAIT, C, "C"));
	item("C reaped, pidfd_send_signal with signal 0: %s", res(pss(fd, 0)));
	item("C reaped, pidfd_send_signal with SIGUSR2: %s", res(pss(fd, SIGUSR2)));
	item("C reaped, kill(C's number, 0): %s", res(kill(C, 0)));
	again = pidfd_open_(C, 0);
	e = errno;
	item("C reaped, a new pidfd_open for C's number: %s", open_text(again, e));
	if (again >= 0) close(again);
	close(fd);
	cleanup(NULL, 0);
	finish("life", run);
	return 0;
}

/* whether /proc/PID/cmdline has the word given as an argument of its own */
static int has_word(pid_t pid, const char *word)
{
	char path[64], b[512];
	snprintf(path, sizeof path, "/proc/%d/cmdline", pid);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return 0;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	if (n <= 0) return 0;
	b[n] = 0;
	for (ssize_t i = 0; i < n; i += (ssize_t)strlen(b + i) + 1)
		if (!strcmp(b + i, word)) return 1;
	return 0;
}

static int exec_case(const char *run, const char *self)
{
	pid_t C = fork();
	if (C == 0) {
		role = "C";
		close(rep_r);
		set_handler(SIGUSR1, h_usr1);
		rec("ready");
		wait_flag(SIGUSR1, &got_usr1);
		execl("/proc/self/exe", self, "idle", (char *)NULL);
		rec("exec failed");
		_exit(9);
	}
	track(C);
	if (!said("C", "ready", 0, 4000)) { item("C did not get ready"); pid_t a[] = { C }; cleanup(a, 1); finish("exec", run); return 1; }
	int fd = pidfd_open_(C, 0), e = errno;
	item("pidfd_open for C before its exec: %s", open_text(fd, e));
	if (fd < 0) { pid_t a[] = { C }; cleanup(a, 1); finish("exec", run); return 1; }
	kill(C, SIGUSR1);
	int runs_new = 0;
	for (int i = 0; i < 400 && !(runs_new = has_word(C, "idle")); i++) msleep(5);
	item("C runs the new program within 2 s, by /proc/C/cmdline: %s", runs_new ? "yes" : "no");
	item("after C's exec, poll of the pidfd for POLLIN: %s", poll_text(fd));
	item("after C's exec, waitid on the pidfd with WEXITED, WNOHANG and WNOWAIT: %s", waitid_text(fd, WNOWAIT, C, "C"));
	item("after C's exec, pidfd_send_signal with signal 0: %s", res(pss(fd, 0)));
	item("after C's exec, pidfd_send_signal with SIGKILL: %s", res(pss(fd, SIGKILL)));
	item("C after that SIGKILL, by waitid on its number with WEXITED and WNOWAIT: %s", exited_text(C));
	item("O's waitid on the pidfd with WEXITED and WNOHANG, which reaps: %s", waitid_text(fd, 0, C, "C"));
	untrack(C);
	item("C reaped, pidfd_send_signal with signal 0: %s", res(pss(fd, 0)));
	close(fd);
	cleanup(NULL, 0);
	finish("exec", run);
	return 0;
}

static int other(const char *run)
{
	pid_t C = fork(), G = 0;
	if (C == 0) {
		role = "C";
		close(rep_r);
		pid_t g = fork();
		if (g == 0) {
			role = "G";
			set_handler(SIGUSR2, h_usr2);
			rec("ready");
			idle();
		}
		recf("child %d", g);
		idle();
	}
	track(C);
	const char *c = said("C", "child ", 0, 4000);
	if (c) sscanf(c, "%d", &G);
	track(G);
	if (G <= 1 || !said("G", "ready", 0, 4000)) { item("G did not get ready"); pid_t a[] = { G, C }; cleanup(a, 2); finish("other", run); return 1; }
	int fd = pidfd_open_(G, 0), e = errno;
	item("pidfd_open for G, a child of O's child: %s", open_text(fd, e));
	if (fd < 0) { pid_t a[] = { G, C }; cleanup(a, 2); finish("other", run); return 1; }
	item("G alive, poll of the pidfd for POLLIN: %s", poll_text(fd));
	item("G alive, O's waitid on the pidfd with WEXITED, WNOHANG and WNOWAIT: %s", waitid_text(fd, WNOWAIT, G, "G"));
	long t = now_us();
	item("G alive, pidfd_send_signal with SIGUSR2: %s", res(pss(fd, SIGUSR2)));
	pump(200);
	item("handlers that ran in G in the 0.2 s after it: %s", sigs("G", t - 1000, now_us()));
	kill(G, SIGKILL);
	const char *state = "gone";
	for (int i = 0; i < 400; i++) {
		state = proc_text(G);
		if (!strncmp(state, "zombie", 6) || !strcmp(state, "gone")) break;
		msleep(5);
	}
	item("G after O's SIGKILL, C alive and not reaping it, as /proc shows it: %s", state);
	item("G exited and not reaped, poll of the pidfd for POLLIN: %s", poll_text(fd));
	item("G exited and not reaped, O's waitid on the pidfd with WEXITED, WNOHANG and WNOWAIT: %s", waitid_text(fd, WNOWAIT, G, "G"));
	item("G exited and not reaped, pidfd_send_signal with signal 0: %s", res(pss(fd, 0)));
	close(fd);
	pid_t a[] = { G, C };                    /* G first: once C is gone, G's number may be given again */
	cleanup(a, 2);
	finish("other", run);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "idle")) idle();
	const char *what = argc > 1 ? argv[1] : "life", *run = argc > 2 ? argv[2] : "1";
	owner_init();
	if (!strcmp(what, "life")) return life(run);
	if (!strcmp(what, "exec")) return exec_case(run, argv[0]);
	if (!strcmp(what, "other")) return other(run);
	fprintf(stderr, "unknown case %s: life, exec or other\n", what);
	return 2;
}
