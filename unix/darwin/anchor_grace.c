/* The anchor's kill grace on macOS against larger and busier targets (the eleventh batch). The anchor answers a signal
 * that fails on a target not yet reaped by waiting up to 200 ms for the reap (its kill grace):
 * a group whose last member is in its exit answers EPERM, and the target's own answer then tells an ending target (0)
 * from a refusing one (EPERM). This program times, target by target, how long that window lasts. darwin/anchor.c is
 * included for its helpers (its main is renamed and not called); none of its cases runs here.
 *
 *   anchor_grace RUNS [--seed N] [--set a|b|c|d] [CASE...]
 *
 * With no CASE and no --set, set a. The cases run once each per run, RUNS times, in an order shuffled each run from
 * the seed (printed first; --seed gives it). Run as root, the cases are named with "-root" after them. O is this
 * program; a pty is made as anchor.c makes it. Times are CLOCK_MONOTONIC's, in seconds.
 *
 * Set a, the size of the target: grace-TARGET-SIGNAL and grace-TARGET-SIGNAL-cpu, TARGET one of
 *   plain           nothing more
 *   threads-512     512 threads (64 KiB stacks) waiting in pause()
 *   fds-10k         10,000 descriptors: 2,500 opens of this program's own file, 1,250 pipes, 1,250 socket pairs
 *                   (AF_UNIX) and 2,500 kqueues, with RLIMIT_NOFILE raised to kern.maxfilesperproc first
 *   maps-guarded    25,000 anonymous mappings of 16 KiB with an inaccessible 16 KiB between each (one reservation,
 *                   every other 16 KiB made readable and writable with mprotect), one byte written per page; T counts
 *                   the regions of the reservation with mach_vm_region
 *   maps-contiguous the same 25,000 times 16 KiB in one mapping, one byte written per page: maps-guarded's pages
 *                   without its map entries
 *   maps-unwritten  maps-guarded's map entries without its pages: the same reservation and mprotect calls, nothing
 *                   written
 *   mem-256m-touch  256 MiB, one byte written per 4 KiB (the tenth batch's memory target)
 *   mem-256m-random, mem-1g-random, mem-2g-random, mem-4g-random, mem-8g-random
 *                   256 MiB, 1, 2, 4 or 8 GiB, every byte written from a xorshift generator (64-bit words), which the
 *                   compressor cannot shrink
 * and SIGNAL hup (L sends T's group SIGHUP, then SIGCONT, as the anchor's hangup does) or kill (SIGKILL). With
 * "-cpu", O starts two processes for each logical CPU (hw.logicalcpu) that never sleep, 0.3 s before L starts, and
 * ends them after the run. A target whose memory is more than 40% of hw.memsize is not run.
 *
 * L, O's child, calls setsid and TIOCSCTTY on the slave, ignores SIGTTOU and opens /dev/tty (O_RDWR, O_NOCTTY,
 * O_NONBLOCK, O_CLOEXEC) and keeps it and the slave, as an anchor keeps its session's terminal. Then, ten times a run
 * (twenty for mem-1g-random, five for mem-4g-random, three for mem-8g-random), it forks T with the slave as its
 * standard input, output and
 * error, in a group of its own that L makes the foreground group; T sets SIGHUP and SIGTTOU to their defaults, sets
 * itself up and tells L what it made, then waits in pause(). L waits for that word up to 30 s (120 s for 2 GiB and
 * more) and signals no target that has not given it. 20 ms after the word, just before the signal, L reads T's
 * footprint, resident size and lifetime largest footprint (proc_pid_rusage, RUSAGE_INFO_V4), the memory available
 * (free and inactive pages of host_statistics64 HOST_VM_INFO64: speculative pages are counted in free already, and
 * purgeable ones are left out, their overlap with the others not known), kern.memorystatus_vm_pressure_level and the
 * load average. After the signal it looks every
 * millisecond (nanosleep of 1 ms) until it has reaped T: at the group (kill(-T, 0)); where the group answers EPERM,
 * at T's own answer (kill(T, 0)), as the anchor asks it; and at waitpid(T, WNOHANG), timing
 * that call; the reap's time is when the waitpid that reaped returned. At the first EPERM it reads T's sizes again, as
 * an anchor that scaled its grace would. It gives up after 5 s (30 s for 1 GiB and more, and for every target of set
 * b): SIGKILL and a wait. After a target of 256 MiB or more, L waits until the memory available is within 5% of what
 * it was before that target, 2 s at most, and says whether it got there.
 *
 * Each target gives a line of its own, "CASE run N target K: ...": what T made and how long it took; its footprint
 * and resident size; the memory available and the pressure level at the signal; the signal's answers; the time from
 * the signal to the reap; from the group's first EPERM to the reap; from T's first own answer of 0 while the group
 * answered EPERM ("ending") to the reap; how long T's own answer read EPERM, if it did; T's sizes at the first EPERM;
 * for a target of 256 MiB or more, its resident size 5 ms after the first EPERM and each time that time has doubled
 * (twelve times at most, to 10.24 s), read two ways (proc_pid_rusage RUSAGE_INFO_V4 and proc_pidinfo
 * PROC_PIDTASKINFO), and the slowest of those readings; how long the reaping waitpid took; L's
 * largest gap between two looks before the first EPERM and after it, and the gaps just before the look that saw the
 * first EPERM and the look that reaped; T's wait status; and the settling.
 * Each run of a case then gives a line "CASE run N: ..." with the load, the number of targets, and the memory (its
 * parts, and the counters of compression and swap), the pressure level, the swap used and the load average at the
 * start and the end.
 *
 * Set b, memory pressure: pressure-TARGET-SIGNAL, TARGET one of plain, mem-256m-touch and mem-1g-random, five targets
 * a run, timed as set a's with 30 s to be reaped whatever the kind. Once a run, before its cases, O starts M, which
 * writes memory the compressor cannot shrink in 64 MiB pieces until the pressure level reads 2 or more, the swap used
 * has grown by 512 MiB, under 1 GiB is available, or a reading fails. M then holds that memory until the run's end,
 * rewriting it in 16 MiB parts, one every 62.5 ms, and reading the level every 10 ms: where the level has read 1 for
 * 3 s it adds a piece, one every 0.5 s at most (none once the swap used has grown by 2 GiB, under 1 GiB is available,
 * or it holds as much as the machine's memory); at level 4 it rewrites nothing and frees a quarter of its pieces, and
 * a quarter more each 0.25 s that level 4 lasts; it ends if level 4 lasts 1 s, if the level cannot be read, if it
 * holds nothing, or if O has gone. A target that holds memory is aged before its signal: L waits until its resident
 * size is half its footprint or less, 10 s at most. T gives its own count of its memory (task_info TASK_VM_INFO:
 * resident, internal, compressed, footprint, ledger_swapins) before the ageing and before the signal. Each target's
 * line has those counts, the ageing, the level and what M held at the signal, and the machine's compressions,
 * swapouts and swapins from T's word to its reap. Each case's line says what M held at its start and its end. A line
 * "pressure-ramp run N: ..." gives the run's ramp: the machine before M, what M wrote and why it stopped, the machine
 * then, its rewrites, its sheddings at level 4, the pieces it added, the most and the least it held, its time at each
 * level, why it last added no piece, how it ended, and the machine after it.
 *
 * Set c, the anchor's answers.
 *
 * close-many-NAME, close-many-NAME-cpu and close-many-NAME-at-once, NAME one of 256m-touch-10 (ten sessions, each
 * with a mem-256m-touch target), plain-50, 1g-random-2 and 1g-random-max (as many mem-1g-random targets as 40% of
 * the machine's memory holds, ten at most; not run where that is two or fewer). Each session has an L and a T of its
 * own, T waiting in pause(). When every T has given its word (one wait of 180 s for all), O closes the masters one
 * after another. Each L, at the kernel's SIGHUP, forwards it as the anchor forwards a hangup: SIGHUP to T's group and
 * then SIGCONT, and where the group answers EPERM, T's own answer. Then L sends the kill an owner would send next: as
 * soon as T's group answers EPERM to a null signal, T's exit begun (the cases named -at-once send it straight after
 * the forward), and waits for the reap, looking each millisecond. Each session gives a line: O's close to the SIGHUP,
 * the forward's answers, the kill's answers, and the times from the SIGHUP, the forward's end, the kill and the
 * group's first EPERM to the reap. The run's line gives the sessions that were ready, how long O's closes took, the
 * most sessions at once between their SIGHUP and their reap, and the most exits in progress at once (from the group's
 * first EPERM to the reap).
 *
 * hangup-KIND and hangup-KIND-sandboxed, ten targets a run, KIND one of: plain (T reads the slave); mem-1g-random
 * and threads-512 (the same after that set-up); writer (1,024 bytes queued on the slave, then a write of 1 byte,
 * which waits); bash and zsh (/bin/bash --norc --noprofile -i and /bin/zsh -f -i, a history file seeded with 10,000
 * lines, O typing "echo hangup-test" once the prompt is quiet, and for zsh "setopt rcs" before it on the same line,
 * without which zsh -f saves no history); stopped (T stops itself with SIGSTOP after its word). L is this program
 * run again (--hangup-leader), in the -sandboxed cases under sandbox-exec with the profile "(version 1)(allow
 * default)(deny signal (target children))", which refuses its signals to T. O closes the master. L, at the kernel's
 * SIGHUP, forwards it as the anchor does. Where the SIGHUP's answer is a refusal (the group EPERM and T's own EPERM),
 * the hangup cannot be sent, and L turns as the anchor does, a wait of 1 ms and a waitpid, counting its turns and
 * timing the first 200 (after which the anchor reports a refusal); L goes on turning until the reap or its cap (30 s
 * for mem-1g-random, 2 s for stopped, 10 s for the others), and O then ends T. T stamps the time its read or write
 * returned, and what it returned. Each target's line has O's close to the SIGHUP and to T's return, the stretch over
 * which T's own answer read EPERM and its first own answer of 0, the forward's answers and what they are to the
 * anchor, the turns to the reap and the time of the first 200, O's close to the reap, the shell's history file
 * afterwards (its lines and its last line), and T's wait status.
 *
 * turns-200, turns-200-cpu, turns-200-sandboxed and turns-200-sandboxed-cpu: L (this program run again,
 * --turns-leader) forks a T that waits, and ten times a run turns 200 times as above, T not ending: the time of the
 * 200 turns and the longest turn.
 *
 * Set d, what a look at T reads, and who refuses L (the twelfth batch).
 *
 * look-REFUSAL-TRIGGER for a T that goes on, and look-REFUSAL-TRIGGER-KIND for one that ends, then "-asking-kill" or
 * "-asking-hup" where the looks ask with that signal and not the null signal. L is this program run again
 * (--look-leader), one L and one pty for each T; L makes the session and T as the hangup cases do, and T's group is the
 * foreground group. REFUSAL, who refuses L's signals to T:
 *   none       nobody
 *   children   L runs under sandbox-exec with "(version 1)(allow default)(deny signal (target children))"
 *   number     the same with "(deny signal (require-all (target children) (signal-number 1)))", which refuses SIGHUP
 *              alone
 *   others     the same with "(deny signal (target others))"
 *   rootowned  T keeps root's ids and L takes the user's (setgroups, setgid, setuid) after the fork; O must be root
 *   otheruser  T takes nobody's ids and L the user's; O must be root
 * TRIGGER for a T that goes on, five targets a run, L looking for 0.3 s: idle (T waits in a read of a pipe), stopped (T
 * has stopped itself with SIGSTOP), exec (T execs a copy of this program, made in /tmp for any user to exec, again and
 * again for 0.6 s, and says how many times). TRIGGER for a T that ends, ten targets a run (five for mem-1g-random,
 * three where that one crashes): exit (L writes T a byte and T calls _exit(0)), crash (the same, and T calls abort()),
 * killed (L tells O, which sends T SIGKILL), hangup (L tells O, which closes the master; T, in a read of the slave,
 * calls _exit(0) when the read returns; L forwards nothing). KIND is plain, mem-1g-random or threads-512, as in set a.
 *
 * A look is six calls: waitid(P_PID, T, WEXITED | WNOHANG | WNOWAIT); kill(-T, sig); getpgid(T); kill(T, sig); and
 * proc_pidinfo(T, PROC_PIDT_SHORTBSDINFO) asked without zombies (its argument 0) and with them (1). L looks with no
 * pause for the first 30 ms after the trigger (all 0.3 s for exec), then once a millisecond. When waitid first shows
 * T's end it looks twice more, reaps T with waitpid and looks once more, with the null signal; it gives up after 5 s
 * (30 s for mem-1g-random), when O ends T. Where T goes on, O ends it after the looks.
 *
 * Each target's line gives T's and L's ids, the signal asked with, the number of looks and the largest gap between two,
 * the time T's read returned (where T ends itself), when the kernel's SIGHUP reached L (hangup), T's count of its execs,
 * and the looks: each stretch of looks that read alike, as "FROM-TO xCOUNT g=G o=O pg=P r=R0/R1 w=W" (the first 48
 * stretches), and each different reading with its count and its first and last times (24 at most). Times are seconds
 * from the trigger: L's byte, its word to O, or the start of the looks where there is none. G is the group's answer and
 * O T's own: ok, or the errno. P is getpgid's: own (T's own group), another, or the errno. R0 and R1 are the record
 * without and with zombies: running, stopped, exit (PROC_FLAG_INEXIT set), zombie (status SZOMB), or the errno. W is
 * waitid's: no (nothing to report), ended, stopped, other, or the errno. Then T's end as waitid first showed it, the
 * reap, T's wait status and, for mem-1g-random, the settling (20 s at most after a crash).
 *
 * lists-RULE: Q, this program run again (--lists-asker) under sandbox-exec with "(version 1)(allow default)RULE", or
 * under none (lists-unsandboxed), asks libproc about itself, its child C, C's child G, O's other child U and its parent
 * O: PROC_PIDLISTFDS, PROC_PIDT_SHORTBSDINFO, PROC_PIDTBSDINFO, proc_pidfdinfo PROC_PIDFDVNODEINFO of descriptor 0,
 * proc_pidpath, and a null signal. Each is given as the call's return value, with the errno where that is 0 or less.
 * RULE is (deny process-info-pidinfo (target others)), the same with (target children) or (target self),
 * (deny process-info-pidfdinfo (target others)) or (deny process-info* (target others)).
 *
 * With no CASE, --set d runs as the user: none, children and number with every TRIGGER, a T that ends being
 * exit-plain, exit-mem-1g-random, exit-threads-512, crash-plain, crash-mem-1g-random, killed-plain, hangup-plain or
 * hangup-mem-1g-random; others with the three that go on and exit-plain, crash-plain and hangup-plain; children
 * "-asking-kill" and number "-asking-hup" for exit-plain, exit-mem-1g-random, crash-plain, hangup-plain and
 * hangup-mem-1g-random; and the six lists cases. As root it runs none, and rootowned and otheruser in the places of
 * children and number, both "-asking-kill"; and the six lists cases. */
#define main anchor_main
#include "anchor.c"
#undef main

#include <dirent.h>
#include <limits.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <mach/mach_vm.h>

static char self_abs[PATH_MAX];
static uint64_t mem_total;                           /* hw.memsize */
static vm_size_t host_page;

/* ---------------------------------------------------------------- the machine */

static int logical_cpus(void)
{
    int n = 0;
    size_t len = sizeof n;
    if (sysctlbyname("hw.logicalcpu", &n, &len, NULL, 0) != 0 || n <= 0) n = 1;
    return n;
}

/* The machine's page counts (host_statistics64, HOST_VM_INFO64). The kernel's structure has grown by revisions, and an
 * SDK names the members of its own day alone: "swapped_count", the first member after the first revision's, is in
 * macOS 26's SDK and not in 15's. So this asks with room for more words than either SDK names and goes by the count
 * the kernel returns (it fills what it knows and returns that revision's count): one source builds against both SDKs,
 * and "in swap" is given where the running kernel gave it. */
#define VM_REV1_WORDS ((mach_msg_type_number_t)((offsetof(vm_statistics64_data_t, total_uncompressed_pages_in_compressor) + sizeof(uint64_t)) / sizeof(integer_t)))
struct vm_counts {
    vm_statistics64_data_t v;                        /* its first revision's members, which every SDK here names */
    int has_swapped;                                 /* whether the kernel returned the second revision's member */
    uint64_t swapped;                                /* "swapped_count": the compressor's pages now stored in swap */
};

static int vm_now(struct vm_counts *c)
{
    union { vm_statistics64_data_t v; integer_t words[VM_REV1_WORDS + 64]; } u;      /* the call takes 256 words at most */
    mach_msg_type_number_t cnt = sizeof u.words / sizeof u.words[0];
    memset(&u, 0, sizeof u);
    mach_port_t h = mach_host_self();                /* asked here: a port name of O's means nothing in its children */
    kern_return_t kr = host_statistics64(h, HOST_VM_INFO64, (host_info64_t)u.words, &cnt);
    mach_port_deallocate(mach_task_self(), h);
    if (kr != KERN_SUCCESS || cnt < VM_REV1_WORDS) return -1;
    c->v = u.v;
    c->has_swapped = cnt >= VM_REV1_WORDS + sizeof(uint64_t) / sizeof(integer_t);
    c->swapped = 0;
    if (c->has_swapped) memcpy(&c->swapped, &u.words[VM_REV1_WORDS], sizeof c->swapped);
    return 0;
}

static long long mib_of(uint64_t pages) { return (long long)(pages * host_page >> 20); }

/* free + inactive, or -1: speculative pages are counted in free_count already (mach/vm_statistics.h), and whether
 * purgeable pages are also in the active or inactive counts is not known, so they are left out here and given apart */
static long long available_mib(void)
{
    struct vm_counts c;
    if (vm_now(&c) != 0) return -1;
    return mib_of((uint64_t)c.v.free_count + c.v.inactive_count);
}

static const char *vm_words(void)                    /* the parts, and the counters of compression and swap */
{
    static char b[2][320];
    static int next;
    char *o = b[next++ % 2];
    struct vm_counts c;
    char swapped[48] = "in swap not given by this kernel";
    if (vm_now(&c) != 0) return "host_statistics64 failed";
    if (c.has_swapped) snprintf(swapped, sizeof swapped, "in swap %lld MiB", mib_of(c.swapped));
    snprintf(o, sizeof b[0], "free %lld MiB (speculative %lld), inactive %lld, purgeable %lld, compressor %lld MiB, %s, "
             "compressions %llu, decompressions %llu, swapouts %llu, swapins %llu", mib_of(c.v.free_count), mib_of(c.v.speculative_count),
             mib_of(c.v.inactive_count), mib_of(c.v.purgeable_count), mib_of(c.v.compressor_page_count), swapped,
             (unsigned long long)c.v.compressions, (unsigned long long)c.v.decompressions, (unsigned long long)c.v.swapouts,
             (unsigned long long)c.v.swapins);
    return o;
}

