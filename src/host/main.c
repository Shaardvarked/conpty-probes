/* conprobe: measures how the Windows pseudoconsole (ConPTY) behaves on the machine it runs on.
 *
 *   conprobe run probe=P arm=A row=ID out=FILE [dll=PATH showhide_abi=BOOL|bool]
 *       Runs one arm of one probe and writes schema-2 JSON lines to FILE. Exit code: 0 done,
 *       1 unsupported here, 2 setup failed, 3 cleanup failed, 4 bad arguments.
 *   conprobe batch rows=FILE outdir=DIR watchdog=SECONDS
 *       The supervisor: runs every line of FILE (the arguments of one "run") as its own process
 *       in its own job object, with a watchdog. After the arm exits it waits for every process
 *       in the job to end; leftovers are recorded and contained, and that arm's cleanup fails.
 *       Writes DIR/ROW.jsonl (the arm's records) and DIR/ROW.arm.jsonl (the supervisor's).
 *
 * With dll=, the pseudoconsole functions come from that conpty.dll, which starts the
 * OpenConsole.exe beside it, or the inbox conhost.exe when there is none. ShowHide is called
 * only through a known declaration (showhide_abi). conchild.exe must sit beside conprobe.exe.
 */
#include "common.h"

#include <bcrypt.h>

LARGE_INTEGER g_qpf;
WCHAR g_self_exe[MAX_PATH], g_child_exe[MAX_PATH];
static int g_argc;
static char **g_argv;
static volatile LONG name_counter;

LONG64 ticks(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart;
}

const char *arg(const char *key, const char *dflt)
{
    size_t k = strlen(key);
    int i;
    for (i = 2; i < g_argc; i++)
        if (strncmp(g_argv[i], key, k) == 0 && g_argv[i][k] == '=')
            return g_argv[i] + k + 1;
    return dflt;
}

int arg_int(const char *key, int dflt)
{
    const char *v = arg(key, NULL);
    return v ? atoi(v) : dflt;
}

/* Arm-unique object names. Random rather than PID-based: the names reach the child's command
 * line, which the host shows as the console title inside the recorded output bytes. */
