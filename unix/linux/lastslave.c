/* The session leader L closes its only (last) slave descriptor with
 * close(2) while O holds the master. Is the session's controlling tty kept
 * (tty_nr in /proc/self/stat, open("/dev/tty"))? Is any signal sent? Then O
 * closes the master: does the hangup still reach L? */
#include "common.h"

static long tty_nr(void)
{
	char b[1024];
	int fd = open("/proc/self/stat", O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	if (n <= 0) return -1;
	b[n] = 0;
	char *p = strrchr(b, ')');
	if (!p) return -1;
	/* fields after ')': state ppid pgrp session tty_nr */
	char st; int ppid, pgrp, sid, nr;
	if (sscanf(p + 2, "%c %d %d %d %d", &st, &ppid, &pgrp, &sid, &nr) != 5) return -1;
	return nr;
}

int main(void)
{
	char name[128];
	owner_init();
	printf("== lastslave probe, owner pid %d\n", getpid());
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m) || ptsname_r(m, name, sizeof name)) { perror("pty"); return 2; }
	pid_t L = fork();
	if (L == 0) {
		role = "L";
		close(m);
		close(rep_r);
		set_handler(SIGHUP, h_hup);
		set_handler(SIGCONT, h_cont);
		setsid();
		int s = open(name, O_RDWR);
		ioctl(s, TIOCSCTTY, 0);
		recf("holds slave fd %d only; tty_nr=%ld", s, tty_nr());
		int c = close(s);
		recf("close(last slave fd)=%d; tty_nr now=%ld", c, tty_nr());
		int t = open("/dev/tty", O_RDWR);
		recf("open(/dev/tty)=%d errno=%s", t, t < 0 ? strerrorname_np(errno) : "-");
		if (t >= 0) close(t);
		recf("after closing /dev/tty fd: tty_nr=%ld", tty_nr());
		rec("ready");
		for (;;) pause();
	}
	track(L);
	if (!wait_for(" ready", 3000)) { pid_t a[] = { L }; cleanup(a, 1); return 1; }
	drain(300);
	rec("closing the master");
	close(m);
	drain(400);
	pid_t all[] = { L };
	cleanup(all, 1);
	printf("== done\n");
	return 0;
}