static const char *level_file;                       /* --level-file, a test: the level is this file's first digit */

static int pressure_level(void)
{
    int v = -1;
    size_t len = sizeof v;
    if (level_file) {                                /* a file being rewritten reads empty for a moment: the last digit read stands */
        static int last_read = -1;
        char c = 0;
        int fd = open(level_file, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            if (read(fd, &c, 1) == 1 && c >= '0' && c <= '9') last_read = c - '0';
            close(fd);
        }
        return last_read;
    }
    if (sysctlbyname("kern.memorystatus_vm_pressure_level", &v, &len, NULL, 0) != 0) return -1;
    return v;
}

static long long swap_used_mib(void)
{
    struct xsw_usage x;
    size_t len = sizeof x;
    if (sysctlbyname("vm.swapusage", &x, &len, NULL, 0) != 0) return -1;
    return (long long)(x.xsu_used >> 20);
}

static const char *machine_words(void)
{
    static char b[4][520];
    static int next;
    char *o = b[next++ % 4];
    double la[3] = {0, 0, 0};
    getloadavg(la, 3);
    snprintf(o, sizeof b[0], "%lld MiB available (free and inactive), pressure level %d, %lld MiB of swap used, load %.2f, %s", available_mib(),
             pressure_level(), swap_used_mib(), la[0], vm_words());
    return o;
}

/* ---------------------------------------------------------------- the load */

static void spinner(pid_t parent)
{
    volatile unsigned long x = 0;
    for (;;)
        if ((++x & 0xffffffUL) == 0 && getppid() != parent) _exit(0);
}

static int start_load(pid_t *spin, int room)
{
    int n = 2 * logical_cpus(), k = 0;
    if (n > room) n = room;
    pid_t o = getpid();
    for (int i = 0; i < n; i++) {
        pid_t p = fork();
        if (p == 0) spinner(o);
        if (p < 0) break;
        spin[k++] = p;
    }
    return k;
}

static void stop_load(const pid_t *spin, int n)
{
    for (int i = 0; i < n; i++) kill(spin[i], SIGKILL);
    for (int i = 0; i < n; i++) waitpid(spin[i], NULL, 0);
}

/* ---------------------------------------------------------------- waits and kills */

/* waitpid(pid) without hanging, for up to secs: 1 if reaped (status in *st), 0 if not, -1 on an error of waitpid's
 * (errno kept). A target whose exit has stalled in the kernel is left, and the case says so. */
static int wait_bounded(pid_t pid, int *st, double secs)
{
    double w0 = now();
    for (;;) {
        pid_t r = waitpid(pid, st, WNOHANG);
        if (r == pid) return 1;
        if (r < 0 && errno != EINTR) return -1;
        if (now() - w0 >= secs) return 0;
        nap(5);
    }
}

static int kill_and_wait(pid_t pid, int *st, double secs)
{
    kill(pid, SIGKILL);
    return wait_bounded(pid, st, secs);
}

/* An L of O's: waited for up to 3 s, then SIGKILL and up to 60 s more. */
static void reap_l(pid_t pid)
{
    if (pid <= 0) return;
    int st;
    int r = wait_bounded(pid, &st, 3);
    if (r == 0) r = kill_and_wait(pid, &st, 60);
    if (r == 1) mark_reaped(pid);
}

/* A T that is not O's child (L's): O knows it by its pid and the start time it read when L named it, and sends
 * SIGKILL only while both still match, so a number reused after L reaped T is never signalled. */
struct known {
    pid_t pid;
    uint64_t sec, usec;
};

static struct known know(pid_t pid)
{
    struct known k = {pid, 0, 0};
    if (pid > 0 && start_time(pid, &k.sec, &k.usec) != 0) k.pid = 0;
    return k;
}

static void kill_known(struct known k)
{
    uint64_t sec, usec;
    if (k.pid <= 0 || start_time(k.pid, &sec, &usec) != 0 || sec != k.sec || usec != k.usec) return;
    kill(k.pid, SIGKILL);
}

/* T's word to L: "SECONDS OK WHAT", OK 1 if its set-up made what the table says, 0 if it fell short. */
static const char *word_made(const char *word, double *secs, int *ok)
{
    char *end;
    *secs = strtod(word, &end);
    *ok = (int)strtol(end, &end, 10);
    return *end == ' ' ? end + 1 : end;
}

/* T's own count of its memory (task_info TASK_VM_INFO), which no other process needs a right to read. */
static const char *task_vm_words(void)
{
    static char b[320];
    task_vm_info_data_t vi;
    mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
    kern_return_t kr = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &cnt);
    if (kr != KERN_SUCCESS) {
        snprintf(b, sizeof b, "task_info failed: %d", kr);
        return b;
    }
    char swapins[64] = "";
    if (cnt >= TASK_VM_INFO_REV6_COUNT) snprintf(swapins, sizeof swapins, ", ledger_swapins %lld", (long long)vi.ledger_swapins);
    snprintf(b, sizeof b, "resident %.1f MiB, internal %.1f MiB, compressed %.1f MiB, footprint %.1f MiB%s", vi.resident_size / 1048576.0,
             vi.internal / 1048576.0, vi.compressed / 1048576.0, vi.phys_footprint / 1048576.0, swapins);
    return b;
}

/* ---------------------------------------------------------------- the targets */

enum { T_PLAIN, T_THREADS, T_FDS, T_MAPS, T_MAPSC, T_MAPSU, T_MEM256, T_MEM256R, T_MEM1G, T_MEM2G, T_MEM4G, T_MEM8G, NKINDS };

static const struct kind {
    const char *name;
    uint64_t mem;                                    /* memory written, for the 40% rule and the waits */
    int per_run;
} KINDS[NKINDS] = {
    {"plain", 0, 10},
    {"threads-512", 0, 10},
    {"fds-10k", 0, 10},
    {"maps-guarded", (uint64_t)25000 * 16384, 10},
    {"maps-contiguous", (uint64_t)25000 * 16384, 10},
    {"maps-unwritten", 0, 10},
    {"mem-256m-touch", (uint64_t)256 << 20, 10},
    {"mem-256m-random", (uint64_t)256 << 20, 10},
    {"mem-1g-random", (uint64_t)1 << 30, 20},
    {"mem-2g-random", (uint64_t)2 << 30, 10},
    {"mem-4g-random", (uint64_t)4 << 30, 5},
    {"mem-8g-random", (uint64_t)8 << 30, 3},
};

static void *idle_thread(void *a)
{
    (void)a;
    for (;;) pause();
    return NULL;
}

static void fill_random(uint64_t *p, size_t n)
{
    uint64_t x = 0x9E3779B97F4A7C15ULL ^ (uint64_t)getpid();
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        p[i] = x;
    }
}

/* T's set-up: what it made, in words, into made. */
static int set_up(int kind, char *made, size_t size)    /* 0, or 1 where it made less than the table says */
{
    int fell = 0;
    switch (kind) {
    case T_PLAIN:
        snprintf(made, size, "nothing");
        break;
    case T_THREADS: {
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 64 * 1024);
        int k = 0, e = 0;
        for (int i = 0; i < 512; i++) {
            pthread_t th;
            int r = pthread_create(&th, &at, idle_thread, NULL);
            if (r != 0) {
                e = r;
                break;
            }
            k++;
        }
        if (e) snprintf(made, size, "%d threads, then %s", k, ename(e));
        else snprintf(made, size, "%d threads", k);
        fell = e != 0;
        break;
    }
    case T_FDS: {
        int maxper = 0;
        size_t len = sizeof maxper;
        struct rlimit rl;
        getrlimit(RLIMIT_NOFILE, &rl);
        rlim_t want = 10240 + 64;
        if (sysctlbyname("kern.maxfilesperproc", &maxper, &len, NULL, 0) == 0 && maxper > 0 && (rlim_t)maxper < want) want = (rlim_t)maxper;
        if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < want) want = rl.rlim_max;
        rl.rlim_cur = want;
        int lim = setrlimit(RLIMIT_NOFILE, &rl) == 0 ? 0 : errno;
        int files = 0, pipes = 0, socks = 0, kqs = 0, e = 0;
        for (int i = 0; i < 2500 && !e; i++) {
            if (open(self_abs, O_RDONLY) < 0) e = errno;
            else files++;
        }
        for (int i = 0; i < 1250 && !e; i++) {
            int p[2];
            if (pipe(p) != 0) e = errno;
            else pipes++;
        }
        for (int i = 0; i < 1250 && !e; i++) {
            int p[2];
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) != 0) e = errno;
            else socks++;
        }
        for (int i = 0; i < 2500 && !e; i++) {
            if (kqueue() < 0) e = errno;
            else kqs++;
        }
        int n = files + 2 * pipes + 2 * socks + kqs;
        snprintf(made, size, "%d descriptors (%d files, %d pipes, %d socket pairs, %d kqueues)%s%s%s%s", n, files, pipes, socks, kqs,
                 e ? ", then " : "", e ? ename(e) : "", lim ? ", RLIMIT_NOFILE not raised: " : "", lim ? ename(lim) : "");
        fell = e != 0;
        break;
    }
    case T_MAPS:
    case T_MAPSU: {
        size_t chunk = 16384, n = 25000, span = 2 * chunk * n;
        char *base = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (base == MAP_FAILED) {
            snprintf(made, size, "the reservation: %s", ename(errno));
            fell = 1;
            break;
        }
        size_t page = (size_t)getpagesize(), done = 0;
        int e = 0;
        for (size_t i = 0; i < n; i++) {
            char *c = base + 2 * i * chunk;
            if (mprotect(c, chunk, PROT_READ | PROT_WRITE) != 0) {
                e = errno;
                break;
            }
            if (kind == T_MAPS)
                for (size_t o = 0; o < chunk; o += page) c[o] = 1;
            done++;
        }
        mach_vm_address_t a = (mach_vm_address_t)(uintptr_t)base, end = a + span;
        int regions = 0, rw = 0;
        while (a < end) {
            mach_vm_size_t sz = 0;
            vm_region_basic_info_data_64_t info;
            mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t obj = MACH_PORT_NULL;
            if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS) break;
            if (a >= end) break;
            regions++;
            if (info.protection & VM_PROT_WRITE) rw++;
            a += sz;
        }
        snprintf(made, size, "%zu mappings %s%s%s, and the reservation has %d regions, %d of them writable", done, kind == T_MAPS ? "written" : "made, none written",
                 e ? ", then " : "", e ? ename(e) : "", regions, rw);
        fell = e != 0;
        break;
    }
    case T_MAPSC: {                                  /* maps-guarded's 25,000 times 16 KiB, in one mapping, the same pages written */
        size_t chunk = 16384, n = 25000;
        char *base = mmap(NULL, chunk * n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (base == MAP_FAILED) {
            snprintf(made, size, "mmap: %s", ename(errno));
            fell = 1;
            break;
        }
        size_t page = (size_t)getpagesize();
        for (size_t o = 0; o < chunk * n; o += page) base[o] = 1;
        snprintf(made, size, "one mapping of %zu KiB, one byte per page written", chunk * n >> 10);
        break;
    }
    case T_MEM256: {
        size_t n = (size_t)256 << 20;
        volatile char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) {
            snprintf(made, size, "mmap: %s", ename(errno));
            fell = 1;
            break;
        }
        for (size_t i = 0; i < n; i += 4096) p[i] = 1;
        snprintf(made, size, "256 MiB, one byte per 4 KiB");
        break;
    }
    default: {                                       /* the random ones */
        size_t n = (size_t)KINDS[kind].mem;
        uint64_t *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) {
            snprintf(made, size, "mmap: %s", ename(errno));
            fell = 1;
            break;
        }
        fill_random(p, n / sizeof *p);
        snprintf(made, size, "%zu MiB, every byte", n >> 20);
        break;
    }
    }
    return fell;
}

/* T: its set-up, its word, then a wait for its signal. With cmd (set b), T answers each byte L sends on it with its own
 * count of its memory, on the word's pipe; where L closes cmd, T waits as the others do. */
static void target_role(int kind, int ready, int cmd)
{
    signal(SIGHUP, SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);                        /* O ignores it; a program an anchor starts does not */
    double t0 = now();
    char made[256];
    int fell = set_up(kind, made, sizeof made);
    char word[320];
    snprintf(word, sizeof word, "%.3f %d %s", now() - t0, !fell, made);
    tell_text(ready, word);
    if (cmd >= 0) {
        char c;
        for (;;) {
            ssize_t r = read(cmd, &c, 1);
            if (r == 1) tell_text(ready, task_vm_words());
            else if (r == 0 || errno != EINTR) break;
        }
        close(cmd);
    }
    for (;;) pause();
}

/* ---------------------------------------------------------------- one target, as L sees it */

static const char *status_words(int st)
{
    static char b[64];
    if (WIFSIGNALED(st)) snprintf(b, sizeof b, "killed by signal %d", WTERMSIG(st));
    else if (WIFEXITED(st)) snprintf(b, sizeof b, "exited %d", WEXITSTATUS(st));
    else snprintf(b, sizeof b, "status %d", st);
    return b;
}

static const char *size_words(pid_t t)              /* proc_pid_rusage's answer: its error, or three sizes */
{
    static char b[2][160];
    static int next;
    char *o = b[next++ % 2];
    struct rusage_info_v4 ri;
    errno = 0;
    int r = proc_pid_rusage(t, RUSAGE_INFO_V4, (rusage_info_t *)&ri);
    if (r != 0) snprintf(o, sizeof b[0], "%s", ename(errno ? errno : r));
    else
        snprintf(o, sizeof b[0], "footprint %.1f MiB, resident %.1f MiB, lifetime largest footprint %.1f MiB", ri.ri_phys_footprint / 1048576.0,
                 ri.ri_resident_size / 1048576.0, ri.ri_lifetime_max_phys_footprint / 1048576.0);
    return o;
}

struct tally {
    int set_up_failed, set_up_short, not_reaped, forks_failed, fork_errno;
};

/* Set b: asks T for its own count of its memory (a byte on cmd, a line on its word's pipe). */
static int ask_t(int cmd, int from_t, char *buf, size_t size)
{
    if (cmd < 0 || write(cmd, "?", 1) != 1) return 0;
    return hear_text(from_t, 5000, buf, size) == 0;
}

/* Set b's ramp, M: what it shares with O and with every L (see ramp_role). */
struct ramp_shared {
    volatile uint64_t rewrites;                      /* 16 MiB parts rewritten */
    volatile int shed, grown, stuck;                 /* sheddings at level 4; pieces added while holding; why it last could not add one */
    volatile int live, most, least;                  /* the 64 MiB pieces M holds, and the most and the fewest it held */
    volatile double hold_from, hold_end;
    volatile double at_level[5];                     /* seconds of the hold at each level read, 0 to 4 */
};

static struct ramp_shared *ramp;

/* One target: forks T, waits for its word, signals its group and looks until the reap. Its line goes to O. Each
 * answer's time is read just after the call that gave it. */