void unique_name(char *out, size_t n, const char *tag)
{
    unsigned long long r = 0;
    if (BCryptGenRandom(NULL, (PUCHAR)&r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        r = (unsigned long long)ticks() ^ ((unsigned long long)GetCurrentProcessId() << 40);
    snprintf(out, n, "Local\\conprobe-%016llx-%lu-%s", r, (unsigned long)InterlockedIncrement(&name_counter), tag);
}

typedef int (*probe_fn)(const char *arm);
DWORD g_extra_flags;
static int probe_flagged(const char *arm);

static const struct {
    const char *name;
    probe_fn fn;
} probes[] = {
    {"eof", probe_eof},           {"closeinput", probe_closeinput}, {"inputclose", probe_inputclose},
    {"ctrl", probe_ctrl},         {"quickexit", probe_quickexit},   {"asuser", probe_asuser},
    {"stdio", probe_stdio},       {"leak", probe_leak},             {"ownerdeath", probe_ownerdeath},
    {"shmtest", probe_shmtest},   {"render", probe_render},         {"ops", probe_ops},
    {"vtout", probe_vtout},
    {"signals", probe_signals},   {"clearcompat", probe_clearcompat}, {"pack", probe_pack},
    {"input", probe_input},       {"wake", probe_wake},           {"query", probe_query},
    {"shutdown", probe_shutdown},         {"order", probe_order},
    {"duplex", probe_duplex},     {"tree", probe_tree},             {"nest", probe_nest},
    {"load", probe_load},         {"legacy", probe_legacy},         {"resize", probe_resize},
    {"ident", probe_ident},       {"restrict", probe_restrict},
    {"hpcon", probe_hpcon},       {"flagged", probe_flagged},
};

/* flagged: arm fN.PROBE.ARM runs ARM of PROBE with creation flags N (hex) added to every pseudoconsole it
 * creates (0x02 is PSEUDOCONSOLE_RESIZE_QUIRK, 0x04 PSEUDOCONSOLE_WIN32_INPUT_MODE; f0 adds nothing: the same
 * arm in the same run, for comparison). The records are the inner probe's, after one "flagged" record; each
 * session's create record holds the flags it was given. duplex and nest create pseudoconsoles of their own
 * without these flags, so they are refused as inner probes. */
static int probe_flagged(const char *arm)
{
    char inner[24] = "";
    unsigned fl = 0;
    int used = 0, st;
    size_t i;

    if (sscanf(arm, "f%x.%23[a-z].%n", &fl, inner, &used) != 2 || !used || !arm[used] || fl > 0xff) {
        rec_begin("unsupported");
        rec_str("why", "bad arm");
        rec_end();
        return ST_UNSUPPORTED;
    }
    for (i = 0; i < sizeof probes / sizeof *probes; i++)
        if (strcmp(inner, probes[i].name) == 0 && probes[i].fn != probe_flagged && probes[i].fn != probe_duplex &&
            probes[i].fn != probe_nest)
            break;
    if (i == sizeof probes / sizeof *probes) {
        rec_begin("unsupported");
        rec_str("why", "no such inner probe");
        rec_end();
        return ST_UNSUPPORTED;
    }
    rec_begin("flagged");
    rec_hex("flags", fl);
    rec_str("inner", inner);
    rec_str("inner_arm", arm + used);
    rec_end();
    g_extra_flags = fl;
    st = probes[i].fn(arm + used);
    g_extra_flags = 0;
    return st;
}

static const char *status_name(int st)
{
    switch (st) {
    case ST_OK: return "completed";
    case ST_UNSUPPORTED: return "unsupported";
    case ST_SETUP_FAILED: return "setup-failed";
    case ST_CLEANUP_FAILED: return "cleanup-failed";
    }
    return "unknown";
}

static int run_arm(void)
{
    const char *probe = arg("probe", ""), *arm = arg("arm", "-"), *row = arg("row", "-"), *outp = arg("out", "");
    FILE *f = stdout;
    DWORD hc_before = 0, hc_after = 0;
    int st = ST_UNSUPPORTED, loaded, found = 0;
    size_t i;

    if (outp[0]) {
        f = fopen(outp, "wb");
        if (!f)
            return 4;
    }
    rec_set_output(f);
    rec_set_context(row, probe, arm);
    loaded = api_load();
    GetProcessHandleCount(GetCurrentProcess(), &hc_before);
    rec_begin("arm-start");
    rec_int("t", ticks());
    rec_int("qpf", g_qpf.QuadPart);
    rec_int("pid", GetCurrentProcessId());
    rec_str("api", g_api.from_dll ? "conpty.dll" : "kernel32");
    rec_bool("api_loaded", loaded);
    if (g_api.load_err)
        rec_int("dll_load_err", g_api.load_err);
    rec_str("showhide_abi", abi_name(g_api.showhide_abi));
    rec_bool("has_release", g_api.release != NULL);
    rec_bool("has_clear", g_api.clear != NULL);
    rec_bool("has_reparent", g_api.reparent != NULL);
    rec_bool("has_pack", g_api.pack != NULL);
    rec_bool("has_asuser", g_api.asuser != NULL);
    rec_int("handles", hc_before);
    rec_end();
    if (strcmp(probe, "env") == 0) {
        found = 1;
        st = loaded ? probe_env() : ST_SETUP_FAILED;
    } else if (strcmp(probe, "precond") == 0) {
        found = 1;
        st = loaded ? probe_precond() : ST_SETUP_FAILED;
    } else {
        for (i = 0; i < sizeof probes / sizeof *probes; i++)
            if (strcmp(probe, probes[i].name) == 0) {
                found = 1;
                st = loaded ? probes[i].fn(arm) : ST_SETUP_FAILED;
            }
    }
    if (!found)
        st = 4;
    GetProcessHandleCount(GetCurrentProcess(), &hc_after);
    rec_begin("arm-end");
    rec_int("t", ticks());
    rec_str("status", found ? status_name(st) : "unknown-probe");
    rec_int("handles", hc_after);
    rec_int("handle_delta", (long long)hc_after - (long long)hc_before);
    rec_bool("records_complete", !rec_failed());
    rec_end();
    if (f != stdout)
        fclose(f);
    return st;
}

/* ---------- the batch supervisor ---------- */

static void job_leftovers(HANDLE job, sbuf *names, DWORD *count)
{
    struct {
        JOBOBJECT_BASIC_PROCESS_ID_LIST h;
        ULONG_PTR more[63];
    } list;
    DWORD i;

    *count = 0;
    memset(&list, 0, sizeof list);
    list.h.NumberOfAssignedProcesses = 64;
    if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, &list, sizeof list, NULL))
        return;
    *count = list.h.NumberOfProcessIdsInList;
    for (i = 0; i < list.h.NumberOfProcessIdsInList && i < 64; i++) {
        proc_t p;
        WCHAR *base;
        char u[MAX_PATH];
        proc_open(&p, (DWORD)list.h.ProcessIdList[i]);
        base = wcsrchr(p.image, L'\\');
        WideCharToMultiByte(CP_UTF8, 0, base ? base + 1 : p.image, -1, u, sizeof u, NULL, NULL);
        sb_printf(names, "%s%s", names->len ? "," : "", u[0] ? u : "?");
        proc_close(&p);
    }
}

