/* conprobe: measures how the Windows pseudoconsole (ConPTY) behaves on the machine it runs on.
 *
 * Usage: conprobe PROBE     (one of: env leak eof closeinput ctrl render render1 render1-noanswer
 *                            ops asuser quickexit ownerdeath stdio all)
 *
 * With the environment variable CONPROBE_DLL set to the path of a conpty.dll, the probes use
 * that DLL's Conpty* functions instead of kernel32's. The DLL starts the OpenConsole.exe beside
 * it (or in an x64/arm64 subfolder), and the inbox conhost.exe when there is none.
 *
 * Each probe prints one JSON object per line on standard output. Times are milliseconds.
 * Byte captures are strings in which every byte outside printable ASCII is written as \xNN.
 * conchild.exe, which runs inside the pseudoconsole, must sit next to conprobe.exe.
 *
 * Entry points are looked up at run time, so that one binary runs on every build
 * (kernel32's ReleasePseudoConsole exists only on newer builds).
 */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 0x00020016
#endif
#define FLAG_INHERIT_CURSOR 0x1

typedef void *PCON;
typedef HRESULT(WINAPI *create_fn)(COORD, HANDLE, HANDLE, DWORD, PCON *);
typedef void(WINAPI *close_fn)(PCON);
typedef HRESULT(WINAPI *release_fn)(PCON);
typedef HRESULT(WINAPI *resize_fn)(PCON, COORD);
typedef HRESULT(WINAPI *bool_fn)(PCON, BOOL);
typedef HRESULT(WINAPI *reparent_fn)(PCON, HWND);
typedef HRESULT(WINAPI *dup_fn)(PCON, DWORD, HANDLE *);
typedef HRESULT(WINAPI *pack_fn)(HANDLE, HANDLE, HANDLE, PCON *);
typedef HRESULT(WINAPI *asuser_fn)(HANDLE, COORD, HANDLE, HANDLE, DWORD, PCON *);

static create_fn p_create;
static close_fn p_close;
static release_fn p_release;
static resize_fn p_resize;
static bool_fn p_clear, p_showhide;
static reparent_fn p_reparent;
static dup_fn p_dup;
static pack_fn p_pack;
static asuser_fn p_asuser;
static HANDLE asuser_token; /* when set, pc_open creates with p_asuser */
static LARGE_INTEGER qpf;
static WCHAR child_exe[MAX_PATH];
static WCHAR self_exe[MAX_PATH];
static WCHAR dll_path[MAX_PATH];
static unsigned temp_counter;

/* ---------- time and output ---------- */

static double qpc_ms(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)qpf.QuadPart;
}

static void put_str(const char *s, size_t n)
{
    size_t i;

    putchar('"');
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\')
            printf("\\%c", c);
        else if (c < 0x20 || c >= 0x7f)
            printf("\\\\x%02x", c);
        else
            putchar(c);
    }
    putchar('"');
}

static void rec_begin(const char *probe, const char *variant)
{
    printf("{\"probe\":\"%s\",\"variant\":\"%s\"", probe, variant);
}
static void rec_num(const char *k, double v) { printf(",\"%s\":%.3f", k, v); }
static void rec_int(const char *k, long long v) { printf(",\"%s\":%lld", k, v); }
static void rec_hex(const char *k, unsigned long v) { printf(",\"%s\":\"0x%08lx\"", k, v); }
static void rec_bool(const char *k, int v) { printf(",\"%s\":%s", k, v ? "true" : "false"); }
static void rec_str(const char *k, const char *s)
{
    printf(",\"%s\":", k);
    put_str(s, strlen(s));
}
static void rec_bytes(const char *k, const char *s, size_t n)
{
    printf(",\"%s\":", k);
    put_str(s, n);
}
static void rec_end(void)
{
    printf("}\n");
    fflush(stdout);
}

/* ---------- temp files and the child's side log ---------- */

static void temp_path(char *out, size_t n, const char *tag)
{
    char dir[MAX_PATH];

    GetTempPathA(sizeof dir, dir);
    snprintf(out, n, "%sconprobe-%lu-%u-%s.log", dir, (unsigned long)GetCurrentProcessId(), ++temp_counter, tag);
    DeleteFileA(out);
}

static char *read_file(const char *path, size_t *len)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    char *buf;
    DWORD size, got = 0;

    *len = 0;
    if (h == INVALID_HANDLE_VALUE)
        return NULL;
    size = GetFileSize(h, NULL);
    buf = malloc((size_t)size + 1);
    if (buf && ReadFile(h, buf, size, &got, NULL))
        buf[got] = 0;
    else if (buf)
        buf[0] = 0;
    CloseHandle(h);
    *len = got;
    return buf;
}

static int side_has(const char *path, const char *word)
{
    size_t n;
    char *s = read_file(path, &n);
    int found = s && strstr(s, word) != NULL;

    free(s);
    return found;
}

static int wait_side(const char *path, const char *word, DWORD timeout_ms)
{
    double end = qpc_ms() + timeout_ms;

    while (qpc_ms() < end) {
        if (side_has(path, word))
            return 1;
        Sleep(10);
    }
    return 0;
}

/* The side log as a JSON array of {"t": ms relative to base, "e": event}. */
static void rec_side(const char *k, const char *path, double base)
{
    size_t n;
    char *s = read_file(path, &n);
    char *line, *next;
    int first = 1;

    printf(",\"%s\":[", k);
    for (line = s; line && *line; line = next) {
        double t;
        char *sp;
        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        else
            next = line + strlen(line);
        t = strtod(line, &sp);
        if (sp == line)
            continue;
        if (*sp == ' ')
            sp++;
        printf("%s{\"t\":%.3f,\"e\":", first ? "" : ",", t - base);
        put_str(sp, strlen(sp));
        putchar('}');
        first = 0;
    }
    putchar(']');
    free(s);
}

/* ---------- processes ---------- */

static int conhost_children(DWORD parent, DWORD *pids, int max)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe;
    int n = 0;

    if (snap == INVALID_HANDLE_VALUE)
        return 0;
    pe.dwSize = sizeof pe;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ParentProcessID == parent && n < max &&
                (_wcsicmp(pe.szExeFile, L"conhost.exe") == 0 || _wcsicmp(pe.szExeFile, L"OpenConsole.exe") == 0))
                pids[n++] = pe.th32ProcessID;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return n;
}

/* The conhost child of parent that is not in old[]; 0 if none appears within timeout_ms. */
static DWORD new_conhost(DWORD parent, const DWORD *old, int nold, DWORD timeout_ms)
{
    double end = qpc_ms() + timeout_ms;
    DWORD now[64];
    int n, i, j;

    do {
        n = conhost_children(parent, now, 64);
        for (i = 0; i < n; i++) {
            for (j = 0; j < nold && old[j] != now[i]; j++)
                ;
            if (j == nold)
                return now[i];
        }
        Sleep(10);
    } while (qpc_ms() < end);
    return 0;
}

