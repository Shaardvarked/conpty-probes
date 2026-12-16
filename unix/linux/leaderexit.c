/* A session leader's exit while the master is open (Linux).
 * usage: leaderexit CASE RUN      CASE: run, stop, orphaned-stop, orphaned-stop-default
 *
 * O (the owner) holds the master (opened non-blocking) and adopts orphans of the probe, so it can reap them. L
 * leads a session with the slave as its controlling terminal. L exits by _exit(0) when O says so.
 *
 * run, stop: M is a member of L's group. F leads a group of its own, which L makes the foreground group, and
 * writes 5 bytes to the slave, which O does not read before L's exit. B leads a background group. In "stop", S
 * is F's child in F's group and T is B's child in B's group, and both stop themselves (SIGSTOP) at their start.
 * F and B are L's children, so once L has exited no member of F's or B's group has its parent in another group
 * of the session.
 * M, F, B, S and T hold the slave and count SIGHUP and SIGCONT. After L's exit O polls and reads the master, and
 * M, F and B each make these calls, one process after the other: a 1-byte write on the slave descriptor, poll for
 * POLLIN with a zero timeout, a read if poll gave anything, tcgetattr, tcgetpgrp, and open("/dev/tty"). Then O
 * closes the master and M, F and B make the calls again. In "stop" O then sends S and T SIGCONT.
 *
 * orphaned-stop: F leaves a child S in its group and exits, and L reaps F, so the foreground group's only member
 * has no parent in the session. O then stops S (SIGSTOP), L exits, and O looks at S a second later, sends it
 * SIGCONT and looks again half a second after that. S counts SIGHUP and SIGCONT; in orphaned-stop-default it has
 * both at their default actions. */
#include "common.h"

static int s_fd = -1;

static void io_test(void)
{
	char c = 'x', b[16];
	ssize_t w = write(s_fd, &c, 1);
	recf("io write=%s", w < 0 ? en(errno) : "writes 1");
	struct pollfd p = { .fd = s_fd, .events = POLLIN };
	int pr = poll(&p, 1, 0);
	recf("io poll=%s", pr < 0 ? en(errno) : poll_names(pr ? p.revents : 0));
	if (pr > 0) {
		ssize_t r = read(s_fd, b, sizeof b);
		if (r < 0) recf("io read=%s", en(errno)); else if (r == 0) rec("io read=end of file (0 bytes)"); else recf("io read=%zd bytes", r);
	} else rec("io read=not made, poll gave nothing");
	struct termios t;
	recf("io tcgetattr=%s", tcgetattr(s_fd, &t) < 0 ? en(errno) : "succeeds");
	recf("io tcgetpgrp=%s", tcgetpgrp(s_fd) < 0 ? en(errno) : "a group");
	int d = open("/dev/tty", O_RDWR | O_NOCTTY);
	recf("io devtty=%s", d < 0 ? en(errno) : "opens");
	if (d >= 0) close(d);
	rec("io done");
}

static void member_loop(void)
{
	for (;;) { wait_flag(SIGUSR1, &got_usr1); io_test(); }
}

static void counting(void)
{
	set_handler(SIGHUP, h_hup);
	set_handler(SIGCONT, h_cont);
	set_handler(SIGUSR1, h_usr1);
}

static void ask(const char *what, const char *key, const char **who, int n, long since)
{
	char all[400] = "";
	const char *first = NULL;
	int same = 1;
	for (int i = 0; i < n; i++) {
		const char *v = or_none(said(who[i], key, since, 0));
		char one[120];
		if (!first) first = v; else if (strcmp(first, v)) same = 0;
		snprintf(one, sizeof one, "%s%s %s", i ? ", " : "", who[i], v);
		strncat(all, one, sizeof all - strlen(all) - 1);
	}
	item("%s: %s", what, same ? first : all);
}

static void calls(const char *when, pid_t *pids, long since)
{
	static const char *who[] = { "M", "F", "B" };
	char what[160];
	for (int i = 0; i < 3; i++) { long t = now_us(); kill(pids[i], SIGUSR1); said(who[i], "io done", t, 2000); }
	snprintf(what, sizeof what, "%s, a 1-byte write on the slave descriptor by M, F and B", when); ask(what, "io write=", who, 3, since);
	snprintf(what, sizeof what, "%s, poll for POLLIN with a zero timeout", when); ask(what, "io poll=", who, 3, since);
	snprintf(what, sizeof what, "%s, a read", when); ask(what, "io read=", who, 3, since);
	snprintf(what, sizeof what, "%s, tcgetattr", when); ask(what, "io tcgetattr=", who, 3, since);
	snprintf(what, sizeof what, "%s, tcgetpgrp", when); ask(what, "io tcgetpgrp=", who, 3, since);
	snprintf(what, sizeof what, "%s, open(\"/dev/tty\")", when); ask(what, "io devtty=", who, 3, since);
}

