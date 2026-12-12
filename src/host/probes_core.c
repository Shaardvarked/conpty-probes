/* The core probes: environment, preconditions, output EOF, closing input (a factorial),
 * control events, quick exits, CreatePseudoConsoleAsUser, standard handles, handle leaks, owner
 * death, and the record ring's own failure-injection test. */
#include "common.h"

#include <tlhelp32.h>

/* ---------- arm helpers ---------- */

int arm_start(arm_t *a, const sess_opts *o, const char *mode_args, int null_std, BOOL inherit)
{
    memset(a, 0, sizeof *a);
    a->ring_ok = ring_create(&a->rh);
    a->ev_ok = events_create(&a->ev);
    rec_begin("arm-setup");
    rec_bool("ring_ok", a->ring_ok);
    rec_str("ring", a->rh.name);
    rec_bool("events_ok", a->ev_ok);
    rec_end();
    if (!a->ring_ok || !a->ev_ok)
        return 0;
    a->opened = sess_open(&a->s, o);
    sess_rec_create(&a->s);
    if (!a->opened)
        return 0;
    if (!mode_args)
        return 1;
    return sess_spawn(&a->s, mode_args, &a->rh, a->ev.base, null_std, inherit);
}

LONG64 arm_wait_ready(arm_t *a, DWORD timeout_ms)
{
    LONG64 t0 = ticks(), idx = ring_wait(&a->rh, "READY", 1, timeout_ms);

    rec_begin("ready");
    rec_bool("seen", idx != 0);
    rec_int("ring_index", idx);
    rec_int("t_waited_from", t0);
    rec_int("t", ticks());
    rec_end();
    return idx;
}

void arm_wait3(arm_t *a, LONG64 t0, DWORD deadline_ms, int poll1ms, const char *label)
{
    session *s = &a->s;
    HANDLE hs[3];
    int done[3] = {0, 0, 0}, have[3], i;
    LONG64 seen[3] = {0, 0, 0}, end = t0 + (LONG64)deadline_ms * g_qpf.QuadPart / 1000;
    static const char *names[3] = {"child_exit", "host_exit", "eof"};

    hs[0] = s->child.h;
    hs[1] = s->host.h;
    hs[2] = s->reader;
    for (i = 0; i < 3; i++)
        have[i] = hs[i] != NULL;
    for (;;) {
        LONG64 now = ticks();
        int pending = 0;
        for (i = 0; i < 3; i++)
            if (have[i] && !done[i] && WaitForSingleObject(hs[i], 0) == WAIT_OBJECT_0) {
                done[i] = 1;
                seen[i] = ticks();
            }
        for (i = 0; i < 3; i++)
            pending += have[i] && !done[i];
        if (!pending || now >= end)
            break;
        if (poll1ms) {
            Sleep(1);
        } else {
            HANDLE w[3];
            int nw = 0;
            DWORD left = (DWORD)((end - now) * 1000 / g_qpf.QuadPart) + 1;
            for (i = 0; i < 3; i++)
                if (have[i] && !done[i])
                    w[nw++] = hs[i];
            WaitForMultipleObjects((DWORD)nw, w, FALSE, left);
        }
    }
    rec_begin("waits");
    rec_str("label", label);
    rec_int("t0", t0);
    rec_int("deadline_ms", deadline_ms);
    rec_bool("poll1ms", poll1ms);
    for (i = 0; i < 3; i++) {
        char k[48];
        snprintf(k, sizeof k, "%s_observable", names[i]);
        rec_bool(k, have[i]);
        snprintf(k, sizeof k, "%s_seen", names[i]);
        rec_bool(k, done[i]);
        if (done[i]) {
            snprintf(k, sizeof k, "%s_t", names[i]);
            rec_int(k, seen[i]);
        }
    }
    EnterCriticalSection(&s->lock);
    if (s->eof) {
        rec_int("eof_reader_t", s->eof_t);
        rec_int("eof_err", s->eof_err);
    }
    LeaveCriticalSection(&s->lock);
    rec_proc("child", &s->child, 0);
    rec_proc("host", &s->host, 0);
    rec_end();
}