static int has_bytes(const char *buf, size_t len, const char *needle)
{
    size_t n = strlen(needle), i;

    if (!buf || len < n)
        return 0;
    for (i = 0; i + n <= len; i++)
        if (memcmp(buf + i, needle, n) == 0)
            return 1;
    return 0;
}

static int alive(HANDLE h) { return h && WaitForSingleObject(h, 0) == WAIT_TIMEOUT; }

static HANDLE open_proc(DWORD pid)
{
    return pid ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, pid) : NULL;
}

static void to_wide(const char *s, WCHAR *w, int n) { MultiByteToWideChar(CP_ACP, 0, s, -1, w, n); }

/* ---------- a pseudoconsole session ---------- */

typedef struct {
    PCON pc;
    HRESULT hr;
    HANDLE in_w, out_r, reader;
    PROCESS_INFORMATION pi;
    CRITICAL_SECTION lock;
    char *buf;
    size_t len, cap, scanned;
    int eof, answer;
    DWORD eof_err;
    double opened_ms, spawn_ms, first_byte_ms, eof_ms, cpr_ms, da1_ms, mark_ms;
    int mark_seen;
    int cpr_requests, da1_requests;
} session;

static void respond(session *s, const char *reply)
{
    DWORD w;
    if (s->in_w)
        WriteFile(s->in_w, reply, (DWORD)strlen(reply), &w, NULL);
}

/* Answers cursor-position (ESC[6n) and primary device attribute (ESC[c, ESC[0c) requests
 * when s->answer is set, and counts them either way. A request cut off at the end of the
 * data so far is decided on the next read. Called with the lock held. */
static void scan_requests(session *s, double t)
{
    size_t i = s->scanned;

    while (i < s->len) {
        size_t left = s->len - i;
        char c2;

        if (s->buf[i] != 0x1b) {
            i++;
            continue;
        }
        if (left < 3)
            break;
        if (s->buf[i + 1] != '[') {
            i++;
            continue;
        }
        c2 = s->buf[i + 2];
        if (c2 == 'c') {
            if (!s->da1_requests++)
                s->da1_ms = t;
            if (s->answer)
                respond(s, "\x1b[?1;0c");
            i += 3;
            continue;
        }
        if (c2 == '6' || c2 == '0') {
            if (left < 4)
                break;
            if (c2 == '6' && s->buf[i + 3] == 'n') {
                if (!s->cpr_requests++)
                    s->cpr_ms = t;
                if (s->answer)
                    respond(s, "\x1b[1;1R");
                i += 4;
                continue;
            }
            if (c2 == '0' && s->buf[i + 3] == 'c') {
                if (!s->da1_requests++)
                    s->da1_ms = t;
                if (s->answer)
                    respond(s, "\x1b[?1;0c");
                i += 4;
                continue;
            }
        }
        i++;
    }
    s->scanned = i;
}

static DWORD WINAPI reader_main(LPVOID p)
{
    session *s = p;
    char tmp[4096];
    DWORD n = 0;

    for (;;) {
        BOOL ok = ReadFile(s->out_r, tmp, sizeof tmp, &n, NULL);
        double t = qpc_ms();
        EnterCriticalSection(&s->lock);
        if (!ok || n == 0) {
            s->eof = 1;
            s->eof_ms = t;
            s->eof_err = ok ? 0 : GetLastError();
            LeaveCriticalSection(&s->lock);
            return 0;
        }
        if (s->len == 0)
            s->first_byte_ms = t;
        if (s->len + n > s->cap) {
            s->cap = (s->len + n) * 2;
            s->buf = realloc(s->buf, s->cap);
        }
        memcpy(s->buf + s->len, tmp, n);
        s->len += n;
        if (!s->mark_seen) {
            size_t from = s->len - n > 8 ? s->len - n - 8 : 0;
            if (has_bytes(s->buf + from, s->len - from, "<<MODE")) {
                s->mark_seen = 1;
                s->mark_ms = t;
            }
        }
        scan_requests(s, t);
        LeaveCriticalSection(&s->lock);
    }
}

static COORD pc_size = {80, 25};

static int pc_open(session *s, DWORD flags, int answer)
{
    HANDLE in_r = NULL, out_w = NULL;
    COORD size = pc_size;

    memset(s, 0, sizeof *s);
    InitializeCriticalSection(&s->lock);
    s->answer = answer;
    if (!CreatePipe(&in_r, &s->in_w, NULL, 0) || !CreatePipe(&s->out_r, &out_w, NULL, 0)) {
        s->hr = HRESULT_FROM_WIN32(GetLastError());
        return 0;
    }
    s->opened_ms = qpc_ms();
    s->hr = asuser_token ? p_asuser(asuser_token, size, in_r, out_w, flags, &s->pc)
                         : p_create(size, in_r, out_w, flags, &s->pc);
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (FAILED(s->hr))
        return 0;
    s->reader = CreateThread(NULL, 0, reader_main, s, 0, NULL);
    return 1;
}

/* Starts conchild.exe (or exe, when given) in the pseudoconsole. With null_std, the child is
 * started with STARTF_USESTDHANDLES and NULL standard handles; without it, as Microsoft's
 * sample does, with no standard handles given. */
static int pc_spawn(session *s, const WCHAR *exe, const WCHAR *args, BOOL inherit, int null_std)
{
    STARTUPINFOEXW si;
    SIZE_T size = 0;
    WCHAR cmd[2048];
    BOOL ok;

    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    if (null_std)
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    si.lpAttributeList = HeapAlloc(GetProcessHeap(), 0, size);
    if (!si.lpAttributeList || !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size) ||
        !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, s->pc, sizeof s->pc,
                                   NULL, NULL))
        return 0;
    swprintf(cmd, 2048, L"\"%ls\" %ls", exe ? exe : child_exe, args);
    ok = CreateProcessW(NULL, cmd, NULL, NULL, inherit, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo,
                        &s->pi);
    s->spawn_ms = qpc_ms();
    DeleteProcThreadAttributeList(si.lpAttributeList);
    HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
    return ok;
}

static DWORD WINAPI closer_main(LPVOID p)
{
    p_close((PCON)p);
    return 0;
}

/* ClosePseudoConsole on its own thread, since on some builds it blocks. Returns the time it
 * took, or -1 if it had not returned after timeout_ms. */
static double pc_close(session *s, DWORD timeout_ms)
{
    double start = qpc_ms();
    HANDLE th;
    DWORD w;

    if (!s->pc)
        return 0;
    th = CreateThread(NULL, 0, closer_main, s->pc, 0, NULL);
    w = WaitForSingleObject(th, timeout_ms);
    CloseHandle(th);
    s->pc = NULL;
    return w == WAIT_OBJECT_0 ? qpc_ms() - start : -1;
}

static void close_input(session *s)
{
    EnterCriticalSection(&s->lock);
    if (s->in_w)
        CloseHandle(s->in_w);
    s->in_w = NULL;
    LeaveCriticalSection(&s->lock);
}

