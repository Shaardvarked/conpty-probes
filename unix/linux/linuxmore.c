/* Linux alone: epoll on a pidfd and on the two ends of a pty, the process connector, thread pidfds (PIDFD_THREAD) and
 * a process whose main thread ends first, PTRACE_SEIZE, and vhangup.
 * usage: linuxmore CASE RUN
 *   CASE: epoll-pidfd, epoll-master, epoll-slave, connector, pidfd-thread, leader-thread-exits, seize, vhangup
 *
 * O is the owner, the top process. "epoll_wait" is one call on an epoll instance holding the one descriptor named,
 * asked for EPOLLIN, EPOLLPRI, EPOLLOUT and EPOLLRDHUP (EPOLLERR and EPOLLHUP are always reported); its answer is
 * the events of the one entry it gave, or "nothing" when it gave none in the time named.
 *
 * epoll-pidfd         C is O's child; O opens a pidfd for it and adds it to an epoll instance. epoll_wait with a
 *                     zero timeout; O tells C to _exit(4); epoll_wait for up to 1 s, and how long it took; waitid
 *                     on the pidfd with WEXITED and WNOHANG; epoll_wait with a zero timeout after that reap.
 * epoll-master        L leads a session with the slave as its controlling terminal; O holds the master
 *                     (non-blocking) in an epoll instance. epoll_wait (zero timeout) before anything; after L writes
 *                     "abc" on its slave descriptor; a read of the master; after L exits (its descriptor the slave's
 *                     only open), epoll_wait for up to 0.5 s, and a read of the master.
 * epoll-slave         O holds the master and an open of the slave of its own (O_NOCTTY, non-blocking) in an epoll
 *                     instance. epoll_wait (zero timeout) before anything; after O writes "xyz" and a newline on the
 *                     master; a read of the slave; after O closes the master, epoll_wait for up to 0.5 s, a read
 *                     and a 1-byte write on the slave.
 * connector           first, where O stands: its PID namespace as /proc/self/ns/pid names it (pid:[4026531836] is the
 *                     first, the one namespace whose listen requests the process connector takes) and whether
 *                     /proc/self/net/connector is there (it is made in the first network namespace alone, where the
 *                     connector's kernel socket is, and where the kernel has the connector).
 *                     O opens a NETLINK_CONNECTOR socket, joins CN_IDX_PROC and sends PROC_CN_MCAST_LISTEN; then C,
 *                     O's child, calls setsid and _exit(3). The answers of socket, bind and send; the
 *                     acknowledgement's error number; and, in the order they came within 1 s, the events whose
 *                     process is C: fork (and whether its parent is O), sid, exit (its exit_code and exit_signal).
 * pidfd-thread        C, O's child, has a thread T. pidfd_open for C; pidfd_open for T's thread id with no flags
 *                     and with PIDFD_THREAD; poll of each pidfd (POLLIN, zero timeout). T ends (the exit system
 *                     call: that thread alone); 0.2 s later the polls again. C's main thread then calls _exit(5);
 *                     0.2 s later the poll of C's pidfd and waitid on it with WEXITED and WNOHANG.
 * leader-thread-exits C as in pidfd-thread; pidfd_open for C with no flags and with PIDFD_THREAD. C's main thread
 *                     ends (the exit system call), T lives: 0.2 s later C as /proc shows it, the polls of the two
 *                     pidfds, waitid on C's pidfd with WEXITED, WNOHANG and WNOWAIT, and kill(C, 0). T then ends,
 *                     the process's last thread: 0.2 s later the polls, and waitid on the pidfd with WEXITED and
 *                     WNOHANG.
 * seize               C, O's child, lets any process trace it (prctl PR_SET_PTRACER, PR_SET_PTRACER_ANY). D,
 *                     another child of O, calls PTRACE_SEIZE on C. At each step: C as /proc shows
 *                     it, the poll of C's pidfd, and O's waitid on C's number with WSTOPPED, WCONTINUED, WEXITED,
 *                     WNOHANG and WNOWAIT, which reaps nothing. Steps: after the seize; D's PTRACE_INTERRUPT and
 *                     D's wait for C (its status, and the ptrace event in it); D's PTRACE_CONT; O's SIGSTOP to C,
 *                     then D's wait for C (the signal's delivery stop); D's PTRACE_CONT with SIGSTOP, then D's wait
 *                     (the group stop); D's PTRACE_LISTEN; O's SIGCONT to C, then D's waits 0.2 s later (two, with
 *                     WNOHANG); D's PTRACE_CONT; O's SIGKILL to C, before D waits; D's wait for C; O's reap of C
 *                     through the pidfd. Each of D's waits that is not WNOHANG looks every 10 ms for 2 s at most.
 * vhangup             L leads a session with the slave as its controlling terminal; M, L's child, is in L's group
 *                     and holds the slave too; both count SIGHUP and SIGCONT. L calls vhangup(): its answer, the
 *                     handlers that ran in L and M in the 0.3 s after it, the master's poll (POLLIN, zero timeout)
 *                     and read, a 1-byte write on the slave by L and by M, an open of /dev/tty by M, and
 *                     tcgetpgrp on the master. (vhangup needs CAP_SYS_TTY_CONFIG.)
 */