static void master_test(int m, const char *when)
{
	char b[64];
	struct pollfd p = { .fd = m, .events = POLLIN | POLLOUT };
	int pr = poll(&p, 1, 0);
	item("the master %s, poll for POLLIN and POLLOUT: %s", when, pr < 0 ? en(errno) : poll_names(pr ? p.revents : 0));
	ssize_t r = read(m, b, sizeof b);
	if (r < 0) item("a read of the master %s: %s", when, en(errno)); else item("a read of the master %s: %zd bytes", when, r);
	r = read(m, b, sizeof b);
	if (r < 0) item("the next read of it %s: %s", when, en(errno)); else item("the next read of it %s: %zd bytes", when, r);
}

static int orphaned(const char *cs, const char *run, int dfl)
{
	char name[128];
	pid_t L, S = 0;
	int m = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (m < 0 || grantpt(m) || unlockpt(m) || ptsname_r(m, name, sizeof name)) { item("no pty: %s", en(errno)); finish(cs, run); return 2; }
	L = fork();
	if (L == 0) {
		int sync_p[2];
		role = "L";
		close(m);
		close(rep_r);
		set_handler(SIGUSR1, h_usr1);
		signal(SIGHUP, SIG_IGN);
		signal(SIGTTOU, SIG_IGN);
		if (setsid() < 0) { rec("failed"); _exit(1); }
		s_fd = open(name, O_RDWR);
		if (s_fd < 0 || ioctl(s_fd, TIOCSCTTY, 0) < 0 || pipe(sync_p)) { rec("failed"); _exit(1); }
		pid_t f_pid = fork();
		if (f_pid == 0) {
			char c;
			role = "F";
			setpgid(0, 0);
			{ ssize_t r = read(sync_p[0], &c, 1); (void)r; }
			pid_t s = fork();
			if (s == 0) {
				role = "S";
				if (dfl) { signal(SIGHUP, SIG_DFL); signal(SIGCONT, SIG_DFL); }
				else { set_handler(SIGHUP, h_hup); set_handler(SIGCONT, h_cont); }
				rec("up");
				idle();
			}
			recf("s %d", s);
			_exit(0);
		}
		setpgid(f_pid, f_pid);
		tcsetpgrp(s_fd, f_pid);
		{ ssize_t r = write(sync_p[1], "g", 1); (void)r; }
		{ int st; waitpid(f_pid, &st, 0); }
		recf("fg %s", tcgetpgrp(s_fd) == f_pid ? "the group S is in" : "another group");
		rec("ready");
		wait_flag(SIGUSR1, &got_usr1);
		_exit(0);
	}
	track(L);
	const char *sp = said("F", "s ", 0, 4000);
	if (!sp || !said("L", "ready", 0, 4000) || !said("S", "up", 0, 4000)) { item("the processes did not get ready"); pid_t a[] = { L }; cleanup(a, 1); finish(cs, run); return 1; }
	sscanf(sp, "%d", &S);
	track(S);
	item("the terminal's foreground group once F is reaped: %s", or_none(said("L", "fg ", 0, 0)));
	pump(200);
	kill(S, SIGSTOP);
	for (int i = 0; i < 200 && strncmp(proc_text(S), "stopped", 7); i++) msleep(5);
	item("S after O's SIGSTOP, as /proc shows it: %s", proc_text(S));
	long t1 = now_us();
	kill(L, SIGUSR1);
	item("L's wait status: %s", reap_text(L, 3000));
	untrack(L);
	pump(1000);
	long t2 = now_us();
	if (!dfl) item("handlers that ran in S from L's exit to 1 s after it: %s", sigs("S", t1, t2));
	item("S 1 s after L's exit, as /proc shows it: %s", proc_text(S));
	item("kill(S, SIGCONT) by O 1 s after L's exit: %s", res(kill(S, SIGCONT)));
	pump(500);
	if (!dfl) item("handlers that ran in S from that SIGCONT to 0.5 s after it: %s", sigs("S", t2, now_us()));
	{
		int st;
		pid_t w = waitpid(S, &st, WNOHANG);
		if (w == S) { untrack(S); item("S 0.5 s after that SIGCONT: ended, %s", status_text(st)); S = 0; }
		else item("S 0.5 s after that SIGCONT, as /proc shows it: %s", proc_text(S));
	}
	close(m);
	pid_t all[] = { S };
	cleanup(all, 1);
	finish(cs, run);
	return 0;
}

