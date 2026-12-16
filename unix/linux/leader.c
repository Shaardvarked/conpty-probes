/* Can a session leader stop leading its session or its group through setsid or setpgid (Linux)?
 * usage: leader RUN
 *
 * O (the owner) forks L, which calls setsid; K is L's child and leads a group of its own in L's session. N is
 * another child of O that leads nothing and stays in O's session. L tries setsid again, setpgid(0, 0), and
 * setpgid into K's group. O, L's parent, tries setpgid(L, L) and setpgid(L, O's own group), and, for comparison,
 * setpgid(N, N). X, a child of O and so no parent of L or of N, tries setpgid(L, L) and setpgid(N, N). */
#include "common.h"

int main(int argc, char **argv)
{
	const char *run = argc > 1 ? argv[1] : "1";
	owner_init();
	pid_t N = fork();
	if (N == 0) { role = "N"; idle(); }
	track(N);
	pid_t L = fork();
	if (L == 0) {
		role = "L";
		close(rep_r);
		{ pid_t r = setsid(); recf("a %s", r == getpid() ? "returns L's own number" : r < 0 ? en(errno) : "returns another number"); }
		pid_t k = fork();
		if (k == 0) { role = "K"; setpgid(0, 0); idle(); }
		setpgid(k, k);
		{ pid_t r = setsid(); recf("b %s", r == getpid() ? "returns L's own number" : r < 0 ? en(errno) : "returns another number"); }
		recf("c %s", res(setpgid(0, 0)));
		recf("d %s", res(setpgid(0, k)));
		recf("e %s", getsid(0) == getpid() && getpgid(0) == getpid() ? "yes" : "no");
		recf("ready %d", k);
		idle();
	}
	track(L);
	pid_t K = 0;
	const char *rdy = said("L", "ready ", 0, 4000);
	if (!rdy) { item("L did not get ready"); pid_t a[] = { L, N }; cleanup(a, 2); finish("leader", run); return 1; }
	sscanf(rdy, "%d", &K);
	track(K);
	item("L's first setsid: %s", or_none(said("L", "a ", 0, 0)));
	item("L's second setsid: %s", or_none(said("L", "b ", 0, 0)));
	item("setpgid(0, 0) by L: %s", or_none(said("L", "c ", 0, 0)));
	item("setpgid(0, K's group) by L: %s", or_none(said("L", "d ", 0, 0)));
	item("L still leads its session and its group after those calls: %s", or_none(said("L", "e ", 0, 0)));
	item("setpgid(L, L) by O, L's parent: %s", res(setpgid(L, L)));
	item("setpgid(L, O's group) by O: %s", res(setpgid(L, getpgid(0))));
	item("setpgid(N, N) by O, N's parent: %s", res(setpgid(N, N)));
	pid_t X = fork();
	if (X == 0) {
		role = "X";
		recf("f %s", res(setpgid(L, L)));
		recf("g %s", res(setpgid(N, N)));
		rec("done");
		_exit(0);
	}
	track(X);
	said("X", "done", 0, 3000);
	item("setpgid(L, L) by X, not L's parent: %s", or_none(said("X", "f ", 0, 0)));
	item("setpgid(N, N) by X, not N's parent: %s", or_none(said("X", "g ", 0, 0)));
	pid_t all[] = { L, K, N, X };
	cleanup(all, 4);
	finish("leader", run);
	return 0;
}