static DWORD active_processes(HANDLE job)
{
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION ai;
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &ai, sizeof ai, NULL))
        return (DWORD)-1;
    return ai.ActiveProcesses;
}

static int run_one(const char *line, const char *outdir, DWORD watchdog_s)
{
    char row[64] = "", outp[MAX_PATH], armp[MAX_PATH], errp[MAX_PATH];
    const char *r = strstr(line, "row=");
    WCHAR cmd[4096], werr[MAX_PATH];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    HANDLE job, errf;
    DWORD code = 0, w, active = 0, left = 0, assign_err = 0;
    BOOL assigned, created;
    LONG64 t0, t1, t_leftover_wait = 0;
    int watchdog_fired = 0, cleanup_ok;
    sbuf names;
    FILE *af;

    if (r)
        sscanf(r + 4, "%63[^ \t\r\n]", row);
    if (strstr(line, " watchdog=")) /* a per-row watchdog from the manifest */
        watchdog_s = (DWORD)atoi(strstr(line, " watchdog=") + 10);
    if (!row[0])
        return 0;
    snprintf(outp, sizeof outp, "%s\\%s.jsonl", outdir, row);
    snprintf(armp, sizeof armp, "%s\\%s.arm.jsonl", outdir, row);
    snprintf(errp, sizeof errp, "%s\\%s.err.txt", outdir, row);
    {
        WCHAR wl[3000], wo[MAX_PATH];
        MultiByteToWideChar(CP_UTF8, 0, line, -1, wl, 3000);
        MultiByteToWideChar(CP_UTF8, 0, outp, -1, wo, MAX_PATH);
        swprintf(cmd, 4096, L"\"%ls\" run %ls out=%ls", g_self_exe, wl, wo);
    }
    MultiByteToWideChar(CP_UTF8, 0, errp, -1, werr, MAX_PATH);
    errf = CreateFileW(werr, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, NULL);
    job = CreateJobObjectW(NULL, NULL);
    memset(&li, 0, sizeof li);
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job)
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = NULL;
    si.hStdOutput = errf;
    si.hStdError = errf;
    t0 = ticks();
    created = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    if (!created) {
        code = GetLastError();
        assigned = FALSE;
    } else {
        assigned = job && AssignProcessToJobObject(job, pi.hProcess);
        assign_err = assigned ? 0 : GetLastError();
        ResumeThread(pi.hThread);
        w = WaitForSingleObject(pi.hProcess, watchdog_s * 1000);
        if (w != WAIT_OBJECT_0) {
            watchdog_fired = 1;
            if (job)
                TerminateJobObject(job, 0xdead);
            else
                TerminateProcess(pi.hProcess, 0xdead);
            WaitForSingleObject(pi.hProcess, 5000);
        }
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    t1 = ticks();
    if (errf != INVALID_HANDLE_VALUE)
        CloseHandle(errf);
    /* retirement: every process the arm started (its host, children, helpers) must end */
    sb_init(&names);
    if (job && assigned) {
        LONG64 end = ticks() + 5 * g_qpf.QuadPart;
        while ((active = active_processes(job)) != 0 && active != (DWORD)-1 && ticks() < end)
            Sleep(50);
        t_leftover_wait = ticks() - t1;
        if (active && active != (DWORD)-1) {
            job_leftovers(job, &names, &left);
            TerminateJobObject(job, 0xdeaf);
        }
    }
    if (job)
        CloseHandle(job);
    cleanup_ok = created && assigned && !watchdog_fired && active == 0;
    af = fopen(armp, "wb");
    if (af) {
        rec_set_output(af);
        {
            char probe[32] = "-";
            const char *pp = strstr(line, "probe=");
            if (pp)
                sscanf(pp + 6, "%31[^ \t\r\n]", probe);
            rec_set_context(row, probe, "-");
        }
        rec_begin("supervisor");
        rec_str("line", line);
        rec_bool("started", created);
        rec_bool("in_job", assigned);
        if (!assigned)
            rec_int("assign_err", assign_err);
        rec_hex("exit_code", code);
        rec_bool("watchdog_fired", watchdog_fired);
        rec_int("watchdog_s", watchdog_s);
        rec_int("t_start", t0);
        rec_int("t_end", t1);
        rec_int("leftover_wait_ticks", t_leftover_wait);
        rec_int("leftover_processes", (long long)active == (DWORD)-1 ? -1 : (long long)active);
        rec_str("leftover_images", names.p ? names.p : "");
        rec_bool("cleanup_ok", cleanup_ok);
        rec_end();
        fclose(af);
        rec_set_output(NULL);
    }
    printf("%s exit=%lu cleanup=%s watchdog=%d\n", row, (unsigned long)code, cleanup_ok ? "ok" : "FAILED",
           watchdog_fired);
    fflush(stdout);
    sb_free(&names);
    return cleanup_ok && code <= 1;
}