static void one_target(int s, int tty, int kind, int sig, int k, int to_o, int age, struct tally *tl)
{
    int rp[2], cp[2] = {-1, -1};
    if (pipe(rp) != 0) {
        tl->forks_failed++;
        tl->fork_errno = errno;
        return;
    }
    if (age && pipe(cp) != 0) {
        tl->forks_failed++;
        tl->fork_errno = errno;
        close(rp[0]);
        close(rp[1]);
        return;
    }
    long long before = KINDS[kind].mem >= ((uint64_t)256 << 20) ? available_mib() : -1;
    pid_t t = fork();
    if (t == 0) {
        close(rp[0]);
        if (cp[1] >= 0) close(cp[1]);
        close(to_o);
        setpgid(0, 0);
        dup2(s, 0);
        dup2(s, 1);
        dup2(s, 2);
        if (s > 2) close(s);
        if (tty >= 0) close(tty);
        target_role(kind, rp[1], cp[0]);
    }
    close(rp[1]);
    if (cp[0] >= 0) close(cp[0]);
    if (t < 0) {
        tl->forks_failed++;
        tl->fork_errno = errno;
        close(rp[0]);
        if (cp[1] >= 0) close(cp[1]);
        return;
    }
    setpgid(t, t);
    tcsetpgrp(s, t);
    char word[320];
    int wait_s = KINDS[kind].mem >= ((uint64_t)2 << 30) || age ? 120 : 30;
    double h0 = now();
    int got = hear_text(rp[0], wait_s * 1000, word, sizeof word) == 0;
    double heard = now() - h0;
    line[0] = 0;
    int st = 0;
    if (!got) {
        tl->set_up_failed++;
        if (heard < wait_s - 1) add("T's set-up", "its pipe ended after %.1f s, with no word", heard);
        else add("T's set-up", "no word in %d s", wait_s);
        int r = kill_and_wait(t, &st, 60);
        add("T's wait status", "%s", r == 1 ? status_words(st) : "not reaped 60 s after SIGKILL");
        char out[17000];
        snprintf(out, sizeof out, "T %d: %s", k, line);
        tell_text(to_o, out);
        line[0] = 0;
        close(rp[0]);
        if (cp[1] >= 0) close(cp[1]);
        return;
    }
    double secs;
    int ok;
    const char *made = word_made(word, &secs, &ok);
    add("T made", "%s", made);
    add("T's set-up took", "%.3f s", secs);
    if (!ok) {
        tl->set_up_short++;
        add("T's set-up", "fell short of the table: not to be counted");
    }
    struct vm_counts v0;
    int have_v0 = vm_now(&v0) == 0;
    if (age) {                                       /* set b: until half of T's footprint is no longer resident, 10 s at most */
        char own[320];
        if (KINDS[kind].mem == 0) add("T's ageing", "none: T has no memory of its own to age");
        else {
            if (ask_t(cp[1], rp[0], own, sizeof own)) add("T's own count before its ageing", "%s", own);
            double a0 = now(), ratio = -1;
            for (;;) {
                struct rusage_info_v4 ri;
                if (proc_pid_rusage(t, RUSAGE_INFO_V4, (rusage_info_t *)&ri) == 0 && ri.ri_phys_footprint > 0) {
                    ratio = (double)ri.ri_resident_size / (double)ri.ri_phys_footprint;
                    if (ratio <= 0.5) break;
                }
                if (now() - a0 >= 10.0) break;
                nap(100);
            }
            add("T's ageing", "%.1f s, its resident size then %.2f of its footprint", now() - a0, ratio);
        }
        if (ask_t(cp[1], rp[0], own, sizeof own)) add("T's own count before the signal", "%s", own);
        else add("T's own count before the signal", "no answer in 5 s");
        close(cp[1]);
    }
    close(rp[0]);
    add("T's size before the signal", "%s", size_words(t));
    nap(20);                                         /* as anchor_third.c: 20 ms after T's word */
    double la[3] = {0, 0, 0};
    getloadavg(la, 3);
    if (age && ramp) add("at the signal", "%lld MiB available, pressure level %d, load %.2f, M holding %d MiB", available_mib(), pressure_level(), la[0], ramp->live * 64);
    else add("at the signal", "%lld MiB available, pressure level %d, load %.2f", available_mib(), pressure_level(), la[0]);
    double t0 = now();
    errno = 0;
    int r = kill(-t, sig);
    int e = errno;
    if (sig == SIGHUP) {
        errno = 0;
        int r2 = kill(-t, SIGCONT);
        int e2 = errno;
        add("the signal", "%s, SIGCONT %s", rc_e(r, e), rc_e(r2, e2));
    } else
        add("the signal", "%s", rc_e(r, e));
    double cap = KINDS[kind].mem >= ((uint64_t)1 << 30) || age ? 30.0 : 5.0;         /* set b: 30 s for every kind */
    double last = now(), first_eperm = -1, first_ending = -1, first_own_eperm = -1, last_own_eperm = -1, gap_before = 0, gap_in = 0,
           took = -1, wait_call = 0, gap_at_eperm = -1, gap_at_reap = -1, size_query = -1;
    int looks = 0, own_eperm_looks = 0, wait_err = 0;
    char size_at_eperm[96] = "";
    /* a target of 256 MiB or more: its resident size as its exit runs, 5 ms after the first EPERM and then each time that
     * time has doubled, twelve times at most (to 10.24 s): whether an exit's progress can be seen from outside */
    int sampled = KINDS[kind].mem >= ((uint64_t)256 << 20), samples = 0;
    char shrink[1024] = "";
    size_t shrink_n = 0;
    double next_sample = 0.005, sample_took = 0;
    while (now() - t0 < cap) {
        double tl0 = now();
        double g = tl0 - last;
        if (first_eperm < 0) {
            if (g > gap_before) gap_before = g;
        } else if (g > gap_in)
            gap_in = g;
        last = tl0;
        looks++;
        errno = 0;
        int gr = kill(-t, 0);
        int ge = errno;
        double tg = now();
        if (gr != 0 && ge == EPERM) {
            int first = first_eperm < 0;
            if (first) {
                first_eperm = tg;
                gap_at_eperm = g;
            }
            errno = 0;
            int own = kill(t, 0);
            int oe = errno;
            double to = now();
            if (own == 0 && first_ending < 0) first_ending = to;
            if (own != 0 && oe == EPERM) {
                if (first_own_eperm < 0) first_own_eperm = to;
                last_own_eperm = to;
                own_eperm_looks++;
            }
            if (first) {                             /* after T's own answer, so that its time is its own */
                double q0 = now();
                snprintf(size_at_eperm, sizeof size_at_eperm, "%s", size_words(t));
                size_query = now() - q0;
            }
        }
        if (sampled && first_eperm >= 0 && samples < 12 && now() - first_eperm >= next_sample) {
            struct rusage_info_v4 ri;
            double q0 = now();
            errno = 0;
            int rr = proc_pid_rusage(t, RUSAGE_INFO_V4, (rusage_info_t *)&ri);
            int re = errno;
            double q = now() - q0;
            if (q > sample_took) sample_took = q;
            struct proc_taskinfo ti;                 /* a second reading, of the task itself */
            double p0 = now();
            errno = 0;
            int pr = proc_pidinfo(t, PROC_PIDTASKINFO, 0, &ti, sizeof ti);
            int pe = errno;
            double pq = now() - p0;
            if (pq > sample_took) sample_took = pq;
            char by_rusage[40], by_task[40];
            if (rr == 0) snprintf(by_rusage, sizeof by_rusage, "%.1f MiB", ri.ri_resident_size / 1048576.0);
            else snprintf(by_rusage, sizeof by_rusage, "%s", ename(re));
            if (pr == (int)sizeof ti) snprintf(by_task, sizeof by_task, "%.1f MiB", ti.pti_resident_size / 1048576.0);
            else snprintf(by_task, sizeof by_task, "%s", pr > 0 ? "a short answer" : ename(pe));
            int wrote = snprintf(shrink + shrink_n, sizeof shrink - shrink_n, "%s%s by its rusage and %s by its task info at %.4f s", samples ? ", " : "", by_rusage, by_task,
                                 q0 - first_eperm);
            if (wrote > 0) shrink_n = shrink_n + (size_t)wrote < sizeof shrink ? shrink_n + (size_t)wrote : sizeof shrink - 1;
            samples++;
            next_sample *= 2;
        }
        double w0 = now();
        pid_t w = waitpid(t, &st, WNOHANG);
        double w1 = now();
        if (w == t) {                                /* the reap's time is when that waitpid returned */
            took = w1 - t0;
            wait_call = w1 - w0;
            gap_at_reap = g;
            break;
        }
        if (w < 0 && errno != EINTR) {
            wait_err = errno;
            break;
        }
        nap(1);
    }
    if (took < 0) {
        tl->not_reaped++;
        if (wait_err) add("waitpid", "%s", ename(wait_err));
        else add("the reap", "not within %.0f s, SIGKILL then", cap);
        if (kill_and_wait(t, &st, 60) != 1) add("after the SIGKILL", "not reaped within 60 s more");
    } else {
        double reap_at = t0 + took;
        add("signal to reap", "%.4f s", took);
        if (first_eperm >= 0) add("group's first EPERM to reap", "%.4f s", reap_at - first_eperm);
        else add("group's first EPERM to reap", "the group never answered EPERM");
        if (first_ending >= 0) add("first ending answer to reap", "%.4f s", reap_at - first_ending);
        else add("first ending answer to reap", "none seen");
        if (own_eperm_looks) add("T's own EPERM", "%.4f s from its first to its last, in %d looks", last_own_eperm - first_own_eperm, own_eperm_looks);
        else add("T's own EPERM", "none");
        if (first_eperm >= 0) {
            add("T's size at the first EPERM", "%s", size_at_eperm);
            add("that size query took", "%.4f s", size_query);
            if (sampled && samples) {
                add("T's resident size as its exit ran, after the first EPERM", "%s", shrink);
                add("the slowest of those size queries", "%.4f s", sample_took);
            } else if (sampled)
                add("T's resident size as its exit ran, after the first EPERM", "not read: the reap came within 5 ms of it");
        }
        add("the reaping waitpid took", "%.6f s", wait_call);
        add("L's largest look gap", "%.4f s before the first EPERM, %.4f s after it", gap_before, gap_in);
        if (gap_at_eperm >= 0) add("the gap before the look that saw the first EPERM", "%.4f s", gap_at_eperm);
        add("the gap before the look that reaped", "%.4f s", gap_at_reap);
        add("looks", "%d", looks);
    }
    add("T's wait status", "%s", status_words(st));
    struct vm_counts v1;
    if (have_v0 && vm_now(&v1) == 0)
        add("the machine's counters from T's word to its reap", "compressions +%llu, swapouts +%llu, swapins +%llu",
            (unsigned long long)(v1.v.compressions - v0.v.compressions), (unsigned long long)(v1.v.swapouts - v0.v.swapouts),
            (unsigned long long)(v1.v.swapins - v0.v.swapins));
    if (before >= 0) {                               /* settle: back within 5% of what was available, 2 s at most */
        double s0 = now();
        long long a = available_mib();
        while (a >= 0 && a < before - before / 20 && now() - s0 < 2.0) {
            nap(20);
            a = available_mib();
        }
        add("settling after it", "%.2f s, %s: %lld MiB available, %lld before T", now() - s0, a >= before - before / 20 ? "back within 5%" : "not back within 5%",
            a, before);
    }
    char out[17000];
    snprintf(out, sizeof out, "T %d: %s", k, line);
    tell_text(to_o, out);
    line[0] = 0;
}

/* L: the session's leader, as an anchor; its targets one after another; its rows to O, then "E" and its tally. */
static void grace_leader(int s, int kind, int sig, int to_o, int per_run, int age)
{
    line[0] = 0;
    setsid();
    if (ioctl(s, TIOCSCTTY, 0) != 0) {
        char b[64];
        snprintf(b, sizeof b, "E TIOCSCTTY %s", ename(errno));
        tell_text(to_o, b);
        quit_child();
    }
    signal(SIGTTOU, SIG_IGN);
    int tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    struct tally tl = {0, 0, 0, 0, 0};
    for (int k = 1; k <= per_run; k++) {
        one_target(s, tty, kind, sig, k, to_o, age, &tl);
        if (tl.forks_failed) break;
    }
    char b[160];
    snprintf(b, sizeof b, "E %d %d %d %d %d", tl.set_up_failed, tl.set_up_short, tl.not_reaped, tl.forks_failed, tl.fork_errno);
    tell_text(to_o, b);
    quit_child();
}

/* ---------------------------------------------------------------- a case of set a or b, as O runs it */

static const char *ramp_state(void);

static void case_targets(int run, const char *name, int kind, int sig, int loaded, int per_run, int age)
{
    if (KINDS[kind].mem * 10 > mem_total * 4) {
        printf("%s%s run %d: not run here: %llu MiB is more than 40%% of this machine's memory (%llu MiB)\n", name, root ? "-root" : "", run,
               (unsigned long long)(KINDS[kind].mem >> 20), (unsigned long long)(mem_total >> 20));
        fflush(stdout);
        return;
    }
    pid_t spin[256];
    int nspin = 0;
    if (loaded) {
        nspin = start_load(spin, 256);
        add("the load", "%d processes that never sleep, on %d logical CPUs", nspin, logical_cpus());
        nap(300);
    } else
        add("the load", "none");
    add("targets", "%d", per_run);
    int pressure = !strncmp(name, "pressure-", 9);
    if (pressure) add("the ramp at the start", "%s", ramp_state());
    add("at the start", "%s", machine_words());
    int m = -1, s = -1, to_o[2] = {-1, -1};
    pid_t l = 0;
    dev_t slave;
    if (open_pair(&m, &s, &slave) != 0) {
        add("the pty", "%s", ename(errno));
        goto out;
    }
    if (pipe(to_o) != 0) {
        add("a pipe", "%s", ename(errno));
        goto out;
    }
    fflush(stdout);
    l = fork();
    if (l == 0) {
        close(m);
        close(to_o[0]);
        grace_leader(s, kind, sig, to_o[1], per_run, age);
    }
    close(s);
    s = -1;
    close(to_o[1]);
    to_o[1] = -1;
    if (fork_failed(l, "L")) goto out;
    {
        char row[17000];
        int ended = 0;
        for (;;) {
            if (hear_text(to_o[0], 300000, row, sizeof row) != 0) break;
            if (row[0] == 'T' && row[1] == ' ') {
                char *colon = strchr(row, ':');
                int k = atoi(row + 2);
                printf("%s%s run %d target %d:%s\n", name, root ? "-root" : "", run, k, colon ? colon + 1 : row);
                fflush(stdout);
            } else if (row[0] == 'E') {
                int a = 0, a2 = 0, b = 0, c = 0, d = 0;
                if (sscanf(row, "E %d %d %d %d %d", &a, &a2, &b, &c, &d) == 5) {
                    add("targets whose set-up gave no word", "%d", a);
                    add("targets whose set-up fell short", "%d", a2);
                    add("targets not reaped within the cap", "%d", b);
                    if (c) add("fork of T", "%s", ename(d));
                } else
                    add("L", "%s", row + 1);
                ended = 1;
                break;
            }
        }
        if (!ended) add("L", "no end in 300 s");
    }
out:
    if (l > 0) reap_l(l);
    if (nspin) stop_load(spin, nspin);
    if (pressure) add("the ramp at the end", "%s", ramp_state());
    add("at the end", "%s", machine_words());
    if (m >= 0) close(m);
    if (s >= 0) close(s);
    for (int i = 0; i < 2; i++)
        if (to_o[i] >= 0) close(to_o[i]);
    emit(name, run);
}

/* ---------------------------------------------------------------- set b: the pressure ramp, one a run */

static long long ramp_max_mib;                       /* --ramp-max-mib, for testing the ramp's mechanics without pressure; 0 no limit */
static pid_t ramp_pid;
static char ramp_words[1600];
static char ramp_end[200];                           /* how M ended, once O knows */

static const char *const RAMP_STUCK[] = {"none", "the swap used had grown by 2 GiB", "under 1 GiB was available", "it held as much as the machine's memory",
                                         "it was at --ramp-max-mib (a test, not pressure)", "mmap failed", "a reading failed", "it had 8192 pieces"};

static uint64_t *ramp_piece(size_t psize)
{
    uint64_t *p = mmap(NULL, psize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return NULL;
    fill_random(p, psize / sizeof *p);
    return p;
}

/* M: writes incompressible memory in 64 MiB pieces until the pressure level reads 2 or more, the swap used has grown
 * by 512 MiB since it started, or under 1 GiB is available; a reading it cannot make stops its growth too. It says so,
 * then holds: it rewrites its memory in 16 MiB parts, one every 62.5 ms (256 MiB/s), reads the level every 10 ms and
 * between parts, and keeps the level at 2 or 3 as far as it can. Where the level has read 1 (or 0) for 3 s it adds a
 * piece, one every 0.5 s at most, and none once the swap used has grown by 2 GiB, under 1 GiB is available, or it
 * holds as much as the machine's memory. At level 4 it rewrites nothing and frees a quarter of its pieces, and a
 * quarter more each 0.25 s that level 4 lasts. It ends if level 4 lasts 1 s, if the level cannot be read, if it holds
 * nothing, or if O has gone. */
static void ramp_role(int to_o, long long swap0, pid_t parent)
{
    enum { MAXP = 8192 };
    static uint64_t *piece[MAXP];
    size_t psize = (size_t)64 << 20, part = (size_t)16 << 20;
    int n = 0;
    const char *why = "it had 8192 pieces";
    char whyb[200];
    double t0 = now();
    while (n < MAXP) {
        if (getppid() != parent) _exit(0);
        long long sw = swap_used_mib(), av = available_mib();
        int lv = pressure_level();
        if (sw < 0 || swap0 < 0 || av < 0 || lv < 0) {
            snprintf(whyb, sizeof whyb, "a reading failed (swap used %lld, %lld at its start, %lld MiB available, level %d)", sw, swap0, av, lv);
            why = whyb;
            break;
        }
        if (lv >= 2) {
            snprintf(whyb, sizeof whyb, "the pressure level read %d", lv);
            why = whyb;
            break;
        }
        if (sw - swap0 >= 512) {
            why = "the swap used had grown by 512 MiB";
            break;
        }
        if (av < 1024) {
            why = "under 1 GiB was available";
            break;
        }
        if (ramp_max_mib > 0 && (long long)(n + 1) * 64 > ramp_max_mib) {
            why = "it reached --ramp-max-mib (a test, not pressure)";
            break;
        }
        uint64_t *p = ramp_piece(psize);
        if (!p) {
            why = "mmap failed";
            break;
        }
        piece[n++] = p;
    }
    ramp->live = ramp->most = ramp->least = n;
    ramp->hold_from = now();
    char b[800];
    snprintf(b, sizeof b, "M wrote %d MiB in %.1f s and stopped as %s, then %s", n * 64, ramp->hold_from - t0, why, machine_words());
    tell_text(to_o, b);
    close(to_o);
    int live = n;
    unsigned next = 0;
    double crit = -1, shed_at = -1, calm = -1, grew = now(), last = now(), prev = now();
    int prev_lv = -1;                                /* the level at the last reading: the time since then is counted as its */
    for (;;) {
        if (getppid() != parent) _exit(0);
        int lv = pressure_level();
        double t = now();
        if (lv < 0) {
            ramp->hold_end = t;
            _exit(5);
        }
        if (prev_lv >= 0) ramp->at_level[prev_lv > 4 ? 4 : prev_lv] += t - prev;
        prev = t;
        prev_lv = lv;
        if (lv >= 4) {
            calm = -1;
            if (crit < 0) {
                crit = t;
                shed_at = -1;
            }
            if (t - crit >= 1.0) {
                ramp->hold_end = t;
                _exit(4);
            }
            if (shed_at < 0 || t - shed_at >= 0.25) {
                int drop = live >= 4 ? live / 4 : 1;                         /* a quarter; the last three go one at a time */
                for (int i = live - drop; i < live; i++) munmap(piece[i], psize);
                live -= drop;
                ramp->live = live;
                if (live < ramp->least) ramp->least = live;
                ramp->shed++;
                shed_at = t;
            }
        } else {
            crit = -1;
            if (lv <= 1) {
                if (calm < 0) calm = t;
            } else
                calm = -1;
        }
        if (live == 0) {
            ramp->hold_end = now();
            _exit(6);
        }
        if (lv <= 1 && calm >= 0 && t - calm >= 3.0 && t - grew >= 0.5) {
            long long sw = swap_used_mib(), av = available_mib();
            int stuck = 0;
            if (sw < 0 || av < 0) stuck = 6;
            else if (sw - swap0 >= 2048) stuck = 1;
            else if (av < 1024) stuck = 2;
            else if ((uint64_t)(live + 1) * 64 > mem_total >> 20) stuck = 3;
            else if (ramp_max_mib > 0 && (long long)(live + 1) * 64 > ramp_max_mib) stuck = 4;
            else if (live >= MAXP) stuck = 7;
            else if (!(piece[live] = ramp_piece(psize))) stuck = 5;
            else {
                live++;
                ramp->live = live;
                if (live > ramp->most) ramp->most = live;
                ramp->grown++;
            }
            ramp->stuck = stuck;
            grew = now();
        }
        if (lv < 4 && now() - last >= 0.0625) {
            unsigned i = next++ % ((unsigned)live * 4);
            fill_random(piece[i / 4] + (i % 4) * (part / sizeof(uint64_t)), part / sizeof(uint64_t));
            ramp->rewrites++;
            last = now();
        }
        nap(10);
    }
}

static const char *m_end_words(int st)
{
    static char b[120];
    if (WIFEXITED(st) && WEXITSTATUS(st) == 4) return "exited 4: level 4 had lasted 1 s";
    if (WIFEXITED(st) && WEXITSTATUS(st) == 5) return "exited 5: the pressure level could not be read";
    if (WIFEXITED(st) && WEXITSTATUS(st) == 6) return "exited 6: it held nothing";
    snprintf(b, sizeof b, "%s", status_words(st));
    return b;
}

static void ramp_start(void)
{
    ramp_words[0] = 0;
    ramp_end[0] = 0;
    ramp_pid = 0;
    if (!ramp) {
        void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) {
            snprintf(ramp_words, sizeof ramp_words, "no shared page: %s", ename(errno));
            snprintf(ramp_end, sizeof ramp_end, "M never started");
            return;
        }
        ramp = p;
    }
    memset(ramp, 0, sizeof *ramp);
    long long swap0 = swap_used_mib();
    char before[600];
    snprintf(before, sizeof before, "%s", machine_words());
    int p[2];
    if (pipe(p) != 0) {
        snprintf(ramp_words, sizeof ramp_words, "a pipe: %s", ename(errno));
        snprintf(ramp_end, sizeof ramp_end, "M never started");
        return;
    }
    fflush(stdout);
    pid_t o = getpid();
    pid_t m = fork();
    if (m == 0) {
        close(p[0]);
        ramp_role(p[1], swap0, o);
    }
    close(p[1]);
    char w[800] = "";
    if (m < 0) {
        snprintf(ramp_words, sizeof ramp_words, "fork of M: %s", ename(errno));
        snprintf(ramp_end, sizeof ramp_end, "M never started");
    } else if (hear_text(p[0], 600000, w, sizeof w) != 0) {
        int st = 0;
        int r = kill_and_wait(m, &st, 60);
        snprintf(ramp_words, sizeof ramp_words, "before M: %s, then M said nothing in 600 s", before);
        snprintf(ramp_end, sizeof ramp_end, "O ended it at 600 s%s", r == 1 ? "" : ", and it was not reaped within 60 s more");
        m = 0;
    } else
        snprintf(ramp_words, sizeof ramp_words, "before M: %s, then %s", before, w);
    close(p[0]);
    ramp_pid = m > 0 ? m : 0;
}