static int wait_reader(session *s, DWORD timeout_ms)
{
    return s->reader && WaitForSingleObject(s->reader, timeout_ms) == WAIT_OBJECT_0;
}

static void pc_cleanup(session *s)
{
    if (s->pi.hProcess && alive(s->pi.hProcess))
        TerminateProcess(s->pi.hProcess, 99);
    if (s->pc)
        pc_close(s, 5000);
    close_input(s);
    if (s->reader && !wait_reader(s, 2000))
        CancelSynchronousIo(s->reader);
    if (s->reader) {
        WaitForSingleObject(s->reader, 2000);
        CloseHandle(s->reader);
    }
    if (s->out_r)
        CloseHandle(s->out_r);
    if (s->pi.hProcess)
        CloseHandle(s->pi.hProcess);
    if (s->pi.hThread)
        CloseHandle(s->pi.hThread);
    free(s->buf);
    DeleteCriticalSection(&s->lock);
    memset(s, 0, sizeof *s);
}

/* Waits for the child. Returns 1 if it exited (its exit code in *code, the time in *exit_ms),
 * 0 if it is still running. */
static int wait_child(session *s, DWORD timeout_ms, long *code, double *exit_ms)
{
    DWORD c = 0;

    if (WaitForSingleObject(s->pi.hProcess, timeout_ms) != WAIT_OBJECT_0)
        return 0;
    if (exit_ms)
        *exit_ms = qpc_ms();
    GetExitCodeProcess(s->pi.hProcess, &c);
    if (code)
        *code = (long)c;
    return 1;
}

static void rec_exit(int exited, long code, double after_ms)
{
    rec_bool("child_exited", exited);
    if (exited) {
        rec_hex("child_exit_code", (unsigned long)code);
        rec_num("child_exit_ms", after_ms);
    }
}

static void rec_session(session *s, double base)
{
    EnterCriticalSection(&s->lock);
    rec_int("output_bytes", (long long)s->len);
    if (s->len)
        rec_num("first_byte_ms", s->first_byte_ms - base);
    rec_bool("output_eof", s->eof);
    if (s->eof) {
        rec_num("eof_ms", s->eof_ms - base);
        rec_int("eof_error", s->eof_err);
    }
    rec_int("cpr_requests", s->cpr_requests);
    if (s->cpr_requests)
        rec_num("first_cpr_ms", s->cpr_ms - base);
    rec_int("da1_requests", s->da1_requests);
    if (s->da1_requests)
        rec_num("first_da1_ms", s->da1_ms - base);
    LeaveCriticalSection(&s->lock);
}

static void rec_fail(const char *probe, const char *variant, const char *what, session *s)
{
    rec_begin(probe, variant);
    rec_str("error", what);
    rec_hex("hresult", (unsigned long)s->hr);
    rec_int("last_error", GetLastError());
    rec_end();
}

/* ---------- probes ---------- */

static void reg_str(HKEY k, const char *name, char *out, DWORD n)
{
    DWORD type = 0;
    out[0] = 0;
    if (RegQueryValueExA(k, name, NULL, &type, (BYTE *)out, &n) != ERROR_SUCCESS || type != REG_SZ)
        out[0] = 0;
}

static void file_version(const WCHAR *path, char *out, size_t n)
{
    DWORD dummy = 0, size = GetFileVersionInfoSizeW(path, &dummy);
    void *data;
    VS_FIXEDFILEINFO *fi = NULL;
    UINT fl = 0;

    snprintf(out, n, "unknown");
    if (!size || !(data = malloc(size)))
        return;
    if (GetFileVersionInfoW(path, 0, size, data) && VerQueryValueW(data, L"\\", (void **)&fi, &fl) && fi)
        snprintf(out, n, "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                 HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
    free(data);
}

static void probe_env(void)
{
    static const char *exports[] = {"CreatePseudoConsole",   "ResizePseudoConsole",   "ClosePseudoConsole",
                                    "ReleasePseudoConsole",  "ClearPseudoConsole",    "ShowHidePseudoConsole",
                                    "ReparentPseudoConsole", "CreatePseudoConsoleAsUser"};
    static const char *conpty_exports[] = {
        "ConptyCreatePseudoConsole",   "ConptyCreatePseudoConsoleAsUser", "ConptyResizePseudoConsole",
        "ConptyClosePseudoConsole",    "ConptyClearPseudoConsole",        "ConptyShowHidePseudoConsole",
        "ConptyReparentPseudoConsole", "ConptyReleasePseudoConsole",      "ConptyPackPseudoConsole",
        "ConptyDuplicateHostProcessHandle"};
    HKEY k;
    char s[256], name[64];
    DWORD ubr = 0, n = sizeof ubr, session_id = 0;
    SYSTEM_INFO si;
    WCHAR sys[MAX_PATH], path[MAX_PATH];
    USHORT pm = 0, nm = 0;
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll"), kb = GetModuleHandleW(L"kernelbase.dll");
    typedef BOOL(WINAPI * wow2_fn)(HANDLE, USHORT *, USHORT *);
    wow2_fn wow2 = (wow2_fn)(void *)GetProcAddress(k32, "IsWow64Process2");
    size_t i;

    rec_begin("env", "-");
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
    if (wow2 && wow2(GetCurrentProcess(), &pm, &nm)) {
        rec_hex("process_machine", pm);
        rec_hex("native_machine", nm);
    }
    GetSystemDirectoryW(sys, MAX_PATH);
    swprintf(path, MAX_PATH, L"%ls\\conhost.exe", sys);
    file_version(path, s, sizeof s);
    rec_str("conhost_version", s);
    swprintf(path, MAX_PATH, L"%ls\\kernelbase.dll", sys);
    file_version(path, s, sizeof s);
    rec_str("kernelbase_version", s);
    for (i = 0; i < sizeof exports / sizeof *exports; i++) {
        snprintf(name, sizeof name, "kernel32_%s", exports[i]);
        rec_bool(name, GetProcAddress(k32, exports[i]) != NULL);
        snprintf(name, sizeof name, "kernelbase_%s", exports[i]);
        rec_bool(name, kb && GetProcAddress(kb, exports[i]) != NULL);
    }
    rec_str("api", dll_path[0] ? "conpty.dll" : "kernel32");
    if (dll_path[0]) {
        WCHAR oc[MAX_PATH], *slash;
        char p8[MAX_PATH * 2];

        WideCharToMultiByte(CP_UTF8, 0, dll_path, -1, p8, sizeof p8, NULL, NULL);
        rec_str("dll_path", p8);
        file_version(dll_path, s, sizeof s);
        rec_str("dll_version", s);
        {
            HMODULE dm = GetModuleHandleW(dll_path);
            for (i = 0; i < sizeof conpty_exports / sizeof *conpty_exports; i++) {
                snprintf(name, sizeof name, "dll_%s", conpty_exports[i]);
                rec_bool(name, dm && GetProcAddress(dm, conpty_exports[i]) != NULL);
            }
        }
        wcscpy(oc, dll_path);
        slash = wcsrchr(oc, L'\\');
        wcscpy(slash ? slash + 1 : oc, L"OpenConsole.exe");
        rec_bool("openconsole_beside_dll", GetFileAttributesW(oc) != INVALID_FILE_ATTRIBUTES);
        if (GetFileAttributesW(oc) != INVALID_FILE_ATTRIBUTES) {
            file_version(oc, s, sizeof s);
            rec_str("openconsole_version", s);
        }
    }
    if (p_create && p_close) {
        session ps;
        DWORD old[64], host;
        int nold = conhost_children(GetCurrentProcessId(), old, 64);

        if (pc_open(&ps, 0, 1) && pc_spawn(&ps, NULL, L"short", FALSE, 1)) {
            host = new_conhost(GetCurrentProcessId(), old, nold, 2000);
            if (host) {
                HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, host);
                WCHAR img[MAX_PATH];
                DWORD len = MAX_PATH;
                char img8[MAX_PATH * 2];

                if (hp && QueryFullProcessImageNameW(hp, 0, img, &len)) {
                    WideCharToMultiByte(CP_UTF8, 0, img, -1, img8, sizeof img8, NULL, NULL);
                    rec_str("host_image", img8);
                    file_version(img, s, sizeof s);
                    rec_str("host_version", s);
                }
                if (hp)
                    CloseHandle(hp);
            } else {
                rec_str("host_image", "none found");
            }
            wait_child(&ps, 5000, NULL, NULL);
            pc_close(&ps, 10000);
            wait_reader(&ps, 5000);
        } else {
            rec_hex("host_check_hresult", (unsigned long)ps.hr);
        }
        pc_cleanup(&ps);
    }
    ProcessIdToSessionId(GetCurrentProcessId(), &session_id);
    rec_int("session_id", session_id);
    rec_bool("has_console_window", GetConsoleWindow() != NULL);
    rec_int("stdout_file_type", GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)));
    rec_end();
}

