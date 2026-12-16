/* What the master's close does to a session on its slave.
 * usage: hup CLOCAL(0|1) HOLDER(0|1)
 *   O (owner) holds the master; L is the session leader (slave is its ctty),
 *   M is a member of L's group, F is a job in its own group made foreground.
 *   F also opens the slave a second time (its own open file).
 *   HOLDER=1: a child H of O holds the same master file; O closes first, then H.
 * After the close(s), O sends SIGUSR1 to L, M, F: each writes 1 byte to the
 * slave (and F to its own open too) and reports errno, a poll+read result
 * and tcgetattr's errno. Then O kills L (SIGKILL) alone and watches what F
 * and M get from L's exit, then cleans up. */
#include "common.h"
#include <pty.h>

static int s_fd = -1, s2_fd = -1;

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
	if (s2_fd >= 0) {
		w = write(s2_fd, &c, 1);
		recf("write(own slave open)=%zd errno=%s", w, w < 0 ? strerrorname_np(errno) : "-");
	}
}

static void member_loop(void)
{
	for (;;) {
		pause();
		if (got_usr1) { got_usr1 = 0; io_test(); }
	}
}

int main(int argc, char **argv)
{
	int clocal = argc > 1 ? atoi(argv[1]) : 0;
	int holder = argc > 2 ? atoi(argv[2]) : 0;
	char name[128];
	pid_t L = 0, H = 0, M = 0, F = 0;

	owner_init();
	printf("== hup probe: CLOCAL=%d holder=%d owner pid %d\n", clocal, holder, getpid());
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m) || ptsname_r(m, name, sizeof name)) { perror("pty"); return 2; }
	printf("   slave %s\n", name);

	if (holder) {
		H = fork();
		if (H == 0) {
			role = "H";
			set_handler(SIGTERM, h_term);
			rec("ready, holds the master");
			while (!got_term) pause();
			rec("closing its master copy");
			close(m);
			rec("closed");
			for (;;) pause();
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
		if (setsid() < 0) { rec("setsid failed"); _exit(1); }
		s_fd = open(name, O_RDWR);
		if (s_fd < 0) { rec("open slave failed"); _exit(1); }
		if (ioctl(s_fd, TIOCSCTTY, 0) < 0) recf("TIOCSCTTY errno=%s", strerrorname_np(errno));
		if (clocal) {
			struct termios t;
			tcgetattr(s_fd, &t);
			t.c_cflag |= CLOCAL;
			if (tcsetattr(s_fd, TCSANOW, &t)) rec("tcsetattr failed");
		}
		{
			struct termios t;
			tcgetattr(s_fd, &t);
			recf("slave c_cflag CLOCAL=%d, sid=%d pgid=%d", !!(t.c_cflag & CLOCAL), getsid(0), getpgid(0));
		}
		pid_t m_pid = fork();
		if (m_pid == 0) {
			role = "M";
			rec("member of L's group");
			member_loop();
		}
		pid_t f_pid = fork();
		if (f_pid == 0) {
			role = "F";
			setpgid(0, 0);
			s2_fd = open(name, O_RDWR | O_NOCTTY);
			if (s2_fd < 0) recf("second open failed errno=%s", strerrorname_np(errno));
			char c; ssize_t r = read(sync_p[0], &c, 1); (void)r; /* wait until made foreground */
			recf("fg job, pgid=%d tcgetpgrp=%d", getpgid(0), tcgetpgrp(s_fd));
			member_loop();
		}
		setpgid(f_pid, f_pid);
		if (tcsetpgrp(s_fd, f_pid)) recf("tcsetpgrp errno=%s", strerrorname_np(errno));
		{ ssize_t r = write(sync_p[1], "g", 1); (void)r; }
		recf("ready M=%d F=%d", m_pid, f_pid);
		member_loop();
	}
	track(L);
	close(sync_p[0]); close(sync_p[1]);

	if (!wait_for("ready M=", 3000)) { printf("   leader not ready\n"); pid_t a[] = { L, H }; cleanup(a, 2); return 1; }
	sscanf(strstr(lastline, "ready M="), "ready M=%d F=%d", &M, &F);
	track(M); track(F);
	drain(200);
	proc_state("L", L); proc_state("M", M); proc_state("F", F);

	rec("closing the master");
	close(m);
	rec("closed the master");
	drain(500);
	if (holder) {
		printf("   -- after the owner's close (holder still has the master):\n");
		proc_state("L", L);
		kill(H, SIGTERM);
		drain(500);
	}
	printf("   -- io test (SIGUSR1 to L, M, F):\n");
	kill(L, SIGUSR1); drain(150);
	kill(M, SIGUSR1); drain(150);
	kill(F, SIGUSR1); drain(150);
	proc_state("L", L); proc_state("M", M); proc_state("F", F);
	printf("   -- SIGKILL to L only; what do F and M get from L's exit?\n");
	rec("SIGKILL to L");
	kill(L, SIGKILL);
	{ int st; waitpid(L, &st, 0); describe_status("L", L, st); }
	drain(400);
	proc_state("M", M); proc_state("F", F);
	pid_t all[] = { M, F, H };
	cleanup(all, 3);
	drain(50);
	printf("== done\n");
	return 0;
}
