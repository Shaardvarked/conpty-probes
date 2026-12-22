/* excback HOST: a program whose parent replaced its exception ports gives them back before its exec. macOS.
 *
 * The parent does one of these to its own task, whose ports a child inherits:
 *   untouched  nothing
 *   faults     its own port for every exception but EXC_RESOURCE and EXC_CORPSE_NOTIFY (the mask 0x17fe)
 *   resource   the same, and its own port for EXC_RESOURCE
 *   corpse     the same, and none for EXC_CORPSE_NOTIFY
 *   every      its own port for all of them, EXC_CORPSE_NOTIFY too
 * Then, five times, a child between its fork and its exec sets the mask 0x17fe to none, reads its port, behavior and flavor
 * for EXC_CORPSE_NOTIFY, and sets those for EXC_RESOURCE, or none where it has no port there. After its exec it prints the
 * calls' answers and its ports, and aborts. Each line says how the child ended, after how long, and whether the parent's
 * port heard of it, up to 1 s after the end. The first child of each case is one that changes nothing ("as inherited"), and does not abort. */
#include <mach/mach.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define FAULTS 0x17fe
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6; }

static void print_ports(const char *what)
{
    exception_mask_t m[32]; mach_port_t p[32]; exception_behavior_t b[32]; thread_state_flavor_t f[32]; mach_msg_type_number_t n = 32;
    kern_return_t k = task_get_exception_ports(mach_task_self(), FAULTS | EXC_MASK_RESOURCE | EXC_MASK_CORPSE_NOTIFY, m, &n, p, b, f);
    printf("%s:", what);
    if (k) printf(" task_get_exception_ports answers %d", k);
    else for (unsigned i = 0; i < n; i++) {
        printf(" [0x%x %s", m[i], p[i] == MACH_PORT_NULL ? "none" : "a port");
        if (p[i] != MACH_PORT_NULL) printf(", behavior 0x%x, flavor %d", b[i], f[i]);
        printf("]");
    }
    printf("\n"); fflush(stdout);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "child")) {
        print_ports(argv[2]);
        if (!strncmp(argv[2], "   as", 5)) return 0;
        signal(SIGABRT, SIG_DFL); abort();
    }
    const char *host = argc > 1 ? argv[1] : "untouched";
    mach_port_t port; kern_return_t k = 0, k2 = 0;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) || mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND)) return 1;
    exception_mask_t mine = !strcmp(host, "untouched") ? 0 : !strcmp(host, "faults") ? FAULTS : FAULTS | EXC_MASK_RESOURCE | (strcmp(host, "every") ? 0 : EXC_MASK_CORPSE_NOTIFY);
    if (mine) k = task_set_exception_ports(mach_task_self(), mine, port, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, THREAD_STATE_NONE);
    if (!strcmp(host, "corpse")) k2 = task_set_exception_ports(mach_task_self(), EXC_MASK_CORPSE_NOTIFY, MACH_PORT_NULL, EXCEPTION_DEFAULT, THREAD_STATE_NONE);
    printf("%s: the parent's calls answer %d and %d; a mask with an unknown bit for EXC_RESOURCE answers %d\n", host, k, k2,
           task_set_exception_ports(mach_task_self(), 0x40000000 | EXC_MASK_RESOURCE, MACH_PORT_NULL, EXCEPTION_DEFAULT, THREAD_STATE_NONE));
    fflush(stdout);
    for (int i = 0; i < 6; i++) {
        double t = now(); pid_t c = fork();
        if (c == 0) {
            char said[200] = "   as inherited";
            if (i) {
                kern_return_t faults = task_set_exception_ports(mach_task_self(), FAULTS, MACH_PORT_NULL, EXCEPTION_DEFAULT, THREAD_STATE_NONE);
                exception_mask_t m; mach_port_t p = MACH_PORT_NULL; exception_behavior_t b = 0; thread_state_flavor_t f = 0; mach_msg_type_number_t n = 1;
                kern_return_t read = task_get_exception_ports(mach_task_self(), EXC_MASK_CORPSE_NOTIFY, &m, &n, &p, &b, &f);
                int have = read == KERN_SUCCESS && n == 1 && MACH_PORT_VALID(p);
                kern_return_t back = have ? task_set_exception_ports(mach_task_self(), EXC_MASK_RESOURCE, p, b, f)
                                          : task_set_exception_ports(mach_task_self(), EXC_MASK_RESOURCE, MACH_PORT_NULL, EXCEPTION_DEFAULT, THREAD_STATE_NONE);
                snprintf(said, sizeof said, "   given back (faults %d, read %d, %s %d)", faults, read, have ? "the same port" : "none", back);
            }
            execl(argv[0], argv[0], "child", said, (char *)NULL); _exit(127);
        }
        int st = 0; pid_t got = 0;
        struct { mach_msg_header_t h; char body[1024]; } msg; memset(&msg, 0, sizeof msg);
        kern_return_t heard = MACH_RCV_TIMED_OUT;
        while (got == 0 && heard == MACH_RCV_TIMED_OUT && now() - t < 5000) {
            heard = mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, port, 1, MACH_PORT_NULL);
            got = waitpid(c, &st, WNOHANG);
        }
        double ms = now() - t;
        if (heard == MACH_RCV_TIMED_OUT) heard = mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, port, 1000, MACH_PORT_NULL);   /* one sent as the child ended */
        if (heard == KERN_SUCCESS) mach_msg_destroy(&msg.h);
        if (got == 0) { kill(c, SIGKILL); waitpid(c, &st, 0); }
        printf("      %s by %s %d; the parent's port heard: %s\n", got ? "ended" : "still there after 5 s or at the message, ended", WIFEXITED(st) ? "exit" : "signal",
               WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st), heard == KERN_SUCCESS ? "yes" : "no");
        fprintf(stderr, "%s %d: %.0f ms\n", host, i, ms);
        fflush(stdout);
    }
    return 0;
}
