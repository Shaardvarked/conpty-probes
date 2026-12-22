/* kinfoexit SECONDS COMMAND [ARG...]: does sysctl's KERN_PROC_PID say that a process is in its exit (P_WEXIT in p_flag, or
 * SZOMB in p_stat) when libproc's short record does (PROC_FLAG_INEXIT, or SZOMB)? COMMAND runs as a child, in a process
 * group of its own. The parent asks, over and over for SECONDS or until the child is a zombie: the short record, sysctl,
 * the short record again, and the null signal to the child. A look where the two short records differ is counted apart. With
 * no COMMAND the child is a copy that has MB=N megabytes written and sends itself SIGKILL after KILL_AFTER=MS, as the parent may
 * not be allowed to; with ROUNDS=N the whole is done N times. A sandbox's rules are the caller's business. macOS. */
#include <errno.h>
#include <libproc.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/proc_info.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define KINDS 4 /* lives, ending, zombie, no answer */
static const char *const NAME[KINDS] = {"lives", "ending", "zombie", "no answer"};
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static int record_errno, kinfo_errno;
static int by_record(pid_t pid) {
    struct proc_bsdshortinfo info;
    errno = 0;
    if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 1, &info, sizeof info) != (int)sizeof info) { record_errno = errno; return 3; }
    return info.pbsi_status == SZOMB ? 2 : info.pbsi_flags & PROC_FLAG_INEXIT ? 1 : 0;
}
static int by_kinfo(pid_t pid) {
    int name[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    struct kinfo_proc info;
    size_t size = sizeof info;
    errno = 0;
    if (sysctl(name, 4, &info, &size, NULL, 0) != 0 || size != sizeof info || info.kp_proc.p_pid != pid) { kinfo_errno = errno; return 3; }
    return info.kp_proc.p_stat == SZOMB ? 2 : info.kp_proc.p_flag & P_WEXIT ? 1 : 0;
}
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    double seconds = atof(argv[1]);
    long kill_after = getenv("KILL_AFTER") ? atol(getenv("KILL_AFTER")) : -1, rounds = getenv("ROUNDS") ? atol(getenv("ROUNDS")) : 1;
    size_t bytes = getenv("MB") ? (size_t)atol(getenv("MB")) << 20 : 0;
    long same[KINDS][KINDS] = {{0}}, moved[KINDS][KINDS][KINDS] = {{{0}}}, null_signal[KINDS][3] = {{0}}, looks = 0, back = 0;
    double longest = 0;
    for (long round = 0; round < rounds; round++) {
        int up[2];
        if (pipe(up)) return 1;
        pid_t t = fork();
        if (t == 0) {
            setpgid(0, 0);
            if (bytes) { char *m = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); for (size_t i = 0; i < bytes; i += 4096) m[i] = (char)i; }
            if (write(up[1], "r", 1) != 1) _exit(1);
            if (argc > 2) { execvp(argv[2], argv + 2); _exit(127); }
            usleep((useconds_t)(kill_after < 0 ? 0 : kill_after) * 1000);
            kill(getpid(), SIGKILL);
            for (;;) pause();
        }
        char byte;
        if (read(up[0], &byte, 1) != 1) return 1;
        close(up[0]); close(up[1]);
        double begun = now(), ending_since = 0;
        int was_ending = 0;
        while (now() - begun < seconds) {
            int before = by_record(t), kinfo = by_kinfo(t), after = by_record(t);
            int own = kill(t, 0) == 0 ? 0 : errno == EPERM ? 1 : 2;
            looks++;
            if (before == after) same[before][kinfo]++; else moved[before][kinfo][after]++;
            null_signal[kinfo][own]++;
            if (was_ending && kinfo == 0) back++;
            if (kinfo == 1 && !was_ending) { was_ending = 1; ending_since = now(); }
            if (kinfo == 2 || kinfo == 3) { if (was_ending && now() - ending_since > longest) longest = now() - ending_since; break; }
        }
        waitpid(t, NULL, 0);
    }
    printf("looks %ld; longest from sysctl's first \"ending\" to its zombie %.3f s; sysctl went back from ending to lives: %ld\n", looks, longest, back);
    for (int b = 0; b < KINDS; b++) for (int k = 0; k < KINDS; k++) if (same[b][k]) {
        printf("  short record %s", NAME[b]); if (b == 3) printf(" (errno %d)", record_errno);
        printf(", sysctl %s", NAME[k]); if (k == 3) printf(" (errno %d)", kinfo_errno);
        printf(": %ld\n", same[b][k]);
    }
    for (int b = 0; b < KINDS; b++) for (int k = 0; k < KINDS; k++) for (int a = 0; a < KINDS; a++) if (moved[b][k][a])
        printf("  short record %s then %s, sysctl between them %s: %ld\n", NAME[b], NAME[a], NAME[k], moved[b][k][a]);
    for (int k = 0; k < KINDS; k++) if (null_signal[k][0] + null_signal[k][1] + null_signal[k][2])
        printf("  null signal while sysctl says %s: 0 %ld, EPERM %ld, ESRCH %ld\n", NAME[k], null_signal[k][0], null_signal[k][1], null_signal[k][2]);
}