/* Does ClosePseudoConsole leave a handle behind, or a conhost running? */
static void probe_leak(void)
{
    enum { N = 20 };
    DWORD old[64];
    long long delta[N];
    int i, lingering = 0, failed = 0;
    DWORD first = 0, last = 0;

    for (i = 0; i < N; i++) {
        session s;
        DWORD before = 0, after = 0, conhost;
        HANDLE hc;
        int nold = conhost_children(GetCurrentProcessId(), old, 64);

        GetProcessHandleCount(GetCurrentProcess(), &before);
        if (i == 0)
            first = before;
        if (!pc_open(&s, 0, 1) || !pc_spawn(&s, NULL, L"short", FALSE, 1)) {
            failed++;
            pc_cleanup(&s);
            continue;
        }
        conhost = new_conhost(GetCurrentProcessId(), old, nold, 2000);
        hc = open_proc(conhost);
        wait_child(&s, 5000, NULL, NULL);
        pc_close(&s, 10000);
        wait_reader(&s, 5000);
        pc_cleanup(&s);
        if (hc) {
            if (WaitForSingleObject(hc, 2000) != WAIT_OBJECT_0)
                lingering++;
            CloseHandle(hc);
        }
        GetProcessHandleCount(GetCurrentProcess(), &after);
        delta[i] = (long long)after - (long long)before;
        last = after;
    }
    rec_begin("leak", "close-after-exit");
    rec_int("iterations", N);
    rec_int("failed", failed);
    rec_int("handle_count_first", first);
    rec_int("handle_count_last", last);
    rec_int("conhost_still_running_2s_after_close", lingering);
    printf(",\"handle_delta_per_iteration\":[");
    for (i = 0; i < N; i++)
        printf("%s%lld", i ? "," : "", delta[i]);
    printf("]");
    rec_end();
}

/* When does the output pipe end: at the child's exit, at ReleasePseudoConsole, or only at
 * ClosePseudoConsole? */
static void probe_eof(int use_release)
{
    const char *variant = use_release ? "release-after-spawn" : "no-release";
    session s;
    double exit_ms = 0, close_ms;
    long code = 0;
    int exited, eof_before_close;
    HRESULT rhr = 0;

    if (use_release && !p_release) {
        rec_begin("eof", variant);
        rec_str("skipped", dll_path[0] ? "conpty.dll has no ConptyReleasePseudoConsole"
                                       : "ReleasePseudoConsole is not exported by kernel32");
        rec_end();
        return;
    }
    if (!pc_open(&s, 0, 1) || !pc_spawn(&s, NULL, L"short", FALSE, 1)) {
        rec_fail("eof", variant, "open or spawn failed", &s);
        pc_cleanup(&s);
        return;
    }
    if (use_release)
        rhr = p_release(s.pc);
    exited = wait_child(&s, 5000, &code, &exit_ms);
    eof_before_close = wait_reader(&s, 3000);
    close_ms = pc_close(&s, 10000);
    wait_reader(&s, 5000);
    rec_begin("eof", variant);
    if (use_release)
        rec_hex("release_hresult", (unsigned long)rhr);
    rec_exit(exited, code, exit_ms - s.spawn_ms);
    rec_bool("eof_within_3s_of_exit_without_close", eof_before_close);
    rec_num("close_duration_ms", close_ms);
    rec_session(&s, s.spawn_ms);
    rec_end();
    pc_cleanup(&s);
}

/* What happens to a child blocked reading its console input when the host closes the
 * input pipe? */
static void probe_closeinput(int use_console)
{
    const char *variant = use_console ? "readconsole" : "readfile";
    session s;
    char side[MAX_PATH];
    WCHAR wside[MAX_PATH], args[MAX_PATH + 32];
    double close_at, exit_ms = 0, pc_close_ms;
    int ready, exited;
    long code = 0;

    temp_path(side, sizeof side, "closeinput");
    to_wide(side, wside, MAX_PATH);
    swprintf(args, MAX_PATH + 32, L"stdin \"%ls\" %ls", wside, use_console ? L"readconsole" : L"readfile");
    if (!pc_open(&s, 0, 1) || !pc_spawn(&s, NULL, args, FALSE, 1)) {
        rec_fail("closeinput", variant, "open or spawn failed", &s);
        pc_cleanup(&s);
        return;
    }
    ready = wait_side(side, "READY", 5000);
    Sleep(200);
    close_at = qpc_ms();
    close_input(&s);
    exited = wait_child(&s, 5000, &code, &exit_ms);
    rec_begin("closeinput", variant);
    rec_bool("child_ready", ready);
    rec_exit(exited, code, exit_ms - close_at);
    pc_close_ms = pc_close(&s, 10000);
    wait_reader(&s, 5000);
    rec_num("close_duration_ms", pc_close_ms);
    rec_session(&s, close_at);
    rec_side("child_log", side, close_at);
    rec_end();
    pc_cleanup(&s);
    DeleteFileA(side);
}