void arm_wait_child(arm_t *a, DWORD timeout_ms, DWORD extra_ms, const char *label)
{
    LONG64 elapsed;

    if (a->s.child.h)
        WaitForSingleObject(a->s.child.h, timeout_ms);
    elapsed = (ticks() - a->s.t_spawn) * 1000 / g_qpf.QuadPart;
    arm_wait3(a, a->s.t_spawn, (DWORD)(elapsed > 0 ? elapsed : 0) + extra_ms, 0, label);
}

int arm_finish(arm_t *a)
{
    int clean = 1;

    if (a->opened || a->s.lock_ok) {
        sess_export(&a->s, "session");
        clean = sess_end(&a->s);
    }
    if (a->ring_ok)
        ring_export(&a->rh);
    events_destroy(&a->ev);
    ring_destroy(&a->rh);
    return clean ? ST_OK : ST_CLEANUP_FAILED;
}

void rec_op(const char *name, int available, HRESULT hr, LONG64 t0, LONG64 t1, const char *note)
{
    rec_begin("op");
    rec_str("op", name);
    rec_bool("available", available);
    if (available)
        rec_hex("hresult", (unsigned long)hr);
    rec_int("t0", t0);
    rec_int("t1", t1);
    if (note && *note)
        rec_str("note", note);
    rec_end();
}

static int setup_failed(arm_t *a)
{
    arm_finish(a);
    return ST_SETUP_FAILED;
}

/* ---------- env ---------- */

static void reg_str(HKEY k, const char *name, char *out, DWORD n)
{
    DWORD type = 0;
    out[0] = 0;
    if (RegQueryValueExA(k, name, NULL, &type, (BYTE *)out, &n) != ERROR_SUCCESS || type != REG_SZ)
        out[0] = 0;
}

static int token_elevated(int *ok)
{
    HANDLE t;
    TOKEN_ELEVATION e;
    DWORD n = 0;

    *ok = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t))
        return 0;
    *ok = GetTokenInformation(t, TokenElevation, &e, sizeof e, &n);
    CloseHandle(t);
    return *ok && e.TokenIsElevated;
}