#include "common.h"
#include <linux/cn_proc.h>
#include <linux/connector.h>
#include <linux/netlink.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/ptrace.h>
#include <sys/socket.h>

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef P_PIDFD
#define P_PIDFD 3
#endif
#ifndef PR_SET_PTRACER
#define PR_SET_PTRACER 0x59616d61
#endif
#ifndef PR_SET_PTRACER_ANY
#define PR_SET_PTRACER_ANY ((unsigned long)-1)
#endif
#define PIDFD_THREAD_ O_EXCL
#define P_SEIZE 0x4206
#define P_INTERRUPT 0x4207
#define P_LISTEN 0x4208
#define P_CONT 7
#define P_EVENT_STOP 128

static int pidfd_open_(pid_t pid, unsigned flags) { return (int)syscall(SYS_pidfd_open, pid, flags); }

static const char *ep_names(unsigned ev)
{
	static char b[4][96];
	static int k;
	static const struct { unsigned bit; const char *n; } t[] = { { EPOLLIN, "EPOLLIN" }, { EPOLLPRI, "EPOLLPRI" }, { EPOLLOUT, "EPOLLOUT" },
		{ EPOLLERR, "EPOLLERR" }, { EPOLLHUP, "EPOLLHUP" }, { EPOLLRDHUP, "EPOLLRDHUP" } };
	char *o = b[k = (k + 1) & 3];
	o[0] = 0;
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
		if (ev & t[i].bit) { if (o[0]) strcat(o, "|"); strcat(o, t[i].n); }
	return o[0] ? o : "no bits";
}

static int ep_for(int fd)
{
	int ep = epoll_create1(EPOLL_CLOEXEC);
	struct epoll_event e = { .events = EPOLLIN | EPOLLPRI | EPOLLOUT | EPOLLRDHUP, .data.fd = fd };
	if (ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) < 0) { item("epoll_ctl: %s", en(errno)); return -1; }
	return ep;
}

static const char *ep_wait(int ep, int ms)
{
	static char b[4][160];
	static int k;
	char *o = b[k = (k + 1) & 3];
	struct epoll_event e;
	long t = now_us();
	int n = epoll_wait(ep, &e, 1, ms);
	if (n < 0) return en(errno);
	if (n == 0) return "nothing";
	if (ms > 0) snprintf(o, sizeof b[0], "%s, after %.3f s", ep_names(e.events), (now_us() - t) / 1e6);
	else snprintf(o, sizeof b[0], "%s", ep_names(e.events));
	return o;
}

