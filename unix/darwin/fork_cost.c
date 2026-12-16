/* How long fork and posix_spawn take on Darwin, in a process with and without the hardened runtime.
 *
 *   fork_cost RUNS LABEL
 *
 * The runner builds this program twice. One copy is left as the compiler made it (LABEL "plain"); the other is
 * signed ad hoc with the runtime option, "codesign -s - -o runtime" (LABEL "runtime"). Each prints whether the
 * system says its process has the runtime flag.
 *
 * LABEL-small   the process as it starts
 * LABEL-512mb   the process holds 512 MB of anonymous memory, every page written
 *
 * In each case, 40 times each: fork (the child exits at once) and waitpid; fork, execv of /usr/bin/true, and
 * waitpid; posix_spawn of /usr/bin/true and waitpid. A case's line gives the median of each as a range (under 1 ms,
 * 1 to 5 ms, 5 to 20 ms, 20 to 100 ms, over 100 ms). The exact medians, in milliseconds, are on a line of their own
 * that begins with "#".
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);

#define ROUNDS 40

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec + t.tv_nsec / 1e9) * 1000;
}

static int by_value(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static double median(double *v)
{
    qsort(v, ROUNDS, sizeof *v, by_value);
    return (v[ROUNDS / 2 - 1] + v[ROUNDS / 2]) / 2;
}

static const char *range(double ms)
{
    return ms < 1 ? "under 1 ms" : ms < 5 ? "1 to 5 ms" : ms < 20 ? "5 to 20 ms" : ms < 100 ? "20 to 100 ms" : "over 100 ms";
}

static void one(const char *label, const char *size, int run)
{
    static double call[3][ROUNDS], whole[3][ROUNDS];
    char *argv[] = {"true", NULL};
    unsigned int flags = 0;
    const char *runtime = csops(getpid(), 0, &flags, sizeof flags) ? "the process has no signature" : flags & 0x10000 ? "set" : "clear";
    double c[3], w[3];
    int st;

    for (int i = 0; i < ROUNDS; i++) {
        for (int kind = 0; kind < 3; kind++) {
            pid_t pid = -1;
            double t0 = now(), t1;
            if (kind == 2) {
                if (posix_spawn(&pid, "/usr/bin/true", NULL, NULL, argv, environ))
                    pid = -1;
            } else {
                pid = fork();
                if (pid == 0) {
                    if (kind == 1)
                        execv("/usr/bin/true", argv);
                    _exit(0);
                }
            }
            t1 = now();
            if (pid > 0)
                waitpid(pid, &st, 0);
            call[kind][i] = t1 - t0;
            whole[kind][i] = now() - t0;
        }
    }
    for (int kind = 0; kind < 3; kind++) {
        c[kind] = median(call[kind]);
        w[kind] = median(whole[kind]);
    }
    printf("%s-%s run %d: the runtime flag of this process: %s; fork returned in, median of 40: %s; fork, the child's exit and waitpid took: %s; "
           "fork before an execv returned in: %s; fork, execv of /usr/bin/true and waitpid took: %s; posix_spawn returned in: %s; "
           "posix_spawn of /usr/bin/true and waitpid took: %s\n",
           label, size, run, runtime, range(c[0]), range(w[0]), range(c[1]), range(w[1]), range(c[2]), range(w[2]));
    printf("# %s-%s run %d medians in ms: fork %.3f, with exit and wait %.3f; fork before execv %.3f, with execv and wait %.3f; posix_spawn %.3f, with wait %.3f\n",
           label, size, run, c[0], w[0], c[1], w[1], c[2], w[2]);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int runs = argc > 1 ? atoi(argv[1]) : 1;
    const char *label = argc > 2 ? argv[2] : "plain";
    size_t len = (size_t)512 << 20;
    char *mem;

    for (int run = 1; run <= runs; run++)
        one(label, "small", run);
    mem = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (mem == MAP_FAILED) {
        for (int run = 1; run <= runs; run++)
            printf("%s-512mb run %d: not run here: mmap of 512 MB failed, errno %d\n", label, run, errno);
        return 0;
    }
    memset(mem, 1, len);
    for (int run = 1; run <= runs; run++)
        one(label, "512mb", run);
    munmap(mem, len);
    return 0;
}
