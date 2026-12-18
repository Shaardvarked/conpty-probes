/* The numbers a program needs for a pseudo-terminal pair and for process watches on this system, as its own
 * headers give them, and what a new pair is like.
 * usage: ptyfacts RUNS
 *
 * numbers  values from the headers the program was built with: open and descriptor flags, terminal requests, wait
 *          flags, sizes of types, and, where the system has kqueue, its filters, flags and the layout of struct
 *          kevent. "not defined" is a name those headers do not define. They are the headers of the machine that
 *          built the program: for a kernel booted in QEMU, those of the runner that built its initramfs, and on
 *          macOS those of the SDK the compiler used (both are named in the machine's own files).
 * pair     posix_openpt with and without O_CLOEXEC, grantpt, unlockpt, ptsname, and an open of the slave with
 *          O_NOCTTY and O_CLOEXEC; fcntl(F_DUPFD_CLOEXEC) on the master; the new slave's terminal settings (the four
 *          flag words in hexadecimal and the names of the flags that are set, the control characters, the speeds)
 *          and its window size; whether tcgetattr on the master gives the same settings and speeds. The speeds,
 *          and the speed bits of c_cflag, are what the C library makes of the kernel's; Linux's C libraries differ
 *          there. Where the headers define CBAUD and CIBAUD (Linux), c_cflag's two speed fields as numbers too.
 * A "read" of the slave or of the master in erase and utf8 reads on until a newline has come, or until 100 ms pass
 * with nothing more (a line can reach the master in two pieces).
 * erase    the terminal as it is made (canonical mode, ECHO set): the top process writes five bytes to the master,
 *          the two bytes of the letter e with an acute accent in UTF-8 (c3 a9), the terminal's erase character, the
 *          letter x and a newline; what the slave then reads, and what the master reads back as the echo, in
 *          hexadecimal. Then the same with IUTF8 turned the other way, where the headers define IUTF8.
 *
 * utf8     on the same pair, as it is made and then with IUTF8 the other way (where the headers define it), the top
 *          process writes these to the master, each followed by a newline, and gives what the slave reads and
 *          what the master reads back, in hexadecimal: a three-byte character (e2 82 ac) then the erase character
 *          and "x"; a four-byte one (f0 9d 84 9e) the same; "e" with a combining acute accent (65 cc 81) the
 *          same; a wide character (e4 b8 ad) the same; "ab " and two multibyte characters (c3 a9 e2 82 ac), then
 *          the word-erase character (VWERASE) and "x"; two multibyte characters and "x", then the line-kill
 *          character (VKILL) and "y".
 * open     openpty (from libutil where the system keeps it there): its answer, the names of its two ends with
 *          digits written as N, and their close-on-exec flags; whether /dev/ptmx is a symbolic link, and to what;
 *          then an open of /dev/ptmx by path (O_RDWR, O_NOCTTY) and, on OpenBSD, of /dev/ptm: the answer, ttyname
 *          of what opened, and ptsname of it.
 *
 * The process is not a session leader and opens the slave with O_NOCTTY. It reads the master empty and closes the
 * master before the slave. */
#if defined(__linux__)
#define _GNU_SOURCE
#endif
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#if !defined(__linux__)
#include <sys/time.h>
#include <sys/event.h>
#define HAVE_KQUEUE 1
#endif
#if defined(__linux__)
#include <pty.h>
#elif defined(__FreeBSD__) || defined(__DragonFly__)
#include <libutil.h>
#else
#include <util.h>
#endif

static char line[16384];
static size_t linen;

static void item(const char *fmt, ...)
{
	va_list ap;
	if (linen && linen < sizeof line - 3) { memcpy(line + linen, "; ", 2); linen += 2; }
	va_start(ap, fmt);
	int n = vsnprintf(line + linen, sizeof line - linen, fmt, ap);
	va_end(ap);
	if (n > 0) linen += (size_t)n < sizeof line - linen ? (size_t)n : sizeof line - linen - 1;
}