static const char *poll_in(int fd)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	int r = poll(&p, 1, 0);
	return r < 0 ? en(errno) : poll_names(r ? p.revents : 0);
}

static const char *read_text(int fd)
{
	static char b[4][48];
	static int k;
	char *o = b[k = (k + 1) & 3], buf[64];
	ssize_t n = read(fd, buf, sizeof buf);
	if (n < 0) return en(errno);
	if (n == 0) return "end of file (0 bytes)";
	snprintf(o, sizeof b[0], "%zd bytes", n);
	return o;
}

static const char *waitid_text(idtype_t type, id_t id, int flags)
{
	static char b[4][64];
	static int k;
	char *o = b[k = (k + 1) & 3];
	siginfo_t si;
	memset(&si, 0, sizeof si);
	if (waitid(type, id, &si, flags) < 0) return en(errno);
	if (si.si_pid == 0) return "returns 0 and names no process";
	const char *what = si.si_code == CLD_EXITED ? "exited" : si.si_code == CLD_KILLED ? "killed" : si.si_code == CLD_DUMPED ? "dumped" :
	                   si.si_code == CLD_STOPPED ? "stopped" : si.si_code == CLD_TRAPPED ? "trapped" : si.si_code == CLD_CONTINUED ? "continued" : "other";
	if (si.si_code == CLD_EXITED) snprintf(o, sizeof b[0], "%s %d", what, si.si_status);
	else snprintf(o, sizeof b[0], "%s, signal %d", what, si.si_status);
	return o;
}

static int cmd_p[2];                    /* O to a child: one letter a command */

static char next_cmd(void)
{
	char c = 0;
	ssize_t r;
	do r = read(cmd_p[0], &c, 1); while (r < 0 && errno == EINTR);
	return r == 1 ? c : 'q';
}

static void tell(char c) { ssize_t r = write(cmd_p[1], &c, 1); (void)r; }

static int open_pty(char *name, size_t n)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m) || ptsname_r(m, name, n)) return -1;
	return m;
}

/* ---- epoll */

static void epoll_pidfd(void)
{
	pid_t c = fork();
	if (c == 0) { role = "C"; close(rep_r); next_cmd(); _exit(4); }
	track(c);
	int pfd = pidfd_open_(c, 0);
	if (pfd < 0) { item("pidfd_open for C: %s", en(errno)); return; }
	int ep = ep_for(pfd);
	if (ep < 0) return;
	item("epoll_wait before C's exit: %s", ep_wait(ep, 0));
	tell('x');
	item("epoll_wait after O told C to exit: %s", ep_wait(ep, 1000));
	item("waitid on the pidfd with WEXITED and WNOHANG: %s", waitid_text((idtype_t)P_PIDFD, (id_t)pfd, WEXITED | WNOHANG));
	untrack(c);
	item("epoll_wait after that reap: %s", ep_wait(ep, 0));
}

static void epoll_master(void)
{
	char name[128];
	int m = open_pty(name, sizeof name);
	if (m < 0) { item("no pty: %s", en(errno)); return; }
	fcntl(m, F_SETFL, fcntl(m, F_GETFL) | O_NONBLOCK);
	pid_t l = fork();
	if (l == 0) {
		role = "L";
		close(m);
		close(rep_r);
		setsid();
		int s = open(name, O_RDWR);
		if (s < 0 || ioctl(s, TIOCSCTTY, 0) < 0) { rec("failed"); _exit(1); }
		rec("ready");
		for (;;) {
			char c = next_cmd();
			if (c == 'w') { ssize_t r = write(s, "abc", 3); (void)r; rec("wrote"); }
			else _exit(0);
		}
	}
	track(l);
	if (!said("L", "ready", 0, 4000)) { item("L did not get ready"); return; }
	int ep = ep_for(m);
	if (ep < 0) return;
	item("epoll_wait on the master before anything: %s", ep_wait(ep, 0));
	long t = now_us();
	tell('w');
	said("L", "wrote", t, 2000);
	msleep(100);
	item("epoll_wait after L's write of \"abc\": %s", ep_wait(ep, 0));
	item("the master's read then: %s", read_text(m));
	tell('x');
	item("L's wait status: %s", reap_text(l, 3000));
	untrack(l);
	item("epoll_wait after L's exit: %s", ep_wait(ep, 500));
	item("the master's read then: %s", read_text(m));
	close(m);
}

