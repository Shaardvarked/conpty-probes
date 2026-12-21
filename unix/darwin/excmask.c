/* excmask inherit|clear: the whole mask in one call. The parent sets its task's port for every exception but EXC_RESOURCE
 * and EXC_CORPSE_NOTIFY to a port of its own, then starts itself again as a child, which prints which exceptions have a
 * port, and then faults (a bad access, a trap, or abort) with handlers of its own for the signals.
 * With clear the child sets that mask to none between its fork and its exec, in one call. */
#include <libproc.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <sys/wait.h>
#include <unistd.h>
#define MASK ((EXC_MASK_ALL & ~EXC_MASK_RESOURCE) | EXC_MASK_CRASH)
static void on_fault(int s) { _exit(40 + s); }
static unsigned with_port(void)
{
    exception_mask_t masks[EXC_TYPES_COUNT]; mach_port_t ports[EXC_TYPES_COUNT];
    exception_behavior_t b[EXC_TYPES_COUNT]; thread_state_flavor_t f[EXC_TYPES_COUNT];
    mach_msg_type_number_t n = EXC_TYPES_COUNT; unsigned set = 0;
    if (task_get_exception_ports(mach_task_self(), EXC_MASK_ALL | EXC_MASK_CRASH | EXC_MASK_CORPSE_NOTIFY, masks, &n, ports, b, f)) return ~0u;
    for (unsigned i = 0; i < n; i++) if (ports[i] != MACH_PORT_NULL) set |= masks[i];
    return set;
}
int main(int argc, char **argv)
{
    if (argc > 2 && !strcmp(argv[1], "child")) {
        signal(SIGSEGV, on_fault); signal(SIGBUS, on_fault); signal(SIGILL, on_fault); signal(SIGTRAP, on_fault);
        printf("   the child's exceptions with a port: 0x%x\n", with_port()); fflush(stdout);
        if (!strcmp(argv[2], "access")) *(volatile int *)8 = 1;
        if (!strcmp(argv[2], "trap")) __builtin_trap();
        abort();
    }
    int clear = argc > 1 && !strcmp(argv[1], "clear");
    static const char *const how[] = {"access", "trap", "abort"};
    printf("%s: the mask is 0x%x; this task's exceptions with a port at its start: 0x%x\n", clear ? "clear" : "inherit", MASK, with_port()); fflush(stdout);
    for (int k = 0; k < 3; k++) {
        mach_port_t port;
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) || mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND)) return 1;
        kern_return_t kr = task_set_exception_ports(mach_task_self(), MASK, port, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, THREAD_STATE_NONE);
        if (kr) { printf("task_set_exception_ports: %s\n", mach_error_string(kr)); return 1; }
        pid_t pid = fork();
        if (pid == 0) {
            if (clear && task_set_exception_ports(mach_task_self(), MASK, MACH_PORT_NULL, EXCEPTION_DEFAULT, THREAD_STATE_NONE)) _exit(126);
            execl(argv[0], argv[0], "child", how[k], (char *)NULL); _exit(127);
        }
        struct { mach_msg_header_t h; char body[1024]; } msg; memset(&msg, 0, sizeof msg);
        kr = mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, port, 1500, MACH_PORT_NULL);
        int st = 0; pid_t got = waitpid(pid, &st, WNOHANG);
        int held = 0;                  /* a SIGKILL does not end a child held at its crash: 1 s of looks, then the port goes */
        if (got == 0) {
            kill(pid, SIGKILL);
            for (held = 0; held < 1000 && waitpid(pid, &st, WNOHANG) == 0; held++) usleep(1000);
        }
        if (held == 1000) {
            struct proc_bsdshortinfo r; memset(&r, 0, sizeof r);
            int n = proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 1, &r, sizeof r), again = kill(pid, SIGKILL);
            printf("   1 s after the SIGKILL the record %s; another SIGKILL answers %d\n", n <= 0 ? "is not given" : (r.pbsi_flags & PROC_FLAG_INEXIT) ? "says it is in its exit" : "says it lives", again);
        }
        if (kr == KERN_SUCCESS) mach_msg_destroy(&msg.h);      /* the reply right with it: what the child waits for */
        mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
        if (held == 1000) waitpid(pid, &st, 0);
        printf("   %s: came to the parent's port: %s; the child: %s %d\n", how[k], kr == KERN_SUCCESS ? "yes" : "no",
               held == 1000 ? "held, and there 1 s after a SIGKILL, ended once the message was dropped, signal" : got == 0 ? "held, ended by the parent's SIGKILL, signal" : WIFEXITED(st) ? "its own handler ran, exit" : "ended by signal", WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
        fflush(stdout);
    }
    return 0;
}