/* For each pressure case, at its start and end: whether M still held its memory. */
static const char *ramp_state(void)
{
    static char b[260];
    if (ramp_pid > 0) {
        int st;
        if (waitpid(ramp_pid, &st, WNOHANG) == ramp_pid) {
            ramp_pid = 0;
            snprintf(ramp_end, sizeof ramp_end, "it had ended: %s", m_end_words(st));
        } else {
            snprintf(b, sizeof b, "M holding %d MiB", ramp ? ramp->live * 64 : -1);
            return b;
        }
    }
    snprintf(b, sizeof b, "no M, %s", ramp_end[0] ? ramp_end : "it never held");
    return b;
}

static void ramp_stop(int run)
{
    char how[260];
    if (ramp_pid > 0) {
        int st = 0;
        if (waitpid(ramp_pid, &st, WNOHANG) == ramp_pid) snprintf(how, sizeof how, "it had ended before the run's end: %s", m_end_words(st));
        else {
            int r = kill_and_wait(ramp_pid, &st, 60);
            snprintf(how, sizeof how, "O's SIGKILL at the run's end%s", r == 1 ? "" : ", then not reaped within 60 s");
        }
    } else
        snprintf(how, sizeof how, "%s", ramp_end[0] ? ramp_end : "no M");
    add("the ramp", "%s", ramp_words);
    if (ramp && ramp->hold_from > 0) {
        double held = (ramp->hold_end > 0 ? ramp->hold_end : now()) - ramp->hold_from;
        add("M's rewrites while it held", "%llu of 16 MiB in %.1f s, %.0f MiB/s", (unsigned long long)ramp->rewrites, held,
            held > 0 ? ramp->rewrites * 16.0 / held : 0.0);
        add("M's sheddings at level 4 (a quarter of its pieces each)", "%d", ramp->shed);
        add("M's pieces added while it held", "%d of 64 MiB", ramp->grown);
        add("M's holding", "%d MiB at most, %d MiB at least, %d MiB at the end", ramp->most * 64, ramp->least * 64, ramp->live * 64);
        add("M's time at each level while it held", "0: %.1f s, 1: %.1f s, 2: %.1f s, 3: %.1f s, 4: %.1f s", ramp->at_level[0], ramp->at_level[1],
            ramp->at_level[2], ramp->at_level[3], ramp->at_level[4]);
        add("why M last added no piece at level 1", "%s", RAMP_STUCK[ramp->stuck >= 0 && ramp->stuck < 8 ? ramp->stuck : 0]);
    }
    add("M's end", "%s", how);
    add("after M", "%s", machine_words());
    emit("pressure-ramp", run);
    ramp_pid = 0;
    ramp_end[0] = 0;
}

/* ---------------------------------------------------------------- set c: the anchor's answers */

static volatile sig_atomic_t hup_seen;
static volatile double hup_at;

static void on_hup_time(int s)
{
    (void)s;
    if (!hup_seen) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        hup_at = ts.tv_sec + ts.tv_nsec / 1e9;
        hup_seen = 1;
    }
}

static void catch_hup(void)
{
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_handler = on_hup_time;
    sigaction(SIGHUP, &a, NULL);
}

/* The answers the anchor's signal goes by: the group's, and where the group answers EPERM, T's own to the same signal.
 * *own is -2 where T was not asked. */
static int group_signal(pid_t t, int sig, int *ge, int *own, int *oe)
{
    errno = 0;
    int g = kill(-t, sig);
    *ge = g ? errno : 0;
    *own = -2;
    *oe = 0;
    if (g != 0 && *ge == EPERM) {
        errno = 0;
        *own = kill(t, sig);
        *oe = *own ? errno : 0;
    }
    return g;
}

static const char *answer_words(int g, int ge, int own, int oe)
{
    static char b[6][128];
    static int next;
    char *o = b[next++ % 6];
    if (g == 0) snprintf(o, sizeof b[0], "the group ok");
    else if (own == -2) snprintf(o, sizeof b[0], "the group %s", ename(ge));
    else
        snprintf(o, sizeof b[0], "the group %s, T's own %s (to the anchor: %s)", ename(ge), own == 0 ? "ok" : ename(oe),
                 own == 0 ? "an ending target" : oe == EPERM ? "a refusal" : oe == ESRCH ? "T gone" : ename(oe));
    return o;
}

/* ---------------------------------------------------------------- set c: many sessions closed, then killed */

static const struct many {
    const char *name;
    int kind, n;                                     /* n 0: the most that fits 40% of the memory, at most 10 */
} MANY[] = {
    {"256m-touch-10", T_MEM256, 10},
    {"plain-50", T_PLAIN, 50},
    {"1g-random-2", T_MEM1G, 2},
    {"1g-random-max", T_MEM1G, 0},
};

/* L of one of the sessions: T waits in pause(); at the kernel's SIGHUP (O's close of the master) L forwards it as
 * the anchor forwards a hangup. Then the kill an owner would send next. By default it goes as soon as T's group answers EPERM,
 * T's exit begun (the moment a kill sent right after a close met before): that picks the sessions where the anchor's
 * grace engages, to time many graces at once, and says nothing of how often an owner's kill meets one. With at_once
 * it goes at once after the forward, as a prompt kill after a close would, and gives how often that meets an ending
 * target. Either way L then waits for the reap as the anchor's record does, waitpid each millisecond, looking at the
 * group each time until it answers EPERM. */
static void close_leader(int s, int kind, int at_once, int to_o)
{
    line[0] = 0;
    setsid();
    if (ioctl(s, TIOCSCTTY, 0) != 0) {
        char b[64];
        snprintf(b, sizeof b, "X TIOCSCTTY %s", ename(errno));
        tell_text(to_o, b);
        quit_child();
    }
    signal(SIGTTOU, SIG_IGN);
    catch_hup();
    int tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    int rp[2];
    if (pipe(rp) != 0) {
        tell_text(to_o, "X a pipe");
        quit_child();
    }
    pid_t t = fork();
    if (t == 0) {
        close(rp[0]);
        close(to_o);
        setpgid(0, 0);
        dup2(s, 0);
        dup2(s, 1);
        dup2(s, 2);
        if (s > 2) close(s);
        if (tty >= 0) close(tty);
        target_role(kind, rp[1], -1);
    }
    close(rp[1]);
    if (t < 0) {
        tell_text(to_o, "X fork of T");
        quit_child();
    }
    setpgid(t, t);
    tcsetpgrp(s, t);
    char word[320];
    int st = 0;
    if (hear_text(rp[0], KINDS[kind].mem >= ((uint64_t)1 << 30) ? 120000 : 60000, word, sizeof word) != 0) {
        int r = kill_and_wait(t, &st, 60);
        char b[160];
        snprintf(b, sizeof b, "X T's set-up gave no word; T's wait status: %s", r == 1 ? status_words(st) : "not reaped 60 s after SIGKILL");
        tell_text(to_o, b);
        quit_child();
    }
    close(rp[0]);
    double secs;
    int ok;
    const char *made = word_made(word, &secs, &ok);
    char r[64];
    snprintf(r, sizeof r, "R %d", (int)t);
    tell_text(to_o, r);
    double w0 = now();
    while (!hup_seen && now() - w0 < 400) nap(1);   /* O waits 180 s for every session's word, then closes */
    if (!hup_seen) {
        kill_and_wait(t, &st, 60);
        tell_text(to_o, "X no SIGHUP in 400 s");
        quit_child();
    }
    double t_hup = hup_at;
    int ge, own, oe, ge2, own2, oe2, kge = 0, kown = -2, koe = 0;
    int g = group_signal(t, SIGHUP, &ge, &own, &oe);
    int g2 = group_signal(t, SIGCONT, &ge2, &own2, &oe2);
    double t_fwd = now();
    double cap = KINDS[kind].mem >= ((uint64_t)1 << 30) ? 30.0 : 5.0, t_exit = -1, t_reap = -1, t_kill = -1;
    int kg = 0, early = 0, no_exit = 0, wait_err = 0;
    if (!at_once) {
        while (now() - t_fwd < cap) {                /* until T's exit has begun */
            errno = 0;
            if (kill(-t, 0) != 0 && errno == EPERM) {
                t_exit = now();
                break;
            }
            pid_t w = waitpid(t, &st, WNOHANG);
            if (w == t) {
                t_reap = now();
                early = 1;
                break;
            }
            if (w < 0 && errno != EINTR) {
                wait_err = errno;
                break;
            }
            nap(1);
        }
        no_exit = !early && !wait_err && t_exit < 0;
    }
    if (!early && !wait_err) {
        kg = group_signal(t, SIGKILL, &kge, &kown, &koe);
        t_kill = now();
        while (now() - t_kill < cap) {
            if (t_exit < 0) {
                errno = 0;
                if (kill(-t, 0) != 0 && errno == EPERM) t_exit = now();
            }
            pid_t w = waitpid(t, &st, WNOHANG);
            if (w == t) {
                t_reap = now();
                break;
            }
            if (w < 0 && errno != EINTR) {
                wait_err = errno;
                break;
            }
            nap(1);
        }
    }
    int stalled = 0;
    if (t_reap < 0 && !wait_err) stalled = kill_and_wait(t, &st, 60) != 1;
    add("T made", "%s", made);
    if (!ok) add("T's set-up", "fell short of the table: not to be counted");
    add("the kill's moment", "%s", at_once ? "at once after the forward" : "at the group's first EPERM");
    add("the forward", "SIGHUP: %s, then SIGCONT: %s", answer_words(g, ge, own, oe), answer_words(g2, ge2, own2, oe2));
    if (early) add("the kill", "not sent: T was reaped before its group answered EPERM");
    else if (t_kill < 0) add("the kill", "not sent: waitpid %s", ename(wait_err));
    else
        add("the kill", "%s%s%s", answer_words(kg, kge, kown, koe), kg ? ", so the anchor would wait in its grace" : ", issued",
            no_exit ? " (the group had not answered EPERM within the cap)" : "");
    add("SIGHUP to the forward's end", "%.4f s", t_fwd - t_hup);
    if (t_kill >= 0) add("the forward's end to the kill", "%.4f s", t_kill - t_fwd);
    if (t_exit >= 0) add("the forward's end to the group's first EPERM", "%.4f s", t_exit - t_fwd);
    if (t_reap >= 0) {
        if (t_kill >= 0) add("the kill to the reap", "%.4f s", t_reap - t_kill);
        if (t_exit >= 0) add("the group's first EPERM to the reap", "%.4f s", t_reap - t_exit);
        add("SIGHUP to the reap", "%.4f s", t_reap - t_hup);
    } else if (wait_err)
        add("waitpid", "%s", ename(wait_err));
    else
        add("the reap", "not within %.0f s of the kill, SIGKILL then%s", cap, stalled ? ", and not reaped within 60 s more" : "");
    add("T's wait status", "%s", status_words(st));
    char out[17000];
    snprintf(out, sizeof out, "T %.6f %.6f %.6f : %s", t_hup, t_reap, t_exit, line);
    tell_text(to_o, out);
    quit_child();
}

static int most_at_once(const double *from, const double *to, int n)    /* the most intervals holding one of their starts */
{
    int most = 0;
    for (int i = 0; i < n; i++) {
        int c = 0;
        for (int j = 0; j < n; j++)
            if (from[j] <= from[i] && from[i] < to[j]) c++;
        if (c > most) most = c;
    }
    return most;
}

static void case_close_many(int run, int which, int loaded, int at_once)
{
    char name[80];
    snprintf(name, sizeof name, "close-many-%s%s%s", MANY[which].name, at_once ? "-at-once" : "", loaded ? "-cpu" : "");
    int kind = MANY[which].kind, n = MANY[which].n;
    uint64_t room = mem_total * 4 / 10;
    if (n == 0) {
        uint64_t k = room / KINDS[kind].mem;
        n = k > 10 ? 10 : (int)k;
        if (n <= 2) {
            printf("%s%s run %d: not run here: the most 1 GiB targets within 40%% of this machine's memory is %d, as in close-many-1g-random-2\n", name,
                   root ? "-root" : "", run, n);
            fflush(stdout);
            return;
        }
    }
    if (KINDS[kind].mem * (uint64_t)n > room) {
        printf("%s%s run %d: not run here: %d of %llu MiB is more than 40%% of this machine's memory (%llu MiB)\n", name, root ? "-root" : "", run, n,
               (unsigned long long)(KINDS[kind].mem >> 20), (unsigned long long)(mem_total >> 20));
        fflush(stdout);
        return;
    }
    pid_t spin[256];
    int nspin = 0;
    if (loaded) {
        nspin = start_load(spin, 256);
        add("the load", "%d processes that never sleep, on %d logical CPUs", nspin, logical_cpus());
        nap(300);
    } else
        add("the load", "none");
    add("sessions", "%d", n);
    add("the kill's moment", "%s", at_once ? "at once after the forward" : "at the group's first EPERM");
    add("at the start", "%s", machine_words());
    int m[64], to_o[64], made = 0, rowed[64];
    pid_t l[64];
    struct known tk[64];
    double closed_at[64];
    for (int i = 0; i < n; i++) {
        int s = -1, p[2];
        dev_t sl;
        m[i] = -1;
        if (open_pair(&m[i], &s, &sl) != 0) {
            add("the pty", "%s, after %d", ename(errno), i);
            if (m[i] >= 0) close(m[i]);
            if (s >= 0) close(s);
            m[i] = -1;
            break;
        }
        if (pipe(p) != 0) {
            add("a pipe", "%s, after %d", ename(errno), i);
            close(m[i]);
            close(s);
            m[i] = -1;
            break;
        }
        fflush(stdout);
        pid_t c = fork();
        if (c == 0) {                                /* no master of O's may stay open in an L, or its close would not hang up */
            for (int j = 0; j <= i; j++) close(m[j]);
            for (int j = 0; j < i; j++) close(to_o[j]);
            close(p[0]);
            close_leader(s, kind, at_once, p[1]);
        }
        close(s);
        close(p[1]);
        if (c < 0) {
            add("fork of L", "%s, after %d", ename(errno), i);
            close(m[i]);
            close(p[0]);
            m[i] = -1;
            break;
        }
        l[made] = c;
        to_o[made] = p[0];
        tk[made].pid = 0;
        rowed[made] = 0;
        made++;
    }
    int ready = 0;
    double ready_end = now() + 180;                  /* one deadline for all: a slow L does not spend the others' wait */
    for (int i = 0; i < made; i++) {
        char w[200];
        int left = (int)((ready_end - now()) * 1000);
        if (hear_text(to_o[i], left > 1 ? left : 1, w, sizeof w) == 0 && w[0] == 'R') {
            tk[i] = know(atoi(w + 2));
            ready++;
        } else {
            printf("%s%s run %d target %d: L: %s\n", name, root ? "-root" : "", run, i + 1, w[0] ? w : "no word within 180 s of the first L's start");
            fflush(stdout);
        }
    }
    add("sessions ready", "%d of %d", ready, n);
    nap(20);
    double c0 = now();
    for (int i = 0; i < made; i++) {
        closed_at[i] = now();
        close(m[i]);
        m[i] = -1;
    }
    add("O's closes of the masters took", "%.4f s", now() - c0);
    double hfrom[64], hto[64], efrom[64], eto[64];
    int hrows = 0, erows = 0, unreaped = 0, missing = 0;
    for (int i = 0; i < made; i++) {
        char row[17000];
        if (hear_text(to_o[i], 120000, row, sizeof row) != 0) {
            missing++;
            printf("%s%s run %d target %d: L: no row in 120 s%s%s\n", name, root ? "-root" : "", run, i + 1, row[0] ? ", only: " : "", row);
            fflush(stdout);
            continue;
        }
        if (row[0] == 'T') {
            double th = -1, tr = -1, tx = -1;
            char *colon = strstr(row, " : ");
            sscanf(row, "T %lf %lf %lf", &th, &tr, &tx);
            rowed[i] = 1;
            printf("%s%s run %d target %d: O's close to the SIGHUP: %.4f s; %s\n", name, root ? "-root" : "", run, i + 1, th - closed_at[i],
                   colon ? colon + 3 : row);
            fflush(stdout);
            if (tr > 0) {
                hfrom[hrows] = th;
                hto[hrows] = tr;
                hrows++;
                if (tx > 0) {
                    efrom[erows] = tx;
                    eto[erows] = tr;
                    erows++;
                }
            } else
                unreaped++;
        } else {
            printf("%s%s run %d target %d: L: %s\n", name, root ? "-root" : "", run, i + 1, row[0] == 'X' ? row + 2 : row);
            fflush(stdout);
        }
    }
    add("the most sessions at once between their SIGHUP and their reap", "%d of %d", most_at_once(hfrom, hto, hrows), hrows);
    add("the most exits in progress at once, from the group's first EPERM to the reap", "%d of %d", most_at_once(efrom, eto, erows), erows);
    add("targets not reaped within the cap", "%d", unreaped);
    add("sessions with no row from L", "%d", missing);
    for (int i = 0; i < made; i++) {
        if (!rowed[i]) kill_known(tk[i]);            /* a T its L did not account for */
        reap_l(l[i]);
        close(to_o[i]);
    }
    if (nspin) stop_load(spin, nspin);
    add("at the end", "%s", machine_words());
    emit(name, run);
}

