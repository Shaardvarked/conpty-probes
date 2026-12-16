/* What getsid and getpgid answer about a process of a session whose leader is alive, has exited without being
 * reaped, and has been reaped: asked by the process itself, by another process of that session, and by a process of
 * another session. No terminal.
 *
 *   O (owner) is the probe's top process. S, O's child, calls setsid() and so leads a new session. Q and W are S's
 *   children, each in a process group of its own (setpgid(0, 0)), so that S's group has no other member. Q is the
 *   process asked about; W asks from inside the session, O from outside it.
 *
 * Cases (one line each, in this order, for every run):
 *   leader-alive   S lives.
 *   leader-exited  O has told S to exit; S called _exit(0) and O has not waited for it. O knows of the exit by the
 *                  end of file on a pipe whose only write end S held; where the probe was built with waitid it
 *                  then waits until waitid with WNOWAIT says S can be reaped; and it asks 0.2 s after that. The
 *                  first item says which of the two showed the exit.
 *   leader-reaped  O has reaped S (the first item gives S's wait status).
 * Items: what each call returned. A returned number is printed as the process whose number it is ("S's number",
 * "Q's number", "W's number", "O's number"), 0 as "0", any other as "another number"; a failed call as its
 * errno's name. "no answer in 5 s" means that Q or W did not write its line in that time, "its pipe was closed"
 * that it had ended.
 *
 * Q and W end when O closes the pipes it asks them through, or by themselves after 60 s, and are left for the
 * system to reap; O signals no process except with signal 0.
 * usage: sessid [RUNS] */
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pid_t O, S, Q, W;

static const char *ename(int e)
{
	static char buf[32];
	switch (e) {
	case EPERM: return "EPERM";
	case ESRCH: return "ESRCH";
	case EINVAL: return "EINVAL";
	case EACCES: return "EACCES";
	case ECHILD: return "ECHILD";
	default: snprintf(buf, sizeof buf, "errno %d", e); return buf;
	}
}

/* A returned process number, as the role of its process. */
static const char *who(long v)
{
	if (v == -1) return ename(errno);
	if (v == 0) return "0";
	if (v == S) return "S's number";
	if (v == Q) return "Q's number";
	if (v == W) return "W's number";
	if (v == O) return "O's number";
	return "another number";
}

/* Q's and W's part: one line for each byte O sends, until O closes its end. */
static void member(int is_q, int cmd, int res)
{
	char c, line[400], a[40], b[40], d[40], e[40];
	alarm(60);
	while (read(cmd, &c, 1) == 1) {
		int n;
		if (is_q) {
			snprintf(a, sizeof a, "%s", who(getsid(0)));
			snprintf(b, sizeof b, "%s", who(getpgid(0)));
			snprintf(d, sizeof d, "%s", who(getpgrp()));
			n = snprintf(line, sizeof line, "Q getsid(0): %s; Q getpgid(0): %s; Q getpgrp(): %s\n", a, b, d);
		} else {
			snprintf(a, sizeof a, "%s", who(getsid(Q)));
			snprintf(b, sizeof b, "%s", who(getpgid(Q)));
			snprintf(d, sizeof d, "%s", who(getsid(0)));
			snprintf(e, sizeof e, "%s", who(getpgid(0)));
			n = snprintf(line, sizeof line, "W getsid(Q): %s; W getpgid(Q): %s; W getsid(0): %s; W getpgid(0): %s\n", a, b, d, e);
		}
		if (write(res, line, (size_t)n) != n)
			break;
	}
	_exit(0);
}

/* Sends one byte to a member and reads its line (without the newline) into out. */
static void ask(int cmd, int res, const char *name, char *out, size_t size)
{
	size_t n = 0;
	struct pollfd p = { res, POLLIN, 0 };
	struct timespec t0, t;
	if (write(cmd, "a", 1) != 1) {
		snprintf(out, size, "%s: could not be asked (%s)", name, ename(errno));
		return;
	}
	clock_gettime(CLOCK_MONOTONIC, &t0);
	while (n + 1 < size) {
		char c;
		long left;
		ssize_t r;
		clock_gettime(CLOCK_MONOTONIC, &t);
		left = 5000 - ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000);
		if (left <= 0 || poll(&p, 1, (int)left) <= 0) {
			snprintf(out, size, "%s: no answer in 5 s", name);
			return;
		}
		r = read(res, &c, 1);
		if (r != 1) {
			snprintf(out, size, "%s: its pipe was closed", name);
			return;
		}
		if (c == '\n')
			break;
		out[n++] = c;
	}
	out[n] = 0;
}

static void line(const char *what, int run, int cq, int rq, int cw, int rw, const char *extra)
{
	char q[400], w[400], a[40], b[40], k[40], g[40];
	int r;
	ask(cq, rq, "Q", q, sizeof q);
	ask(cw, rw, "W", w, sizeof w);
	snprintf(a, sizeof a, "%s", who(getsid(Q)));
	snprintf(b, sizeof b, "%s", who(getpgid(Q)));
	r = kill(S, 0);
	snprintf(k, sizeof k, "%s", r == 0 ? "0" : ename(errno));
	r = kill(-S, 0);
	snprintf(g, sizeof g, "%s", r == 0 ? "0" : ename(errno));
	printf("%s run %d: %sO kill(S, 0): %s; O kill(-S, 0): %s; %s; %s; O getsid(Q): %s; O getpgid(Q): %s\n",
	       what, run, extra, k, g, q, w, a, b);
	fflush(stdout);
}

