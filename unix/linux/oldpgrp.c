/* The tty_old_pgrp case: a session leader L with a stopped job J in its own
 * (foreground) group.
 * usage: oldpgrp MODE
 *   a   : L exits while the master is open (O holds it); J holds slave fds.
 *   a2  : as a, but J closed its slave fds, so L holds the last slave fds.
 *   b   : O closes the master first; L ignores SIGHUP (SIG_IGN), then exits.
 *   b2  : as b, but J has recording SIGHUP/SIGCONT handlers (so it survives
 *         and reports what it got).
 * O is a subreaper, so J is reparented to O when L exits and O can see how J
 * ends. J's default SIGHUP disposition is kept except in b2. */
#include "common.h"

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "a";
	int close_first = (mode[0] == 'b');
	int j_handlers = !strcmp(mode, "b2");
	int j_closes = !strcmp(mode, "a2");
	char name[128];
	pid_t L, J = 0;

	owner_init();
	printf("== oldpgrp probe mode %s, owner pid %d\n", mode, getpid());
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m) || ptsname_r(m, name, sizeof name)) { perror("pty"); return 2; }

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
		if (s < 0) { rec("open slave failed"); _exit(1); }
		ioctl(s, TIOCSCTTY, 0);
		dup2(s, 0); dup2(s, 1); dup2(s, 2);
		pid_t j = fork();
		if (j == 0) {
			role = "J";
			signal(SIGHUP, SIG_DFL);
			signal(SIGCONT, SIG_DFL);
			if (j_handlers) { set_handler(SIGHUP, h_hup); set_handler(SIGCONT, h_cont); }
			if (j_closes) { close(0); close(1); close(2); close(s); }
			recf("job in L's group: pgid=%d sid=%d tcgetpgrp=%d", getpgid(0), getsid(0), j_closes ? -1 : tcgetpgrp(s));
			raise(SIGSTOP);
			rec("running again after the stop");
			for (;;) pause();
		}
		recf("ready J=%d; L pgid=%d sid=%d fg pgrp=%d", j, getpgid(0), getsid(0), tcgetpgrp(s));
		while (!got_usr1) pause();
		rec("leader exiting (_exit 0)");
		_exit(0);
	}

	track(L);
	if (!wait_for("ready J=", 3000)) { pid_t a[] = { L }; cleanup(a, 1); return 1; }
	sscanf(strstr(lastline, "ready J="), "ready J=%d", &J);
	track(J);
	drain(300);
	proc_state("J", J);

	if (close_first) {
		rec("closing the master");
		close(m);
		rec("closed the master");
		drain(400);
		printf("   -- after the master's close, before L exits:\n");
		proc_state("L", L); proc_state("J", J);
	}
	kill(L, SIGUSR1);
	{ int st; waitpid(L, &st, 0); describe_status("L", L, st); }
	drain(500);
	printf("   -- after L's exit:\n");
	proc_state("J", J);
	{
		int st;
		pid_t w = waitpid(J, &st, WNOHANG);
		if (w == J) describe_status("J", J, st);
		else printf("   J not ended (waitpid=%d)\n", w);
		if (w == J) J = 0;
	}
	if (!close_first) {
		rec("closing the master now");
		close(m);
		drain(300);
		if (J) proc_state("J", J);
	}
	pid_t all[] = { J };
	cleanup(all, 1);
	drain(50);
	printf("== done\n");
	return 0;
}