int probe_env(void)
{
    static const char *exports[] = {"CreatePseudoConsole",   "ResizePseudoConsole",   "ClosePseudoConsole",
                                    "ReleasePseudoConsole",  "ClearPseudoConsole",    "ShowHidePseudoConsole",
                                    "ReparentPseudoConsole", "CreatePseudoConsoleAsUser"};
    static const char *dll_exports[] = {
        "ConptyCreatePseudoConsole",   "ConptyCreatePseudoConsoleAsUser", "ConptyResizePseudoConsole",
        "ConptyClosePseudoConsole",    "ConptyClearPseudoConsole",        "ConptyShowHidePseudoConsole",
        "ConptyReparentPseudoConsole", "ConptyReleasePseudoConsole",      "ConptyPackPseudoConsole",
        "ConptyDuplicateHostProcessHandle"};
    HKEY k;
    char s[256], name[96], hex[80];
    DWORD ubr = 0, n = sizeof ubr, sid = 0;
    BOOL in_job = FALSE;
    SYSTEM_INFO si;
    WCHAR sys[MAX_PATH], path[MAX_PATH];
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll"), kb = GetModuleHandleW(L"kernelbase.dll");
    size_t i;
    int elev_ok, elevated = token_elevated(&elev_ok), sid_ok, job_ok;
    arm_t a;
    sess_opts o;
    int st;

    rec_begin("env");
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ, &k) ==
        ERROR_SUCCESS) {
        reg_str(k, "ProductName", s, sizeof s);
        rec_str("product", s);
        reg_str(k, "DisplayVersion", s, sizeof s);
        rec_str("display_version", s);
        reg_str(k, "EditionID", s, sizeof s);
        rec_str("edition", s);
        reg_str(k, "InstallationType", s, sizeof s);
        rec_str("installation_type", s);
        reg_str(k, "CurrentBuild", s, sizeof s);
        rec_str("build", s);
        if (RegQueryValueExA(k, "UBR", NULL, NULL, (BYTE *)&ubr, &n) == ERROR_SUCCESS)
            rec_int("ubr", ubr);
        RegCloseKey(k);
    }
    GetNativeSystemInfo(&si);
    rec_int("native_arch", si.wProcessorArchitecture);
    GetSystemDirectoryW(sys, MAX_PATH);
    swprintf(path, MAX_PATH, L"%ls\\conhost.exe", sys);
    file_version(path, s, sizeof s);
    rec_str("conhost_version", s);
    if (file_sha256(path, hex, sizeof hex))
        rec_str("conhost_sha256", hex);
    swprintf(path, MAX_PATH, L"%ls\\kernelbase.dll", sys);
    file_version(path, s, sizeof s);
    rec_str("kernelbase_version", s);
    for (i = 0; i < sizeof exports / sizeof *exports; i++) {
        snprintf(name, sizeof name, "kernel32_%s", exports[i]);
        rec_bool(name, GetProcAddress(k32, exports[i]) != NULL);
        snprintf(name, sizeof name, "kernelbase_%s", exports[i]);
        rec_bool(name, kb && GetProcAddress(kb, exports[i]) != NULL);
    }
    rec_str("api", g_api.from_dll ? "conpty.dll" : "kernel32");
    if (g_api.from_dll) {
        WCHAR oc[MAX_PATH], *slash;
        rec_wstr("dll_file", wcsrchr(g_api.dll_path, L'\\') ? wcsrchr(g_api.dll_path, L'\\') + 1 : g_api.dll_path);
        file_version(g_api.dll_path, s, sizeof s);
        rec_str("dll_version", s);
        if (file_sha256(g_api.dll_path, hex, sizeof hex))
            rec_str("dll_sha256", hex);
        for (i = 0; i < sizeof dll_exports / sizeof *dll_exports; i++) {
            snprintf(name, sizeof name, "dll_%s", dll_exports[i]);
            rec_bool(name, g_api.dll && GetProcAddress(g_api.dll, dll_exports[i]) != NULL);
        }
        wcscpy(oc, g_api.dll_path);
        slash = wcsrchr(oc, L'\\');
        wcscpy(slash ? slash + 1 : oc, L"OpenConsole.exe");
        rec_bool("openconsole_beside_dll", GetFileAttributesW(oc) != INVALID_FILE_ATTRIBUTES);
        if (GetFileAttributesW(oc) != INVALID_FILE_ATTRIBUTES) {
            file_version(oc, s, sizeof s);
            rec_str("openconsole_version", s);
            if (file_sha256(oc, hex, sizeof hex))
                rec_str("openconsole_sha256", hex);
        }
    }
    rec_str("showhide_abi", abi_name(g_api.showhide_abi));
    sid_ok = ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    rec_bool("session_id_ok", sid_ok);
    if (sid_ok)
        rec_int("session_id", sid);
    else
        rec_int("session_id_err", GetLastError());
    job_ok = IsProcessInJob(GetCurrentProcess(), NULL, &in_job);
    rec_bool("in_job_ok", job_ok);
    if (job_ok)
        rec_bool("in_job", in_job);
    rec_bool("elevation_ok", elev_ok);
    if (elev_ok)
        rec_bool("elevated", elevated);
    rec_int("qpf", g_qpf.QuadPart);
    rec_bool("has_console_window", GetConsoleWindow() != NULL);
    rec_end();

    /* which host binary actually runs */
    sess_default_opts(&o);
    if (!arm_start(&a, &o, "short", 1, FALSE))
        return setup_failed(&a);
    arm_wait_child(&a, 5000, 300, "after-spawn");
    rec_begin("host");
    rec_wstr("image_file", wcsrchr(a.s.host.image, L'\\') ? wcsrchr(a.s.host.image, L'\\') + 1 : a.s.host.image);
    {
        WCHAR sysdir[MAX_PATH];
        GetSystemDirectoryW(sysdir, MAX_PATH);
        rec_bool("image_in_system32", _wcsnicmp(a.s.host.image, sysdir, wcslen(sysdir)) == 0);
    }
    if (a.s.host.image[0]) {
        file_version(a.s.host.image, s, sizeof s);
        rec_str("version", s);
        if (file_sha256(a.s.host.image, hex, sizeof hex))
            rec_str("sha256", hex);
    }
    rec_end();
    sess_close(&a.s, 10000);
    sess_wait_eof(&a.s, 5000);
    st = arm_finish(&a);
    return st;
}

