/* consmoke: a pseudoconsole smoke test that imports kernel32 alone (no user32, the static C
 * runtime), for minimal container images such as nanoserver.
 *
 *   consmoke out=FILE     creates a pseudoconsole through kernel32, starts "consmoke child" in it,
 *                         waits for the child's marker, types a line, waits for its echo, the
 *                         child's exit, Close and EOF; writes one JSON object per stage to FILE
 *   consmoke child        run inside the pseudoconsole: writes SMOKE-MARKER, reads one cooked line,
 *                         writes GOT:<line>, exits 0
 *
 * Exit codes: 0 every stage passed, 1 a stage failed (see FILE), 2 FILE could not be opened. A
 * process that never starts (a missing DLL) is classified by its launcher, not here.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef HRESULT(WINAPI *create_fn)(COORD, HANDLE, HANDLE, DWORD, void **);
typedef void(WINAPI *close_fn)(void *);
typedef LONG(WINAPI *rtlver_fn)(OSVERSIONINFOW *);

#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 0x00020016
#endif

static HANDLE g_log = INVALID_HANDLE_VALUE;
static HANDLE g_out_r, g_in_w;
static CRITICAL_SECTION g_lock;
static char g_buf[65536];
static size_t g_len;
static volatile LONG g_eof;
static int g_da1_answered;

static void out(const char *fmt, ...)
{
    char b[1024];
    va_list ap;
    int n;
    DWORD w;

    va_start(ap, fmt);
    n = _vsnprintf(b, sizeof b - 2, fmt, ap);
    va_end(ap);
    if (n < 0)
        n = (int)sizeof b - 3;
    b[n++] = '\n';
    WriteFile(g_log, b, (DWORD)n, &w, NULL);
}

static const char *arg(int argc, char **argv, const char *key)
{
    size_t k = strlen(key);
    int i;
    for (i = 1; i < argc; i++)
        if (strncmp(argv[i], key, k) == 0 && argv[i][k] == '=')
            return argv[i] + k + 1;
    return NULL;
}

static int child(void)
{
    HANDLE o = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    HANDLE i = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    char line[128], msg[160];
    DWORD n = 0, w, k;

    if (o == INVALID_HANDLE_VALUE)
        return 3;
    WriteFile(o, "SMOKE-MARKER\r\n", 14, &w, NULL);
    if (i == INVALID_HANDLE_VALUE || !ReadFile(i, line, sizeof line - 1, &n, NULL))
        n = 0;
    for (k = 0; k < n; k++)
        if (line[k] == '\r' || line[k] == '\n')
            break;
    line[k] = 0;
    n = (DWORD)_snprintf(msg, sizeof msg, "GOT:%s\r\n", line);
    WriteFile(o, msg, n, &w, NULL);
    Sleep(200);
    return 0;
}

static DWORD WINAPI reader(LPVOID unused)
{
    char b[4096];
    DWORD n, w;
    (void)unused;
    for (;;) {
        if (!ReadFile(g_out_r, b, sizeof b, &n, NULL) || n == 0) {
            InterlockedExchange(&g_eof, 1);
            return 0;
        }
        EnterCriticalSection(&g_lock);
        if (g_len + n < sizeof g_buf) {
            memcpy(g_buf + g_len, b, n);
            g_len += n;
            g_buf[g_len] = 0;
        }
        /* a host that waits for the terminal's DA1 answer gets one */
        if (!g_da1_answered && strstr(g_buf, "\x1b[c")) {
            g_da1_answered = 1;
            WriteFile(g_in_w, "\x1b[?1;0c", 7, &w, NULL);
        }
        LeaveCriticalSection(&g_lock);
    }
}

static int wait_for(const char *needle, DWORD ms)
{
    DWORD start = GetTickCount();
    int found;
    do {
        EnterCriticalSection(&g_lock);
        found = strstr(g_buf, needle) != NULL;
        LeaveCriticalSection(&g_lock);
        if (found)
            return 1;
        Sleep(10);
    } while (GetTickCount() - start < ms);
    return 0;
}

