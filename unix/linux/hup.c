/* What the master's close does to a session on its slave (Linux).
 * usage: hup CASE RUN      CASE: plain, clocal, second-holder, clocal-second-holder
 *
 * O (the owner) holds the master. L leads a session with the slave as its controlling terminal. M is a member
 * of L's group. F leads a group of its own, which L makes the foreground group; F also opens the slave a second
 * time by name. L, M and F count SIGHUP and SIGCONT. "clocal": L set CLOCAL on the terminal first. "second-holder":
 * H, a child of O, holds the same open master; O closes its descriptor first, H closes its own half a second
 * later, and only that is the master's close.
 * Half a second after the close L, M and F each make these calls, one process after the other: a 1-byte write on
 * the slave descriptor, poll for POLLIN with a zero timeout, a read if poll gave anything, tcgetattr, and a new
 * open of the slave by name (O_NONBLOCK, O_NOCTTY); F also writes 1 byte to its second open.
 * Then O, which is outside the session, opens the slave by name (O_RDWR, O_NOCTTY, O_NONBLOCK) and writes 1 byte
 * there. Then O kills L alone (SIGKILL), reaps it, and looks at M and F 0.4 s later. */
#include "common.h"
#include <pty.h>

static int s_fd = -1, s2_fd = -1;
static char name[128];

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
	int d = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK);
	recf("io open=%s", d < 0 ? en(errno) : "opens");
	if (d >= 0) close(d);
	if (s2_fd >= 0) {
		w = write(s2_fd, &c, 1);
		recf("io write2=%s", w < 0 ? en(errno) : "writes 1");
	}
	rec("io done");
}

static void member_loop(void)
{
	for (;;) { wait_flag(SIGUSR1, &got_usr1); io_test(); }
}

static void ask(const char *what, const char *key, pid_t *pids, const char **who, int n, long since)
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
	(void)pids;
	item("%s: %s", what, same ? first : all);
}

