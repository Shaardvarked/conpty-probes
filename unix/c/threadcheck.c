/* threadcheck: whether this build can start a thread on this kernel, and if not, where it faults. Each step runs in a
 * child; the parent prints what the child printed and how it ended. Steps: "clone3" and "rseq" (what the bare system
 * calls give), "thread" (pthread_create, then pthread_join), "thread-norseq" (the same, re-run by exec with
 * GLIBC_TUNABLES=glibc.pthread.rseq=0, so the C library does not register rseq for its threads), "thread-noclone3" (the
 * same, with a seccomp filter that answers clone3 with ENOSYS, so the C library starts the thread with clone; the filter
 * checks the call's architecture first). A fault prints the signal, its code, its address, the program counter and, on
 * aarch64, the thread pointer register (tpidr_el0), formatted by hand and written with the bare write system call (no
 * C library call that could touch the faulting thread's thread-local storage); the build's symbol table (nm -n) is
 * saved beside the results. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef SYS_clone3
#define SYS_clone3 435
#endif
#ifndef SYS_rseq
#ifdef __aarch64__
#define SYS_rseq 293
#else
#define SYS_rseq 334
#endif
#endif

static void out(const char *s) { ssize_t r = write(1, s, strlen(s)); (void)r; }

/* a number in hexadecimal into p, no C library call; gives the end */
static char *hexto(char *p, unsigned long v)
{
	char t[20];
	int n = 0;
	do { t[n++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
	*p++ = '0'; *p++ = 'x';
	while (n) *p++ = t[--n];
	return p;
}

static char *textto(char *p, const char *s) { while (*s) *p++ = *s++; return p; }

static void on_fault(int sig, siginfo_t *si, void *ctx)
{
	char b[200], *p = b;
	unsigned long pc = 0, tp = 0;
#ifdef __aarch64__
	pc = ((ucontext_t *)ctx)->uc_mcontext.pc;
	__asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
#elif defined(__x86_64__)
	pc = ((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP];
#endif
	(void)tp;
	p = textto(p, "fault: signal ");
	p = hexto(p, (unsigned long)sig);
	p = textto(p, ", code ");
	p = hexto(p, (unsigned long)(long)si->si_code);
	p = textto(p, ", address ");
	p = hexto(p, (unsigned long)si->si_addr);
	p = textto(p, ", pc ");
	p = hexto(p, pc);
#ifdef __aarch64__
	p = textto(p, ", tpidr_el0 ");
	p = hexto(p, tp);
#endif
	p = textto(p, "; ");
	syscall(SYS_write, 1, b, (size_t)(p - b));
	syscall(SYS_exit_group, 99);
}

static void *body(void *a) { (void)a; out("the thread ran; "); return NULL; }

static void thread_step(void)
{
	static char alt[65536];
	stack_t ss = { .ss_sp = alt, .ss_size = sizeof alt };
	sigaltstack(&ss, NULL);
	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	pthread_t t;
	int e = pthread_create(&t, NULL, body, NULL);
	char b[100];
	snprintf(b, sizeof b, "pthread_create: %s; ", e ? strerror(e) : "0");
	out(b);
	if (!e) {
		e = pthread_join(t, NULL);
		snprintf(b, sizeof b, "pthread_join: %s; ", e ? strerror(e) : "0");
		out(b);
	}
	_exit(0);
}

static void bare(long nr, const char *what)
{
	char b[120];
	long r = syscall(nr, NULL, 0, 0, 0);
	snprintf(b, sizeof b, "%s with no arguments: %ld (%s); ", what, r, r < 0 ? strerror(errno) : "-");
	out(b);
	_exit(0);
}

static void refuse_clone3(void)
{
#ifdef __aarch64__
#define THIS_ARCH AUDIT_ARCH_AARCH64
#else
#define THIS_ARCH AUDIT_ARCH_X86_64
#endif
	struct sock_filter f[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, THIS_ARCH, 1, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone3, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ENOSYS),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
	};
	struct sock_fprog prog = { .len = sizeof f / sizeof f[0], .filter = f };
	char b[120];
	int r = prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
	if (r == 0) r = prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog);
	snprintf(b, sizeof b, "the filter: %s; ", r == 0 ? "in place" : strerror(errno));
	out(b);
	long c = syscall(SYS_clone3, NULL, 0, 0, 0);
	snprintf(b, sizeof b, "clone3 then: %ld (%s); ", c, c < 0 ? strerror(errno) : "-");
	out(b);
}

static void step(const char *name, char *self)
{
	fflush(stdout);
	pid_t c = fork();
	if (c == 0) {
		if (!strcmp(name, "clone3")) bare(SYS_clone3, "syscall clone3");
		if (!strcmp(name, "rseq")) bare(SYS_rseq, "syscall rseq");
		if (!strcmp(name, "thread")) thread_step();
		if (!strcmp(name, "thread-noclone3")) { refuse_clone3(); thread_step(); }
		if (!strcmp(name, "thread-norseq")) {
			setenv("GLIBC_TUNABLES", "glibc.pthread.rseq=0", 1);
			execl(self, self, "--thread", (char *)NULL);
			out("exec failed; ");
			_exit(98);
		}
		_exit(97);
	}
	int st;
	while (waitpid(c, &st, 0) < 0 && errno == EINTR) {}
	char b[100];
	if (WIFEXITED(st)) snprintf(b, sizeof b, "exited %d\n", WEXITSTATUS(st));
	else snprintf(b, sizeof b, "killed by signal %d\n", WTERMSIG(st));
	out(b);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 1 && !strcmp(argv[1], "--thread")) thread_step();
	const char *build = argc > 1 ? argv[1] : "?";
	char self[512];
	ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
	self[n > 0 ? n : 0] = 0;
	printf("%s: AT_HWCAP %#lx, AT_HWCAP2 %#lx\n", build, getauxval(AT_HWCAP), getauxval(AT_HWCAP2));
	const char *steps[] = { "clone3", "rseq", "thread", "thread-norseq", "thread-noclone3" };
	for (int i = 0; i < 5; i++) {
		printf("%s %s: ", build, steps[i]);
		step(steps[i], self);
	}
	return 0;
}
