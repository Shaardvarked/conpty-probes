/* A tracer for py/traced.py's "attach" cases: attach PID poll|block. It calls ptrace(PT_ATTACH) on the process
 * and waits for its stop: with "poll" by asking every 5 ms for 3 s (WNOHANG), with "block" in one wait that
 * blocks. At the first line on its standard input it calls PT_CONTINUE; at the second it waits for the process
 * once more, blocking; at the third it ends. Each step prints one line. Built with the debugger entitlement of
 * darwin/debugger.plist. */
#include <sys/types.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *name(int e)
{
    static char other[32];
    switch (e) {
    case EPERM: return "EPERM";
    case ESRCH: return "ESRCH";
    case EBUSY: return "EBUSY";
    case EINVAL: return "EINVAL";
    case ECHILD: return "ECHILD";
    }
    snprintf(other, sizeof other, "errno %d", e);
    return other;
}

static void waited(const char *what, pid_t pid, int poll)
{
    int st;
    pid_t r = 0;
    if (poll) {
        for (int i = 0; i < 600 && (r = waitpid(pid, &st, WNOHANG)) == 0; i++) usleep(5000);
        if (r == 0) { printf("%s nothing to report in 3 s\n", what); fflush(stdout); return; }
    } else {
        r = waitpid(pid, &st, 0);
    }
    if (r < 0) printf("%s %s\n", what, name(errno));
    else if (WIFSTOPPED(st)) printf("%s stopped by signal %d\n", what, WSTOPSIG(st));
    else if (WIFEXITED(st)) printf("%s exited %d\n", what, WEXITSTATUS(st));
    else if (WIFSIGNALED(st)) printf("%s killed by signal %d\n", what, WTERMSIG(st));
    else printf("%s status %d\n", what, st);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    char line[16];
    if (argc != 3) return 2;
    int poll = argv[2][0] == 'p';
    pid_t t = (pid_t)atoi(argv[1]);
    int r = ptrace(PT_ATTACH, t, 0, 0);
    printf("attach %s\n", r == 0 ? "ok" : name(errno));
    fflush(stdout);
    if (r == 0) waited("wait", t, poll);
    else { printf("wait not asked\n"); fflush(stdout); }
    if (!fgets(line, sizeof line, stdin)) return 0;
    r = ptrace(PT_CONTINUE, t, (caddr_t)1, 0);
    printf("continue %s\n", r == 0 ? "ok" : name(errno));
    fflush(stdout);
    if (!fgets(line, sizeof line, stdin)) return 0;
    waited("lastwait", t, 0);
    if (!fgets(line, sizeof line, stdin)) return 0;     /* stays until it is told to end: its wait and its end are two events */
    return 0;
}
