/* pidfd_send_signal with the flag PIDFD_SIGNAL_PROCESS_GROUP (Linux).
 * usage: pidfdgrp RUN
 *
 * G leads a group of its own; P is G's child in that group. Both count SIGUSR2. O (the owner) opens a pidfd for
 * each and makes the calls the items name, in the order of the items: with G and P alive; after G was killed
 * (SIGKILL) and reaped while P lives; with flags that do not exist or do not go together; and after P was killed
 * and reaped too. "handlers that ran" are those of the 0.2 s after a call. */
#include "common.h"
/* values as in /usr/include/linux/pidfd.h (that header clashes with glibc's fcntl.h) */
#define PIDFD_SIGNAL_THREAD        (1UL << 0)
#define PIDFD_SIGNAL_THREAD_GROUP  (1UL << 1)
#define PIDFD_SIGNAL_PROCESS_GROUP (1UL << 2)

static int pidfd_open_(pid_t pid) { return (int)syscall(SYS_pidfd_open, pid, 0); }
static int pss(int fd, int sig, unsigned flags) { return (int)syscall(SYS_pidfd_send_signal, fd, sig, NULL, flags); }

static void call(const char *what, int r, int watch)
{
	const char *v = res(r);
	long t = now_us();
	item("%s: %s", what, v);
	if (watch) {
		pump(200);
		item("handlers that ran in G and in P in the 0.2 s after this call (%s): %s / %s", what, sigs("G", t - 1000, now_us()), sigs("P", t - 1000, now_us()));
	}
}

int main(int argc, char **argv)
{
	const char *run = argc > 1 ? argv[1] : "1";
	owner_init();
	pid_t G = fork();
	if (G == 0) {
		role = "G";
		close(rep_r);
		setpgid(0, 0);
		set_handler(SIGUSR2, h_usr2);
		pid_t p = fork();
		if (p == 0) { role = "P"; idle(); }
		recf("ready %d", p);
		idle();
	}
	setpgid(G, G);
	track(G);
	pid_t P = 0;
	const char *rdy = said("G", "ready ", 0, 4000);
	if (!rdy) { item("G did not get ready"); pid_t a[] = { G }; cleanup(a, 1); finish("pidfdgrp", run); return 1; }
	sscanf(rdy, "%d", &P);
	track(P);
	int fdG = pidfd_open_(G), eg = errno, fdP = pidfd_open_(P), ep = errno;
	if (fdG < 0 || fdP < 0) {
		item("pidfd_open for G and for P: %s / %s", fdG < 0 ? en(eg) : "opens", fdP < 0 ? en(ep) : "opens");
		pid_t a[] = { G, P }; cleanup(a, 2); finish("pidfdgrp", run); return 1;
	}
	pump(100);
	call("G and P alive, flags 0 on G's pidfd with SIGUSR2", pss(fdG, SIGUSR2, 0), 1);
	call("G and P alive, PIDFD_SIGNAL_PROCESS_GROUP on P's pidfd (P leads no group) with signal 0", pss(fdP, 0, PIDFD_SIGNAL_PROCESS_GROUP), 0);
	call("G and P alive, PIDFD_SIGNAL_PROCESS_GROUP on P's pidfd (P leads no group) with SIGUSR2", pss(fdP, SIGUSR2, PIDFD_SIGNAL_PROCESS_GROUP), 1);
	call("G and P alive, PIDFD_SIGNAL_PROCESS_GROUP on G's pidfd with SIGUSR2", pss(fdG, SIGUSR2, PIDFD_SIGNAL_PROCESS_GROUP), 1);
	kill(G, SIGKILL);
	item("G's wait status after O's SIGKILL: %s", reap_text(G, 3000));
	untrack(G);
	item("P after G was killed and reaped, as /proc shows it: %s", proc_text(P));
	call("G reaped and P alive, flags 0 on G's pidfd with SIGUSR2", pss(fdG, SIGUSR2, 0), 1);
	call("G reaped and P alive, PIDFD_SIGNAL_PROCESS_GROUP on G's pidfd with SIGUSR2", pss(fdG, SIGUSR2, PIDFD_SIGNAL_PROCESS_GROUP), 1);
	call("G reaped and P alive, a flag that does not exist (1<<3) on G's pidfd", pss(fdG, SIGUSR2, 1u << 3), 0);
	call("G reaped and P alive, PIDFD_SIGNAL_PROCESS_GROUP together with PIDFD_SIGNAL_THREAD on G's pidfd", pss(fdG, SIGUSR2, PIDFD_SIGNAL_PROCESS_GROUP | PIDFD_SIGNAL_THREAD), 0);
	call("a flag that does not exist (1<<3) on descriptor -1", pss(-1, SIGUSR2, 1u << 3), 0);
	call("PIDFD_SIGNAL_PROCESS_GROUP on descriptor -1", pss(-1, SIGUSR2, PIDFD_SIGNAL_PROCESS_GROUP), 0);
	call("flags 0 on descriptor -1", pss(-1, SIGUSR2, 0), 0);
	kill(P, SIGKILL);
	item("P's wait status after O's SIGKILL: %s", reap_text(P, 3000));
	untrack(P);
	call("G and P both reaped, PIDFD_SIGNAL_PROCESS_GROUP on G's pidfd with signal 0", pss(fdG, 0, PIDFD_SIGNAL_PROCESS_GROUP), 0);
	call("G and P both reaped, PIDFD_SIGNAL_PROCESS_GROUP on G's pidfd with SIGUSR2", pss(fdG, SIGUSR2, PIDFD_SIGNAL_PROCESS_GROUP), 0);
	call("flags 0 on P's pidfd with SIGUSR2", pss(fdP, SIGUSR2, 0), 0);
	cleanup(NULL, 0);
	finish("pidfdgrp", run);
	return 0;
}