/* Which console control events reach the child: Ctrl+C typed as 0x03, then
 * ClosePseudoConsole while the child is still running. */
static void probe_ctrl(void)
{
    session s;
    char side[MAX_PATH];
    WCHAR wside[MAX_PATH], args[MAX_PATH + 16];
    double typed_at, close_at, exit_ms = 0, close_ms;
    DWORD w;
    int ready, exited;
    long code = 0;

    temp_path(side, sizeof side, "ctrl");
    to_wide(side, wside, MAX_PATH);
    swprintf(args, MAX_PATH + 16, L"ctrl \"%ls\"", wside);
    if (!pc_open(&s, 0, 1) || !pc_spawn(&s, NULL, args, FALSE, 1)) {
        rec_fail("ctrl", "ctrl-c-then-close", "open or spawn failed", &s);
        pc_cleanup(&s);
        return;
    }
    ready = wait_side(side, "READY", 5000);
    Sleep(200);
    typed_at = qpc_ms();
    WriteFile(s.in_w, "\x03", 1, &w, NULL);
    Sleep(1000);
    close_at = qpc_ms();
    close_ms = pc_close(&s, 10000);
    exited = wait_child(&s, 5000, &code, &exit_ms);
    wait_reader(&s, 5000);
    rec_begin("ctrl", "ctrl-c-then-close");
    rec_bool("child_ready", ready);
    rec_num("close_at_ms", close_at - typed_at);
    rec_num("close_duration_ms", close_ms);
    rec_exit(exited, code, exit_ms - close_at);
    rec_session(&s, typed_at);
    rec_side("child_log", side, typed_at);
    rec_end();
    pc_cleanup(&s);
    DeleteFileA(side);
}

/* The bytes the host writes for child output, from the moment the pseudoconsole is created.
 * child_args is "emit" (the whole catalogue) or "item N" (one item). The screen is 120x50,
 * larger than any one item, so an item is not scrolled away. */
static void probe_render(const char *variant, const WCHAR *child_args, DWORD flags, int answer)
{
    session s;
    double exit_ms = 0, close_ms;
    long code = 0;
    int exited;
    COORD saved = pc_size;

    pc_size.X = 120;
    pc_size.Y = 50;
    if (!pc_open(&s, flags, answer) || !pc_spawn(&s, NULL, child_args, FALSE, 1)) {
        pc_size = saved;
        rec_fail("render", variant, "open or spawn failed", &s);
        pc_cleanup(&s);
        return;
    }
    pc_size = saved;
    exited = wait_child(&s, 15000, &code, &exit_ms);
    Sleep(500);
    close_ms = pc_close(&s, 10000);
    wait_reader(&s, 5000);
    rec_begin("render", variant);
    rec_hex("flags", flags);
    rec_bool("host_answers_requests", answer);
    rec_exit(exited, code, exit_ms - s.opened_ms);
    rec_num("spawn_ms", s.spawn_ms - s.opened_ms);
    rec_num("close_duration_ms", close_ms);
    EnterCriticalSection(&s.lock);
    rec_bool("child_output_seen", s.mark_seen);
    if (s.mark_seen)
        rec_num("child_output_ms", s.mark_ms - s.opened_ms);
    LeaveCriticalSection(&s.lock);
    rec_session(&s, s.opened_ms);
    EnterCriticalSection(&s.lock);
    rec_bytes("output", s.buf ? s.buf : "", s.len);
    LeaveCriticalSection(&s.lock);
    rec_end();
    pc_cleanup(&s);
}

/* One session per catalogue item (the names are conchild's). */
static void probe_render_items(void)
{
    static const char *items[] = {"01-plain", "02-sgr", "03-osc0-title", "04-api-title", "05-osc8-link",
                                  "06-unknown-osc", "07-mode-2027", "08-combining", "09-emoji", "10-cjk",
                                  "11-zwj", "12-bel", "13-long-line", "14-cr", "15-cup", "16-alt-screen",
                                  "17-focus-mode"};
    size_t i;
    char variant[64];
    WCHAR args[32];

    for (i = 0; i < sizeof items / sizeof *items; i++) {
        snprintf(variant, sizeof variant, "item-%s", items[i]);
        swprintf(args, 32, L"item %u", (unsigned)(i + 1));
        probe_render(variant, args, 0, 1);
    }
}

/* A hidden top-level window on its own thread, which pumps its messages, so that a host
 * that sends it messages is never blocked by this process. */
static HWND owner_window;

static DWORD WINAPI window_main(LPVOID ready)
{
    WNDCLASSW wc;
    MSG msg;

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"conprobe-owner";
    RegisterClassW(&wc);
    owner_window = CreateWindowExW(0, L"conprobe-owner", L"conprobe owner", WS_OVERLAPPEDWINDOW, 0, 0, 200, 100,
                                   NULL, NULL, wc.hInstance, NULL);
    SetEvent((HANDLE)ready);
    while (GetMessageW(&msg, NULL, 0, 0) > 0)
        DispatchMessageW(&msg);
    return 0;
}

/* One operation's record: whether the function exists, its result, and the bytes the host
 * wrote in the 400 ms after the call. */
static void op_record(session *s, const char *name, int available, HRESULT hr, double base, double at,
                      size_t from, const char *note)
{
    rec_begin("ops", name);
    rec_bool("available", available);
    if (available)
        rec_hex("hresult", (unsigned long)hr);
    rec_num("at_ms", at - base);
    if (note && *note)
        rec_str("note", note);
    EnterCriticalSection(&s->lock);
    rec_bytes("output", s->buf ? s->buf + from : "", s->len - from);
    LeaveCriticalSection(&s->lock);
    rec_end();
}

#define OP(name, avail, call, note)                                                                                \
    do {                                                                                                           \
        double at_ = qpc_ms();                                                                                     \
        size_t from_;                                                                                              \
        HRESULT hr_ = 0;                                                                                           \
        EnterCriticalSection(&s.lock);                                                                             \
        from_ = s.len;                                                                                             \
        LeaveCriticalSection(&s.lock);                                                                             \
        if (avail)                                                                                                 \
            hr_ = (call);                                                                                          \
        Sleep(400);                                                                                                \
        op_record(&s, name, (avail) != 0, hr_, base, at_, from_, note);                                            \
    } while (0)