static void finish(const char *name, int run)
{
	printf("%s run %d: %s\n", name, run, line);
	fflush(stdout);
	linen = 0;
	line[0] = 0;
}

static const char *en(int e)
{
	static char b[4][24];
	static int k;
	switch (e) {
	case EINVAL: return "EINVAL";
	case ENOTTY: return "ENOTTY";
	case EBADF: return "EBADF";
	case EIO: return "EIO";
	case ENXIO: return "ENXIO";
	case EACCES: return "EACCES";
	case EPERM: return "EPERM";
	case ENOENT: return "ENOENT";
	case EAGAIN: return "EAGAIN";
	case ENOSYS: return "ENOSYS";
	}
	k = (k + 1) & 3;
	snprintf(b[k], sizeof b[k], "errno %d", e);
	return b[k];
}

#define HEX(name) item(#name ": %#lx", (unsigned long)(name))
#define DEC(name) item(#name ": %ld", (long)(name))
#define NONE(name) item(name ": not defined")
#define SIZE(type) item("sizeof(" #type "): %lu", (unsigned long)sizeof(type))

static void numbers(int run)
{
	HEX(O_RDWR); HEX(O_NOCTTY); HEX(O_NONBLOCK); HEX(O_CLOEXEC);
#ifdef O_CLOFORK
	HEX(O_CLOFORK);
#else
	NONE("O_CLOFORK");
#endif
	DEC(F_GETFD); DEC(F_SETFD); DEC(F_GETFL); DEC(F_SETFL); DEC(F_DUPFD); DEC(FD_CLOEXEC);
#ifdef F_DUPFD_CLOEXEC
	DEC(F_DUPFD_CLOEXEC);
#else
	NONE("F_DUPFD_CLOEXEC");
#endif
	HEX(TIOCSWINSZ); HEX(TIOCGWINSZ); HEX(TIOCSCTTY); HEX(TIOCNOTTY); HEX(TIOCOUTQ); HEX(FIONREAD); HEX(TIOCGPGRP); HEX(TIOCSPGRP);
#ifdef TIOCSIG
	HEX(TIOCSIG);
#else
	NONE("TIOCSIG");
#endif
#ifdef TIOCPKT
	HEX(TIOCPKT);
#else
	NONE("TIOCPKT");
#endif
#ifdef IUTF8
	HEX(IUTF8);
#else
	NONE("IUTF8");
#endif
	DEC(TCSANOW); DEC(TCSADRAIN); DEC(TCSAFLUSH); DEC(NCCS);
	DEC(WNOHANG); DEC(WUNTRACED);
#ifdef WCONTINUED
	DEC(WCONTINUED);
#else
	NONE("WCONTINUED");
#endif
#ifdef WEXITED
	DEC(WEXITED);
#else
	NONE("WEXITED");
#endif
#ifdef WSTOPPED
	DEC(WSTOPPED);
#else
	NONE("WSTOPPED");
#endif
#ifdef WNOWAIT
	DEC(WNOWAIT);
#else
	NONE("WNOWAIT");
#endif
	DEC(POLLIN); DEC(POLLOUT); DEC(POLLERR); DEC(POLLHUP); DEC(POLLNVAL);
	DEC(SIGHUP); DEC(SIGINT); DEC(SIGQUIT); DEC(SIGKILL); DEC(SIGTERM); DEC(SIGSTOP); DEC(SIGTSTP); DEC(SIGCONT); DEC(SIGCHLD); DEC(SIGTTIN); DEC(SIGTTOU);
	DEC(SIGWINCH); DEC(SIGUSR1); DEC(SIGUSR2); DEC(SIGPIPE);
	SIZE(pid_t); SIZE(nfds_t); SIZE(tcflag_t); SIZE(speed_t); SIZE(cc_t); SIZE(struct termios); SIZE(struct winsize); SIZE(struct pollfd);
	item("offsets in struct termios of c_iflag, c_oflag, c_cflag, c_lflag, c_cc: %lu, %lu, %lu, %lu, %lu", (unsigned long)offsetof(struct termios, c_iflag),
	     (unsigned long)offsetof(struct termios, c_oflag), (unsigned long)offsetof(struct termios, c_cflag), (unsigned long)offsetof(struct termios, c_lflag),
	     (unsigned long)offsetof(struct termios, c_cc));
#ifdef HAVE_KQUEUE
	DEC(EVFILT_READ); DEC(EVFILT_WRITE); DEC(EVFILT_VNODE); DEC(EVFILT_PROC); DEC(EVFILT_SIGNAL); DEC(EVFILT_TIMER);
	HEX(EV_ADD); HEX(EV_DELETE); HEX(EV_ENABLE); HEX(EV_ONESHOT); HEX(EV_CLEAR); HEX(EV_EOF); HEX(EV_ERROR);
	HEX(NOTE_EXIT); HEX(NOTE_FORK); HEX(NOTE_EXEC);
#ifdef NOTE_EXITSTATUS
	HEX(NOTE_EXITSTATUS);
#else
	NONE("NOTE_EXITSTATUS");
#endif
#ifdef NOTE_TRACK
	HEX(NOTE_TRACK);
#else
	NONE("NOTE_TRACK");
#endif
	SIZE(struct kevent);
	{
		struct kevent k;
		item("struct kevent, offset and size of ident: %lu and %lu", (unsigned long)offsetof(struct kevent, ident), (unsigned long)sizeof k.ident);
		item("of filter: %lu and %lu", (unsigned long)offsetof(struct kevent, filter), (unsigned long)sizeof k.filter);
		item("of flags: %lu and %lu", (unsigned long)offsetof(struct kevent, flags), (unsigned long)sizeof k.flags);
		item("of fflags: %lu and %lu", (unsigned long)offsetof(struct kevent, fflags), (unsigned long)sizeof k.fflags);
		item("of data: %lu and %lu", (unsigned long)offsetof(struct kevent, data), (unsigned long)sizeof k.data);
		item("of udata: %lu and %lu", (unsigned long)offsetof(struct kevent, udata), (unsigned long)sizeof k.udata);
		k.filter = EVFILT_PROC;
		item("EVFILT_PROC in a struct kevent's filter is less than zero: %s", k.filter < 0 ? "yes" : "no");
	}
#else
	item("kqueue: this system's headers have no sys/event.h");
#endif
	finish("numbers", run);
}

