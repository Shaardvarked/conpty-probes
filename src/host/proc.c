/* proc: process observation. A state is read only from a verified handle: a process we could not
 * open is "inaccessible", never "gone". */
#include "common.h"

#include <tlhelp32.h>

const char *ps_name(int s)
{
    switch (s) {
    case PS_LIVE: return "live";
    case PS_EXITED: return "exited";
    case PS_INACCESSIBLE: return "inaccessible";
    case PS_WAIT_FAILED: return "wait-failed";
    }
    return "unobserved";
}

int proc_open(proc_t *p, DWORD pid)
{
    DWORD len = MAX_PATH;

    memset(p, 0, sizeof *p);
    p->pid = pid;
    if (!pid)
        return 0;
    p->h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, pid);
    if (!p->h) {
        p->open_err = GetLastError();
        return 0;
    }
    if (!QueryFullProcessImageNameW(p->h, 0, p->image, &len))
        p->image[0] = 0;
    return 1;
}

void proc_adopt(proc_t *p, HANDLE h, DWORD pid)
{
    DWORD len = MAX_PATH;

    memset(p, 0, sizeof *p);
    p->pid = pid;
    p->h = h;
    if (h && !QueryFullProcessImageNameW(h, 0, p->image, &len))
        p->image[0] = 0;
}

void proc_close(proc_t *p)
{
    if (p->h)
        CloseHandle(p->h);
    p->h = NULL;
}

int proc_state(proc_t *p, DWORD timeout_ms, DWORD *code)
{
    DWORD w;

    if (!p->pid)
        return PS_UNOBSERVED;
    if (!p->h)
        return PS_INACCESSIBLE;
    w = WaitForSingleObject(p->h, timeout_ms);
    if (w == WAIT_TIMEOUT)
        return PS_LIVE;
    if (w != WAIT_OBJECT_0)
        return PS_WAIT_FAILED;
    if (code && !GetExitCodeProcess(p->h, code))
        *code = 0xffffffff;
    return PS_EXITED;
}

/* "<prefix>_state", "<prefix>_exit_code", "<prefix>_t" (ticks when the state was read). */
void rec_proc(const char *prefix, proc_t *p, DWORD timeout_ms)
{
    char k[64];
    DWORD code = 0;
    int s = proc_state(p, timeout_ms, &code);
    LONG64 t = ticks();

    snprintf(k, sizeof k, "%s_state", prefix);
    rec_str(k, ps_name(s));
    snprintf(k, sizeof k, "%s_t", prefix);
    rec_int(k, t);
    if (s == PS_EXITED) {
        FILETIME created, exited, kernel, user, now;
        snprintf(k, sizeof k, "%s_exit_code", prefix);
        rec_hex(k, code);
        /* when it exited, as microseconds before this record: places the exit on the tick timeline */
        if (GetProcessTimes(p->h, &created, &exited, &kernel, &user)) {
            ULONGLONG e = ((ULONGLONG)exited.dwHighDateTime << 32) | exited.dwLowDateTime, n;
            GetSystemTimePreciseAsFileTime(&now);
            n = ((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime;
            snprintf(k, sizeof k, "%s_exited_us_ago", prefix);
            rec_int(k, n >= e ? (long long)((n - e) / 10) : -1);
        }
    }
    if (s == PS_INACCESSIBLE) {
        snprintf(k, sizeof k, "%s_open_err", prefix);
        rec_int(k, p->open_err);
    }
}

int host_children(DWORD parent, DWORD *pids, int max)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe;
    int n = 0;

    if (snap == INVALID_HANDLE_VALUE)
        return -1;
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

DWORD new_host(DWORD parent, const DWORD *old, int nold, DWORD timeout_ms)
{
    LONG64 end = ticks() + (LONG64)timeout_ms * g_qpf.QuadPart / 1000;
    DWORD now[64];
    int n, i, j;

    do {
        n = host_children(parent, now, 64);
        for (i = 0; i < n; i++) {
            for (j = 0; j < nold && old[j] != now[i]; j++)
                ;
            if (j == nold)
                return now[i];
        }
        Sleep(5);
    } while (ticks() < end);
    return 0;
}