static void pipe_or_die(int fd[2])
{
	if (pipe(fd) != 0) {
		perror("pipe");
		exit(2);
	}
}

static void one(int run)
{
	int to_s[2], gone[2], pids[2], cq[2], rq[2], cw[2], rw[2], status = 0;
	char c, extra[160];
	struct pollfd p;
	pid_t got[2];

	pipe_or_die(to_s); pipe_or_die(gone); pipe_or_die(pids);
	pipe_or_die(cq); pipe_or_die(rq); pipe_or_die(cw); pipe_or_die(rw);
	S = fork();
	if (S < 0) {
		perror("fork");
		exit(2);
	}
	if (S == 0) {
		S = getpid();
		close(to_s[1]); close(gone[0]); close(pids[0]);
		if (setsid() < 0)
			_exit(3);
		Q = fork();
		if (Q == 0) {
			Q = getpid();
			setpgid(0, 0);
			close(to_s[0]); close(gone[1]); close(pids[1]);
			close(cq[1]); close(rq[0]); close(cw[0]); close(cw[1]); close(rw[0]); close(rw[1]);
			member(1, cq[0], rq[1]);
		}
		W = fork();
		if (W == 0) {
			W = getpid();
			setpgid(0, 0);
			close(to_s[0]); close(gone[1]); close(pids[1]);
			close(cw[1]); close(rw[0]); close(cq[0]); close(cq[1]); close(rq[0]); close(rq[1]);
			member(0, cw[0], rw[1]);
		}
		/* S keeps none of the members' pipes, so that its exit closes nothing they use. */
		close(cq[0]); close(cq[1]); close(rq[0]); close(rq[1]);
		close(cw[0]); close(cw[1]); close(rw[0]); close(rw[1]);
		got[0] = Q; got[1] = W;
		if (Q < 0 || W < 0 || write(pids[1], got, sizeof got) != sizeof got)
			_exit(4);
		close(pids[1]);
		while (read(to_s[0], &c, 1) < 0 && errno == EINTR)
			;
		_exit(0);
	}
	close(to_s[0]); close(gone[1]); close(pids[1]);
	close(cq[0]); close(rq[1]); close(cw[0]); close(rw[1]);
	if (read(pids[0], got, sizeof got) != sizeof got) {
		printf("leader-alive run %d: S did not report its children\n", run);
		close(to_s[1]);
		waitpid(S, &status, 0);
		goto out;
	}
	Q = got[0]; W = got[1];
	usleep(100 * 1000);                     /* Q and W have called setpgid by now */

	line("leader-alive", run, cq[1], rq[0], cw[1], rw[0], "");

	if (write(to_s[1], "x", 1) != 1)
		perror("write");
	p.fd = gone[0]; p.events = POLLIN; p.revents = 0;
	if (poll(&p, 1, 5000) <= 0 || read(gone[0], &c, 1) != 0) {
		printf("leader-exited run %d: S's exit was not seen in 5 s\n", run);
	} else {
		const char *how = "the end of file on its pipe";
#ifdef HAVE_WAITID
		int i;
		how = "the end of file on its pipe, waitid not having said so in 2 s";
		for (i = 0; i < 1000; i++) {
			siginfo_t si;
			memset(&si, 0, sizeof si);
			if (waitid(P_PID, (id_t)S, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == S) {
				how = "waitid with WNOWAIT";
				break;
			}
			usleep(2000);
		}
#endif
		usleep(200 * 1000);
		snprintf(extra, sizeof extra, "S has exited and is not reaped, shown by: %s; ", how);
		line("leader-exited", run, cq[1], rq[0], cw[1], rw[0], extra);
	}

	if (waitpid(S, &status, 0) == S && WIFEXITED(status))
		snprintf(extra, sizeof extra, "S's wait status: exited %d; ", WEXITSTATUS(status));
	else
		snprintf(extra, sizeof extra, "S's wait status: status 0x%x; ", status);
	line("leader-reaped", run, cq[1], rq[0], cw[1], rw[0], extra);
out:
	close(to_s[1]); close(gone[0]); close(pids[0]);
	close(cq[1]); close(rq[0]); close(cw[1]); close(rw[0]);  /* Q and W read end of file and exit */
	usleep(100 * 1000);
}

int main(int argc, char **argv)
{
	int runs = argc > 1 ? atoi(argv[1]) : 1, i;
	O = getpid();
	signal(SIGPIPE, SIG_IGN);
	printf("== sessid; O leads its session: %s; O leads its group: %s; built with waitid: %s\n",
	       getsid(0) == O ? "yes" : "no", getpgrp() == O ? "yes" : "no",
#ifdef HAVE_WAITID
	       "yes"
#else
	       "no"
#endif
	       );
	for (i = 1; i <= runs; i++)
		one(i);
	return 0;
}
