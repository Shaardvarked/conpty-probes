/* pidfd_send_signal with PIDFD_SIGNAL_PROCESS_GROUP.
 * G leads its own group; P is G's child in G's group. O (owner, subreaper)
 * holds pidfds. Signals used: SIGUSR2 (G and P record it) and 0.
 *   (a) pidfd for P (alive, leads no group), flag PGROUP.
 *   (b) G killed (SIGKILL) and reaped while P lives: flags 0 vs PGROUP on G's pidfd.
 *   (c) unknown flag bit (1<<3), and two flags, on an exited target's pidfd,
 *       and an unknown flag on fd -1.
 *   (d) once P is also reaped: PGROUP on G's pidfd. */
#include "common.h"
/* values as in /usr/include/linux/pidfd.h (that header clashes with glibc's fcntl.h) */
#define PIDFD_SIGNAL_THREAD        (1UL << 0)
#define PIDFD_SIGNAL_THREAD_GROUP  (1UL << 1)
#define PIDFD_SIGNAL_PROCESS_GROUP (1UL << 2)

static int pidfd_open(pid_t pid) { return (int)syscall(SYS_pidfd_open, pid, 0); }
static int pss(int fd, int sig, unsigned flags) { return (int)syscall(SYS_pidfd_send_signal, fd, sig, NULL, flags); }

static void report(const char *what, int r)
{
	printf("   %-62s -> %d %s\n", what, r, r < 0 ? strerrorname_np(errno) : "");
}

int main(void)
{
	owner_init();
	printf("== pidfd group probe, owner pid %d; PIDFD_SIGNAL_PROCESS_GROUP=0x%lx\n", getpid(), (unsigned long)PIDFD_SIGNAL_PROCESS_GROUP);
	pid_t G = fork();
	if (G == 0) {
		role = "G";
		close(rep_r);
		setpgid(0, 0);
		set_handler(SIGUSR2, h_usr2);
		pid_t p = fork();
		if (p == 0) {
			role = "P";
			recf("member pgid=%d", getpgid(0));
			for (;;) pause();
		}
		recf("ready P=%d pgid=%d", p, getpgid(0));
		for (;;) pause();
	}
	setpgid(G, G);
	track(G);
	pid_t P = 0;
	if (!wait_for("ready P=", 3000)) { pid_t a[] = { G }; cleanup(a, 1); return 1; }
	sscanf(strstr(lastline, "ready P="), "ready P=%d", &P);
	track(P);
	drain(200);
	int fdG = pidfd_open(G), fdP = pidfd_open(P);
	printf("   G=%d P=%d fdG=%d fdP=%d\n", G, P, fdG, fdP);

	printf("   (a) P is alive and leads no group:\n");
	report("pidfd_send_signal(fdP, 0, NULL, PGROUP)", pss(fdP, 0, PIDFD_SIGNAL_PROCESS_GROUP));
	report("pidfd_send_signal(fdP, SIGUSR2, NULL, PGROUP)", pss(fdP, SIGUSR2, PIDFD_SIGNAL_PROCESS_GROUP));
	drain(200);
	printf("   control, G alive and leads the group:\n");
	report("pidfd_send_signal(fdG, SIGUSR2, NULL, PGROUP)", pss(fdG, SIGUSR2, PIDFD_SIGNAL_PROCESS_GROUP));
	drain(200);

	printf("   (b) G killed and reaped, P alive:\n");
	kill(G, SIGKILL);
	{ int st; waitpid(G, &st, 0); describe_status("G", G, st); }
	proc_state("P", P);
	report("pidfd_send_signal(fdG, SIGUSR2, NULL, 0)", pss(fdG, SIGUSR2, 0));
	report("pidfd_send_signal(fdG, SIGUSR2, NULL, PGROUP)", pss(fdG, SIGUSR2, PIDFD_SIGNAL_PROCESS_GROUP));
	drain(200);

	printf("   (c) exited target's pidfd (fdG) with bad flags:\n");
	report("pidfd_send_signal(fdG, SIGUSR2, NULL, 1<<3)", pss(fdG, SIGUSR2, 1u << 3));
	report("pidfd_send_signal(fdG, SIGUSR2, NULL, PGROUP|THREAD)", pss(fdG, SIGUSR2, PIDFD_SIGNAL_PROCESS_GROUP | PIDFD_SIGNAL_THREAD));
	report("pidfd_send_signal(-1, SIGUSR2, NULL, 1<<3)", pss(-1, SIGUSR2, 1u << 3));
	report("pidfd_send_signal(-1, SIGUSR2, NULL, 0)", pss(-1, SIGUSR2, 0));
	drain(100);

	printf("   (d) P killed and reaped too:\n");
	kill(P, SIGKILL);
	{ int st; pid_t w = waitpid(P, &st, 0); if (w == P) describe_status("P", P, st); else printf("   waitpid P: %s\n", strerror(errno)); }
	report("pidfd_send_signal(fdG, 0, NULL, PGROUP)", pss(fdG, 0, PIDFD_SIGNAL_PROCESS_GROUP));
	report("pidfd_send_signal(fdG, SIGUSR2, NULL, PGROUP)", pss(fdG, SIGUSR2, PIDFD_SIGNAL_PROCESS_GROUP));
	report("pidfd_send_signal(fdP, SIGUSR2, NULL, 0)", pss(fdP, SIGUSR2, 0));
	pid_t all[] = { P };
	cleanup(all, 1);
	drain(50);
	printf("== done\n");
	return 0;
}