static const char *cloexec(int fd)
{
	int f = fcntl(fd, F_GETFD);
	return f < 0 ? en(errno) : (f & FD_CLOEXEC) ? "set" : "clear";
}

/* a path with each run of digits written as N */
static const char *shape(const char *path)
{
	static char b[128];
	size_t n = 0;
	for (const char *p = path; *p && n < sizeof b - 2; p++) {
		if (*p >= '0' && *p <= '9') {
			if (n == 0 || b[n - 1] != 'N') b[n++] = 'N';
		} else b[n++] = *p;
	}
	b[n] = 0;
	return b;
}

struct flag { unsigned long bit; const char *name; };
#define F(x) { (unsigned long)(x), #x }

static const char *names(unsigned long word, const struct flag *t, size_t n)
{
	static char b[4][512];
	static int k;
	char *o = b[k = (k + 1) & 3];
	o[0] = 0;
	for (size_t i = 0; i < n; i++)
		if (t[i].bit && (word & t[i].bit) == t[i].bit) {
			if (o[0]) strcat(o, " ");
			strcat(o, t[i].name);
		}
	return o[0] ? o : "none of those asked";
}

static const struct flag IFLAGS[] = { F(IGNBRK), F(BRKINT), F(IGNPAR), F(PARMRK), F(INPCK), F(ISTRIP), F(INLCR), F(IGNCR), F(ICRNL), F(IXON), F(IXOFF), F(IXANY),
#ifdef IMAXBEL
	F(IMAXBEL),
#endif
#ifdef IUTF8
	F(IUTF8),
#endif
};
static const struct flag OFLAGS[] = { F(OPOST), F(ONLCR),
#ifdef OCRNL
	F(OCRNL),
#endif
#ifdef ONOCR
	F(ONOCR),
#endif
#ifdef ONLRET
	F(ONLRET),
#endif
#ifdef OXTABS
	F(OXTABS),
#endif
#ifdef ONOEOT
	F(ONOEOT),
#endif
};
static const struct flag CFLAGS[] = { F(CREAD), F(PARENB), F(PARODD), F(HUPCL), F(CLOCAL), F(CSTOPB),
#ifdef CRTSCTS
	F(CRTSCTS),
#endif
};
static const struct flag LFLAGS[] = { F(ECHO), F(ECHOE), F(ECHOK), F(ECHONL), F(ISIG), F(ICANON), F(IEXTEN), F(NOFLSH), F(TOSTOP),
#ifdef ECHOKE
	F(ECHOKE),
#endif
#ifdef ECHOCTL
	F(ECHOCTL),
#endif
#ifdef ECHOPRT
	F(ECHOPRT),
#endif
#ifdef PENDIN
	F(PENDIN),
#endif
#ifdef FLUSHO
	F(FLUSHO),
#endif
#ifdef ALTWERASE
	F(ALTWERASE),
#endif
#ifdef EXTPROC
	F(EXTPROC),
#endif
#ifdef NOKERNINFO
	F(NOKERNINFO),
#endif
};
#define COUNT(a) (sizeof(a) / sizeof(a)[0])