/* Every pseudoconsole operation in turn, on a running child that logs what it sees. */
static void probe_ops(void)
{
    session s;
    char side[MAX_PATH], note[160];
    WCHAR wside[MAX_PATH], args[MAX_PATH + 16];
    DWORD old[64], host_pid;
    HANDLE ready, th;
    double base;
    COORD c100 = {100, 30}, c60 = {60, 20}, c0 = {0, 0}, c80 = {80, 25}, c81 = {81, 25}, c90 = {90, 28};
    int nold;

    temp_path(side, sizeof side, "ops");
    to_wide(side, wside, MAX_PATH);
    swprintf(args, MAX_PATH + 16, L"watch \"%ls\"", wside);
    ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    th = CreateThread(NULL, 0, window_main, ready, 0, NULL);
    WaitForSingleObject(ready, 5000);
    nold = conhost_children(GetCurrentProcessId(), old, 64);
    if (!pc_open(&s, 0, 1) || !pc_spawn(&s, NULL, args, FALSE, 1)) {
        rec_fail("ops", "-", "open or spawn failed", &s);
        pc_cleanup(&s);
        return;
    }
    host_pid = new_conhost(GetCurrentProcessId(), old, nold, 2000);
    wait_side(side, "READY", 5000);
    Sleep(500);
    base = qpc_ms();
    OP("resize-100x30", p_resize, p_resize(s.pc, c100), "");
    OP("resize-60x20", p_resize, p_resize(s.pc, c60), "");
    OP("resize-0x0", p_resize, p_resize(s.pc, c0), "invalid size");
    OP("resize-80x25", p_resize, p_resize(s.pc, c80), "");
    /* After each operation that is not a resize, a resize to 81x25 or 80x25 shows whether the
     * host still handles signals at all. Clear comes last: on some hosts it stops later signals. */
    OP("showhide-hide", p_showhide, p_showhide(s.pc, FALSE), "");
    OP("showhide-show", p_showhide, p_showhide(s.pc, TRUE), "");
    OP("check-resize-81x25-after-showhide", p_resize, p_resize(s.pc, c81), "");
    snprintf(note, sizeof note, "window %p", (void *)owner_window);
    OP("reparent-window", p_reparent && owner_window, p_reparent(s.pc, owner_window), note);
    OP("reparent-null", p_reparent, p_reparent(s.pc, NULL), "");
    OP("check-resize-80x25-after-reparent", p_resize, p_resize(s.pc, c80), "");
    {
        HANDLE hp = NULL;
        HRESULT hr = 0;
        double at = qpc_ms();
        size_t from;

        EnterCriticalSection(&s.lock);
        from = s.len;
        LeaveCriticalSection(&s.lock);
        if (p_dup)
            hr = p_dup(s.pc, PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, &hp);
        snprintf(note, sizeof note, "host pid %lu, handle's pid %lu", (unsigned long)host_pid,
                 (unsigned long)(hp ? GetProcessId(hp) : 0));
        op_record(&s, "duplicate-host-handle", p_dup != NULL, hr, base, at, from, note);
        if (hp)
            CloseHandle(hp);
    }
    {
        /* Pack: rebuild an HPCON from duplicates of the three handles in the DLL's private
         * layout {signal, reference, process}, after checking the process handle is the host,
         * then resize through the packed one. */
        HANDLE *layout = (HANDLE *)s.pc, ds = NULL, dr = NULL, dp = NULL;
        PCON packed = NULL;
        int layout_ok = p_pack && layout && GetProcessId(layout[2]) == host_pid && host_pid != 0;
        HRESULT hr = 0;
        double at = qpc_ms();
        size_t from;

        EnterCriticalSection(&s.lock);
        from = s.len;
        LeaveCriticalSection(&s.lock);
        if (layout_ok && DuplicateHandle(GetCurrentProcess(), layout[0], GetCurrentProcess(), &ds, 0, FALSE,
                                         DUPLICATE_SAME_ACCESS) &&
            DuplicateHandle(GetCurrentProcess(), layout[1], GetCurrentProcess(), &dr, 0, FALSE,
                            DUPLICATE_SAME_ACCESS) &&
            DuplicateHandle(GetCurrentProcess(), layout[2], GetCurrentProcess(), &dp, 0, FALSE,
                            DUPLICATE_SAME_ACCESS)) {
            hr = p_pack(dp, dr, ds, &packed);
            if (SUCCEEDED(hr) && packed)
                hr = p_resize(packed, c90);
        }
        Sleep(400);
        snprintf(note, sizeof note, "%s; then resize to 90x28 through the packed handle",
                 !p_pack ? "no pack function" : layout_ok ? "layout checked" : "layout did not match; not packed");
        op_record(&s, "pack-then-resize-90x28", p_pack != NULL && layout_ok, hr, base, at, from, note);
        /* the packed HPCON is not closed: closing it would wait for the host to exit */
    }
    OP("check-resize-80x25-after-pack", p_resize, p_resize(s.pc, c80), "");
    OP("clear-keep-cursor-row", p_clear, p_clear(s.pc, TRUE), "");
    OP("check-resize-81x25-after-clear-keep", p_resize, p_resize(s.pc, c81), "");
    OP("clear", p_clear, p_clear(s.pc, FALSE), "");
    OP("check-resize-80x25-after-clear", p_resize, p_resize(s.pc, c80), "");
    {
        double close_at = qpc_ms(), close_ms = pc_close(&s, 10000);
        long code = 0;
        double exit_ms = 0;
        int exited = wait_child(&s, 5000, &code, &exit_ms);

        wait_reader(&s, 5000);
        rec_begin("ops", "close");
        rec_num("at_ms", close_at - base);
        rec_num("close_duration_ms", close_ms);
        rec_exit(exited, code, exit_ms - close_at);
        rec_side("child_log", side, base);
        rec_end();
    }
    pc_cleanup(&s);
    DeleteFileA(side);
    if (owner_window)
        PostMessageW(owner_window, WM_QUIT, 0, 0);
    WaitForSingleObject(th, 2000);
}

/* A child that writes a marker and exits after lingering N ms: does the marker reach the
 * terminal, with and without ReleasePseudoConsole? */
static void probe_quickexit(void)
{
    static const int lingers[] = {0, 10, 30, 100, 300};
    size_t i;
    int rel;

    for (rel = 0; rel < 2; rel++) {
        for (i = 0; i < sizeof lingers / sizeof *lingers; i++) {
            session s;
            char variant[48];
            WCHAR args[32];
            double exit_ms = 0;
            long code = 0;
            int exited, eof_early = 0;

            snprintf(variant, sizeof variant, "linger-%d%s", lingers[i], rel ? "-release" : "");
            if (rel && !p_release) {
                rec_begin("quickexit", variant);
                rec_str("skipped", "no ReleasePseudoConsole");
                rec_end();
                continue;
            }
            swprintf(args, 32, L"linger %d", lingers[i]);
            if (!pc_open(&s, 0, 1) || !pc_spawn(&s, NULL, args, FALSE, 1)) {
                rec_fail("quickexit", variant, "open or spawn failed", &s);
                pc_cleanup(&s);
                continue;
            }
            if (rel)
                p_release(s.pc);
            exited = wait_child(&s, 5000, &code, &exit_ms);
            eof_early = wait_reader(&s, 1500);
            pc_close(&s, 10000);
            wait_reader(&s, 5000);
            rec_begin("quickexit", variant);
            rec_exit(exited, code, exit_ms - s.spawn_ms);
            rec_bool("eof_before_close", eof_early);
            EnterCriticalSection(&s.lock);
            rec_bool("marker_seen", has_bytes(s.buf, s.len, "QUICK-MARKER"));
            LeaveCriticalSection(&s.lock);
            rec_session(&s, exit_ms);
            rec_end();
            pc_cleanup(&s);
        }
    }
}