int main(int argc, char **argv)
{
	const char *cs = argc > 1 ? argv[1] : "plain", *run = argc > 2 ? argv[2] : "1";
	int clocal = !strncmp(cs, "clocal", 6), holder = strstr(cs, "second-holder") != NULL;
	pid_t L = 0, H = 0, M = 0, F = 0;

	owner_init();
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m) || ptsname_r(m, name, sizeof name)) { item("no pty: %s", en(errno)); finish(cs, run); return 2; }

	if (holder) {
		H = fork();
		if (H == 0) {
			role = "H";
			set_handler(SIGTERM, h_term);
			rec("ready");
			wait_flag(SIGTERM, &got_term);
			close(m);
			rec("closed");
			idle();
		}
		track(H);
	}

	int sync_p[2];
	if (pipe(sync_p)) return 2;
	L = fork();
	if (L == 0) {
		role = "L";
		close(m);
		close(rep_r);
		set_handler(SIGHUP, h_hup);
		set_handler(SIGCONT, h_cont);
		set_handler(SIGUSR1, h_usr1);
		if (setsid() < 0) { rec("failed setsid"); _exit(1); }
		s_fd = open(name, O_RDWR);
		if (s_fd < 0) { rec("failed open"); _exit(1); }
		if (ioctl(s_fd, TIOCSCTTY, 0) < 0) { rec("failed TIOCSCTTY"); _exit(1); }
		struct termios t;
		if (clocal) {
			tcgetattr(s_fd, &t);
			t.c_cflag |= CLOCAL;
			tcsetattr(s_fd, TCSANOW, &t);
		}
		tcgetattr(s_fd, &t);
		recf("clocal %s", t.c_cflag & CLOCAL ? "set" : "clear");
		pid_t m_pid = fork();
		if (m_pid == 0) { role = "M"; member_loop(); }
		pid_t f_pid = fork();
		if (f_pid == 0) {
			char c;
			role = "F";
			setpgid(0, 0);
			s2_fd = open(name, O_RDWR | O_NOCTTY);
			ssize_t r = read(sync_p[0], &c, 1); (void)r; /* until made the foreground group */
			recf("fg %s", tcgetpgrp(s_fd) == getpgid(0) ? "F's group" : "another group");
			member_loop();
		}
		setpgid(f_pid, f_pid);
		tcsetpgrp(s_fd, f_pid);
		{ ssize_t r = write(sync_p[1], "g", 1); (void)r; }
		recf("ready %d %d", m_pid, f_pid);
		member_loop();
	}
	track(L);
	close(sync_p[0]); close(sync_p[1]);

	const char *rdy = said("L", "ready ", 0, 4000);
	if (!rdy || (holder && !said("H", "ready", 0, 4000))) { item("the processes did not get ready"); pid_t a[] = { L, H }; cleanup(a, 2); finish(cs, run); return 1; }
	sscanf(rdy, "%d %d", &M, &F);
	track(M); track(F);
	item("CLOCAL on the terminal, as L read it back: %s", or_none(said("L", "clocal ", 0, 1000)));
	item("the terminal's foreground group: %s", or_none(said("F", "fg ", 0, 1000)));
	pump(200);

	long t1 = now_us();
	close(m);
	if (holder) {
		pump(500);
		long mid = now_us();
		item("handlers that ran in L from O's close of its master descriptor to 0.5 s after it, H still holding the master: %s", sigs("L", t1, mid));
		item("handlers that ran in M from O's close of its master descriptor to 0.5 s after it, H still holding the master: %s", sigs("M", t1, mid));
		item("handlers that ran in F from O's close of its master descriptor to 0.5 s after it, H still holding the master: %s", sigs("F", t1, mid));
		t1 = now_us();
		kill(H, SIGTERM);
		if (!said("H", "closed", t1, 3000)) item("H did not close");
	}
	pump(500);
	long t2 = now_us();
	item("handlers that ran in L from the master's last close to 0.5 s after it: %s", sigs("L", t1, t2));
	item("handlers that ran in M from the master's last close to 0.5 s after it: %s", sigs("M", t1, t2));
	item("handlers that ran in F from the master's last close to 0.5 s after it: %s", sigs("F", t1, t2));
	item("L, M and F 0.5 s after the master's last close, as /proc shows them: %s / %s / %s", proc_text(L), proc_text(M), proc_text(F));

	pid_t three[] = { L, M, F };
	const char *who[] = { "L", "M", "F" };
	for (int i = 0; i < 3; i++) { long t = now_us(); kill(three[i], SIGUSR1); said(who[i], "io done", t, 2000); }
	ask("after the master's last close, a 1-byte write on the slave descriptor by L, M and F", "io write=", three, who, 3, t2);
	ask("after the master's last close, poll for POLLIN with a zero timeout by L, M and F", "io poll=", three, who, 3, t2);
	ask("after the master's last close, a read by L, M and F", "io read=", three, who, 3, t2);
	ask("after the master's last close, tcgetattr by L, M and F", "io tcgetattr=", three, who, 3, t2);
	ask("after the master's last close, a new open of the slave by name by L, M and F", "io open=", three, who, 3, t2);
	item("after the master's last close, F's 1-byte write on its second open of the slave: %s", or_none(said("F", "io write2=", t2, 0)));
	{
		int o = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK);
		item("after the master's last close, an open of the slave by name by O, outside the session: %s", o < 0 ? en(errno) : "opens");
		if (o >= 0) {
			char c = 'o';
			ssize_t w = write(o, &c, 1);
			item("O's 1-byte write there: %s", w < 0 ? en(errno) : "writes 1");
			close(o);
		}
	}
	long t3 = now_us();
	item("handlers that ran while those calls were made, in L, M and F: %s / %s / %s", sigs("L", t2, t3), sigs("M", t2, t3), sigs("F", t2, t3));

	kill(L, SIGKILL);
	item("L's wait status after O's SIGKILL: %s", reap_text(L, 3000));
	untrack(L);
	pump(400);
	long t4 = now_us();
	item("handlers that ran in M from L's death to 0.4 s after it: %s", sigs("M", t3, t4));
	item("handlers that ran in F from L's death to 0.4 s after it: %s", sigs("F", t3, t4));
	item("M and F 0.4 s after L's death, as /proc shows them: %s / %s", proc_text(M), proc_text(F));
	pid_t all[] = { M, F, H };
	cleanup(all, 3);
	finish(cs, run);
	return 0;
}
