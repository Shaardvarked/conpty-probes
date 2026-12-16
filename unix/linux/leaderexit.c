/* A session leader's exit while the master is open.
 * usage: leaderexit MODE
 *   run  : every other process is running.
 *   stop : the foreground group and the background group each also have a
 *          stopped member (S and T).
 * O (owner) holds the master. L leads a session with the slave as its
 * controlling terminal. M is a member of L's group. F leads a group of its
 * own, which L makes the foreground group. B leads a background group. In
 * mode stop, S is F's child in F's group and T is B's child in B's group; both
 * stop themselves (SIGSTOP). M, F, B, S and T hold the slave and record SIGHUP
 * and SIGCONT. F writes 5 bytes to the slave, which O does not read.
 * O tells L to exit (SIGUSR1; L calls _exit(0)). Then O polls and reads the
 * master, and sends SIGUSR1 to M, F and B: each reports write, poll and read,
 * tcgetattr and tcgetpgrp on its slave descriptor and open("/dev/tty"). Then
 * O closes the master and asks M, F and B again. In mode stop it then sends
 * SIGCONT to S and T. */
#include "common.h"

static int s_fd = -1;

static void io_test(void)
{
	char c = 'x';
	ssize_t w = write(s_fd, &c, 1);
	recf("write(slave)=%zd errno=%s", w, w < 0 ? strerrorname_np(errno) : "-");
	struct pollfd p = { .fd = s_fd, .events = POLLIN };
	int pr = poll(&p, 1, 0);
	if (pr > 0) {
		char b[16];
		ssize_t r = read(s_fd, b, sizeof b);
		recf("poll revents=0x%x read=%zd errno=%s", p.revents, r, r < 0 ? strerrorname_np(errno) : "-");
	} else recf("poll=%d (not readable)", pr);
	struct termios t;
	int g = tcgetattr(s_fd, &t);
	recf("tcgetattr=%d errno=%s", g, g < 0 ? strerrorname_np(errno) : "-");
	pid_t fg = tcgetpgrp(s_fd);
	recf("tcgetpgrp=%s errno=%s", fg < 0 ? "-1" : "a group", fg < 0 ? strerrorname_np(errno) : "-");
	int d = open("/dev/tty", O_RDWR | O_NOCTTY);
	recf("open(/dev/tty)=%s errno=%s", d < 0 ? "-1" : "a descriptor", d < 0 ? strerrorname_np(errno) : "-");
	if (d >= 0) close(d);
}

static void member_loop(void)
{
	for (;;) {
		pause();
		if (got_usr1) { got_usr1 = 0; io_test(); }
	}
}

/* owner: a process that has ended and is ours to reap is reaped and described; any other is shown from /proc */
static void look(const char *label, pid_t pid)
{
	int st;
	if (pid <= 1) return;
	pid_t w = waitpid(pid, &st, WNOHANG);
	if (w == pid) describe_status(label, pid, st);
	else proc_state(label, pid);
}

static void master_test(int m, const char *when)
{
	struct pollfd p = { .fd = m, .events = POLLIN | POLLOUT };
	int pr = poll(&p, 1, 0);
	printf("   O: master %s: poll=%d revents=0x%x\n", when, pr, pr > 0 ? p.revents : 0);
	for (int i = 1; i <= 2; i++) {
		char b[64];
		ssize_t r = read(m, b, sizeof b);
		printf("   O: master read %d -> %zd %s\n", i, r, r < 0 ? strerrorname_np(errno) : "");
	}
}

