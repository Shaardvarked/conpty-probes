/* PID 1 for a kernel booted in QEMU with this program and the probes in its
 * initramfs. It mounts /proc, /dev and /dev/pts, sends output to the second
 * serial port, runs each line of /run.list as a command, one after the other
 * (all of them in one session, led by a child of PID 1 that has no
 * controlling terminal), reaps the orphans they leave, and resets the
 * machine, which ends QEMU when it was started with -no-reboot.
 *
 * A line is a command and its arguments, printed as "##### name arguments"
 * with the command's last path component for its name. Or it is
 *     @SECONDS words -- command arguments
 * which is printed as "##### words" and may run for SECONDS: after that every
 * process but this one and PID 1 is killed and "##### timeout after SECONDS s"
 * is printed where the exit status would be. One more child of PID 1 leads a
 * session of its own and only waits, until a time limit's kill ends it. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* SIGKILL to every process /proc lists but process 1, the caller and keep */
static void kill_all_but(pid_t keep)
{
	DIR *d = opendir("/proc");
	if (!d) { kill(-1, SIGKILL); return; }
	for (struct dirent *e; (e = readdir(d));) {
		char *end;
		long pid = strtol(e->d_name, &end, 10);
		if (*end || pid <= 1 || pid == (long)getpid() || pid == (long)keep) continue;
		kill((pid_t)pid, SIGKILL);
	}
	closedir(d);
}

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
	/* the results go to the second serial port, or to the device named in /results.dev (aarch64's virt machine has
	 * one UART: there qemu.sh names a virtio console, /dev/hvc0, since the 8250 driver's ttyS1 has no UART behind it) */
	char dev[64] = "/dev/ttyS1";
	FILE *named = fopen("/results.dev", "re");
	if (named) {
		if (fgets(dev, sizeof dev, named)) dev[strcspn(dev, "\n")] = 0;
		fclose(named);
	}
	int fd = open(dev, O_WRONLY | O_NOCTTY);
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

	pid_t idle = fork();                     /* a process of root's that leads a group and a session of its own and does
	                                          * nothing: killpg.py's refusing case looks for such a group */
	if (idle == 0) {
		setsid();
		for (;;) pause();
	}

	pid_t sh = fork();
	if (sh == 0) {
		char line[512];
		setsid();
		FILE *f = fopen("/run.list", "re");
		if (!f) printf("no /run.list: %s\n", strerror(errno));
		while (f && fgets(line, sizeof line, f)) {
			char *words[32], **argv = words;
			int n = 0, limit = 0, late = 0;
			for (char *t = strtok(line, " \n"); t && n < 31; t = strtok(NULL, " \n")) words[n++] = t;
			words[n] = NULL;
			if (!n || words[0][0] == '#') continue;
			printf("#####");
			if (words[0][0] == '@') {
				int sep = 1;
				limit = atoi(words[0] + 1);
				while (sep < n && strcmp(words[sep], "--")) sep++;
				for (int i = 1; i < sep; i++) printf(" %s", words[i]);
				if (limit <= 0 || sep + 1 >= n) {
					printf("\n##### not run: the line is not \"@SECONDS words -- command\"\n");
					fflush(stdout);
					continue;
				}
				argv = words + sep + 1;
			} else {
				for (int i = 0; i < n; i++) printf(" %s", i ? argv[i] : (strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0]));
			}
			printf("\n");
			fflush(stdout);
			pid_t p = fork();
			if (p == 0) {
				execv(argv[0], argv);
				printf("exec %s: %s\n", argv[0], strerror(errno));
				_exit(127);
			}
			double t0 = now();
			for (;;) {
				pid_t w = waitpid(p, &st, limit ? WNOHANG : 0);
				if (w == p || (w < 0 && errno != EINTR)) break;
				if (limit && now() - t0 > limit) {     /* every process but PID 1, this one and idle (killpg.py's refusing case needs it) */
					kill_all_but(idle);
					while (waitpid(p, &st, 0) < 0 && errno == EINTR) ;
					late = 1;
					break;
				}
				if (limit) usleep(20000);
			}
			if (late) printf("##### timeout after %d s\n", limit);
			else printf("##### exit %d\n", WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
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