/* ---------- preconditions for later phases ---------- */

int probe_precond(void)
{
    arm_t a;
    sess_opts o;
    int elev_ok, elevated = token_elevated(&elev_ok), st;
    BOOL in_job = FALSE;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    WCHAR cmd[1024];
    DWORD code = 0;
    char line[256];

    rec_begin("precond");
    rec_bool("elevation_ok", elev_ok);
    rec_bool("elevated", elevated);
    rec_bool("in_job_ok", IsProcessInJob(GetCurrentProcess(), NULL, &in_job));
    rec_bool("in_job", in_job);
    rec_end();

    /* can a process outside the pseudoconsole attach to its child's console? */
    sess_default_opts(&o);
    if (!arm_start(&a, &o, "idle", 1, FALSE))
        return setup_failed(&a);
    if (!arm_wait_ready(&a, 10000)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    swprintf(cmd, 1024, L"\"%ls\" attach-helper pid=%lu ring=%hs", g_self_exe, (unsigned long)a.s.pi.dwProcessId,
             a.rh.name);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, DETACHED_PROCESS, NULL, NULL, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 10000);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        rec_begin("attach-helper");
        rec_bool("started", 1);
        rec_hex("exit_code", code);
        if (ring_find_last(&a.rh, "ATTACH", line, sizeof line))
            rec_str("result", line);
        rec_end();
    } else {
        rec_begin("attach-helper");
        rec_bool("started", 0);
        rec_int("err", GetLastError());
        rec_end();
    }
    sess_close(&a.s, 10000);
    sess_wait_eof(&a.s, 5000);
    st = arm_finish(&a);
    return st;
}

int run_attach_helper(void)
{
    ring_host rh;
    DWORD pid = (DWORD)arg_int("pid", 0), list[64], n = 0;
    BOOL ok;
    DWORD err;

    if (!ring_attach_writer(&rh, arg("ring", "")))
        return 2;
    FreeConsole();
    ok = AttachConsole(pid);
    err = ok ? 0 : GetLastError();
    if (ok)
        n = GetConsoleProcessList(list, 64);
    ring_emit(&rh, 5, "ATTACH ok=%d err=%lu members=%lu", ok, (unsigned long)err, (unsigned long)n);
    if (ok)
        FreeConsole();
    return ok ? 0 : 1;
}

/* ---------- output EOF ---------- */

int probe_eof(const char *arm)
{
    arm_t a;
    sess_opts o;
    int rel = strcmp(arm, "release") == 0;
    HRESULT hr = 0;
    LONG64 t0 = 0, t1 = 0;

    if (rel && !g_api.release) {
        rec_begin("unsupported");
        rec_str("why", "no release function");
        rec_end();
        return ST_UNSUPPORTED;
    }
    sess_default_opts(&o);
    if (!arm_start(&a, &o, "short", 1, FALSE))
        return setup_failed(&a);
    if (rel) {
        t0 = ticks();
        hr = g_api.release(a.s.pc);
        t1 = ticks();
        rec_op("release", 1, hr, t0, t1, "right after spawn");
    }
    /* no Close until the waits have ended */
    arm_wait3(&a, a.s.t_spawn, 5000, 0, "before-close");
    rec_sample("before-close", &a.s);
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}

/* ---------- closing input: the factorial ---------- */

/* Arms: CHILD-INPUT-HANDLE[-ORDER][-exact[-da1|-events]]
 *   CHILD  idle | readfile | readconsole
 *   INPUT  closed | open
 *   HANDLE retained | released
 *   ORDER  closefirst | releasefirst (when closed and released)
 *   -exact an earlier harness exactly: no DA1 or CPR answers, polling every 1 ms; -exact-da1
 *          answers DA1, -exact-events waits on events instead of polling. */
