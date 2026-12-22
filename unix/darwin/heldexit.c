/* heldexit SECONDS: a program that stays in its exit for SECONDS, with no large memory and nothing asked of whoever started
 * it. T starts a keeper K and gives K's port as its own for EXC_CRASH; T then aborts. K takes the kernel's message and
 * answers nothing until SECONDS have passed; then K exits and T's exit goes on. K gives T its port over a port of T's that
 * K inherits as T's exception port. K leaves T's group and session first, so T is alone in its group. */
#include <mach/mach.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
struct give { mach_msg_header_t h; mach_msg_body_t b; mach_msg_port_descriptor_t p; };
int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 5;
    mach_port_t mine;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mine) ||
        mach_port_insert_right(mach_task_self(), mine, mine, MACH_MSG_TYPE_MAKE_SEND) ||
        task_set_exception_ports(mach_task_self(), EXC_MASK_CRASH, mine, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, THREAD_STATE_NONE))
        return 1;
    if (fork() == 0) {
        setsid();
        for (int fd = 0; fd < 64; fd++) close(fd);
        exception_mask_t m[EXC_TYPES_COUNT]; mach_port_t p[EXC_TYPES_COUNT], keep; exception_behavior_t b[EXC_TYPES_COUNT];
        thread_state_flavor_t f[EXC_TYPES_COUNT]; mach_msg_type_number_t n = EXC_TYPES_COUNT;
        if (task_get_exception_ports(mach_task_self(), EXC_MASK_CRASH, m, &n, p, b, f) || n < 1 ||
            mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &keep)) _exit(2);
        struct give g; memset(&g, 0, sizeof g);
        g.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX; g.h.msgh_size = sizeof g;
        g.h.msgh_remote_port = p[0]; g.b.msgh_descriptor_count = 1;
        g.p.name = keep; g.p.disposition = MACH_MSG_TYPE_MAKE_SEND; g.p.type = MACH_MSG_PORT_DESCRIPTOR;
        if (mach_msg(&g.h, MACH_SEND_MSG, sizeof g, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL)) _exit(3);
        struct { mach_msg_header_t h; char body[1024]; } msg;
        if (mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, keep, 5000, MACH_PORT_NULL)) _exit(4);
        sleep((unsigned)seconds);
        _exit(0);
    }
    struct { struct give g; char trailer[64]; } got;
    if (mach_msg(&got.g.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof got, mine, 5000, MACH_PORT_NULL) ||
        task_set_exception_ports(mach_task_self(), EXC_MASK_CRASH, got.g.p.name, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, THREAD_STATE_NONE))
        return 1;
    abort();
}