/* ---------------------------------------------------------------- set c: a hangup the anchor cannot forward */

#define DENY_CHILDREN "(version 1)(allow default)(deny signal (target children))"

static const char *const HANGUPS[] = {"plain", "mem-1g-random", "threads-512", "writer", "bash", "zsh", "stopped"};
enum { NHANGUPS = 7 };

/* T of the hangup cases, the slave on 0, 1 and 2, its time stamp to stp, its word ("SECONDS OK WHAT") to ready. */
static void hangup_target(int which, int ready, int stp, const char *dir)
{
    signal(SIGPIPE, SIG_DFL);
    char made[256] = "nothing", word[400], fg[64] = "";
    double f0 = now();                               /* in the foreground first: a read in the background would stop T (SIGTTIN) */
    while (tcgetpgrp(0) != getpgrp() && now() - f0 < 5) nap(1);
    if (tcgetpgrp(0) != getpgrp()) snprintf(fg, sizeof fg, ", not in the foreground after 5 s");
    int fell = 0;
    if (which == 1) fell = set_up(T_MEM1G, made, sizeof made);
    else if (which == 2) fell = set_up(T_THREADS, made, sizeof made);
    if (which == 4 || which == 5) {                  /* a shell, with nothing of this machine's read at its start */
        char hist[PATH_MAX];
        snprintf(hist, sizeof hist, "%s/history-%d", dir, (int)getpid());
        FILE *h = fopen(hist, "w");                  /* 10,000 lines it reads at its start and saves at the hangup */
        int seeded = h != NULL;
        if (h) {
            for (int i = 1; i <= 10000; i++) fprintf(h, "echo seeded history line %d\n", i);
            if (fclose(h) != 0) seeded = 0;
        }
        setenv("HOME", dir, 1);
        setenv("ZDOTDIR", dir, 1);
        setenv("TERM", "dumb", 1);
        setenv("HISTFILE", hist, 1);
        setenv("HISTSIZE", "10000", 1);
        setenv("HISTFILESIZE", "10000", 1);
        setenv("SAVEHIST", "10000", 1);
        unsetenv("BASH_ENV");
        unsetenv("ENV");
        unsetenv("PROMPT_COMMAND");
        snprintf(word, sizeof word, "0 %d %s, its history file seeded with 10,000 lines%s%s", seeded,
                 which == 4 ? "/bin/bash --norc --noprofile -i" : "/bin/zsh -f -i", seeded ? "" : " (that failed)", fg);
        tell_text(ready, word);
        close(ready);
        close(stp);
        if (which == 4) execl("/bin/bash", "bash", "--norc", "--noprofile", "-i", (char *)NULL);
        else execl("/bin/zsh", "zsh", "-f", "-i", (char *)NULL);
        _exit(127);
    }
    char sb[200];
    if (which == 3) {                                /* the writer: fills the slave's queue, then blocks in a write */
        char b[1024];
        memset(b, 'w', sizeof b);
        int fl = fcntl(1, F_GETFL);
        fcntl(1, F_SETFL, fl | O_NONBLOCK);
        long total = 0;
        for (;;) {
            ssize_t w = write(1, b, sizeof b);
            if (w > 0) total += w;
            else break;
        }
        fcntl(1, F_SETFL, fl);
        snprintf(word, sizeof word, "0 1 %ld bytes queued on the slave, then a write of 1 byte that waits%s", total, fg);
        tell_text(ready, word);
        close(ready);
        errno = 0;
        ssize_t w = write(1, b, 1);
        int e = w < 0 ? errno : 0;
        double ts = now();
        errno = 0;
        ssize_t w2 = write(1, b, 1);
        int e2 = w2 < 0 ? errno : 0;
        snprintf(sb, sizeof sb, "S %.6f the waiting write returned %zd%s%s, the next %zd%s%s", ts, w, e ? " " : "", e ? ename(e) : "", w2,
                 e2 ? " " : "", e2 ? ename(e2) : "");
        tell_text(stp, sb);
        _exit(0);
    }
    if (which == 6) snprintf(made, sizeof made, "nothing, then a stop of its own (SIGSTOP)");
    snprintf(word, sizeof word, "0 %d %s, then a read of the slave%s", !fell, made, fg);
    tell_text(ready, word);
    close(ready);
    if (which == 6) raise(SIGSTOP);
    char c;
    for (;;) {
        ssize_t r = read(0, &c, 1);
        if (r > 0) continue;
        int e = errno;
        if (r < 0 && e == EINTR) continue;
        snprintf(sb, sizeof sb, "S %.6f the read %s", now(), r == 0 ? "end of file" : ename(e));
        tell_text(stp, sb);
        _exit(0);
    }
}

static void note_own(int own, int oe, double at, double *foe, double *loe, double *f0)
{
    if (own == 0 && *f0 < 0) *f0 = at;
    if (own != -2 && own != 0 && oe == EPERM) {
        if (*foe < 0) *foe = at;
        *loe = at;
    }
}

/* L of a hangup case, exec'd by O, under sandbox-exec or not: the slave on 3, O's pipe on 4, T's stamp pipe on 5. L
 * names T to O ("P pid") as soon as it has forked it, so that O, outside any sandbox, can end T on every path. */
static int hangup_leader(int which, const char *dir)
{
    int s = 3, to_o = 4, stp = 5;
    line[0] = 0;
    setsid();
    if (ioctl(s, TIOCSCTTY, 0) != 0) {
        char b[64];
        snprintf(b, sizeof b, "X TIOCSCTTY %s", ename(errno));
        tell_text(to_o, b);
        return 0;
    }
    signal(SIGTTOU, SIG_IGN);
    catch_hup();
    int tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    int rp[2];
    if (pipe(rp) != 0) {
        tell_text(to_o, "X a pipe");
        return 0;
    }
    pid_t t = fork();
    if (t == 0) {
        close(rp[0]);
        close(to_o);
        if (tty >= 0) close(tty);
        setpgid(0, 0);
        dup2(s, 0);
        dup2(s, 1);
        dup2(s, 2);
        close(s);
        signal(SIGHUP, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
        hangup_target(which, rp[1], stp, dir);
    }
    int fe = errno;
    close(rp[1]);
    close(stp);
    char b[200];
    if (t < 0) {
        snprintf(b, sizeof b, "X fork of T: %s", ename(fe));
        tell_text(to_o, b);
        return 0;
    }
    snprintf(b, sizeof b, "P %d", (int)t);
    tell_text(to_o, b);
    setpgid(t, t);
    tcsetpgrp(s, t);
    char word[400];
    if (hear_text(rp[0], 120000, word, sizeof word) != 0) {
        kill(t, SIGKILL);                            /* refused under the sandbox: O ends T then */
        tell_text(to_o, "X T's set-up gave no word in 120 s");
        return 0;
    }
    close(rp[0]);
    int st = 0;
    if (which == 6) {                                /* T stops itself: R only once it has */
        double s0 = now();
        int stopped = 0;
        while (now() - s0 < 5) {
            pid_t w = waitpid(t, &st, WNOHANG | WUNTRACED);
            if (w == t && WIFSTOPPED(st)) {
                stopped = 1;
                break;
            }
            if (w == t || (w < 0 && errno != EINTR)) break;
            nap(1);
        }
        if (!stopped) {
            kill(t, SIGKILL);
            tell_text(to_o, "X T did not stop within 5 s");
            return 0;
        }
    }
    snprintf(b, sizeof b, "R %d", (int)t);
    tell_text(to_o, b);
    double w0 = now();
    while (!hup_seen && now() - w0 < 120) nap(1);
    if (!hup_seen) {
        kill(t, SIGKILL);
        tell_text(to_o, "X no SIGHUP in 120 s");
        return 0;
    }
    double t_hup = hup_at, foe = -1, loe = -1, f0 = -1;
    int ge, own, oe, ge2, own2, oe2;
    int g = group_signal(t, SIGHUP, &ge, &own, &oe);
    note_own(own, oe, now(), &foe, &loe, &f0);
    int g2 = group_signal(t, SIGCONT, &ge2, &own2, &oe2);
    double t_fwd = now();
    note_own(own2, oe2, t_fwd, &foe, &loe, &f0);
    int unsendable = g != 0 && ge == EPERM && own != 0 && oe == EPERM;     /* the anchor's unsendable hangup: the SIGHUP's answer alone */
    double cap = which == 1 ? 30.0 : which == 6 ? 2.0 : 10.0, t_reap = -1, t200 = -1;
    int turns = 0, told_cap = 0, wait_err = 0;
    for (;;) {
        pid_t w = waitpid(t, &st, WNOHANG);
        if (w == t) {
            t_reap = now();
            break;
        }
        if (w < 0 && errno != EINTR) {
            wait_err = errno;
            break;
        }
        errno = 0;
        int o = kill(t, 0);
        int oerr = errno;
        double tn = now();
        note_own(o, oerr, tn, &foe, &loe, &f0);
        if (unsendable) {                            /* the anchor's turn: poll(NULL, 0, 1), then waitpid again */
            poll(NULL, 0, 1);
            if (++turns == 200) t200 = now();
        } else
            nap(1);
        if (!told_cap && tn - t_hup > cap) {
            tell_text(to_o, "C");
            told_cap = 1;
        }
        if (told_cap && tn - t_hup > cap + 10) break;
    }
    double secs;
    int ok;
    const char *made = word_made(word, &secs, &ok);
    add("T made", "%s", made);
    if (!ok) add("T's set-up", "fell short: not to be counted");
    add("the forward", "SIGHUP: %s, then SIGCONT: %s", answer_words(g, ge, own, oe), answer_words(g2, ge2, own2, oe2));
    add("to the anchor", "%s", unsendable ? "the hangup cannot be sent: it turns until the reap, 200 turns at most, then reports a refusal"
                                          : "the hangup went, or the target is ending: it waits for the reap");
    add("SIGHUP to the forward's end", "%.4f s", t_fwd - t_hup);
    if (unsendable) add("this loop's turns to the reap, each with a look at T", "%d", turns);
    if (wait_err) add("waitpid", "%s", ename(wait_err));
    else if (t_reap < 0) add("the reap", "none within %.0f s of the SIGHUP, O's SIGKILL at %.0f s included", cap + 10, cap);
    add("T's wait status", "%s", t_reap >= 0 ? status_words(st) : "not reaped");
    char out[17000];
    snprintf(out, sizeof out, "H %.6f %.6f %.6f %.6f %.6f %.6f %.6f : %s", t_hup, t_reap, t200, foe, loe, f0, t_fwd, line);
    tell_text(to_o, out);
    return 0;
}

/* O's fork and exec of an L with fds 3, 4 and 5, under sandbox-exec or not. The three are copied above 9 first, so
 * that no copy lands on a number another is moved to. */
static pid_t exec_leader(int s, int to_o, int stp, int sandboxed, const char *mode, const char *arg1, const char *arg2)
{
    fflush(stdout);
    pid_t x = fork();
    if (x != 0) return x;
    int fs = fcntl(s, F_DUPFD, 10), fo = fcntl(to_o, F_DUPFD, 10), ft = stp >= 0 ? fcntl(stp, F_DUPFD, 10) : -1;
    if (fs < 0 || fo < 0 || (stp >= 0 && ft < 0)) _exit(126);
    if (dup2(fs, 3) != 3 || dup2(fo, 4) != 4 || (ft >= 0 && dup2(ft, 5) != 5)) _exit(126);
    if (ft < 0) close(5);
    int top = getdtablesize();
    for (int fd = 6; fd < top; fd++) close(fd);
    int nul = open("/dev/null", O_RDONLY);
    if (nul < 0) _exit(126);
    if (nul != 0) {
        if (dup2(nul, 0) != 0) _exit(126);
        close(nul);
    }
    if (sandboxed) execl("/usr/bin/sandbox-exec", "sandbox-exec", "-p", DENY_CHILDREN, self_abs, mode, arg1, arg2, (char *)NULL);
    else execl(self_abs, self_abs, mode, arg1, arg2, (char *)NULL);
    _exit(127);
}

static double field(const char *row, int k)          /* the k-th number after the row's letter */
{
    const char *p = row + 1;
    double v = -1;
    for (int i = 0; i <= k; i++) {
        char *end;
        v = strtod(p, &end);
        if (end == p) return -1;
        p = end;
    }
    return v;
}

/* Reads what the master has until it has been quiet for quiet_ms after something came, max_ms at most: the bytes. */
static int drain_quiet(int fd, int quiet_ms, int max_ms)
{
    char b[4096];
    int total = 0;
    double end = now() + max_ms / 1000.0, last = -1;
    for (;;) {
        double tn = now();
        if (tn >= end || (last > 0 && (tn - last) * 1000 >= quiet_ms)) break;
        struct pollfd pf = {fd, POLLIN, 0};
        if (poll(&pf, 1, 10) > 0) {
            ssize_t n = read(fd, b, sizeof b);
            if (n > 0) {
                total += (int)n;
                last = now();
            } else if (n == 0 || (errno != EAGAIN && errno != EINTR))
                break;
        }
    }
    return total;
}

static const char *history_words(const char *path)  /* its lines and its last line */
{
    static char b[200];
    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(b, sizeof b, "%s", ename(errno));
        return b;
    }
    char l[256], lastl[256] = "";
    int n = 0;
    while (fgets(l, sizeof l, f)) {
        n++;
        snprintf(lastl, sizeof lastl, "%s", l);
    }
    fclose(f);
    lastl[strcspn(lastl, "\n")] = 0;
    int semi = 0;
    for (char *c = lastl; *c; c++)
        if (*c == ';') *c = ',', semi = 1;          /* "; " would end the item */
    snprintf(b, sizeof b, "%d lines, the last \"%.60s\"%s", n, lastl, semi ? " (its semicolons shown as commas)" : "");
    return b;
}

static void case_hangup(int run, int which, int sandboxed)
{
    char name[64];
    snprintf(name, sizeof name, "hangup-%s%s", HANGUPS[which], sandboxed ? "-sandboxed" : "");
    if (which == 1 && KINDS[T_MEM1G].mem * 10 > mem_total * 4) {
        printf("%s%s run %d: not run here: 1024 MiB is more than 40%% of this machine's memory\n", name, root ? "-root" : "", run);
        fflush(stdout);
        return;
    }
    char dir[] = "/tmp/anchor_grace.XXXXXX";
    if (!mkdtemp(dir)) {
        add("mkdtemp", "%s", ename(errno));
        emit(name, run);
        return;
    }
    int shell = which == 4 || which == 5;
    add("the sandbox", "%s", sandboxed ? "sandbox-exec -p \"" DENY_CHILDREN "\"" : "none");
    add("targets", "%d", 10);
    add("at the start", "%s", machine_words());
    static char summary[sizeof line];                /* the case's own line, kept while each target's is made */
    snprintf(summary, sizeof summary, "%s", line);
    line[0] = 0;
    int unreaped = 0;
    char whicharg[8];
    snprintf(whicharg, sizeof whicharg, "%d", which);
    for (int k = 1; k <= 10; k++) {
        int m = -1, s = -1, to_o[2] = {-1, -1}, stp[2] = {-1, -1};
        dev_t sl;
        if (open_pair(&m, &s, &sl) != 0 || pipe(to_o) != 0 || pipe(stp) != 0) {
            int e = errno;
            int fds[6] = {m, s, to_o[0], to_o[1], stp[0], stp[1]};
            for (int i = 0; i < 6; i++)
                if (fds[i] >= 0) close(fds[i]);
            printf("%s%s run %d target %d: the pty or a pipe: %s\n", name, root ? "-root" : "", run, k, ename(e));
            fflush(stdout);
            break;
        }
        pid_t x = exec_leader(s, to_o[1], stp[1], sandboxed, "--hangup-leader", whicharg, dir);
        int xe = errno;
        close(s);
        close(to_o[1]);
        close(stp[1]);
        if (x < 0) {
            printf("%s%s run %d target %d: fork of L: %s\n", name, root ? "-root" : "", run, k, ename(xe));
            fflush(stdout);
            close(m);
            close(to_o[0]);
            close(stp[0]);
            break;
        }
        char w[17000] = "";
        struct known tk = {0, 0, 0};
        pid_t tp = 0;
        double ready_end = now() + 150;
        for (;;) {
            int left = (int)((ready_end - now()) * 1000);
            if (left <= 0 || hear_text(to_o[0], left, w, sizeof w) != 0) break;
            if (w[0] == 'P') {
                tk = know(atoi(w + 2));
                continue;
            }
            if (w[0] == 'R') tp = atoi(w + 2);
            break;
        }
        if (tp <= 0) {
            printf("%s%s run %d target %d: L: %s\n", name, root ? "-root" : "", run, k, w[0] ? (w[0] == 'X' ? w + 2 : w) : "no word in 150 s");
            fflush(stdout);
            close(m);
            kill_known(tk);
            reap_l(x);
            close(to_o[0]);
            close(stp[0]);
            continue;
        }
        char typed[200] = "";
        if (shell) {                                 /* at its prompt, with one command of this session in its history */
            int b1 = drain_quiet(m, 150, 10000);
            /* zsh saves its history at its exit only with the option RCS, which -f unsets (zexit); setting it now
             * reads no file of the machine's, as -f's start did not */
            const char *cmd = which == 5 ? "setopt rcs; echo hangup-test\n" : "echo hangup-test\n";
            ssize_t wr = write(m, cmd, strlen(cmd));
            int b2 = drain_quiet(m, 150, 5000);
            snprintf(typed, sizeof typed, "%d bytes until its prompt was quiet, then %s typed (%zd bytes) and %d bytes back", b1,
                     which == 5 ? "\"setopt rcs\" and \"echo hangup-test\" on one line" : "\"echo hangup-test\"", wr, b2);
        }
        nap(20);
        double tc = now();
        close(m);
        int got = 0;
        for (;;) {
            if (hear_text(to_o[0], 60000, w, sizeof w) != 0) break;
            if (w[0] == 'C') {                       /* L's cap: O, outside any sandbox, ends T */
                kill_known(tk);
                continue;
            }
            got = 1;
            break;
        }
        char sb[200] = "";
        hear_text(stp[0], 1000, sb, sizeof sb);
        if (got && w[0] == 'H') {
            double th = field(w, 0), tr = field(w, 1), t200 = field(w, 2), foe = field(w, 3), loe = field(w, 4), f0 = field(w, 5), tfwd = field(w, 6);
            char *colon = strstr(w, " : ");
            add("O's close to the SIGHUP", "%.4f s", th - tc);
            if (typed[0]) add("the shell", "%s", typed);
            double ts = -1;
            if (sb[0] == 'S') {
                ts = atof(sb + 2);
                char *what = strchr(sb + 2, ' ');
                add("O's close to T's return", "%.4f s (%s)", ts - tc, what ? what + 1 : "");
            } else
                add("T's return", "%s", shell ? "not stamped (a shell)" : "not stamped");
            if (foe > 0) add("T's own EPERM", "from %.4f s to %.4f s after the SIGHUP", foe - th, loe - th);
            else add("T's own EPERM", "none");
            if (ts > 0 && foe > 0) {
                if (loe >= ts) add("T's own EPERM after its return", "until %.4f s after it", loe - ts);
                else add("T's own EPERM after its return", "none, its last %.4f s before it", ts - loe);
            }
            if (f0 > 0) add("T's first own answer of 0", "%.4f s after the SIGHUP", f0 - th);
            if (tr > 0) add("O's close to the reap", "%.4f s", tr - tc);
            else unreaped++;
            if (t200 > 0) add("this loop's 200 turns, each with a look at T, took", "%.4f s from the forward's end", t200 - tfwd);
            if (shell) {
                char hist[PATH_MAX];
                snprintf(hist, sizeof hist, "%s/history-%d", dir, (int)tp);
                add("the history file afterwards", "%s", history_words(hist));
            }
            printf("%s%s run %d target %d: %s; %s\n", name, root ? "-root" : "", run, k, line, colon ? colon + 3 : "");
            line[0] = 0;
        } else {
            printf("%s%s run %d target %d: L: %s\n", name, root ? "-root" : "", run, k, got ? (w[0] == 'X' ? w + 2 : w) : "no row in 60 s");
            unreaped++;
        }
        fflush(stdout);
        kill_known(tk);                              /* where L did not reap T: its start time stops a reused number */
        reap_l(x);
        kill_known(tk);
        close(to_o[0]);
        close(stp[0]);
    }
    snprintf(line, sizeof line, "%s", summary);
    add("targets not reaped", "%d", unreaped);
    add("at the end", "%s", machine_words());
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char path[PATH_MAX];
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            unlink(path);
        }
        closedir(d);
    }
    rmdir(dir);
    emit(name, run);
}

