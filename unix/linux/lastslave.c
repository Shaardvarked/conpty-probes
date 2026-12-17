/* A session leader closes its only slave descriptor while the master stays open (Linux).
 * usage: lastslave CASE RUN      CASE: devtty, bare, devtty-clocal, bare-clocal
 *
 * O (the owner) holds the master. L leads a session with the slave as its controlling terminal, counts SIGHUP and
 * SIGCONT, and closes its slave descriptor, the slave's only open. L reads the terminal number of its own
 * /proc/self/stat before and after. "devtty": L then opens /dev/tty and closes it again. "bare": it does not.
 * "-clocal": L sets CLOCAL on the terminal (and reads it back) before closing its slave descriptor.
 * Then O closes the master and looks at L 0.4 s later. */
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
	char st; int ppid, pgrp, sid, nr;      /* after ')': state ppid pgrp session tty_nr */
	if (sscanf(p + 2, "%c %d %d %d %d", &st, &ppid, &pgrp, &sid, &nr) != 5) return -1;
	return nr;
}

int main(int argc, char **argv)
{
	const char *cs = argc > 1 ? argv[1] : "devtty", *run = argc > 2 ? argv[2] : "1";
	int devtty = !strncmp(cs, "devtty", 6), clocal = strstr(cs, "clocal") != NULL;
	char name[128];
	owner_init();
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m) || ptsname_r(m, name, sizeof name)) { item("no pty: %s", en(errno)); finish(cs, run); return 2; }
	pid_t L = fork();
	if (L == 0) {
		role = "L";
		close(m);
		close(rep_r);
		set_handler(SIGHUP, h_hup);
		set_handler(SIGCONT, h_cont);
		setsid();
		int s = open(name, O_RDWR);
		if (s < 0 || ioctl(s, TIOCSCTTY, 0) < 0) { rec("failed"); _exit(1); }
		if (clocal) {
			struct termios t;
			tcgetattr(s, &t);
			t.c_cflag |= CLOCAL;
			tcsetattr(s, TCSANOW, &t);
			tcgetattr(s, &t);
			recf("clocal %s", t.c_cflag & CLOCAL ? "set" : "clear");
		}
		long before = tty_nr();
		recf("a %s", before > 0 ? "yes" : "no");
		int c = close(s);
		recf("b %s", res(c));
		recf("c %s", tty_nr() == before ? "yes" : "no");
		if (devtty) {
			int t = open("/dev/tty", O_RDWR);
			recf("d %s", t < 0 ? en(errno) : "opens");
			if (t >= 0) close(t);
			recf("e %s", tty_nr() == before ? "yes" : "no");
		}
		rec("ready");
		idle();
	}
	track(L);
	if (!said("L", "ready", 0, 4000)) { item("L did not get ready"); pid_t a[] = { L }; cleanup(a, 1); finish(cs, run); return 1; }
	if (clocal) item("CLOCAL on the terminal, as L read it back: %s", or_none(said("L", "clocal ", 0, 0)));
	item("L's terminal number in /proc/self/stat, the slave open, is not 0: %s", or_none(said("L", "a ", 0, 0)));
	item("L's close of its slave descriptor, the slave's only open: %s", or_none(said("L", "b ", 0, 0)));
	item("L's terminal number after that close is the same: %s", or_none(said("L", "c ", 0, 0)));
	if (devtty) {
		item("open(\"/dev/tty\") by L after that close: %s", or_none(said("L", "d ", 0, 0)));
		item("L's terminal number after closing the /dev/tty descriptor is the same: %s", or_none(said("L", "e ", 0, 0)));
	}
	pump(300);
	long t1 = now_us();
	item("handlers that ran in L before the master's close: %s", sigs("L", 0, t1));
	close(m);
	pump(400);
	item("handlers that ran in L from the master's close to 0.4 s after it: %s", sigs("L", t1, now_us()));
	item("L 0.4 s after the master's close, as /proc shows it: %s", proc_text(L));
	pid_t all[] = { L };
	cleanup(all, 1);
	finish(cs, run);
	return 0;
}