int probe_inputclose(const char *arm)
{
    char child[32] = "", input[16] = "", handle[16] = "", rest[64] = "";
    char mode[64];
    arm_t a;
    sess_opts o;
    int closed, released, release_first = 0, exact = 0, poll1ms = 0, st;
    LONG64 t0;

    if (sscanf(arm, "%31[a-z]-%15[a-z]-%15[a-z]-%63s", child, input, handle, rest) < 3) {
        rec_begin("unsupported");
        rec_str("why", "bad arm");
        rec_end();
        return ST_UNSUPPORTED;
    }
    closed = strcmp(input, "closed") == 0;
    released = strcmp(handle, "released") == 0;
    if (strstr(rest, "releasefirst"))
        release_first = 1;
    if (strstr(rest, "exact"))
        exact = 1;
    if (released && !g_api.release) {
        rec_begin("unsupported");
        rec_str("why", "no release function");
        rec_end();
        return ST_UNSUPPORTED;
    }
    sess_default_opts(&o);
    if (exact) {
        poll1ms = !strstr(rest, "events");
        o.start.cpr = o.app.cpr = CPR_SILENT;
        if (!strstr(rest, "da1"))
            o.start.da1 = o.app.da1 = DA1_SILENT;
    }
    if (strcmp(child, "idle") == 0)
        snprintf(mode, sizeof mode, "idle");
    else
        snprintf(mode, sizeof mode, "stdin api=%s", child);
    if (!arm_start(&a, &o, mode, 1, FALSE))
        return setup_failed(&a);
    if (!arm_wait_ready(&a, 10000)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    sess_set_phase(&a.s, 1);
    Sleep(200);
    /* the barrier: time zero; only this arm's interventions follow */
    t0 = ticks();
    rec_begin("barrier");
    rec_int("t", t0);
    rec_bool("close_input", closed);
    rec_bool("release", released);
    rec_bool("release_first", release_first);
    rec_end();
    if (released && release_first) {
        LONG64 r0 = ticks();
        HRESULT hr = g_api.release(a.s.pc);
        rec_op("release", 1, hr, r0, ticks(), "");
    }
    if (closed)
        sess_close_input(&a.s, 1);
    if (released && !release_first) {
        LONG64 r0 = ticks();
        HRESULT hr = g_api.release(a.s.pc);
        rec_op("release", 1, hr, r0, ticks(), "");
    }
    arm_wait3(&a, t0, 5000, poll1ms, "from-barrier");
    rec_sample("before-close", &a.s);
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    st = arm_finish(&a);
    return st;
}

int probe_closeinput(const char *arm)
{
    char farm[64];
    snprintf(farm, sizeof farm, "%s-closed-retained", arm);
    return probe_inputclose(farm);
}

/* ---------- control events ---------- */

int probe_ctrl(const char *arm)
{
    arm_t a;
    sess_opts o;
    LONG64 t;

    sess_default_opts(&o);
    if (!arm_start(&a, &o, "ctrl", 1, FALSE))
        return setup_failed(&a);
    if (!arm_wait_ready(&a, 10000)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    sess_set_phase(&a.s, 1);
    Sleep(200);
    t = ticks();
    sess_write(&a.s, "\x03", 1, "ctrl-c", 1);
    rec_op("type-ctrl-c", 1, S_OK, t, ticks(), "");
    Sleep(1000);
    rec_sample("before-close", &a.s);
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}

/* ---------- quick exits ---------- */

/* Arms: lingerN-norelease|release, payload-norelease|release */
int probe_quickexit(const char *arm)
{
    arm_t a;
    sess_opts o;
    char mode[48];
    int rel = strstr(arm, "-release") != NULL, payload = strncmp(arm, "payload", 7) == 0, linger = 0;
    size_t off = 0;
    LONG64 seen_t = 0;
    const char *marker = payload ? "QX-END" : "QUICK-MARKER";

    if (rel && !g_api.release) {
        rec_begin("unsupported");
        rec_str("why", "no release function");
        rec_end();
        return ST_UNSUPPORTED;
    }
    if (payload)
        snprintf(mode, sizeof mode, "payload lines=20");
    else {
        sscanf(arm, "linger%d", &linger);
        snprintf(mode, sizeof mode, "linger ms=%d", linger);
    }
    sess_default_opts(&o);
    if (!arm_start(&a, &o, mode, 1, FALSE))
        return setup_failed(&a);
    if (rel) {
        LONG64 t0 = ticks();
        HRESULT hr = g_api.release(a.s.pc);
        rec_op("release", 1, hr, t0, ticks(), "right after spawn");
    }
    arm_wait3(&a, a.s.t_spawn, 5000, 0, "before-close");
    rec_begin("marker");
    rec_str("marker", marker);
    rec_bool("seen_before_close", sess_output_has(&a.s, marker, &off, &seen_t));
    if (seen_t) {
        rec_int("offset", (long long)off);
        rec_int("t", seen_t);
    }
    rec_end();
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    rec_begin("marker-final");
    rec_bool("seen", sess_output_has(&a.s, marker, NULL, NULL));
    rec_end();
    return arm_finish(&a);
}

/* ---------- CreatePseudoConsoleAsUser with our own token ---------- */

int probe_asuser(const char *arm)
{
    arm_t a;
    sess_opts o;
    HANDLE t = NULL, dup = NULL;
    int st;

    if (!g_api.asuser) {
        rec_begin("unsupported");
        rec_str("why", "no CreatePseudoConsoleAsUser");
        rec_end();
        return ST_UNSUPPORTED;
    }
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY, &t) ||
        !DuplicateTokenEx(t, MAXIMUM_ALLOWED, NULL, SecurityImpersonation, TokenPrimary, &dup)) {
        rec_begin("error");
        rec_str("what", "token");
        rec_int("err", GetLastError());
        rec_end();
        if (t)
            CloseHandle(t);
        return ST_SETUP_FAILED;
    }
    sess_default_opts(&o);
    o.use_asuser = 1;
    o.token = dup;
    if (!arm_start(&a, &o, "short", 1, FALSE)) {
        CloseHandle(dup);
        CloseHandle(t);
        return setup_failed(&a);
    }
    arm_wait_child(&a, 5000, 300, "before-close");
    rec_begin("marker");
    rec_bool("seen_before_close", sess_output_has(&a.s, "SHORT-MARKER", NULL, NULL));
    rec_end();
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    st = arm_finish(&a);
    CloseHandle(dup);
    CloseHandle(t);
    return st;
}

