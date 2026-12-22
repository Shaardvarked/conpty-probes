/* portexec keep|clear PROGRAM [ARGUMENT...]: becomes PROGRAM with this task's exception ports as they are (keep), or
 * with the task's port for EXC_CRASH alone set to none (clear). Exception ports go through exec and to children. */
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 3 || (strcmp(argv[1], "keep") && strcmp(argv[1], "clear"))) {
        fprintf(stderr, "usage: portexec keep|clear PROGRAM [ARGUMENT...]\n");
        return 2;
    }
    if (!strcmp(argv[1], "clear")) {
        kern_return_t kr = task_set_exception_ports(mach_task_self(), EXC_MASK_CRASH, MACH_PORT_NULL,
                                                    EXCEPTION_DEFAULT, THREAD_STATE_NONE);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "task_set_exception_ports: %s\n", mach_error_string(kr));
            return 1;
        }
    }
    execv(argv[2], argv + 2);
    perror(argv[2]);
    return 1;
}