static const char *hex(const unsigned char *b, ssize_t n)
{
	static char o[4][200];
	static int k;
	char *p = o[k = (k + 1) & 3];
	p[0] = 0;
	for (ssize_t i = 0; i < n && i < 60; i++) sprintf(p + strlen(p), i ? " %02x" : "%02x", b[i]);
	return p;
}

/* what one descriptor gives within ms milliseconds: its bytes in hexadecimal. It reads on until a newline has come,
 * or until 100 ms pass with nothing more, so that a line that comes in two pieces is read whole. */
static const char *take(int fd, int ms)
{
	unsigned char b[64];
	ssize_t have = 0;
	struct pollfd p = { fd, POLLIN, 0 };
	if (poll(&p, 1, ms) <= 0) return "nothing within the wait";
	for (;;) {
		ssize_t n = read(fd, b + have, sizeof b - (size_t)have);
		if (n < 0 && !have) return en(errno);
		if (n == 0 && !have) return "end of file";
		if (n <= 0) break;
		have += n;
		if (memchr(b, '\n', (size_t)have) || have == (ssize_t)sizeof b) break;
		if (poll(&p, 1, 100) <= 0) break;
	}
	return hex(b, have);
}

static void erase_once(int m, int s, const char *when)
{
	struct termios t;
	if (tcgetattr(s, &t) != 0) { item("%s: tcgetattr %s", when, en(errno)); return; }
	unsigned char in[5] = { 0xc3, 0xa9, t.c_cc[VERASE], 'x', '\n' };
	ssize_t w = write(m, in, sizeof in);
	item("%s, the write of the five bytes to the master: %s", when, w == 5 ? "5" : w < 0 ? en(errno) : "a short write");
	item("%s, the slave reads: %s", when, take(s, 1000));
	item("%s, the master reads back: %s", when, take(m, 500));
}

/* one sequence written to the master and a newline after it; what the slave and the master then read */
static void send_seq(int m, int s, const char *when, const char *what, const unsigned char *b, size_t n)
{
	unsigned char buf[32];
	memcpy(buf, b, n);
	buf[n] = '\n';
	ssize_t w = write(m, buf, n + 1);
	if (w != (ssize_t)(n + 1)) { item("%s, %s: the write gave %s", when, what, w < 0 ? en(errno) : "a short write"); return; }
	item("%s, %s, what the slave reads: %s", when, what, take(s, 1000));
	item("%s, %s, what the master reads back: %s", when, what, take(m, 500));
}