/* ---------- standard handles ---------- */

/* The inner host of probe_stdio: its own stdout and stderr are a file. Exit code bits:
 * 1 STDOUT-MARK and 2 STDERR-MARK reached the pseudoconsole output; 4 setup failed. */
int run_stdio_inner(void)
{
    const char *arm = arg("arm", "");
    int null_std = strncmp(arm, "nullstd", 7) == 0;
    BOOL inherit = strstr(arm, "-inherit") != NULL;
    ring_host rh;
    session s;
    sess_opts o;
    int bits = 0;

    if (!ring_attach_writer(&rh, arg("ring", "")))
        return 4;
    sess_default_opts(&o);
    if (!sess_open(&s, &o) || !sess_spawn(&s, "stdio", &rh, NULL, null_std, inherit)) {
        sess_end(&s);
        return 4;
    }
    WaitForSingleObject(s.child.h, 5000);
    Sleep(300);
    sess_close(&s, 10000);
    sess_wait_eof(&s, 5000);
    if (sess_output_has(&s, "STDOUT-MARK", NULL, NULL))
        bits |= 1;
    if (sess_output_has(&s, "STDERR-MARK", NULL, NULL))
        bits |= 2;
    sess_end(&s);
    return bits;
}

static char *read_all(const WCHAR *path, size_t *n)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, 0, NULL);
    DWORD size, got = 0;
    char *b;

    *n = 0;
    if (h == INVALID_HANDLE_VALUE)
        return NULL;
    size = GetFileSize(h, NULL);
    b = malloc((size_t)size + 1);
    if (b && ReadFile(h, b, size, &got, NULL))
        b[got] = 0;
    else if (b)
        b[0] = 0;
    CloseHandle(h);
    *n = got;
    return b;
}

