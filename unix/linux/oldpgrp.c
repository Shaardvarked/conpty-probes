/* A session leader with a stopped job in its own group: what the job gets from the leader's exit and from the
 * master's close (Linux).
 * usage: oldpgrp CASE RUN      CASE: a, a2, b, b2, a-clocal, b-clocal
 *
 * O (the owner) holds the master and adopts orphans of the probe, so that it can reap J. L leads a session with
 * the slave as its controlling terminal, on its descriptors 0, 1 and 2 too. J is L's child and stays in L's own
 * group, which is the terminal's foreground group; J stops itself (SIGSTOP). L exits by _exit(0) when O says so.
 *   a    L exits with the master open; J holds the slave and has SIGHUP and SIGCONT at their default actions.
 *        O then closes the master.
 *   a2   as a, but J closed its slave descriptors first, so L's are the slave's only opens.
 *   b    O closes the master first; L ignores SIGHUP; then L exits. J as in a.
 *   b2   as b, but J counts SIGHUP and SIGCONT.
*   a-clocal, b-clocal   as a and b, but L sets CLOCAL on the terminal (and reads it back) before J's fork.
 * L counts SIGCONT, and SIGHUP too in a and a2. */
#include "common.h"

int main(int argc, char **argv)
{
	const char *cs = argc > 1 ? argv[1] : "a", *run = argc > 2 ? argv[2] : "1";
	int close_first = (cs[0] == 'b');
	int j_handlers = !strcmp(cs, "b2");
	int j_closes = !strcmp(cs, "a2");
	int clocal = strstr(cs, "clocal") != NULL;
	char name[128];
	pid_t L, J = 0;

	owner_init();
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m) || ptsname_r(m, name, sizeof name)) { item("no pty: %s", en(errno)); finish(cs, run); return 2; }

	L = fork();
	if (L == 0) {
		role = "L";
		close(m);
		close(rep_r);
		set_handler(SIGCONT, h_cont);
		set_handler(SIGUSR1, h_usr1);
		if (close_first) signal(SIGHUP, SIG_IGN); else set_handler(SIGHUP, h_hup);
		setsid();
		int s = open(name, O_RDWR);
		if (s < 0 || ioctl(s, TIOCSCTTY, 0) < 0) { rec("failed"); _exit(1); }
		dup2(s, 0); dup2(s, 1); dup2(s, 2);
		if (clocal) {
			struct termios t;
			tcgetattr(s, &t);
			t.c_cflag |= CLOCAL;
			tcsetattr(s, TCSANOW, &t);
			tcgetattr(s, &t);
			recf("clocal %s", t.c_cflag & CLOCAL ? "set" : "clear");
		}
		pid_t j = fork();
		if (j == 0) {
			role = "J";
			signal(SIGHUP, SIG_DFL);
			signal(SIGCONT, SIG_DFL);
			if (j_handlers) { set_handler(SIGHUP, h_hup); set_handler(SIGCONT, h_cont); }
			recf("where %s", getpgid(0) == getppid() && getsid(0) == getppid() ? "in L's group and session" : "elsewhere");
			if (j_closes) { close(0); close(1); close(2); close(s); }
			raise(SIGSTOP);
			idle();
		}
		recf("fg %s", tcgetpgrp(s) == getpid() ? "L's group" : "another group");
		recf("ready %d", j);
		wait_flag(SIGUSR1, &got_usr1);
		_exit(0);
	}
	track(L);
	const char *rdy = said("L", "ready ", 0, 4000);
	if (!rdy) { item("L did not get ready"); pid_t a[] = { L }; cleanup(a, 1); finish(cs, run); return 1; }
	sscanf(rdy, "%d", &J);
	track(J);
	if (clocal) item("CLOCAL on the terminal, as L read it back: %s", or_none(said("L", "clocal ", 0, 0)));
	item("J at its start: %s", or_none(said("J", "where ", 0, 1000)));
	item("the terminal's foreground group: %s", or_none(said("L", "fg ", 0, 0)));
	for (int i = 0; i < 200 && strncmp(proc_text(J), "stopped", 7); i++) msleep(5);
	item("J once it has stopped itself, as /proc shows it: %s", proc_text(J));
	pump(100);

	long t1 = now_us();
	if (close_first) {
		close(m);
		pump(400);
		long t = now_us();
		item("handlers that ran from the master's close to 0.4 s after it, in L: %s", sigs("L", t1, t));
		if (j_handlers) item("handlers that ran in J from the master's close to 0.4 s after it: %s", sigs("J", t1, t));
		item("L and J 0.4 s after the master's close, as /proc shows them: %s / %s", proc_text(L), proc_text(J));
		t1 = now_us();
	}
	kill(L, SIGUSR1);
	item("L's wait status: %s", reap_text(L, 3000));
	untrack(L);
	pump(500);
	long t2 = now_us();
	if (j_handlers) item("handlers that ran in J from L's exit to 0.5 s after it: %s", sigs("J", t1, t2));
	{
		int st;
		pid_t w = waitpid(J, &st, WNOHANG);
		if (w == J) { untrack(J); item("J 0.5 s after L's exit: ended, %s", status_text(st)); J = 0; }
		else item("J 0.5 s after L's exit, as /proc shows it: %s", proc_text(J));
	}
	if (!close_first) {
		close(m);
		pump(300);
		if (J) {
			int st;
			pid_t w = waitpid(J, &st, WNOHANG);
			if (w == J) { untrack(J); item("J 0.3 s after the master's close: ended, %s", status_text(st)); J = 0; }
			else item("J 0.3 s after the master's close, as /proc shows it: %s", proc_text(J));
		}
	}
	pid_t all[] = { J };
	cleanup(all, 1);
	finish(cs, run);
	return 0;
}