static void utf8_once(int m, int s, const char *when)
{
	struct termios t;
	if (tcgetattr(s, &t) != 0) { item("%s: tcgetattr %s", when, en(errno)); return; }
	unsigned char er = t.c_cc[VERASE], kill_ = t.c_cc[VKILL];
	const unsigned char three[] = { 0xe2, 0x82, 0xac, er, 'x' }, four[] = { 0xf0, 0x9d, 0x84, 0x9e, er, 'x' },
	                    comb[] = { 'e', 0xcc, 0x81, er, 'x' }, wide[] = { 0xe4, 0xb8, 0xad, er, 'x' },
	                    kill_seq[] = { 0xc3, 0xa9, 0xe2, 0x82, 0xac, 'x', kill_, 'y' };
	send_seq(m, s, when, "a three-byte character, erase, x", three, sizeof three);
	send_seq(m, s, when, "a four-byte character, erase, x", four, sizeof four);
	send_seq(m, s, when, "e with a combining accent, erase, x", comb, sizeof comb);
	send_seq(m, s, when, "a wide character, erase, x", wide, sizeof wide);
#ifdef VWERASE
	const unsigned char word[] = { 'a', 'b', ' ', 0xc3, 0xa9, 0xe2, 0x82, 0xac, t.c_cc[VWERASE], 'x' };
	send_seq(m, s, when, "\"ab \" and two multibyte characters, word erase, x", word, sizeof word);
#else
	item("%s: VWERASE not defined", when);
#endif
	send_seq(m, s, when, "two multibyte characters and x, line kill, y", kill_seq, sizeof kill_seq);
}

static void opens(int run)
{
	int am = -1, as = -1;
	char an[128] = "";
	int r = openpty(&am, &as, an, NULL, NULL);
	item("openpty: %s", r == 0 ? "0" : en(errno));
	if (r == 0) {
		item("its slave's name, its digits written as N: %s", shape(an));
		errno = 0;
		const char *mn = ttyname(am);
		item("ttyname of its master: %s", mn ? shape(mn) : errno ? en(errno) : "NULL, errno 0");
		item("the close-on-exec flags of its master and slave: %s and %s", cloexec(am), cloexec(as));
		close(as);
		close(am);
	}
	{
		char target[256];
		ssize_t n = readlink("/dev/ptmx", target, sizeof target - 1);
		int le = errno;
		if (n >= 0) target[n] = 0;
		item("/dev/ptmx as a link: %s%s", n >= 0 ? "a link to " : le == EINVAL ? "not a link" : en(le), n >= 0 ? target : "");
	}
	const char *paths[] = { "/dev/ptmx",
#ifdef __OpenBSD__
		"/dev/ptm",
#endif
	};
	for (size_t i = 0; i < sizeof paths / sizeof *paths; i++) {
		int fd = open(paths[i], O_RDWR | O_NOCTTY);
		if (fd < 0) { item("an open of %s: %s", paths[i], en(errno)); continue; }
		errno = 0;
		const char *tn = ttyname(fd);
		char keep[128];
		snprintf(keep, sizeof keep, "%s", tn ? shape(tn) : errno ? en(errno) : "NULL, errno 0");
		errno = 0;
		const char *pn = ptsname(fd);
		item("an open of %s: opens; ttyname of it: %s; ptsname of it: %s", paths[i], keep, pn ? shape(pn) : errno ? en(errno) : "NULL, errno 0");
		close(fd);
	}
	finish("open", run);
}