static void epoll_slave(void)
{
	char name[128];
	int m = open_pty(name, sizeof name);
	if (m < 0) { item("no pty: %s", en(errno)); return; }
	int s = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (s < 0) { item("O's open of the slave: %s", en(errno)); close(m); return; }
	int ep = ep_for(s);
	if (ep < 0) return;
	item("epoll_wait on the slave before anything: %s", ep_wait(ep, 0));
	{ ssize_t r = write(m, "xyz\n", 4); (void)r; }
	msleep(100);
	item("epoll_wait after O's write of \"xyz\" and a newline on the master: %s", ep_wait(ep, 0));
	item("the slave's read then: %s", read_text(s));
	close(m);
	item("epoll_wait after O's close of the master: %s", ep_wait(ep, 500));
	item("the slave's read then: %s", read_text(s));
	char c = 'q';
	ssize_t w = write(s, &c, 1);
	item("a 1-byte write on the slave then: %s", w < 0 ? en(errno) : "writes 1");
	close(s);
}

/* ---- the process connector */

/* what /proc/self/ns/pid names: pid:[4026531836] is the first PID namespace (its inode number is fixed, 0xEFFFFFFC) */
static const char *pid_ns(void)
{
	static char out[96];
	ssize_t n = readlink("/proc/self/ns/pid", out, sizeof out - 1);
	if (n < 0) return en(errno);
	out[n] = 0;
	return out;
}

static void connector(void)
{
	item("O's PID namespace, as /proc/self/ns/pid names it (the first namespace's is pid:[4026531836]): %s", pid_ns());
	item("/proc/self/net/connector: %s", access("/proc/self/net/connector", F_OK) == 0 ? "there" : en(errno));
	int sk = socket(PF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_CONNECTOR);
	item("socket(PF_NETLINK, NETLINK_CONNECTOR): %s", sk < 0 ? en(errno) : "opens");
	if (sk < 0) return;
	struct sockaddr_nl sa;
	memset(&sa, 0, sizeof sa);
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = CN_IDX_PROC;
	int b = bind(sk, (struct sockaddr *)&sa, sizeof sa);
	item("bind to CN_IDX_PROC: %s", b < 0 ? en(errno) : "succeeds");
	if (b < 0) { close(sk); return; }
	char msg[NLMSG_SPACE(sizeof(struct cn_msg) + sizeof(int))];
	memset(msg, 0, sizeof msg);
	struct nlmsghdr *nh = (struct nlmsghdr *)msg;
	nh->nlmsg_len = NLMSG_LENGTH(sizeof(struct cn_msg) + sizeof(int));
	nh->nlmsg_type = NLMSG_DONE;
	nh->nlmsg_pid = getpid();
	struct cn_msg *cn = NLMSG_DATA(nh);
	cn->id.idx = CN_IDX_PROC;
	cn->id.val = CN_VAL_PROC;
	cn->len = sizeof(int);
	int op = PROC_CN_MCAST_LISTEN;
	memcpy(cn->data, &op, sizeof op);
	ssize_t sent = send(sk, msg, nh->nlmsg_len, 0);
	item("send of PROC_CN_MCAST_LISTEN: %s", sent < 0 ? en(errno) : "succeeds");
	pid_t c = fork();
	if (c == 0) { setsid(); _exit(3); }
	track(c);
	char events[600] = "", ack[64] = "no acknowledgement";
	long end = now_us() + 1000000L;
	while (now_us() < end) {
		struct pollfd p = { .fd = sk, .events = POLLIN };
		if (poll(&p, 1, (int)((end - now_us()) / 1000)) <= 0) break;
		char buf[8192] __attribute__((aligned(NLMSG_ALIGNTO)));
		ssize_t n = recv(sk, buf, sizeof buf, 0);
		if (n <= 0) break;
		int len = (int)n;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, len); h = NLMSG_NEXT(h, len)) {
			struct cn_msg *cm = NLMSG_DATA(h);
			struct proc_event *ev = (struct proc_event *)cm->data;
			char one[120] = "";
			if (ev->what == PROC_EVENT_NONE) { snprintf(ack, sizeof ack, "%s", ev->event_data.ack.err ? en(ev->event_data.ack.err) : "0"); continue; }
			if (ev->what == PROC_EVENT_FORK && ev->event_data.fork.child_tgid == c)
				snprintf(one, sizeof one, "fork (its parent %s)", ev->event_data.fork.parent_tgid == getpid() ? "O" : "another process");
			else if (ev->what == PROC_EVENT_SID && ev->event_data.sid.process_tgid == c)
				snprintf(one, sizeof one, "sid");
			else if (ev->what == PROC_EVENT_EXIT && ev->event_data.exit.process_tgid == c)
				snprintf(one, sizeof one, "exit (exit_code 0x%x, exit_signal %u)", ev->event_data.exit.exit_code, ev->event_data.exit.exit_signal);
			if (one[0]) { if (events[0]) strcat(events, ", "); strncat(events, one, sizeof events - strlen(events) - 1); }
		}
	}
	item("the acknowledgement's error number: %s", ack);
	item("C's events, in the order they came within 1 s: %s", events[0] ? events : "none");
	item("C's wait status: %s", reap_text(c, 2000));
	untrack(c);
	close(sk);
}