/* CreatePseudoConsoleAsUser with this process's own token: does it start a working host? */
static void probe_asuser(void)
{
    session s;
    HANDLE tok = NULL;
    DWORD old[64], host;
    double exit_ms = 0;
    long code = 0;
    int exited, nold;
    char img8[MAX_PATH * 2] = "";

    if (!p_asuser) {
        rec_begin("asuser", "own-token");
        rec_str("skipped", "no CreatePseudoConsoleAsUser");
        rec_end();
        return;
    }
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY, &tok)) {
        rec_begin("asuser", "own-token");
        rec_str("error", "OpenProcessToken failed");
        rec_int("last_error", GetLastError());
        rec_end();
        return;
    }
    nold = conhost_children(GetCurrentProcessId(), old, 64);
    asuser_token = tok;
    if (!pc_open(&s, 0, 1) || !pc_spawn(&s, NULL, L"short", FALSE, 1)) {
        asuser_token = NULL;
        rec_fail("asuser", "own-token", "open or spawn failed", &s);
        pc_cleanup(&s);
        CloseHandle(tok);
        return;
    }
    asuser_token = NULL;
    host = new_conhost(GetCurrentProcessId(), old, nold, 2000);
    if (host) {
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, host);
        WCHAR img[MAX_PATH];
        DWORD len = MAX_PATH;
        if (hp && QueryFullProcessImageNameW(hp, 0, img, &len))
            WideCharToMultiByte(CP_UTF8, 0, img, -1, img8, sizeof img8, NULL, NULL);
        if (hp)
            CloseHandle(hp);
    }
    exited = wait_child(&s, 5000, &code, &exit_ms);
    Sleep(300);
    pc_close(&s, 10000);
    wait_reader(&s, 5000);
    rec_begin("asuser", "own-token");
    rec_hex("hresult", (unsigned long)s.hr);
    rec_str("host_image", host ? img8 : "none found");
    rec_exit(exited, code, exit_ms - s.spawn_ms);
    EnterCriticalSection(&s.lock);
    rec_bool("child_output_seen", has_bytes(s.buf, s.len, "SHORT-MARKER"));
    LeaveCriticalSection(&s.lock);
    rec_session(&s, s.spawn_ms);
    rec_end();
    pc_cleanup(&s);
    CloseHandle(tok);
}

/* The owner half of probe_ownerdeath: holds a pseudoconsole with a running child until it
 * is killed. */
static int run_owner(const char *side)
{
    session s;
    DWORD old[64], conhost;
    WCHAR wside[MAX_PATH], args[MAX_PATH + 16];
    char line[128];
    HANDLE h;
    DWORD w;
    int nold = conhost_children(GetCurrentProcessId(), old, 64);

    to_wide(side, wside, MAX_PATH);
    swprintf(args, MAX_PATH + 16, L"alive \"%ls\"", wside);
    if (!pc_open(&s, 0, 1) || !pc_spawn(&s, NULL, args, FALSE, 1))
        return 3;
    conhost = new_conhost(GetCurrentProcessId(), old, nold, 2000);
    snprintf(line, sizeof line, "%.3f OWNER child=%lu conhost=%lu\n", qpc_ms(), (unsigned long)s.pi.dwProcessId,
             (unsigned long)conhost);
    h = CreateFileA(side, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    WriteFile(h, line, (DWORD)strlen(line), &w, NULL);
    CloseHandle(h);
    Sleep(INFINITE);
    return 0;
}

/* If the process that owns a pseudoconsole is killed, do its conhost and child live on? */
static void probe_ownerdeath(void)
{
    char side[MAX_PATH];
    WCHAR wside[MAX_PATH], cmd[2048];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    unsigned long child = 0, conhost = 0;
    HANDLE hchild = NULL, hconhost = NULL;
    double killed_at;
    static const DWORD checks[] = {100, 1000, 3000};
    int i, got;
    size_t n;
    char *log, *at;

    temp_path(side, sizeof side, "owner");
    to_wide(side, wside, MAX_PATH);
    swprintf(cmd, 2048, L"\"%ls\" owner \"%ls\"", self_exe, wside);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        rec_begin("ownerdeath", "terminate-owner");
        rec_str("error", "could not start the owner");
        rec_int("last_error", GetLastError());
        rec_end();
        return;
    }
    got = wait_side(side, "OWNER", 10000) && wait_side(side, "READY", 5000);
    log = read_file(side, &n);
    at = log ? strstr(log, "OWNER child=") : NULL;
    if (at)
        sscanf(at, "OWNER child=%lu conhost=%lu", &child, &conhost);
    free(log);
    hchild = open_proc(child);
    hconhost = open_proc(conhost);
    Sleep(300);
    killed_at = qpc_ms();
    TerminateProcess(pi.hProcess, 9);
    WaitForSingleObject(pi.hProcess, 5000);
    rec_begin("ownerdeath", "terminate-owner");
    rec_bool("owner_ready", got);
    rec_bool("conhost_found", conhost != 0);
    for (i = 0; i < 3; i++) {
        char k[64];
        while (qpc_ms() - killed_at < checks[i])
            Sleep(10);
        snprintf(k, sizeof k, "child_alive_%lums", (unsigned long)checks[i]);
        rec_bool(k, alive(hchild));
        snprintf(k, sizeof k, "conhost_alive_%lums", (unsigned long)checks[i]);
        rec_bool(k, alive(hconhost));
    }
    rec_side("child_log", side, killed_at);
    rec_end();
    if (alive(hchild))
        TerminateProcess(hchild, 99);
    if (alive(hconhost))
        TerminateProcess(hconhost, 99);
    if (hchild)
        CloseHandle(hchild);
    if (hconhost)
        CloseHandle(hconhost);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    DeleteFileA(side);
}

/* The inner half of probe_stdio: its standard output is a file. Exit 0 if the child's
 * marker reached the pseudoconsole output, 1 if not, 3 on failure. */
static int run_stdio_inner(int inherit, int null_std, const char *side)
{
    session s;
    WCHAR wside[MAX_PATH], args[MAX_PATH + 16];
    int seen;

    to_wide(side, wside, MAX_PATH);
    swprintf(args, MAX_PATH + 16, L"marker \"%ls\"", wside);
    if (!pc_open(&s, 0, 1) || !pc_spawn(&s, NULL, args, inherit, null_std))
        return 3;
    wait_child(&s, 5000, NULL, NULL);
    Sleep(300);
    pc_close(&s, 10000);
    wait_reader(&s, 5000);
    EnterCriticalSection(&s.lock);
    seen = has_bytes(s.buf, s.len, "ESCAPE-MARKER-42");
    LeaveCriticalSection(&s.lock);
    printf("inner done\n");
    fflush(stdout);
    pc_cleanup(&s);
    return seen ? 0 : 1;
}