static void pair(int run)
{
	char name[128] = "";
	int m = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC), e = errno;
	item("posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC): %s", m < 0 ? en(e) : "opens");
	if (m >= 0) item("the close-on-exec flag of the master opened with O_CLOEXEC: %s", cloexec(m));
	int m2 = posix_openpt(O_RDWR | O_NOCTTY);
	e = errno;
	item("posix_openpt(O_RDWR | O_NOCTTY): %s", m2 < 0 ? en(e) : "opens");
	if (m2 >= 0) item("the close-on-exec flag of the master opened without O_CLOEXEC: %s", cloexec(m2));
	if (m < 0) { m = m2; m2 = -1; }
	if (m2 >= 0) close(m2);
	if (m < 0) { finish("pair", run); item("not run here: no master could be opened"); finish("erase", run); return; }
	item("grantpt: %s", grantpt(m) == 0 ? "0" : en(errno));
	item("unlockpt: %s", unlockpt(m) == 0 ? "0" : en(errno));
	const char *pn = ptsname(m);
	if (pn) snprintf(name, sizeof name, "%s", pn);
	item("ptsname, its digits written as N: %s", pn ? shape(pn) : en(errno));
	int s = pn ? open(name, O_RDWR | O_NOCTTY | O_CLOEXEC) : -1;
	e = errno;
	item("open of the slave with O_RDWR | O_NOCTTY | O_CLOEXEC: %s", s < 0 ? en(e) : "opens");
	if (s >= 0) item("the slave descriptor's close-on-exec flag: %s", cloexec(s));
#ifdef F_DUPFD_CLOEXEC
	int d = fcntl(m, F_DUPFD_CLOEXEC, 0);
	e = errno;
	item("fcntl(F_DUPFD_CLOEXEC) on the master: %s", d < 0 ? en(e) : "gives a descriptor");
	if (d >= 0) { item("that descriptor's close-on-exec flag: %s", cloexec(d)); close(d); }
#else
	item("fcntl(F_DUPFD_CLOEXEC) on the master: not asked, the headers do not define it");
#endif
	item("isatty on the master: %s", isatty(m) ? "1" : "0");
	if (s < 0) { close(m); finish("pair", run); item("not run here: the slave could not be opened"); finish("erase", run); return; }
	item("isatty on the slave: %s", isatty(s) ? "1" : "0");
	struct termios t, tm;
	struct winsize ws;
	memset(&t, 0, sizeof t);
	memset(&tm, 0, sizeof tm);
	if (tcgetattr(s, &t) != 0) item("tcgetattr on the slave: %s", en(errno));
	else {
		item("the new slave's c_iflag: %#lx (%s)", (unsigned long)t.c_iflag, names(t.c_iflag, IFLAGS, COUNT(IFLAGS)));
		item("c_oflag: %#lx (%s)", (unsigned long)t.c_oflag, names(t.c_oflag, OFLAGS, COUNT(OFLAGS)));
		item("c_cflag: %#lx (%s, character size %s)", (unsigned long)t.c_cflag, names(t.c_cflag, CFLAGS, COUNT(CFLAGS)),
		     (t.c_cflag & CSIZE) == CS8 ? "CS8" : (t.c_cflag & CSIZE) == CS7 ? "CS7" : "another");
		item("c_lflag: %#lx (%s)", (unsigned long)t.c_lflag, names(t.c_lflag, LFLAGS, COUNT(LFLAGS)));
		item("control characters VINTR, VQUIT, VERASE, VKILL, VEOF, VSUSP, VSTART, VSTOP, VMIN, VTIME: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
		     t.c_cc[VINTR], t.c_cc[VQUIT], t.c_cc[VERASE], t.c_cc[VKILL], t.c_cc[VEOF], t.c_cc[VSUSP], t.c_cc[VSTART], t.c_cc[VSTOP], t.c_cc[VMIN], t.c_cc[VTIME]);
#if defined(VWERASE) && defined(VREPRINT) && defined(VLNEXT)
		item("VWERASE, VREPRINT, VLNEXT: %02x %02x %02x", t.c_cc[VWERASE], t.c_cc[VREPRINT], t.c_cc[VLNEXT]);
#endif
#ifdef VSTATUS
		item("VSTATUS: %02x", t.c_cc[VSTATUS]);
#else
		item("VSTATUS: not defined");
#endif
#ifdef VDSUSP
		item("VDSUSP: %02x", t.c_cc[VDSUSP]);
#else
		item("VDSUSP: not defined");
#endif
		item("cfgetispeed and cfgetospeed, as numbers: %lu and %lu", (unsigned long)cfgetispeed(&t), (unsigned long)cfgetospeed(&t));
#if defined(CBAUD) && defined(CIBAUD)
		item("c_cflag's output speed bits (CBAUD) and input speed bits (CIBAUD, shifted down), as numbers: %lu and %lu",
		     (unsigned long)(t.c_cflag & CBAUD), (unsigned long)((t.c_cflag & CIBAUD) / ((CIBAUD) & -(CIBAUD)) ));
#endif
		item("B38400 as a number: %lu", (unsigned long)B38400);
	}
	if (tcgetattr(m, &tm) != 0) item("tcgetattr on the master: %s", en(errno));
	else item("tcgetattr on the master: gives %s", tm.c_iflag == t.c_iflag && tm.c_oflag == t.c_oflag && tm.c_cflag == t.c_cflag && tm.c_lflag == t.c_lflag &&
	          !memcmp(tm.c_cc, t.c_cc, sizeof t.c_cc) && cfgetispeed(&tm) == cfgetispeed(&t) && cfgetospeed(&tm) == cfgetospeed(&t) ?
	          "the slave's settings and speeds" : "other settings or speeds than the slave's");
	if (ioctl(s, TIOCGWINSZ, &ws) != 0) item("TIOCGWINSZ on the slave: %s", en(errno));
	else item("the new slave's window size, rows, columns, x pixels, y pixels: %u, %u, %u, %u", ws.ws_row, ws.ws_col, ws.ws_xpixel, ws.ws_ypixel);
	finish("pair", run);

	erase_once(m, s, "as the terminal is made");