int probe_stdio(const char *arm)
{
    ring_host rh;
    WCHAR dir[MAX_PATH], path[MAX_PATH], cmd[2048];
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE f;
    DWORD code = 0;
    char *text;
    size_t n;

    if (!ring_create(&rh))
        return ST_SETUP_FAILED;
    GetTempPathW(MAX_PATH, dir);
    swprintf(path, MAX_PATH, L"%lsconprobe-%lu-stdio.txt", dir, (unsigned long)GetCurrentProcessId());
    f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, 0, NULL);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = NULL;
    si.hStdOutput = f;
    si.hStdError = f;
    swprintf(cmd, 2048, L"\"%ls\" stdio-inner arm=%hs ring=%hs dll=%hs showhide_abi=%hs", g_self_exe, arm, rh.name,
             arg("dll", ""), arg("showhide_abi", ""));
    if (f == INVALID_HANDLE_VALUE || !CreateProcessW(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        rec_begin("error");
        rec_str("what", "inner host did not start");
        rec_int("err", GetLastError());
        rec_end();
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        ring_destroy(&rh);
        return ST_SETUP_FAILED;
    }
    CloseHandle(f);
    if (WaitForSingleObject(pi.hProcess, 30000) != WAIT_OBJECT_0)
        TerminateProcess(pi.hProcess, 98);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    text = read_all(path, &n);
    rec_begin("stdio");
    rec_hex("inner_exit_code", code);
    rec_bool("inner_setup_failed", (code & 4) != 0 || code > 7);
    rec_bool("stdout_mark_in_pseudoconsole", (code & 1) != 0 && code <= 7);
    rec_bool("stderr_mark_in_pseudoconsole", (code & 2) != 0 && code <= 7);
    rec_bool("stdout_mark_in_host_file", text && strstr(text, "STDOUT-MARK") != NULL);
    rec_bool("stderr_mark_in_host_file", text && strstr(text, "STDERR-MARK") != NULL);
    rec_end();
    free(text);
    DeleteFileW(path);
    ring_export(&rh);
    ring_destroy(&rh);
    return ST_OK;
}

/* ---------- handle leaks ---------- */

int probe_leak(const char *arm)
{
    enum { N = 20 };
    int i, failed = 0, clean_all = 1;

    for (i = 0; i < N; i++) {
        session s;
        sess_opts o;
        DWORD before = 0, after = 0, code = 0;
        int hb = GetProcessHandleCount(GetCurrentProcess(), &before), ha, hstate = PS_UNOBSERVED, ok;

        sess_default_opts(&o);
        ok = sess_open(&s, &o) && sess_spawn(&s, "short", NULL, NULL, 1, FALSE);
        if (ok) {
            WaitForSingleObject(s.child.h, 5000);
            sess_close(&s, 10000);
            sess_wait_eof(&s, 5000);
            hstate = proc_state(&s.host, 2000, &code);
        } else {
            failed++;
        }
        clean_all &= sess_end(&s);
        ha = GetProcessHandleCount(GetCurrentProcess(), &after);
        rec_begin("cycle");
        rec_int("i", i);
        rec_bool("ok", ok);
        if (hb && ha)
            rec_int("handle_delta", (long long)after - (long long)before);
        else
            rec_null("handle_delta");
        rec_str("host_state_2s_after_close", ps_name(hstate));
        rec_end();
    }
    rec_begin("leak");
    rec_int("cycles", N);
    rec_int("failed", failed);
    rec_end();
    return clean_all ? ST_OK : ST_CLEANUP_FAILED;
}

/* ---------- owner death ---------- */

int run_owner(void)
{
    ring_host rh;
    session s;
    sess_opts o;

    if (!ring_attach_writer(&rh, arg("ring", "")))
        return 2;
    if (!api_load())
        return 3;
    sess_default_opts(&o);
    if (!sess_open(&s, &o) || !sess_spawn(&s, "alive", &rh, NULL, 1, FALSE)) {
        ring_emit(&rh, 4, "OWNER-FAILED hr=0x%08lx", (unsigned long)s.create_hr);
        return 3;
    }
    ring_emit(&rh, 4, "OWNER child=%lu host=%lu", (unsigned long)s.pi.dwProcessId, (unsigned long)s.host.pid);
    Sleep(60000);
    return 0;
}

