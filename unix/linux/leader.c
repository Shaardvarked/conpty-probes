/* kernel/sys.c: can a session leader stop being one, or leave its group?
 * L: setsid() then tries setsid(), setpgid(0,0), setpgid(0, pgid of a sibling
 * group in its session). O (L's parent, another session) tries setpgid(L, L)
 * and setpgid(L, O's pgid). A third process T (not L's parent) tries setpgid(L, L). */
#include "common.h"

static void r(const char *what, int v)
{
	recf("%s -> %d %s", what, v, v < 0 ? strerrorname_np(errno) : "");
}

int main(void)
{
	owner_init();
	printf("== leader probe, owner pid %d pgid %d\n", getpid(), getpgid(0));
	pid_t L = fork();
	if (L == 0) {
		role = "L";
		close(rep_r);
		r("setsid() first", setsid());
		pid_t k = fork();
		if (k == 0) { role = "K"; setpgid(0, 0); for (;;) pause(); }
		setpgid(k, k);
		msleep(50);
		r("setsid() again", setsid());
		r("setpgid(0, 0)", setpgid(0, 0));
		char b[64]; snprintf(b, sizeof b, "setpgid(0, %d) (child K's group, same session)", k);
		r(b, setpgid(0, k));
		recf("still sid=%d pgid=%d pid=%d", getsid(0), getpgid(0), getpid());
		recf("ready K=%d", k);
		for (;;) pause();
	}
	track(L);
	pid_t K = 0;
	if (!wait_for("ready K=", 3000)) { pid_t a[] = { L }; cleanup(a, 1); return 1; }
	sscanf(strstr(lastline, "ready K="), "ready K=%d", &K);
	track(K);
	errno = 0; int v = setpgid(L, L);
	printf("   O: setpgid(L=%d, L) -> %d %s\n", L, v, v < 0 ? strerrorname_np(errno) : "");
	errno = 0; v = setpgid(L, getpgid(0));
	printf("   O: setpgid(L, O's pgid %d) -> %d %s\n", getpgid(0), v, v < 0 ? strerrorname_np(errno) : "");
	pid_t T = fork();
	track(T);
	if (T == 0) {
		role = "T";
		errno = 0; int x = setpgid(L, L);
		recf("third party: setpgid(L, L) -> %d %s", x, x < 0 ? strerrorname_np(errno) : "");
		_exit(0);
	}
	{ int st; waitpid(T, &st, 0); untrack(T); }
	drain(200);
	pid_t all[] = { L, K };
	cleanup(all, 2);
	printf("== done\n");
	return 0;
}