int main(int argc, char **argv)
{
    const char *path = arg(argc, argv, "out");
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll"), nt = GetModuleHandleW(L"ntdll.dll");
    create_fn create = (create_fn)(void *)GetProcAddress(k32, "CreatePseudoConsole");
    close_fn closepc = (close_fn)(void *)GetProcAddress(k32, "ClosePseudoConsole");
    rtlver_fn rtlver = nt ? (rtlver_fn)(void *)GetProcAddress(nt, "RtlGetVersion") : NULL;
    OSVERSIONINFOW vi;
    HANDLE in_r = NULL, out_w = NULL, th;
    void *pc = NULL;
    COORD size = {80, 25};
    HRESULT hr;
    STARTUPINFOEXW si;
    PROCESS_INFORMATION pi;
    SIZE_T asz = 0;
    WCHAR self[MAX_PATH], cmd[MAX_PATH + 16];
    DWORD w, code = 0;
    BOOL ok;
    int marker = 0, echo = 0, exited = 0, eof = 0;

    if (argc > 1 && strcmp(argv[1], "child") == 0)
        return child();
    if (!path)
        return 2;
    {
        WCHAR wp[MAX_PATH];
        MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, MAX_PATH);
        g_log = CreateFileW(wp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
    }
    if (g_log == INVALID_HANDLE_VALUE)
        return 2;
    InitializeCriticalSection(&g_lock);
    memset(&vi, 0, sizeof vi);
    vi.dwOSVersionInfoSize = sizeof vi;
    if (rtlver)
        rtlver(&vi);
    out("{\"stage\":\"start\",\"build\":%lu,\"major\":%lu,\"minor\":%lu,\"has_create\":%s,\"has_close\":%s}",
        (unsigned long)vi.dwBuildNumber, (unsigned long)vi.dwMajorVersion, (unsigned long)vi.dwMinorVersion,
        create ? "true" : "false", closepc ? "true" : "false");
    if (!create || !closepc) {
        out("{\"stage\":\"done\",\"result\":\"no-pseudoconsole-api\"}");
        return 1;
    }
    if (!CreatePipe(&in_r, &g_in_w, NULL, 0) || !CreatePipe(&g_out_r, &out_w, NULL, 0)) {
        out("{\"stage\":\"done\",\"result\":\"pipes-failed\",\"err\":%lu}", (unsigned long)GetLastError());
        return 1;
    }
    hr = create(size, in_r, out_w, 0, &pc);
    CloseHandle(in_r);
    CloseHandle(out_w);
    out("{\"stage\":\"create\",\"hresult\":\"0x%08lx\"}", (unsigned long)hr);
    if (FAILED(hr)) {
        out("{\"stage\":\"done\",\"result\":\"create-failed\"}");
        return 1;
    }
    th = CreateThread(NULL, 0, reader, NULL, 0, NULL);
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    InitializeProcThreadAttributeList(NULL, 1, 0, &asz);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, asz);
    ok = si.lpAttributeList && InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &asz) &&
         UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, pc, sizeof pc, NULL,
                                   NULL);
    GetModuleFileNameW(NULL, self, MAX_PATH);
    _snwprintf(cmd, MAX_PATH + 16, L"\"%s\" child", self);
    memset(&pi, 0, sizeof pi);
    ok = ok && CreateProcessW(NULL, cmd, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo,
                              &pi);
    out("{\"stage\":\"spawn\",\"ok\":%s,\"err\":%lu}", ok ? "true" : "false", (unsigned long)(ok ? 0 : GetLastError()));
    if (ok) {
        marker = wait_for("SMOKE-MARKER", 15000);
        WriteFile(g_in_w, "hello\r", 6, &w, NULL);
        echo = wait_for("GOT:hello", 5000);
        exited = WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    closepc(pc);
    eof = th && WaitForSingleObject(th, 5000) == WAIT_OBJECT_0;
    out("{\"stage\":\"done\",\"result\":\"%s\",\"marker\":%s,\"echo\":%s,\"child_exited\":%s,\"child_exit_code\":\"0x%08lx\","
        "\"eof\":%s,\"da1_answered\":%s,\"bytes\":%lu}",
        ok && marker && echo && exited && eof ? "ok" : "stage-failed", marker ? "true" : "false", echo ? "true" : "false",
        exited ? "true" : "false", (unsigned long)code, eof ? "true" : "false", g_da1_answered ? "true" : "false",
        (unsigned long)g_len);
    return ok && marker && echo && exited && eof ? 0 : 1;
}