/* ---- thread pidfds */

static int t_cmd[2];

static void *t_body(void *a)
{
	(void)a;
	recf("tid %ld", (long)syscall(SYS_gettid));
	char c;
	ssize_t r;
	do r = read(t_cmd[0], &c, 1); while (r < 0 && errno == EINTR);
	syscall(SYS_exit, 0);                   /* this thread alone */
	return NULL;
}

static pid_t start_threaded(pid_t *tid)
{
	if (pipe(t_cmd)) return -1;
	pid_t c = fork();
	if (c == 0) {
		role = "C";
		close(rep_r);
		pthread_t t;
		pthread_create(&t, NULL, t_body, NULL);
		for (;;) {
			char k = next_cmd();
			if (k == 'e') _exit(5);
			if (k == 'x') syscall(SYS_exit, 0);     /* the main thread alone */
		}
	}
	track(c);
	const char *s = said("C", "tid ", 0, 3000);
	*tid = s ? (pid_t)atol(s) : 0;
	return c;
}

static void pidfd_thread(void)
{
	pid_t tid, c = start_threaded(&tid);
	if (c < 0 || !tid) { item("C did not get ready"); return; }
	int pfd = pidfd_open_(c, 0);
	item("pidfd_open for C: %s", pfd < 0 ? en(errno) : "opens");
	int t0fd = pidfd_open_(tid, 0);
	item("pidfd_open for T's thread id, no flags: %s", t0fd < 0 ? en(errno) : "opens");
	int tfd = pidfd_open_(tid, PIDFD_THREAD_);
	item("pidfd_open for T's thread id with PIDFD_THREAD: %s", tfd < 0 ? en(errno) : "opens");
	if (pfd >= 0) item("poll of C's pidfd with both threads alive: %s", poll_in(pfd));
	if (tfd >= 0) item("poll of T's pidfd then: %s", poll_in(tfd));
	{ ssize_t r = write(t_cmd[1], "x", 1); (void)r; }
	msleep(200);
	if (pfd >= 0) item("poll of C's pidfd 0.2 s after T's end: %s", poll_in(pfd));
	if (tfd >= 0) item("poll of T's pidfd then: %s", poll_in(tfd));
	tell('e');
	msleep(200);
	if (pfd >= 0) {
		item("poll of C's pidfd 0.2 s after C's _exit(5): %s", poll_in(pfd));
		item("waitid on C's pidfd with WEXITED and WNOHANG: %s", waitid_text((idtype_t)P_PIDFD, (id_t)pfd, WEXITED | WNOHANG));
	} else item("C's wait status: %s", reap_text(c, 2000));
	untrack(c);
}