/* ---------------------------------------------------------------- set c: the anchor's 200 turns, timed */

static int turns_leader(void)                        /* exec'd by O, under sandbox-exec or not; O's pipe on 4 */
{
    int to_o = 4;
    pid_t parent = getpid();
    pid_t t = fork();
    if (t == 0) {                                    /* a living child, which ends with L if O never could end it */
        close(to_o);
        for (;;) {
            if (getppid() != parent) _exit(0);
            nap(100);
        }
    }
    char b[200];
    if (t < 0) {
        snprintf(b, sizeof b, "X fork of T: %s", ename(errno));
        tell_text(to_o, b);
        return 0;
    }
    errno = 0;
    int o = kill(t, 0);
    int oe = o ? errno : 0;
    snprintf(b, sizeof b, "R %d L's null signal to T, its child: %s", (int)t, rc_e(o, oe));
    tell_text(to_o, b);
    for (int k = 1; k <= 10; k++) {
        double t0 = now(), last = t0, longest = 0;
        for (int i = 0; i < 200; i++) {
            waitpid(t, NULL, WNOHANG);
            poll(NULL, 0, 1);
            double n = now();
            if (n - last > longest) longest = n - last;
            last = n;
        }
        snprintf(b, sizeof b, "T %d: 200 turns took: %.4f s; the longest turn: %.4f s", k, last - t0, longest);
        tell_text(to_o, b);
    }
    tell_text(to_o, "E");
    double w0 = now();
    while (waitpid(t, NULL, WNOHANG) != t && now() - w0 < 10) nap(10);
    return 0;
}

static void case_turns(int run, int sandboxed, int loaded)
{
    char name[64];
    snprintf(name, sizeof name, "turns-200%s%s", sandboxed ? "-sandboxed" : "", loaded ? "-cpu" : "");
    pid_t spin[256];
    int nspin = 0;
    if (loaded) {
        nspin = start_load(spin, 256);
        add("the load", "%d processes that never sleep, on %d logical CPUs", nspin, logical_cpus());
        nap(300);
    } else
        add("the load", "none");
    add("the sandbox", "%s", sandboxed ? "sandbox-exec -p \"" DENY_CHILDREN "\"" : "none");
    int to_o[2];
    if (pipe(to_o) != 0) {
        add("a pipe", "%s", ename(errno));
        if (nspin) stop_load(spin, nspin);
        emit(name, run);
        return;
    }
    int nul = open("/dev/null", O_RDWR);
    pid_t x = nul >= 0 ? exec_leader(nul, to_o[1], -1, sandboxed, "--turns-leader", "-", "-") : -1;
    int xe = errno;
    if (nul >= 0) close(nul);
    close(to_o[1]);
    char w[400] = "";
    struct known tk = {0, 0, 0};
    if (x < 0) add("L", "%s: %s", nul < 0 ? "/dev/null" : "fork", ename(xe));
    else if (hear_text(to_o[0], 30000, w, sizeof w) == 0 && w[0] == 'R') {
        tk = know(atoi(w + 2));
        char *rest = strchr(w + 2, ' ');
        add("L", "%s", rest ? rest + 1 : "");
        for (;;) {
            if (hear_text(to_o[0], 60000, w, sizeof w) != 0 || w[0] == 'E') break;
            char *colon = strchr(w, ':');
            printf("%s%s run %d target %d:%s\n", name, root ? "-root" : "", run, atoi(w + 2), colon ? colon + 1 : w);
            fflush(stdout);
        }
    } else
        add("L", "%s", w[0] ? (w[0] == 'X' ? w + 2 : w) : "no word in 30 s");
    kill_known(tk);
    if (x > 0) reap_l(x);
    kill_known(tk);
    close(to_o[0]);
    if (nspin) stop_load(spin, nspin);
    emit(name, run);
}

/* ---------------------------------------------------------------- set d: what a look at T reads, by who refuses L */

enum { R_NONE, R_CHILDREN, R_NUMBER, R_OTHERS, R_ROOTOWNED, R_OTHERUSER, NREFUSALS };

static const struct refusal {
    const char *name;
    const char *profile;                             /* L's sandbox-exec profile, or NULL */
    const char *words;
} REFUSALS[NREFUSALS] = {
    {"none", NULL, "nobody: L is in no sandbox and T has L's ids"},
    {"children", "(version 1)(allow default)(deny signal (target children))", NULL},
    {"number", "(version 1)(allow default)(deny signal (require-all (target children) (signal-number 1)))", NULL},
    {"others", "(version 1)(allow default)(deny signal (target others))", NULL},
    {"rootowned", NULL, "T's ids: T keeps root's, and L, its parent, takes the user's after the fork"},
    {"otheruser", NULL, "T's ids: T takes nobody's, and L, its parent, takes the user's after the fork"},
};

enum { G_IDLE, G_STOPPED, G_EXEC, G_EXIT, G_CRASH, G_KILLED, G_HANGUP, NTRIGGERS };

static const struct trigger {
    const char *name;
    const char *words;
} TRIGGERS[NTRIGGERS] = {
    {"idle", "none, T waits in a read of a pipe, and L looks for 0.3 s"},
    {"stopped", "none, T has stopped itself (SIGSTOP), and L looks for 0.3 s"},
    {"exec", "none, T execs this program again and again for 0.6 s, and L looks for 0.3 s of it without a pause"},
    {"exit", "L's byte to T, which then calls _exit(0)"},
    {"crash", "L's byte to T, which then calls abort()"},
    {"killed", "L's word to O, which then sends T SIGKILL"},
    {"hangup", "L's word to O, which then closes the master, and T, in a read of the slave, calls _exit(0) when the read returns"},
};

/* One look: six answers in one number. From the low byte up: waitid(P_PID, T, WEXITED | WNOHANG | WNOWAIT) (0 nothing,
 * 1 T's end, 2 a stop, 3 another report, 100 + errno); the group's answer to the signal (0 or errno); getpgid(T) (0 its
 * own group, 1 another, 100 + errno); T's own answer to the signal (0 or errno); T's short record asked without zombies,
 * and asked with them (0 running, 1 stopped, 2 in its exit, 3 a zombie, 100 + errno). */
static int record_code(pid_t t, int zombies)
{
    struct proc_bsdshortinfo sb;
    errno = 0;
    if (proc_pidinfo(t, PROC_PIDT_SHORTBSDINFO, (uint64_t)zombies, &sb, (int)sizeof sb) != (int)sizeof sb) return 100 + errno;
    if (sb.pbsi_status == SZOMB) return 3;
    if (sb.pbsi_flags & PROC_FLAG_INEXIT) return 2;
    if (sb.pbsi_status == SSTOP) return 1;
    return 0;
}

static uint64_t look_once(pid_t t, int sig)
{
    siginfo_t info;
    memset(&info, 0, sizeof info);
    errno = 0;
    int w = waitid(P_PID, (id_t)t, &info, WEXITED | WNOHANG | WNOWAIT);
    int wc = w != 0 ? 100 + errno
             : info.si_pid != t ? 0
             : info.si_code == CLD_EXITED || info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED ? 1
             : info.si_code == CLD_STOPPED ? 2 : 3;
    errno = 0;
    int g = kill(-t, sig);
    int gc = g ? errno : 0;
    errno = 0;
    pid_t pg = getpgid(t);
    int pc = pg < 0 ? 100 + errno : pg == t ? 0 : 1;
    errno = 0;
    int o = kill(t, sig);
    int oc = o ? errno : 0;
    int r0 = record_code(t, 0), r1 = record_code(t, 1);
    return (uint64_t)(wc & 255) | (uint64_t)(gc & 255) << 8 | (uint64_t)(pc & 255) << 16 | (uint64_t)(oc & 255) << 24 | (uint64_t)(r0 & 255) << 32 |
           (uint64_t)(r1 & 255) << 40;
}

static const char *look_words(uint64_t key)
{
    static char b[4][160];
    static int next;
    static const char *const rec[] = {"running", "stopped", "exit", "zombie"};
    char *o = b[next++ % 4];
    int wc = (int)(key & 255), gc = (int)(key >> 8 & 255), pc = (int)(key >> 16 & 255), oc = (int)(key >> 24 & 255), r0 = (int)(key >> 32 & 255),
        r1 = (int)(key >> 40 & 255);
    snprintf(o, sizeof b[0], "g=%s o=%s pg=%s r=%s/%s w=%s", gc ? ename(gc) : "ok", oc ? ename(oc) : "ok",
             pc == 0 ? "own" : pc == 1 ? "another" : ename(pc - 100), r0 < 4 ? rec[r0] : ename(r0 - 100), r1 < 4 ? rec[r1] : ename(r1 - 100),
             wc == 0 ? "no" : wc == 1 ? "ended" : wc == 2 ? "stopped" : wc == 3 ? "other" : ename(wc - 100));
    return o;
}

/* The looks of one target: each stretch of looks that read alike (the first LOOK_SEGS of them), and every different
 * reading with its count and its first and last times. */
struct look_seg {
    uint64_t key;
    double first, last;
    long n;
};
enum { LOOK_SEGS = 48, LOOK_KEYS = 24 };
struct look_log {
    struct look_seg seg[LOOK_SEGS];
    int nseg;
    long more;                                       /* changes of reading after the last stretch kept */
    struct look_seg key[LOOK_KEYS];
    int nkey;
    long other;                                      /* looks whose reading had no place among the LOOK_KEYS */
    long looks;
    uint64_t cur;
    double gap, prev;
};

static void look_note(struct look_log *l, uint64_t key, double at)
{
    if (l->looks && at - l->prev > l->gap) l->gap = at - l->prev;
    l->prev = at;
    if (!l->looks || l->cur != key) {                /* a change of reading: a stretch of its own while there is room */
        if (l->nseg < LOOK_SEGS && !l->more) l->seg[l->nseg++] = (struct look_seg){key, at, at, 1};
        else l->more++;
    } else if (!l->more) {
        l->seg[l->nseg - 1].last = at;
        l->seg[l->nseg - 1].n++;
    }
    l->cur = key;
    l->looks++;
    int i;
    for (i = 0; i < l->nkey; i++)
        if (l->key[i].key == key) break;
    if (i == l->nkey && l->nkey < LOOK_KEYS) l->key[l->nkey++] = (struct look_seg){key, at, at, 0};
    if (i < l->nkey) {
        l->key[i].last = at;
        l->key[i].n++;
    } else
        l->other++;
}

static void put(char *out, size_t size, size_t *n, const char *fmt, ...)
{
    if (*n >= size) return;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(out + *n, size - *n, fmt, ap);
    va_end(ap);
    if (w > 0) *n += (size_t)w;
    if (*n >= size) *n = size - 1;
}

static void add_long(const char *what, const char *text)
{
    size_t n = strlen(line);
    snprintf(line + n, sizeof line - n, "%s%s: %s", n ? "; " : "", what, text);
}

static void add_looks(const struct look_log *l, double t0)
{
    static char text[6000];
    size_t n = 0;
    text[0] = 0;
    for (int i = 0; i < l->nseg; i++)
        put(text, sizeof text, &n, "%s%.6f-%.6f x%ld %s", i ? " | " : "", l->seg[i].first - t0, l->seg[i].last - t0, l->seg[i].n, look_words(l->seg[i].key));
    if (l->more) put(text, sizeof text, &n, " | and %ld changes of reading more", l->more);
    add_long("the looks, each stretch that read alike", text);
    n = 0;
    text[0] = 0;
    for (int i = 0; i < l->nkey; i++)
        put(text, sizeof text, &n, "%s%s x%ld %.6f-%.6f", i ? " | " : "", look_words(l->key[i].key), l->key[i].n, l->key[i].first - t0, l->key[i].last - t0);
    if (l->other) put(text, sizeof text, &n, " | and %ld looks with other readings", l->other);
    add_long("the looks by reading", text);
}

/* T of a look case: the slave on 0, 1 and 2, in the foreground. Its word ("0 OK WHAT") goes to `ready`, and so does
 * the time its read returned, where it ends itself. L's byte comes on `cmd`. */
static void look_target(int refusal, int trigger, int kind, int ready, int cmd, const char *copy)
{
    signal(SIGPIPE, SIG_DFL);
    signal(SIGABRT, SIG_DFL);
    char made[256] = "nothing", word[700], fg[64] = "", ids[200] = "";
    double f0 = now();
    while (tcgetpgrp(0) != getpgrp() && now() - f0 < 5) nap(1);
    if (tcgetpgrp(0) != getpgrp()) snprintf(fg, sizeof fg, ", not in the foreground after 5 s");
    if (refusal == R_OTHERUSER) {
        struct passwd *pw = getpwnam("nobody");
        errno = 0;
        int sg = setgroups(0, NULL);
        int sge = errno;
        errno = 0;
        int g = setgid(pw ? pw->pw_gid : (gid_t)-2);
        int ge = errno;
        errno = 0;
        int u = setuid(pw ? pw->pw_uid : (uid_t)-2);
        int ue = errno;
        snprintf(ids, sizeof ids, ", after its setgroups, setgid and setuid to nobody (%s, %s, %s)", rc_e(sg, sge), rc_e(g, ge), rc_e(u, ue));
    }
    int fell = 0;
    if (kind != T_PLAIN) fell = set_up(kind, made, sizeof made);
    snprintf(word, sizeof word, "0 %d %s%s, with the real and effective user ids %d and %d%s", !fell, made, fg, (int)getuid(), (int)geteuid(), ids);
    tell_text(ready, word);
    char sb[160];
    if (trigger == G_EXEC) {
        char until[32], fdr[16], fdc[16];
        snprintf(until, sizeof until, "%.6f", now() + 0.6);
        snprintf(fdr, sizeof fdr, "%d", ready);
        snprintf(fdc, sizeof fdc, "%d", cmd);
        execl(copy, "anchor_grace", "--look-exec", until, "0", fdr, fdc, copy, (char *)NULL);
        snprintf(sb, sizeof sb, "E -1 %s", ename(errno));
        tell_text(ready, sb);
    }
    if (trigger == G_STOPPED) raise(SIGSTOP);
    char c;
    if (trigger == G_HANGUP) {
        for (;;) {
            ssize_t r = read(0, &c, 1);
            if (r > 0) continue;
            int e = errno;
            if (r < 0 && e == EINTR) continue;
            snprintf(sb, sizeof sb, "S %.6f the read of the slave %s", now(), r == 0 ? "end of file" : ename(e));
            tell_text(ready, sb);
            _exit(0);
        }
    }
    for (;;) {
        ssize_t r = read(cmd, &c, 1);
        if (r < 0 && errno == EINTR) continue;
        if (r == 1 && (c == 'x' || c == 'c')) {
            snprintf(sb, sizeof sb, "S %.6f the read of L's byte", now());
            tell_text(ready, sb);
            if (c == 'c') abort();
        }
        _exit(0);                                    /* told to, or L has gone */
    }
}

/* T of the exec trigger, exec'd again: once more until the time is up, then its count to L and a wait. */
static int look_exec(const char *until, const char *count, const char *fdr, const char *fdc, const char *copy)
{
    long n = atol(count) + 1;
    int ready = atoi(fdr), cmd = atoi(fdc);
    char b[64];
    if (now() < atof(until)) {
        snprintf(b, sizeof b, "%ld", n);
        execl(copy, "anchor_grace", "--look-exec", until, b, fdr, fdc, copy, (char *)NULL);
        snprintf(b, sizeof b, "E -1 %s", ename(errno));
    } else
        snprintf(b, sizeof b, "E %ld", n);
    tell_text(ready, b);
    close(ready);
    char c;
    while (read(cmd, &c, 1) < 0 && errno == EINTR) {
    }
    return 0;
}

/* L of a look case, exec'd by O, under sandbox-exec or not: the slave on 3, O's pipe on 4. L names T to O ("P pid") as
 * soon as it has forked it, so that O, in no sandbox and with the ids to do it, can end T on every path. */