/* Does the child's output escape into the host's own redirected standard output? */
static void probe_stdio(const char *variant)
{
    char path[MAX_PATH], side[MAX_PATH];
    WCHAR cmd[2048], wvar[64], wside[MAX_PATH];
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE f;
    DWORD code = 0;
    size_t n;
    char *text;
    double started;

    temp_path(path, sizeof path, "stdio");
    temp_path(side, sizeof side, "stdio-child");
    to_wide(variant, wvar, 64);
    to_wide(side, wside, MAX_PATH);
    f = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = NULL;
    si.hStdOutput = f;
    si.hStdError = f;
    swprintf(cmd, 2048, L"\"%ls\" stdio-inner %ls \"%ls\"", self_exe, wvar, wside);
    started = qpc_ms();
    if (f == INVALID_HANDLE_VALUE || !CreateProcessW(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        rec_begin("stdio", variant);
        rec_str("error", "could not start the inner host");
        rec_int("last_error", GetLastError());
        rec_end();
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        return;
    }
    CloseHandle(f);
    if (WaitForSingleObject(pi.hProcess, 30000) != WAIT_OBJECT_0)
        TerminateProcess(pi.hProcess, 98);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    text = read_file(path, &n);
    rec_begin("stdio", variant);
    rec_int("inner_exit_code", code);
    rec_bool("marker_in_pseudoconsole_output", code == 0);
    rec_bool("marker_in_host_stdout", text && strstr(text, "ESCAPE-MARKER-42") != NULL);
    rec_bytes("host_stdout", text ? text : "", n);
    rec_side("child_log", side, started);
    rec_end();
    free(text);
    DeleteFileA(path);
    DeleteFileA(side);
}

int main(int argc, char **argv)
{
    const char *probe = argc > 1 ? argv[1] : "all";
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    WCHAR *slash;
    int all = strcmp(probe, "all") == 0;

    QueryPerformanceFrequency(&qpf);
    GetModuleFileNameW(NULL, self_exe, MAX_PATH);
    wcscpy(child_exe, self_exe);
    slash = wcsrchr(child_exe, L'\\');
    wcscpy(slash ? slash + 1 : child_exe, L"conchild.exe");
    if (GetEnvironmentVariableW(L"CONPROBE_DLL", dll_path, MAX_PATH) && dll_path[0]) {
        HMODULE dll = LoadLibraryExW(dll_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!dll) {
            rec_begin("error", "-");
            rec_str("error", "CONPROBE_DLL could not be loaded");
            rec_int("last_error", GetLastError());
            rec_end();
            return 1;
        }
        p_create = (create_fn)(void *)GetProcAddress(dll, "ConptyCreatePseudoConsole");
        p_close = (close_fn)(void *)GetProcAddress(dll, "ConptyClosePseudoConsole");
        p_release = (release_fn)(void *)GetProcAddress(dll, "ConptyReleasePseudoConsole");
        p_resize = (resize_fn)(void *)GetProcAddress(dll, "ConptyResizePseudoConsole");
        p_clear = (bool_fn)(void *)GetProcAddress(dll, "ConptyClearPseudoConsole");
        p_showhide = (bool_fn)(void *)GetProcAddress(dll, "ConptyShowHidePseudoConsole");
        p_reparent = (reparent_fn)(void *)GetProcAddress(dll, "ConptyReparentPseudoConsole");
        p_dup = (dup_fn)(void *)GetProcAddress(dll, "ConptyDuplicateHostProcessHandle");
        p_pack = (pack_fn)(void *)GetProcAddress(dll, "ConptyPackPseudoConsole");
        p_asuser = (asuser_fn)(void *)GetProcAddress(dll, "ConptyCreatePseudoConsoleAsUser");
    } else {
        dll_path[0] = 0;
        p_create = (create_fn)(void *)GetProcAddress(k32, "CreatePseudoConsole");
        p_close = (close_fn)(void *)GetProcAddress(k32, "ClosePseudoConsole");
        p_release = (release_fn)(void *)GetProcAddress(k32, "ReleasePseudoConsole");
        p_resize = (resize_fn)(void *)GetProcAddress(k32, "ResizePseudoConsole");
        p_clear = (bool_fn)(void *)GetProcAddress(k32, "ClearPseudoConsole");
        p_showhide = (bool_fn)(void *)GetProcAddress(k32, "ShowHidePseudoConsole");
        p_reparent = (reparent_fn)(void *)GetProcAddress(k32, "ReparentPseudoConsole");
        p_asuser = (asuser_fn)(void *)GetProcAddress(k32, "CreatePseudoConsoleAsUser");
    }

    if (strcmp(probe, "owner") == 0)
        return argc > 2 ? run_owner(argv[2]) : 2;
    if (strcmp(probe, "stdio-inner") == 0 && argc > 3)
        return run_stdio_inner(strcmp(argv[2], "sample-inherit") == 0, strcmp(argv[2], "null-std-handles") == 0,
                               argv[3]);

    if (all || strcmp(probe, "env") == 0)
        probe_env();
    if (!p_create || !p_close) {
        rec_begin("error", "-");
        rec_str("error", "CreatePseudoConsole or ClosePseudoConsole is not exported");
        rec_end();
        return 1;
    }
    if (all || strcmp(probe, "eof") == 0) {
        probe_eof(0);
        probe_eof(1);
    }
    if (all || strcmp(probe, "closeinput") == 0) {
        probe_closeinput(0);
        probe_closeinput(1);
    }
    if (all || strcmp(probe, "ctrl") == 0)
        probe_ctrl();
    if (strcmp(probe, "render1") == 0)
        probe_render("item-01-plain", L"item 1", 0, 1);
    if (strcmp(probe, "render1-noanswer") == 0)
        probe_render("item-01-unanswered", L"item 1", 0, 0);
    if (all || strcmp(probe, "ops") == 0)
        probe_ops();
    if (all || strcmp(probe, "asuser") == 0)
        probe_asuser();
    if (all || strcmp(probe, "quickexit") == 0)
        probe_quickexit();
    if (all || strcmp(probe, "render") == 0) {
        probe_render("plain", L"emit", 0, 0);
        probe_render("answer-requests", L"emit", 0, 1);
        probe_render("inherit-cursor", L"emit", FLAG_INHERIT_CURSOR, 1);
        probe_render_items();
    }
    if (all || strcmp(probe, "ownerdeath") == 0)
        probe_ownerdeath();
    if (all || strcmp(probe, "stdio") == 0) {
        probe_stdio("sample-no-inherit");
        probe_stdio("sample-inherit");
        probe_stdio("null-std-handles");
    }
    if (all || strcmp(probe, "leak") == 0)
        probe_leak();
    return 0;
}