static void leader_thread_exits(void)
{
	pid_t tid, c = start_threaded(&tid);
	if (c < 0 || !tid) { item("C did not get ready"); return; }
	int pfd = pidfd_open_(c, 0);
	item("pidfd_open for C: %s", pfd < 0 ? en(errno) : "opens");
	int lfd = pidfd_open_(c, PIDFD_THREAD_);
	item("pidfd_open for C with PIDFD_THREAD: %s", lfd < 0 ? en(errno) : "opens");
	tell('x');
	msleep(200);
	item("C 0.2 s after its main thread's end, T alive, as /proc shows it: %s", proc_text(c));
	if (pfd >= 0) item("poll of C's pidfd then: %s", poll_in(pfd));
	if (lfd >= 0) item("poll of the PIDFD_THREAD pidfd then: %s", poll_in(lfd));
	if (pfd >= 0) item("waitid on C's pidfd with WEXITED, WNOHANG and WNOWAIT then: %s",
	                   waitid_text((idtype_t)P_PIDFD, (id_t)pfd, WEXITED | WNOHANG | WNOWAIT));
	item("kill(C, 0) then: %s", kill(c, 0) == 0 ? "0" : en(errno));
	{ ssize_t r = write(t_cmd[1], "x", 1); (void)r; }
	msleep(200);
	if (pfd >= 0) item("poll of C's pidfd 0.2 s after T's end too: %s", poll_in(pfd));
	if (lfd >= 0) item("poll of the PIDFD_THREAD pidfd then: %s", poll_in(lfd));
	if (pfd >= 0) item("waitid on C's pidfd with WEXITED and WNOHANG then: %s", waitid_text((idtype_t)P_PIDFD, (id_t)pfd, WEXITED | WNOHANG));
	else item("C's wait status: %s", reap_text(c, 2000));
	untrack(c);
}

/* ---- PTRACE_SEIZE */

static int d_cmd[2];

static const char *d_wait_text(pid_t c, int flags)
{
	static char b[4][96];
	static int k;
	char *o = b[k = (k + 1) & 3];
	int st;
	pid_t w = 0;
	if (flags & WNOHANG) w = waitpid(c, &st, __WALL | WNOHANG);
	else
		for (int i = 0; i < 200 && (w = waitpid(c, &st, __WALL | WNOHANG)) == 0; i++) msleep(10);
	if (w < 0) return en(errno);
	if (w == 0) return (flags & WNOHANG) ? "nothing to report" : "nothing to report within 2 s";
	if (WIFSTOPPED(st)) {
		int ev = (st >> 16) & 0xff;
		snprintf(o, sizeof b[0], "stopped, signal %d%s", WSTOPSIG(st), ev == P_EVENT_STOP ? ", event PTRACE_EVENT_STOP" : ev ? ", another event" : "");
		return o;
	}
	return status_text(st);
}