int main(int argc, char **argv)
{
	int stop = argc > 1 && !strcmp(argv[1], "stop");
	char name[128];
	pid_t L, M = 0, F = 0, B = 0, S = 0, T = 0;

	owner_init();
	printf("== leaderexit probe mode %s, owner pid %d\n", stop ? "stop" : "run", getpid());
	int m = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (m < 0 || grantpt(m) || unlockpt(m) || ptsname_r(m, name, sizeof name)) { perror("pty"); return 2; }

	L = fork();
	if (L == 0) {
		int sync_p[2], ps[2], pt[2];
		role = "L";
		close(m);
		close(rep_r);
		set_handler(SIGHUP, h_hup);
		set_handler(SIGCONT, h_cont);
		set_handler(SIGUSR1, h_usr1);
		signal(SIGTTOU, SIG_IGN);
		signal(SIGTTIN, SIG_IGN);
		if (setsid() < 0) { rec("setsid failed"); _exit(1); }
		s_fd = open(name, O_RDWR);
		if (s_fd < 0) { rec("open slave failed"); _exit(1); }
		if (ioctl(s_fd, TIOCSCTTY, 0) < 0) recf("TIOCSCTTY errno=%s", strerrorname_np(errno));
		if (pipe(sync_p) || pipe(ps) || pipe(pt)) { rec("pipe failed"); _exit(1); }
		pid_t m_pid = fork();
		if (m_pid == 0) {
			role = "M";
			rec("member of L's group");
			member_loop();
		}
		pid_t f_pid = fork();
		if (f_pid == 0) {
			pid_t s = 0;
			char c;
			role = "F";
			setpgid(0, 0);
			if (stop) {
				s = fork();
				if (s == 0) {
					role = "S";
					rec("member of F's group, stopping");
					raise(SIGSTOP);
					rec("running again after the stop");
					member_loop();
				}
			}
			{ ssize_t r = write(ps[1], &s, sizeof s); (void)r; }
			{ ssize_t r = read(sync_p[0], &c, 1); (void)r; } /* wait until made foreground */
			{ ssize_t r = write(s_fd, "fdata", 5); recf("wrote %zd bytes to the slave", r); }
			recf("fg job, own group=%d tcgetpgrp is own group=%d", getpgid(0) == getpid(), tcgetpgrp(s_fd) == getpgid(0));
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
				if (t == 0) {
					role = "T";
					rec("member of B's group, stopping");
					raise(SIGSTOP);
					rec("running again after the stop");
					member_loop();
				}
			}
			{ ssize_t r = write(pt[1], &t, sizeof t); (void)r; }
			rec("bg job");
			member_loop();
		}
		setpgid(b_pid, b_pid);
		if (tcsetpgrp(s_fd, f_pid)) recf("tcsetpgrp errno=%s", strerrorname_np(errno));
		{ ssize_t r = write(sync_p[1], "g", 1); (void)r; }
		pid_t s_pid = 0, t_pid = 0;
		{ ssize_t r = read(ps[0], &s_pid, sizeof s_pid); r = read(pt[0], &t_pid, sizeof t_pid); (void)r; }
		msleep(200);
		recf("ready M=%d F=%d B=%d S=%d T=%d", m_pid, f_pid, b_pid, s_pid, t_pid);
		while (!got_usr1) pause();
		rec("leader exiting (_exit 0)");
		_exit(0);
	}
	track(L);
	if (!wait_for("ready M=", 4000)) { printf("   leader not ready\n"); pid_t a[] = { L }; cleanup(a, 1); return 1; }
	sscanf(strstr(lastline, "ready M="), "ready M=%d F=%d B=%d S=%d T=%d", &M, &F, &B, &S, &T);
	track(M); track(F); track(B); track(S); track(T);
	drain(300);
	proc_state("L", L); proc_state("M", M); proc_state("F", F); proc_state("B", B);
	if (stop) { proc_state("S", S); proc_state("T", T); }

	printf("   -- L told to exit\n");
	kill(L, SIGUSR1);
	{ int st; waitpid(L, &st, 0); describe_status("L", L, st); }
	drain(500);
	printf("   -- after L's exit:\n");
	look("M", M); look("F", F); look("B", B); look("S", S); look("T", T);
	master_test(m, "after L's exit");
	printf("   -- io test (SIGUSR1 to M, F, B):\n");
	kill(M, SIGUSR1); drain(150);
	kill(F, SIGUSR1); drain(150);
	kill(B, SIGUSR1); drain(150);
	master_test(m, "after the io test");

	rec("closing the master");
	close(m);
	rec("closed the master");
	drain(500);
	printf("   -- after the master's close:\n");
	look("M", M); look("F", F); look("B", B); look("S", S); look("T", T);
	printf("   -- io test again (SIGUSR1 to M, F, B):\n");
	kill(M, SIGUSR1); drain(150);
	kill(F, SIGUSR1); drain(150);
	kill(B, SIGUSR1); drain(150);
	if (stop) {
		printf("   -- SIGCONT to S and T:\n");
		kill(S, SIGCONT); kill(T, SIGCONT);
		drain(300);
		look("S", S); look("T", T);
	}
	pid_t all[] = { M, F, B, S, T };
	cleanup(all, 5);
	drain(50);
	printf("== done\n");
	return 0;
}