static int run_batch(void)
{
    const char *rows = arg("rows", ""), *outdir = arg("outdir", ".");
    DWORD watchdog = (DWORD)arg_int("watchdog", 240);
    FILE *f = fopen(rows, "rb");
    char line[3000];
    int n = 0, good = 0;

    if (!f)
        return 4;
    CreateDirectoryA(outdir, NULL);
    while (fgets(line, sizeof line, f)) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r'))
            line[--l] = 0;
        if (!l || line[0] == '#')
            continue;
        n++;
        good += run_one(line, outdir, watchdog);
    }
    fclose(f);
    printf("batch: %d arms, %d clean\n", n, good);
    return good == n ? 0 : 1;
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "";
    WCHAR *slash;

    g_argc = argc;
    g_argv = argv;
    QueryPerformanceFrequency(&g_qpf);
    GetModuleFileNameW(NULL, g_self_exe, MAX_PATH);
    wcscpy(g_child_exe, g_self_exe);
    slash = wcsrchr(g_child_exe, L'\\');
    wcscpy(slash ? slash + 1 : g_child_exe, L"conchild.exe");

    if (strcmp(cmd, "run") == 0)
        return run_arm();
    if (strcmp(cmd, "batch") == 0)
        return run_batch();
    if (strcmp(cmd, "owner") == 0)
        return run_owner();
    if (strcmp(cmd, "stdio-inner") == 0)
        return api_load() ? run_stdio_inner() : 4;
    if (strcmp(cmd, "attach-helper") == 0)
        return run_attach_helper();
    if (strcmp(cmd, "jobworker") == 0)
        return run_jobworker();
    if (strcmp(cmd, "relay") == 0)
        return run_relay();
    fprintf(stderr, "usage: conprobe run|batch ... (see the comment at the top of main.c)\n");
    return 4;
}