int probe_ownerdeath(const char *arm)
{
    static const DWORD offsets[] = {0, 5, 10, 25, 50, 100, 250, 500, 1000, 2000};
    ring_host rh;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    WCHAR cmd[2048];
    char line[200];
    unsigned long child_pid = 0, host_pid = 0;
    proc_t child, host;
    LONG64 t0, idx;
    size_t i;
    BOOL term;
    DWORD term_err;
    int clean = 1;

    if (!ring_create(&rh))
        return ST_SETUP_FAILED;
    swprintf(cmd, 2048, L"\"%ls\" owner ring=%hs dll=%hs showhide_abi=%hs", g_self_exe, rh.name, arg("dll", ""),
             arg("showhide_abi", ""));
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        rec_begin("error");
        rec_str("what", "owner did not start");
        rec_int("err", GetLastError());
        rec_end();
        ring_destroy(&rh);
        return ST_SETUP_FAILED;
    }
    idx = ring_wait(&rh, "OWNER", 1, 10000);
    ring_wait(&rh, "READY", 1, 5000);
    if (idx && ring_find_last(&rh, "OWNER child=", line, sizeof line))
        sscanf(line, "OWNER child=%lu host=%lu", &child_pid, &host_pid);
    proc_open(&child, child_pid);
    proc_open(&host, host_pid);
    rec_begin("owner");
    rec_bool("reported", child_pid != 0);
    rec_bool("child_handle", child.h != NULL);
    rec_bool("host_handle", host.h != NULL);
    rec_wstr("child_image", wcsrchr(child.image, L'\\') ? wcsrchr(child.image, L'\\') + 1 : child.image);
    rec_wstr("host_image", wcsrchr(host.image, L'\\') ? wcsrchr(host.image, L'\\') + 1 : host.image);
    rec_end();
    rec_begin("sample");
    rec_str("label", "before");
    rec_proc("child", &child, 0);
    rec_proc("host", &host, 0);
    rec_end();
    Sleep(300);
    t0 = ticks();
    term = TerminateProcess(pi.hProcess, 9);
    term_err = term ? 0 : GetLastError();
    rec_begin("terminate-owner");
    rec_int("t", t0);
    rec_bool("ok", term);
    rec_int("err", term_err);
    rec_end();
    for (i = 0; i < sizeof offsets / sizeof *offsets; i++) {
        while ((ticks() - t0) * 1000 / g_qpf.QuadPart < (LONG64)offsets[i])
            Sleep(1);
        rec_begin("sample");
        rec_int("offset_ms", offsets[i]);
        rec_int("t", ticks());
        rec_proc("child", &child, 0);
        rec_proc("host", &host, 0);
        rec_proc("owner", &(proc_t){pi.dwProcessId, pi.hProcess, 0, {0}}, 0);
        rec_end();
    }
    if (proc_state(&child, 0, NULL) == PS_LIVE) {
        TerminateProcess(child.h, 99);
        clean = 0;
    }
    if (proc_state(&host, 0, NULL) == PS_LIVE) {
        TerminateProcess(host.h, 99);
        clean = 0;
    }
    rec_begin("leftover");
    rec_bool("terminated_any", !clean);
    rec_end();
    proc_close(&child);
    proc_close(&host);
    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    ring_export(&rh);
    ring_destroy(&rh);
    return ST_OK;
}

/* ---------- the ring's failure-injection test ---------- */

int probe_shmtest(const char *arm)
{
    ring_host rh;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    WCHAR cmd[1024];
    DWORD code = 0;
    char die[64] = "";

    if (!ring_create(&rh))
        return ST_SETUP_FAILED;
    if (strncmp(arm, "die-", 4) == 0)
        snprintf(die, sizeof die, " die=%s:3", arm + 4);
    swprintf(cmd, 1024, L"\"%ls\" shmtest ring=%hs n=5%hs", g_child_exe, rh.name, die);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        ring_destroy(&rh);
        return ST_SETUP_FAILED;
    }
    WaitForSingleObject(pi.hProcess, 10000);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    rec_begin("shmtest");
    rec_str("die", die[0] ? die + 5 : "none");
    rec_hex("exit_code", code);
    rec_end();
    ring_export(&rh);
    ring_destroy(&rh);
    return ST_OK;
}