static void seize(void)
{
	pid_t c = fork();
	if (c == 0) {
		role = "C";
		close(rep_r);
		prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
		rec("ready");
		idle();
	}
	track(c);
	if (!said("C", "ready", 0, 3000)) { item("C did not get ready"); return; }
	if (pipe(d_cmd)) return;
	pid_t d = fork();
	if (d == 0) {
		role = "D";
		close(rep_r);
		close(d_cmd[1]);                        /* so that O's close of its end ends D */
		for (;;) {
			char k = 0;
			ssize_t r;
			do r = read(d_cmd[0], &k, 1); while (r < 0 && errno == EINTR);
			if (r != 1) _exit(0);
			if (k == 's') recf("did %s", res(ptrace(P_SEIZE, c, 0, 0)));
			else if (k == 'i') { long v = ptrace(P_INTERRUPT, c, 0, 0); recf("did %s, then its wait: %s", res(v), d_wait_text(c, 0)); }
			else if (k == 'c') recf("did %s", res(ptrace(P_CONT, c, 0, 0)));
			else if (k == 'S') recf("did %s", res(ptrace(P_CONT, c, 0, (void *)(long)SIGSTOP)));
			else if (k == 'w') recf("did %s", d_wait_text(c, WNOHANG));
			else if (k == 'W') recf("did %s", d_wait_text(c, 0));
			else if (k == 'l') recf("did %s", res(ptrace(P_LISTEN, c, 0, 0)));
		}
	}
	track(d);
	int pfd = pidfd_open_(c, 0);
	const int look = WSTOPPED | WCONTINUED | WEXITED | WNOHANG | WNOWAIT;
#define STEP(letter, what) do { long t_ = now_us() + 1; char k_ = letter;     /* D's answer comes after O's write: later than t_ */ ssize_t r_ = write(d_cmd[1], &k_, 1); (void)r_; \
	item("%s: %s", what, or_none(said("D", "did ", t_, 3000))); } while (0)
#define LOOK(when) do { msleep(100); item("C %s, as /proc shows it: %s", when, proc_text(c)); \
	if (pfd >= 0) item("poll of C's pidfd %s: %s", when, poll_in(pfd)); \
	item("O's waitid on C %s: %s", when, waitid_text(P_PID, (id_t)c, look)); } while (0)
	STEP('s', "D's PTRACE_SEIZE on C");
	LOOK("after the seize");
	STEP('i', "D's PTRACE_INTERRUPT");
	LOOK("in that stop");
	STEP('c', "D's PTRACE_CONT");
	LOOK("after it");
	item("O's SIGSTOP to C: %s", kill(c, SIGSTOP) == 0 ? "ok" : en(errno));
	msleep(100);
	STEP('W', "D's wait for C then");
	LOOK("after that wait");
	STEP('S', "D's PTRACE_CONT with SIGSTOP");
	STEP('W', "D's wait for C then");
	LOOK("after that wait");
	STEP('l', "D's PTRACE_LISTEN");
	LOOK("after it");
	item("O's SIGCONT to C: %s", kill(c, SIGCONT) == 0 ? "ok" : en(errno));
	msleep(200);
	STEP('w', "D's wait for C 0.2 s later, WNOHANG");
	STEP('w', "D's second wait for C, WNOHANG");
	LOOK("after those waits");
	STEP('c', "D's PTRACE_CONT");
	LOOK("after it");
	item("O's SIGKILL to C: %s", kill(c, SIGKILL) == 0 ? "ok" : en(errno));
	LOOK("after it, D not having waited");
	STEP('W', "D's wait for C then");
	LOOK("after that wait");
	if (pfd >= 0) item("O's reap of C through the pidfd: %s", waitid_text((idtype_t)P_PIDFD, (id_t)pfd, WEXITED | WNOHANG));
	untrack(c);
	close(d_cmd[1]);
	const char *ds = reap_text(d, 2000);
	item("D's wait status: %s", ds);
	if (strcmp(ds, "not ended")) untrack(d);
}

/* ---- vhangup */