static int look_leader(int refusal, int trigger, int kind, int ask, uid_t user, const char *copy)
{
    int s = 3, to_o = 4;
    char b[400];
    line[0] = 0;
    setsid();
    if (ioctl(s, TIOCSCTTY, 0) != 0) {
        snprintf(b, sizeof b, "X TIOCSCTTY %s", ename(errno));
        tell_text(to_o, b);
        return 0;
    }
    signal(SIGTTOU, SIG_IGN);
    catch_hup();
    int tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    int rp[2], cp[2];
    if (pipe(rp) != 0 || pipe(cp) != 0) {
        tell_text(to_o, "X a pipe");
        return 0;
    }
    pid_t t = fork();
    if (t == 0) {
        close(rp[0]);
        close(cp[1]);
        close(to_o);
        if (tty >= 0) close(tty);
        setpgid(0, 0);
        dup2(s, 0);
        dup2(s, 1);
        dup2(s, 2);
        close(s);
        signal(SIGHUP, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
        look_target(refusal, trigger, kind, rp[1], cp[0], copy);
    }
    int fe = errno;
    close(rp[1]);
    close(cp[0]);
    if (t < 0) {
        snprintf(b, sizeof b, "X fork of T: %s", ename(fe));
        tell_text(to_o, b);
        return 0;
    }
    snprintf(b, sizeof b, "P %d", (int)t);
    tell_text(to_o, b);
    setpgid(t, t);
    tcsetpgrp(s, t);
    char took[200] = "";
    if (refusal == R_ROOTOWNED || refusal == R_OTHERUSER) {
        struct passwd *pw = getpwuid(user);
        gid_t gid = pw ? pw->pw_gid : 20;
        errno = 0;
        int sg = setgroups(0, NULL);
        int sge = errno;
        errno = 0;
        int g = setgid(gid);
        int ge = errno;
        errno = 0;
        int u = setuid(user);
        int ue = errno;
        snprintf(took, sizeof took, ", after its setgroups, setgid and setuid to the user (%s, %s, %s)", rc_e(sg, sge), rc_e(g, ge), rc_e(u, ue));
        if (u != 0 || getuid() == 0 || geteuid() == 0) {
            snprintf(b, sizeof b, "X L did not take the user's ids%s", took);
            tell_text(to_o, b);
            return 0;
        }
    }
    char word[700];
    if (hear_text(rp[0], 120000, word, sizeof word) != 0) {
        kill(t, SIGKILL);                            /* refused in most of these cases: O ends T then */
        tell_text(to_o, "X T's set-up gave no word in 120 s");
        return 0;
    }
    int st = 0;
    if (trigger == G_STOPPED) {
        double s0 = now();
        int stopped = 0;
        while (now() - s0 < 5) {
            pid_t w = waitpid(t, &st, WNOHANG | WUNTRACED);
            if (w == t && WIFSTOPPED(st)) {
                stopped = 1;
                break;
            }
            if (w == t || (w < 0 && errno != EINTR)) break;
            nap(1);
        }
        if (!stopped) {
            kill(t, SIGKILL);
            tell_text(to_o, "X T did not stop within 5 s");
            return 0;
        }
    }
    snprintf(b, sizeof b, "R %d", (int)t);
    tell_text(to_o, b);
    nap(20);
    int sig = ask == 1 ? SIGKILL : ask == 2 ? SIGHUP : 0;
    int living = trigger <= G_EXEC;
    static struct look_log lg;
    memset(&lg, 0, sizeof lg);
    double cap = kind == T_MEM1G ? 30.0 : 5.0, t_reap = -1, t_end = -1;
    int told_cap = 0, wait_err = 0, ended = 0, reaped = 0;
    long spun = 0;
    double t0 = now();
    if (trigger == G_EXIT || trigger == G_CRASH) {
        while (write(cp[1], trigger == G_EXIT ? "x" : "c", 1) < 0 && errno == EINTR) {
        }
    } else if (trigger == G_KILLED || trigger == G_HANGUP)
        tell_text(to_o, "K");
    for (;;) {
        uint64_t key = look_once(t, sig);
        double tn = now();
        look_note(&lg, key, tn);
        if (living) {
            if (tn - t0 >= 0.3) break;
        } else {
            if ((key & 255) == 1) {                  /* T's end can be collected: two looks more at it, then the reap */
                if (t_end < 0) t_end = tn;
                if (++ended >= 3) {
                    pid_t w = waitpid(t, &st, WNOHANG);
                    if (w == t) {
                        t_reap = now();
                        reaped = 1;
                        look_note(&lg, look_once(t, 0), now());      /* after the reap the null signal alone: the number is no longer T's */
                        break;
                    }
                    if (w < 0 && errno != EINTR) {
                        wait_err = errno;
                        break;
                    }
                }
            }
            if (!told_cap && tn - t0 > cap) {
                tell_text(to_o, "C");
                told_cap = 1;
            }
            if (told_cap && tn - t0 > cap + 10) break;
        }
        if (trigger == G_EXEC || tn - t0 < 0.03) spun++;
        else nap(1);
    }
    char execs[64] = "", stamp[160] = "";
    if (trigger == G_EXEC) hear_text(rp[0], 3000, execs, sizeof execs);
    if (trigger == G_EXIT || trigger == G_CRASH || trigger == G_HANGUP) hear_text(rp[0], 200, stamp, sizeof stamp);
    if (living) {
        tell_text(to_o, "C");                        /* O ends T: L may not */
        int r = wait_bounded(t, &st, 10);
        if (r == 1) {
            t_reap = now();
            reaped = 1;
        } else if (r < 0)
            wait_err = errno;
    }
    double secs;
    int ok;
    const char *made = word_made(word, &secs, &ok);
    add("T made", "%s", made);
    if (!ok) add("T's set-up", "fell short: not to be counted");
    add("L's real and effective user ids", "%d and %d%s", (int)getuid(), (int)geteuid(), took);
    add("the looks ask with", "%s", sig == SIGKILL ? "SIGKILL" : sig == SIGHUP ? "SIGHUP" : "the null signal");
    add("looks", "%ld, %ld of them with no pause before the next", lg.looks, spun);
    add("the largest gap between two looks", "%.6f s", lg.gap);
    if (stamp[0] == 'S') {
        char *what = strchr(stamp + 2, ' ');
        add("T's return", "%.6f s (%s)", atof(stamp + 2) - t0, what ? what + 1 : "");
    } else if (trigger == G_EXIT || trigger == G_CRASH || trigger == G_HANGUP)
        add("T's return", "not stamped");
    if (trigger == G_HANGUP) {
        if (hup_seen) add("the kernel's SIGHUP reached L", "%.6f s", hup_at - t0);
        else add("the kernel's SIGHUP reached L", "not seen");
    }
    if (trigger == G_EXEC) add("T's execs in its 0.6 s", "%s", execs[0] == 'E' ? execs + 2 : "no count in 3 s");
    add_looks(&lg, t0);
    if (!living) {
        if (t_end >= 0) add("T's end first seen", "%.6f s", t_end - t0);
        if (wait_err) add("waitpid", "%s", ename(wait_err));
        else if (!reaped) add("the reap", "none within %.0f s, O's SIGKILL at %.0f s included", cap + 10, cap);
        else add("the reap", "%.6f s", t_reap - t0);
    } else if (wait_err)
        add("waitpid", "%s", ename(wait_err));
    add("T's wait status", "%s", reaped ? status_words(st) : "not reaped");
    static char out[17000];
    snprintf(out, sizeof out, "H %.6f %.6f : %s", t0, reaped ? t_reap : -1.0, line);
    tell_text(to_o, out);
    return 0;
}

/* O's fork and exec of this program again with fds 3 and 4, and its standard error to `er`, under sandbox-exec with
 * `profile` or not. The descriptors are copied above 9 first, so that no copy lands on a number another is moved to. */
static pid_t exec_under(const char *profile, int fd3, int fd4, int er, char *const args[])
{
    fflush(stdout);
    pid_t x = fork();
    if (x != 0) return x;
    int a = fd3 >= 0 ? fcntl(fd3, F_DUPFD, 10) : -1, b = fcntl(fd4, F_DUPFD, 10), c = er >= 0 ? fcntl(er, F_DUPFD, 10) : -1;
    if ((fd3 >= 0 && a < 0) || b < 0 || (er >= 0 && c < 0)) _exit(126);
    if (a >= 0 && dup2(a, 3) != 3) _exit(126);
    if (a < 0) close(3);
    if (dup2(b, 4) != 4) _exit(126);
    if (c >= 0 && dup2(c, 2) != 2) _exit(126);
    int top = getdtablesize();
    for (int fd = 5; fd < top; fd++) close(fd);
    int nul = open("/dev/null", O_RDONLY);
    if (nul < 0) _exit(126);
    if (nul != 0) {
        if (dup2(nul, 0) != 0) _exit(126);
        close(nul);
    }
    char *argv[20];
    int n = 0;
    if (profile) {
        argv[n++] = "sandbox-exec";
        argv[n++] = "-p";
        argv[n++] = (char *)profile;
    }
    argv[n++] = self_abs;
    for (int i = 0; args[i] && n < 19; i++) argv[n++] = args[i];
    argv[n] = NULL;
    execv(profile ? "/usr/bin/sandbox-exec" : self_abs, argv);
    _exit(127);
}

/* What a child wrote to its standard error, in a line's words ("; " and newlines made spaces), 300 bytes at most. */
static const char *err_words(int fd)
{
    static char b[320];
    size_t n = 0;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    for (;;) {
        ssize_t r = read(fd, b + n, 300 - n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        n += (size_t)r;
        if (n >= 300) break;
    }
    b[n] = 0;
    for (size_t i = 0; i < n; i++)
        if (b[i] == '\n' || b[i] == ';' || b[i] == '\r') b[i] = ' ';
    while (n > 0 && b[n - 1] == ' ') b[--n] = 0;
    return b;
}

/* A copy of this program that any user may exec, for the exec trigger: T may have another user's ids. */
static char look_copy[PATH_MAX], look_copy_dir[64];

static const char *make_look_copy(void)
{
    if (look_copy[0]) return look_copy;
    char dir[] = "/tmp/anchor_look.XXXXXX", path[PATH_MAX];
    if (!mkdtemp(dir)) return NULL;
    chmod(dir, 0755);
    snprintf(path, sizeof path, "%s/anchor_grace", dir);
    int in = open(self_abs, O_RDONLY), out = open(path, O_WRONLY | O_CREAT | O_EXCL, 0755);
    int ok = in >= 0 && out >= 0;
    static char buf[65536];
    ssize_t r = 0;
    while (ok && (r = read(in, buf, sizeof buf)) > 0) {
        ssize_t done = 0;
        while (done < r) {
            ssize_t w = write(out, buf + done, (size_t)(r - done));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) {
                ok = 0;
                break;
            }
            done += w;
        }
    }
    if (r < 0) ok = 0;
    if (out >= 0 && fchmod(out, 0755) != 0) ok = 0;
    if (in >= 0) close(in);
    if (out >= 0 && close(out) != 0) ok = 0;
    if (!ok) {
        unlink(path);
        rmdir(dir);
        return NULL;
    }
    snprintf(look_copy_dir, sizeof look_copy_dir, "%s", dir);
    snprintf(look_copy, sizeof look_copy, "%s", path);
    return look_copy;
}

static void remove_look_copy(void)
{
    if (!look_copy[0]) return;
    unlink(look_copy);
    rmdir(look_copy_dir);
    look_copy[0] = 0;
}

static void case_look(int run, const char *name, int refusal, int trigger, int kind, int ask)
{
    const char *rs = root ? "-root" : "";
    if (kind == T_MEM1G && KINDS[T_MEM1G].mem * 10 > mem_total * 4) {
        printf("%s%s run %d: not run here: 1024 MiB is more than 40%% of this machine's memory\n", name, rs, run);
        fflush(stdout);
        return;
    }
    if ((refusal == R_ROOTOWNED || refusal == R_OTHERUSER) && !root) {
        printf("%s%s run %d: not run here: O is not root, and T's ids cannot be made to differ from L's\n", name, rs, run);
        fflush(stdout);
        return;
    }
    const char *copy = "-";
    if (trigger == G_EXEC && !(copy = make_look_copy())) {
        printf("%s%s run %d: not run here: no copy of this program in /tmp for T to exec: %s\n", name, rs, run, ename(errno));
        fflush(stdout);
        return;
    }
    int n = trigger <= G_EXEC ? 5 : kind == T_MEM1G ? (trigger == G_CRASH ? 3 : 5) : 10;
    if (REFUSALS[refusal].profile) add("who refuses L", "its sandbox, sandbox-exec -p \"%s\"", REFUSALS[refusal].profile);
    else add("who refuses L", "%s", REFUSALS[refusal].words);
    add("the trigger", "%s", TRIGGERS[trigger].words);
    add("targets", "%d", n);
    add("at the start", "%s", machine_words());
    static char summary[sizeof line];                /* the case's own line, kept while each target's is made */
    snprintf(summary, sizeof summary, "%s", line);
    line[0] = 0;
    int unreaped = 0;
    char a_ref[8], a_trig[8], a_kind[8], a_ask[8], a_user[16];
    snprintf(a_ref, sizeof a_ref, "%d", refusal);
    snprintf(a_trig, sizeof a_trig, "%d", trigger);
    snprintf(a_kind, sizeof a_kind, "%d", kind);
    snprintf(a_ask, sizeof a_ask, "%d", ask);
    snprintf(a_user, sizeof a_user, "%d", (int)(root ? sudo_user() : getuid()));
    char *args[] = {"--look-leader", a_ref, a_trig, a_kind, a_ask, a_user, (char *)copy, NULL};
    for (int k = 1; k <= n; k++) {
        int m = -1, s = -1, to_o[2] = {-1, -1}, er[2] = {-1, -1};
        dev_t sl;
        long long before = kind == T_MEM1G ? available_mib() : -1;
        if (open_pair(&m, &s, &sl) != 0 || pipe(to_o) != 0 || pipe(er) != 0) {
            int e = errno;
            int fds[6] = {m, s, to_o[0], to_o[1], er[0], er[1]};
            for (int i = 0; i < 6; i++)
                if (fds[i] >= 0) close(fds[i]);
            printf("%s%s run %d target %d: the pty or a pipe: %s\n", name, rs, run, k, ename(e));
            fflush(stdout);
            break;
        }
        pid_t x = exec_under(REFUSALS[refusal].profile, s, to_o[1], er[1], args);
        int xe = errno;
        close(s);
        close(to_o[1]);
        close(er[1]);
        if (x < 0) {
            printf("%s%s run %d target %d: fork of L: %s\n", name, rs, run, k, ename(xe));
            fflush(stdout);
            close(m);
            close(to_o[0]);
            close(er[0]);
            break;
        }
        static char w[17000];
        w[0] = 0;
        struct known tk = {0, 0, 0};
        pid_t tp = 0;
        double ready_end = now() + 150;
        for (;;) {
            int left = (int)((ready_end - now()) * 1000);
            if (left <= 0 || hear_text(to_o[0], left, w, sizeof w) != 0) break;
            if (w[0] == 'P') {
                tk = know(atoi(w + 2));
                continue;
            }
            if (w[0] == 'R') tp = atoi(w + 2);
            break;
        }
        static char row[17600];
        row[0] = 0;
        if (tp <= 0) {
            snprintf(row, sizeof row, "L: %s", w[0] ? (w[0] == 'X' ? w + 2 : w) : "no word in 150 s");
            unreaped++;
        } else {
            double ta = -1;
            int got = 0;
            for (;;) {
                if (hear_text(to_o[0], 60000, w, sizeof w) != 0) break;
                if (w[0] == 'K') {                   /* L's word: O's part of the trigger */
                    if (trigger == G_KILLED) kill_known(tk);
                    else if (trigger == G_HANGUP) {
                        close(m);
                        m = -1;
                    }
                    ta = now();
                    continue;
                }
                if (w[0] == 'C') {                   /* L's cap, or the end of its looks at a T that goes on: O ends T */
                    kill_known(tk);
                    continue;
                }
                got = 1;
                break;
            }
            if (got && w[0] == 'H') {
                double t0 = field(w, 0), tr = field(w, 1);
                char *colon = strstr(w, " : ");
                if (ta > 0) add(trigger == G_KILLED ? "O's SIGKILL sent" : "O's close of the master returned", "%.6f s", ta - t0);
                if (tr <= 0) unreaped++;
                snprintf(row, sizeof row, "%s%s%s", colon ? colon + 3 : "", line[0] ? "; " : "", line);
                line[0] = 0;
            } else {
                snprintf(row, sizeof row, "L: %s", got ? (w[0] == 'X' ? w + 2 : w) : "no row in 60 s");
                unreaped++;
            }
        }
        if (m >= 0) close(m);
        kill_known(tk);                              /* where L did not reap T: its start time stops a reused number */
        reap_l(x);
        kill_known(tk);
        close(to_o[0]);
        const char *said = err_words(er[0]);
        close(er[0]);
        char settle[200] = "";
        if (before >= 0) {                           /* back within 5% of what was available: 2 s at most, 20 s after a crash */
            double s0 = now(), most = trigger == G_CRASH ? 20.0 : 2.0;
            long long a = available_mib();
            while (a >= 0 && a < before - before / 20 && now() - s0 < most) {
                nap(20);
                a = available_mib();
            }
            snprintf(settle, sizeof settle, "; settling after it: %.2f s, %s: %lld MiB available, %lld before T", now() - s0,
                     a >= before - before / 20 ? "back within 5%" : "not back within 5%", a, before);
        }
        printf("%s%s run %d target %d: %s%s%s%s\n", name, rs, run, k, row, settle, said[0] ? "; L's stderr: " : "", said);
        fflush(stdout);
    }
    snprintf(line, sizeof line, "%s", summary);
    add("targets not reaped", "%d", unreaped);
    add("at the end", "%s", machine_words());
    emit(name, run);
}

/* ---------------------------------------------------------------- set d: libproc's answers under a rule by target */

static const struct lists {
    const char *name;
    const char *profile;
} LISTS[] = {
    {"unsandboxed", NULL},
    {"pidinfo-others", "(version 1)(allow default)(deny process-info-pidinfo (target others))"},
    {"pidinfo-children", "(version 1)(allow default)(deny process-info-pidinfo (target children))"},
    {"pidinfo-self", "(version 1)(allow default)(deny process-info-pidinfo (target self))"},
    {"pidfdinfo-others", "(version 1)(allow default)(deny process-info-pidfdinfo (target others))"},
    {"all-others", "(version 1)(allow default)(deny process-info* (target others))"},
};
enum { NLISTS = 6 };

static const char *asks_of(pid_t pid)
{
    static char b[8][300];
    static int next;
    char *o = b[next++ % 8];
    struct proc_fdinfo fds[64];
    struct proc_bsdshortinfo sb;
    struct proc_bsdinfo bi;
    struct vnode_fdinfo vi;
    char path[PROC_PIDPATHINFO_MAXSIZE];
    errno = 0;
    int l = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, (int)sizeof fds);
    int le = errno;
    errno = 0;
    int sh = proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &sb, (int)sizeof sb);
    int she = errno;
    errno = 0;
    int fu = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, (int)sizeof bi);
    int fue = errno;
    errno = 0;
    int f0 = proc_pidfdinfo(pid, 0, PROC_PIDFDVNODEINFO, &vi, (int)sizeof vi);
    int f0e = errno;
    errno = 0;
    int pa = proc_pidpath(pid, path, (uint32_t)sizeof path);
    int pae = errno;
    errno = 0;
    int ks = kill(pid, 0);
    int ke = errno;
    snprintf(o, sizeof b[0], "descriptor list %d%s%s, short record %d%s%s, full record %d%s%s, descriptor 0 %d%s%s, path %s%s%s, null signal %s", l,
             l <= 0 ? " " : "", l <= 0 ? ename(le) : "", sh, sh <= 0 ? " " : "", sh <= 0 ? ename(she) : "", fu, fu <= 0 ? " " : "",
             fu <= 0 ? ename(fue) : "", f0, f0 <= 0 ? " " : "", f0 <= 0 ? ename(f0e) : "", pa > 0 ? "given" : "0", pa <= 0 ? " " : "",
             pa <= 0 ? ename(pae) : "", rc_e(ks, ke));
    return o;
}