#ifdef IUTF8
	{
		int was = (t.c_iflag & IUTF8) != 0;
		struct termios u = t;
		if (was) u.c_iflag &= ~(tcflag_t)IUTF8; else u.c_iflag |= IUTF8;
		item("tcsetattr that %s IUTF8: %s", was ? "clears" : "sets", tcsetattr(s, TCSANOW, &u) == 0 ? "0" : en(errno));
		if (tcgetattr(s, &u) == 0) item("IUTF8 after it: %s", (u.c_iflag & IUTF8) ? "set" : "clear");
		erase_once(m, s, was ? "with IUTF8 cleared" : "with IUTF8 set");
	}
#else
	item("IUTF8: not defined, so the second time is not run");
#endif
	finish("erase", run);
	{
		struct termios u = t;
		item("tcsetattr back to the settings as made: %s", tcsetattr(s, TCSANOW, &u) == 0 ? "0" : en(errno));
	}
	utf8_once(m, s, "as the terminal is made");
#ifdef IUTF8
	{
		int was = (t.c_iflag & IUTF8) != 0;
		struct termios u = t;
		if (was) u.c_iflag &= ~(tcflag_t)IUTF8; else u.c_iflag |= IUTF8;
		item("tcsetattr that %s IUTF8: %s", was ? "clears" : "sets", tcsetattr(s, TCSANOW, &u) == 0 ? "0" : en(errno));
		if (tcgetattr(s, &u) == 0) item("IUTF8 after it: %s", (u.c_iflag & IUTF8) ? "set" : "clear");
		utf8_once(m, s, was ? "with IUTF8 cleared" : "with IUTF8 set");
	}
#else
	item("IUTF8: not defined, so the second time is not run");
#endif
	finish("utf8", run);
	int fl = fcntl(m, F_GETFL);
	if (fl >= 0) fcntl(m, F_SETFL, fl | O_NONBLOCK);
	for (unsigned char b[64]; read(m, b, sizeof b) > 0;) ;
	close(m);
	close(s);
}

int main(int argc, char **argv)
{
	int runs = argc > 1 ? atoi(argv[1]) : 1;
	alarm(60);
	for (int run = 1; run <= runs; run++) {
		numbers(run);
		pair(run);
		opens(run);
	}
	return 0;
}