int main(int argc, char **argv)
{
	const char *cs = argc > 1 ? argv[1] : "run", *run = argc > 2 ? argv[2] : "1";
	int stop = !strcmp(cs, "stop");
	char name[128];
	pid_t L, M = 0, F = 0, B = 0, S = 0, T = 0;

	owner_init();
	if (!strncmp(cs, "orphaned-stop", 13)) return orphaned(cs, run, !strcmp(cs, "orphaned-stop-default"));
	int m = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (m < 0 || grantpt(m) || unlockpt(m) || ptsname_r(m, name, sizeof name)) { item("no pty: %s", en(errno)); finish(cs, run); return 2; }

	L = fork();
	if (L == 0) {
		int sync_p[2], ps[2], pt[2];
		role = "L";
		close(m);
		close(rep_r);
		counting();
		signal(SIGTTOU, SIG_IGN);
		signal(SIGTTIN, SIG_IGN);
		if (setsid() < 0) { rec("failed"); _exit(1); }
		s_fd = open(name, O_RDWR);
		if (s_fd < 0 || ioctl(s_fd, TIOCSCTTY, 0) < 0 || pipe(sync_p) || pipe(ps) || pipe(pt)) { rec("failed"); _exit(1); }
		pid_t m_pid = fork();
		if (m_pid == 0) { role = "M"; member_loop(); }
		pid_t f_pid = fork();
		if (f_pid == 0) {
			pid_t s = 0;
			char c;
			role = "F";
			setpgid(0, 0);
			if (stop) {
				s = fork();
				if (s == 0) { role = "S"; raise(SIGSTOP); member_loop(); }
			}
			{ ssize_t r = write(ps[1], &s, sizeof s); (void)r; }
			{ ssize_t r = read(sync_p[0], &c, 1); (void)r; } /* until made the foreground group */
			{ ssize_t r = write(s_fd, "fdata", 5); recf("wrote %zd", r); }
			recf("fg %s", tcgetpgrp(s_fd) == getpgid(0) && getpgid(0) == getpid() ? "F's group" : "another group");
			member_loop();
		}
		setpgid(f_pid, f_pid);
		pid_t b_pid = fork();
		if (b_pid == 0) {
			pid_t t = 0;
			role = "B";
			setpgid(0, 0);
			if (stop) {
				t = fork();
				if (t == 0) { role = "T"; raise(SIGSTOP); member_loop(); }
			}
			{ ssize_t r = write(pt[1], &t, sizeof t); (void)r; }
			member_loop();
		}
		setpgid(b_pid, b_pid);
		tcsetpgrp(s_fd, f_pid);
		{ ssize_t r = write(sync_p[1], "g", 1); (void)r; }
		pid_t s_pid = 0, t_pid = 0;
		{ ssize_t r = read(ps[0], &s_pid, sizeof s_pid); r = read(pt[0], &t_pid, sizeof t_pid); (void)r; }
		msleep(200);
		recf("ready %d %d %d %d %d", m_pid, f_pid, b_pid, s_pid, t_pid);
		wait_flag(SIGUSR1, &got_usr1);
		_exit(0);
	}
	track(L);
	const char *rdy = said("L", "ready ", 0, 5000);
	if (!rdy) { item("the processes did not get ready"); pid_t a[] = { L }; cleanup(a, 1); finish(cs, run); return 1; }
	sscanf(rdy, "%d %d %d %d %d", &M, &F, &B, &S, &T);
	track(M); track(F); track(B); track(S); track(T);
	item("bytes F wrote to the slave: %s", or_none(said("F", "wrote ", 0, 1000)));
	item("the terminal's foreground group: %s", or_none(said("F", "fg ", 0, 1000)));
	if (stop) {
		for (int i = 0; i < 200 && (strncmp(proc_text(S), "stopped", 7) || strncmp(proc_text(T), "stopped", 7)); i++) msleep(5);
		item("S and T before L's exit, as /proc shows them: %s / %s", proc_text(S), proc_text(T));
	}
	pump(100);

	pid_t three[] = { M, F, B };
	long t1 = now_us();
	item("handlers that ran before L's exit, in M, F and B: %s / %s / %s", sigs("M", 0, t1), sigs("F", 0, t1), sigs("B", 0, t1));
	kill(L, SIGUSR1);
	item("L's wait status: %s", reap_text(L, 3000));
	untrack(L);
	pump(500);
	long t2 = now_us();
	item("handlers that ran in M from L's exit to 0.5 s after it: %s", sigs("M", t1, t2));
	item("handlers that ran in F from L's exit to 0.5 s after it: %s", sigs("F", t1, t2));
	item("handlers that ran in B from L's exit to 0.5 s after it: %s", sigs("B", t1, t2));
	if (stop) {
		item("handlers that ran in S from L's exit to 0.5 s after it: %s", sigs("S", t1, t2));
		item("handlers that ran in T from L's exit to 0.5 s after it: %s", sigs("T", t1, t2));
		item("S and T 0.5 s after L's exit, as /proc shows them: %s / %s", proc_text(S), proc_text(T));
	}
	master_test(m, "after L's exit");
	calls("after L's exit", three, t2);
	master_test(m, "after those calls");

	long t3 = now_us();
	close(m);
	pump(500);
	long t4 = now_us();
	item("handlers that ran from the master's close to 0.5 s after it, in M, F and B: %s / %s / %s", sigs("M", t3, t4), sigs("F", t3, t4), sigs("B", t3, t4));
	if (stop) item("handlers that ran from the master's close to 0.5 s after it, in S and T: %s / %s", sigs("S", t3, t4), sigs("T", t3, t4));
	calls("after the master's close", three, t4);
	if (stop) {
		long t5 = now_us();
		kill(S, SIGCONT); kill(T, SIGCONT);
		pump(300);
		item("handlers that ran from O's SIGCONT at S and T to 0.3 s after it, in S and T: %s / %s", sigs("S", t5, now_us()), sigs("T", t5, now_us()));
	}
	pid_t all[] = { M, F, B, S, T };
	cleanup(all, 5);
	finish(cs, run);
	return 0;
}