/* Q of a lists case, exec'd by O under sandbox-exec or not: O's pipe on 4. */
static int lists_asker(pid_t u)
{
    int to_o = 4, cg[2], hold[2];
    line[0] = 0;
    if (pipe(cg) != 0 || pipe(hold) != 0) {
        tell_text(to_o, "X a pipe");
        return 0;
    }
    pid_t c = fork();
    if (c == 0) {
        close(cg[0]);
        close(hold[1]);
        close(to_o);
        char x;
        pid_t g = fork();
        if (g == 0) {
            close(cg[1]);
            while (read(hold[0], &x, 1) < 0 && errno == EINTR) {
            }
            _exit(0);
        }
        tell_int(cg[1], (int)g);
        close(cg[1]);
        while (read(hold[0], &x, 1) < 0 && errno == EINTR) {
        }
        if (g > 0) waitpid(g, NULL, 0);
        _exit(0);
    }
    close(cg[1]);
    close(hold[0]);
    int g = -1;
    if (c < 0 || hear_int(cg[0], 5000, &g) != 0 || g <= 0) {
        tell_text(to_o, "X Q's child or grandchild did not start");
        close(hold[1]);
        return 0;
    }
    add("Q itself", "%s", asks_of(getpid()));
    add("C (Q's child)", "%s", asks_of(c));
    add("G (C's child)", "%s", asks_of((pid_t)g));
    add("U (O's other child)", "%s", asks_of(u));
    add("O (Q's parent)", "%s", asks_of(getppid()));
    close(hold[1]);
    waitpid(c, NULL, 0);
    static char out[17000];
    snprintf(out, sizeof out, "H : %s", line);
    tell_text(to_o, out);
    return 0;
}

static void case_rule_lists(int run, int which)
{
    char name[64];
    snprintf(name, sizeof name, "lists-%s", LISTS[which].name);
    int to_o[2] = {-1, -1}, er[2] = {-1, -1}, hold[2] = {-1, -1};
    if (pipe(to_o) != 0 || pipe(er) != 0 || pipe(hold) != 0) {
        add("a pipe", "%s", ename(errno));
        emit(name, run);
        return;
    }
    pid_t u = fork();
    if (u == 0) {                                    /* U: /dev/null on 0, then a wait until O closes its pipe */
        close(hold[1]);
        close(to_o[0]);
        close(to_o[1]);
        close(er[0]);
        close(er[1]);
        int nul = open("/dev/null", O_RDONLY);
        if (nul > 0) {
            dup2(nul, 0);
            close(nul);
        }
        char x;
        while (read(hold[0], &x, 1) < 0 && errno == EINTR) {
        }
        _exit(0);
    }
    close(hold[0]);
    if (fork_failed(u, "U")) {
        close(hold[1]);
        close(to_o[0]);
        close(to_o[1]);
        close(er[0]);
        close(er[1]);
        emit(name, run);
        return;
    }
    char a_u[16];
    snprintf(a_u, sizeof a_u, "%d", (int)u);
    char *args[] = {"--lists-asker", a_u, NULL};
    pid_t x = exec_under(LISTS[which].profile, -1, to_o[1], er[1], args);
    close(to_o[1]);
    close(er[1]);
    add("Q's sandbox", "%s%s%s", LISTS[which].profile ? "sandbox-exec -p \"" : "none", LISTS[which].profile ? LISTS[which].profile : "",
        LISTS[which].profile ? "\"" : "");
    static char w[17000];
    w[0] = 0;
    if (x < 0) add("fork of Q", "failed");
    else if (hear_text(to_o[0], 20000, w, sizeof w) != 0 || w[0] != 'H') add("Q", "%s", w[0] == 'X' ? w + 2 : "no row in 20 s");
    if (x > 0) reap_l(x);
    const char *said = err_words(er[0]);
    if (said[0]) add("Q's stderr", "%s", said);
    close(to_o[0]);
    close(er[0]);
    close(hold[1]);
    reap(u);
    if (w[0] == 'H' && strlen(w) > 4) {              /* Q's items, as they are */
        size_t n = strlen(line);
        snprintf(line + n, sizeof line - n, "%s%s", n ? "; " : "", w + 4);
    }
    emit(name, run);
}

/* ---------------------------------------------------------------- the cases and their order */

static uint64_t rng;

static uint64_t next_rand(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static int kind_named(const char *s, const char **rest)    /* the kind whose name s begins with, followed by '-' */
{
    for (int k = 0; k < NKINDS; k++) {
        size_t n = strlen(KINDS[k].name);
        if (!strncmp(s, KINDS[k].name, n) && s[n] == '-') {
            *rest = s + n + 1;
            return k;
        }
    }
    return -1;
}

static int grace_one(const char *c, int run)
{
    nstarted = 0;
    const char *rest;
    char name[64];
    if (!strncmp(c, "grace-", 6) || !strncmp(c, "pressure-", 9)) {
        int b = c[0] == 'p';
        int k = kind_named(c + (b ? 9 : 6), &rest);
        if (k < 0) return -1;
        int sig = !strncmp(rest, "hup", 3) ? SIGHUP : !strncmp(rest, "kill", 4) ? SIGKILL : 0;
        if (!sig) return -1;
        const char *tail = rest + (sig == SIGHUP ? 3 : 4);
        if (*tail && (b || strcmp(tail, "-cpu"))) return -1;
        snprintf(name, sizeof name, "%s", c);
        if (b) case_targets(run, name, k, sig, 0, 5, 1);
        else case_targets(run, name, k, sig, *tail != 0, KINDS[k].per_run, 0);
        return 0;
    }
    if (!strncmp(c, "close-many-", 11)) {
        for (int w = 0; w < 4; w++) {
            size_t n = strlen(MANY[w].name);
            if (strncmp(c + 11, MANY[w].name, n)) continue;
            const char *x = c + 11 + n;
            int at_once = !strncmp(x, "-at-once", 8);
            if (at_once) x += 8;
            if (*x && strcmp(x, "-cpu")) continue;
            case_close_many(run, w, *x != 0, at_once);
            return 0;
        }
        return -1;
    }
    if (!strncmp(c, "hangup-", 7)) {
        for (int w = 0; w < NHANGUPS; w++) {
            size_t n = strlen(HANGUPS[w]);
            if (strncmp(c + 7, HANGUPS[w], n)) continue;
            if (c[7 + n] && strcmp(c + 7 + n, "-sandboxed")) continue;
            case_hangup(run, w, c[7 + n] != 0);
            return 0;
        }
        return -1;
    }
    if (!strncmp(c, "turns-200", 9)) {
        const char *x = c + 9;
        int sb = !strncmp(x, "-sandboxed", 10);
        if (sb) x += 10;
        if (*x && strcmp(x, "-cpu")) return -1;
        case_turns(run, sb, *x != 0);
        return 0;
    }
    if (!strncmp(c, "look-", 5)) {                   /* look-REFUSAL-TRIGGER, and for a T that ends -KIND and then -asking-kill or -asking-hup */
        static const int lk[] = {T_PLAIN, T_MEM1G, T_THREADS};
        const char *x = c + 5;
        int r, g, i, kind = T_PLAIN, ask = 0;
        for (r = 0; r < NREFUSALS; r++) {
            size_t n = strlen(REFUSALS[r].name);
            if (!strncmp(x, REFUSALS[r].name, n) && x[n] == '-') {
                x += n + 1;
                break;
            }
        }
        if (r == NREFUSALS) return -1;
        for (g = 0; g < NTRIGGERS; g++) {
            size_t n = strlen(TRIGGERS[g].name);
            if (!strncmp(x, TRIGGERS[g].name, n) && (!x[n] || x[n] == '-')) {
                x += n;
                break;
            }
        }
        if (g == NTRIGGERS) return -1;
        if (g <= G_EXEC) {
            if (*x) return -1;
        } else {
            if (*x != '-') return -1;
            x++;
            for (i = 0; i < 3; i++) {
                size_t n = strlen(KINDS[lk[i]].name);
                if (!strncmp(x, KINDS[lk[i]].name, n) && (!x[n] || x[n] == '-')) {
                    kind = lk[i];
                    x += n;
                    break;
                }
            }
            if (i == 3) return -1;
            if (!strcmp(x, "-asking-kill")) ask = 1;
            else if (!strcmp(x, "-asking-hup")) ask = 2;
            else if (*x) return -1;
        }
        case_look(run, c, r, g, kind, ask);
        return 0;
    }
    if (!strncmp(c, "lists-", 6)) {
        for (int w = 0; w < NLISTS; w++)
            if (!strcmp(c + 6, LISTS[w].name)) {
                case_rule_lists(run, w);
                return 0;
            }
        return -1;
    }
    return -1;
}

int main(int argc, char **argv)
{
    if (argc >= 7 && !strcmp(argv[1], "--look-exec")) return look_exec(argv[2], argv[3], argv[4], argv[5], argv[6]);    /* first: it is timed */
    root = geteuid() == 0;
    self_path = argv[0];
    if (!realpath(argv[0], self_abs)) snprintf(self_abs, sizeof self_abs, "%s", argv[0]);
    signal(SIGPIPE, SIG_IGN);
    size_t len = sizeof mem_total;
    if (sysctlbyname("hw.memsize", &mem_total, &len, NULL, 0) != 0) mem_total = 0;
    mach_port_t h = mach_host_self();
    if (host_page_size(h, &host_page) != KERN_SUCCESS) host_page = (vm_size_t)getpagesize();
    mach_port_deallocate(mach_task_self(), h);
    if (argc >= 4 && !strcmp(argv[1], "--hangup-leader")) _exit(hangup_leader(atoi(argv[2]), argv[3]));
    if (argc >= 2 && !strcmp(argv[1], "--turns-leader")) _exit(turns_leader());
    if (argc >= 8 && !strcmp(argv[1], "--look-leader"))
        _exit(look_leader(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), atoi(argv[5]), (uid_t)atoi(argv[6]), argv[7]));
    if (argc >= 3 && !strcmp(argv[1], "--lists-asker")) _exit(lists_asker((pid_t)atoi(argv[2])));
    if (argc < 2 || atoi(argv[1]) <= 0) {
        fprintf(stderr, "usage: anchor_grace RUNS [--seed N] [--set a|b|c|d] [--ramp-max-mib N] [--level-file PATH] [CASE...], RUNS 1 or more\n");
        return 2;
    }
    int runs = atoi(argv[1]);
    uint64_t seed = (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 20);
    const char *set = NULL;
    static char names[96][64];
    static const char *cases[96];
    int ncases = 0;
    for (int k = 2; k < argc; k++) {
        if (!strncmp(argv[k], "--", 2) && k + 1 >= argc) {
            fprintf(stderr, "anchor_grace: %s needs a value\n", argv[k]);
            return 2;
        }
        if (!strcmp(argv[k], "--seed") && k + 1 < argc) seed = strtoull(argv[++k], NULL, 10);
        else if (!strcmp(argv[k], "--set") && k + 1 < argc) set = argv[++k];
        else if (!strcmp(argv[k], "--ramp-max-mib") && k + 1 < argc) ramp_max_mib = atoll(argv[++k]);
        else if (!strcmp(argv[k], "--level-file") && k + 1 < argc) level_file = argv[++k];
        else if (ncases < 96) cases[ncases++] = argv[k];
    }
    if (!ncases && (!set || !strcmp(set, "a"))) {
        for (int k = 0; k < NKINDS; k++)
            for (int sg = 0; sg < 2; sg++)
                for (int loaded = 0; loaded < 2; loaded++) {
                    char *b = names[ncases];
                    snprintf(b, sizeof names[0], "grace-%s-%s%s", KINDS[k].name, sg ? "kill" : "hup", loaded ? "-cpu" : "");
                    cases[ncases++] = b;
                }
    } else if (!ncases && !strcmp(set, "b")) {
        static const int bk[] = {T_PLAIN, T_MEM256, T_MEM1G};
        for (int k = 0; k < 3; k++)
            for (int sg = 0; sg < 2; sg++) {
                char *b = names[ncases];
                snprintf(b, sizeof names[0], "pressure-%s-%s", KINDS[bk[k]].name, sg ? "kill" : "hup");
                cases[ncases++] = b;
            }
    } else if (!ncases && !strcmp(set, "c")) {
        for (int w = 0; w < 4; w++)
            for (int loaded = 0; loaded < 2; loaded++)
                snprintf(names[ncases], sizeof names[0], "close-many-%s%s", MANY[w].name, loaded ? "-cpu" : ""), cases[ncases] = names[ncases], ncases++;
        for (int w = 0; w < 4; w++)
            snprintf(names[ncases], sizeof names[0], "close-many-%s-at-once", MANY[w].name), cases[ncases] = names[ncases], ncases++;
        for (int w = 0; w < NHANGUPS; w++)
            for (int sb = 0; sb < 2; sb++)
                snprintf(names[ncases], sizeof names[0], "hangup-%s%s", HANGUPS[w], sb ? "-sandboxed" : ""), cases[ncases] = names[ncases], ncases++;
        for (int sb = 0; sb < 2; sb++)
            for (int loaded = 0; loaded < 2; loaded++)
                snprintf(names[ncases], sizeof names[0], "turns-200%s%s", sb ? "-sandboxed" : "", loaded ? "-cpu" : ""), cases[ncases] = names[ncases],
                                                                                                                        ncases++;
    } else if (!ncases && !strcmp(set, "d")) {
        /* as the user: no refusal and three sandboxes; as root: no refusal and the two where T's ids are not L's */
        static const int user_r[] = {R_NONE, R_CHILDREN, R_NUMBER, R_OTHERS}, root_r[] = {R_NONE, R_ROOTOWNED, R_OTHERUSER};
        static const char *const ends[] = {"exit-plain", "exit-mem-1g-random", "exit-threads-512", "crash-plain", "crash-mem-1g-random", "killed-plain",
                                           "hangup-plain", "hangup-mem-1g-random"};
        static const char *const few[] = {"exit-plain", "crash-plain", "hangup-plain"};
        static const char *const asked[] = {"exit-plain", "exit-mem-1g-random", "crash-plain", "hangup-plain", "hangup-mem-1g-random"};
        const int *rs = root ? root_r : user_r;
        int nr = root ? 3 : 4;
        for (int i = 0; i < nr; i++) {
            const char *r = REFUSALS[rs[i]].name;
            for (int g = G_IDLE; g <= G_EXEC; g++) snprintf(names[ncases], sizeof names[0], "look-%s-%s", r, TRIGGERS[g].name), cases[ncases] = names[ncases], ncases++;
            if (rs[i] == R_OTHERS) {
                for (int e = 0; e < 3; e++) snprintf(names[ncases], sizeof names[0], "look-%s-%s", r, few[e]), cases[ncases] = names[ncases], ncases++;
                continue;
            }
            for (int e = 0; e < 8; e++) snprintf(names[ncases], sizeof names[0], "look-%s-%s", r, ends[e]), cases[ncases] = names[ncases], ncases++;
            if (rs[i] == R_NONE) continue;           /* where L's signal is refused while T lives: the looks ask with it */
            for (int e = 0; e < 5; e++)
                snprintf(names[ncases], sizeof names[0], "look-%s-%s-asking-%s", r, asked[e], rs[i] == R_NUMBER ? "hup" : "kill"), cases[ncases] = names[ncases],
                                                                                                                                 ncases++;
        }
        for (int w = 0; w < NLISTS; w++) snprintf(names[ncases], sizeof names[0], "lists-%s", LISTS[w].name), cases[ncases] = names[ncases], ncases++;
    } else if (!ncases) {
        fprintf(stderr, "anchor_grace: no set %s\n", set);
        return 2;
    }
    int need_ramp = 0;
    for (int k = 0; k < ncases; k++)
        if (!strncmp(cases[k], "pressure-", 9)) need_ramp = 1;
    rng = seed ? seed : 1;
    printf("# anchor_grace: seed %llu; hw.memsize %llu MiB; page %lu bytes; logical CPUs %d; %s\n", (unsigned long long)seed,
           (unsigned long long)(mem_total >> 20), (unsigned long)host_page, logical_cpus(), machine_words());
    if (ramp_max_mib > 0) printf("# a test, not a measurement: --ramp-max-mib %lld\n", ramp_max_mib);
    if (level_file) printf("# a test, not a measurement: the pressure level is read from a file (--level-file)\n");
    fflush(stdout);
    for (int run = 1; run <= runs; run++) {
        const char *order[96];
        for (int k = 0; k < ncases; k++) order[k] = cases[k];
        for (int k = ncases - 1; k > 0; k--) {
            int j = (int)(next_rand() % (uint64_t)(k + 1));
            const char *x = order[k];
            order[k] = order[j];
            order[j] = x;
        }
        printf("# run %d order:", run);
        for (int k = 0; k < ncases; k++) printf(" %s", order[k]);
        printf("\n");
        fflush(stdout);
        if (need_ramp) ramp_start();
        for (int k = 0; k < ncases; k++)
            if (grace_one(order[k], run) != 0) {
                printf("%s%s run %d: not a case\n", order[k], root ? "-root" : "", run);
                fflush(stdout);
            }
        if (need_ramp) ramp_stop(run);
    }
    remove_look_copy();
    return 0;
}