static void vhangup_case(void)
{
	char name[128];
	int m = open_pty(name, sizeof name);
	if (m < 0) { item("no pty: %s", en(errno)); return; }
	fcntl(m, F_SETFL, fcntl(m, F_GETFL) | O_NONBLOCK);
	int mcmd[2];
	if (pipe(mcmd)) return;
	pid_t l = fork();
	if (l == 0) {
		role = "L";
		close(m);
		close(rep_r);
		close(mcmd[1]);                     /* O's alone: its close ends M */
		set_handler(SIGHUP, h_hup);
		set_handler(SIGCONT, h_cont);
		setsid();
		int s = open(name, O_RDWR);
		if (s < 0 || ioctl(s, TIOCSCTTY, 0) < 0) { rec("failed"); _exit(1); }
		pid_t mm = fork();
		if (mm == 0) {
			role = "M";
			for (;;) {
				char k = 0;
				ssize_t r;
				do r = read(mcmd[0], &k, 1); while (r < 0 && errno == EINTR);
				if (r != 1) _exit(0);
				char c = 'm';
				ssize_t w = write(s, &c, 1);
				int we = errno;
				int t = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK);
				int te = errno;
				char wt[32];
				snprintf(wt, sizeof wt, "%s", w < 0 ? en(we) : "writes 1");
				recf("did write %s, /dev/tty %s", wt, t < 0 ? en(te) : "opens");
				if (t >= 0) close(t);
			}
		}
		recf("ready %d", mm);
		for (;;) {
			char k = next_cmd();
			if (k == 'v') recf("did %s", res(vhangup()));
			else if (k == 'w') { char c = 'l'; ssize_t w = write(s, &c, 1); recf("did %s", w < 0 ? en(errno) : "writes 1"); }
			else _exit(0);
		}
	}
	track(l);
	const char *rdy = said("L", "ready ", 0, 4000);
	if (!rdy) { item("L did not get ready"); return; }
	pid_t mm = (pid_t)atol(rdy);
	track(mm);
	pump(100);
	long t1 = now_us();
	tell('v');
	item("L's vhangup(): %s", or_none(said("L", "did ", t1, 3000)));
	pump(300);
	long t2 = now_us();
	item("handlers that ran in L and M in the 0.3 s after it: %s / %s", sigs("L", t1, t2), sigs("M", t1, t2));
	item("the master's poll then: %s", poll_in(m));
	item("the master's read then: %s", read_text(m));
	tell('w');
	item("L's 1-byte write on the slave then: %s", or_none(said("L", "did ", t2, 3000)));
	long t3 = now_us();
	{ ssize_t r = write(mcmd[1], "w", 1); (void)r; }
	item("M's 1-byte write on the slave then, and its open of /dev/tty: %s", or_none(said("M", "did ", t3, 3000)));
	pid_t g = tcgetpgrp(m);
	char gt[48];
	snprintf(gt, sizeof gt, "the number %ld", (long)g);
	item("tcgetpgrp on the master then: %s", g < 0 ? en(errno) : g == l ? "L's group" : gt);
	close(mcmd[1]);
	close(m);
}

int main(int argc, char **argv)
{
	const char *cs = argc > 1 ? argv[1] : "epoll-pidfd", *run = argc > 2 ? argv[2] : "1";
	owner_init();
	if (pipe(cmd_p)) return 2;
	if (!strcmp(cs, "epoll-pidfd")) epoll_pidfd();
	else if (!strcmp(cs, "epoll-master")) epoll_master();
	else if (!strcmp(cs, "epoll-slave")) epoll_slave();
	else if (!strcmp(cs, "connector")) connector();
	else if (!strcmp(cs, "pidfd-thread")) pidfd_thread();
	else if (!strcmp(cs, "leader-thread-exits")) leader_thread_exits();
	else if (!strcmp(cs, "seize")) seize();
	else if (!strcmp(cs, "vhangup")) vhangup_case();
	else { item("unknown case"); finish(cs, run); return 2; }
	cleanup((pid_t *)kill_list, nkill);
	finish(cs, run);
	return 0;
}
