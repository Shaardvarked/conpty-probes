/* PID 1 for a kernel booted in QEMU with this program and the probes in its
 * initramfs. It mounts /proc, /dev and /dev/pts, sends output to the second
 * serial port, runs each line of /run.list as a command, one after the other
 * (all of them in one session, led by a child of PID 1 that has no
 * controlling terminal), reaps the orphans they leave, and resets the
 * machine, which ends QEMU when it was started with -no-reboot. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

int main(void)
{
	struct utsname u;
	int st;

	mkdir("/proc", 0555);
	mkdir("/dev", 0755);
	mkdir("/tmp", 01777);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mkdir("/dev/pts", 0755);
	mount("devpts", "/dev/pts", "devpts", 0, "mode=620,ptmxmode=666");
	int fd = open("/dev/ttyS1", O_WRONLY | O_NOCTTY);
	if (fd < 0) fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		struct termios t;
		if (tcgetattr(fd, &t) == 0) { cfmakeraw(&t); tcsetattr(fd, TCSANOW, &t); }
		dup2(fd, 1);
		dup2(fd, 2);
	}
	if (fd > 2) close(fd);
	int nul = open("/dev/null", O_RDONLY);
	if (nul >= 0) dup2(nul, 0);
	if (nul > 2) close(nul);
	setvbuf(stdout, NULL, _IOLBF, 0);
	uname(&u);
	printf("== system: %s %s %s %s\n", u.sysname, u.release, u.version, u.machine);
	fflush(stdout);

	pid_t sh = fork();
	if (sh == 0) {
		char line[512];
		setsid();
		FILE *f = fopen("/run.list", "re");
		if (!f) printf("no /run.list: %s\n", strerror(errno));
		while (f && fgets(line, sizeof line, f)) {
			char *argv[16];
			int n = 0;
			for (char *t = strtok(line, " \n"); t && n < 15; t = strtok(NULL, " \n")) argv[n++] = t;
			argv[n] = NULL;
			if (!n || argv[0][0] == '#') continue;
			printf("#####");
			for (int i = 0; i < n; i++) printf(" %s", i ? argv[i] : (strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0]));
			printf("\n");
			fflush(stdout);
			pid_t p = fork();
			if (p == 0) {
				execv(argv[0], argv);
				printf("exec %s: %s\n", argv[0], strerror(errno));
				_exit(127);
			}
			while (waitpid(p, &st, 0) < 0 && errno == EINTR) ;
			printf("##### exit %d\n", WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
			fflush(stdout);
		}
		printf("== end of list\n");
		fflush(stdout);
		_exit(0);
	}
	for (;;) {                               /* PID 1 reaps the orphans the probes leave, as they come */
		pid_t w = waitpid(-1, &st, 0);
		if (w == sh || (w < 0 && errno != EINTR)) break;
	}
	while (waitpid(-1, &st, WNOHANG) > 0) ;
	fflush(stdout);
	sync();
	tcdrain(1);
	reboot(RB_AUTOBOOT);
	for (;;) pause();
}
