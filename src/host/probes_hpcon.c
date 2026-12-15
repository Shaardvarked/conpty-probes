/* hpcon: what a pseudoconsole handle points at, and ending the host's hold on the session by hand.
 *
 * Arms (the child is conchild's short mode, as in eof; nothing calls Close until the waits have ended):
 *   layout    records the heap block behind the handle and what each pointer-sized slot of it holds
 *             (a handle or not, the object's type, a file's type and name, whether a process handle
 *             is the host's), then waits as eof's control arm does
 *   refclose  only where slot 0 is a pipe, slot 1 a handle and slot 2 the host process: right after
 *             the spawn, slot 1 is set to NULL and the handle it held is closed; then the same waits
 *   xrelease  through a conpty.dll only, and only where kernel32 exports ReleasePseudoConsole: that
 *             function is called on the DLL's handle right after the spawn; then the same waits
 * Each arm runs in its own process, so a wrong read or a refused call ends that arm alone. */
#include "common.h"

#define SLOTS 6

typedef struct {
    USHORT Length, MaximumLength;
    WCHAR *Buffer;
} ustr_t;

typedef LONG(NTAPI *ntqo_fn)(HANDLE, int, PVOID, ULONG, PULONG);

typedef struct {
    ntqo_fn q;
    HANDLE h;
    LONG status;
    WCHAR out[320];
} nameq_t;

static int unsupported(const char *why)
{
    rec_begin("unsupported");
    rec_str("why", why);
    rec_end();
    return ST_UNSUPPORTED;
}

static ntqo_fn ntqo(void)
{
    HMODULE m = GetModuleHandleW(L"ntdll.dll");
    return m ? (ntqo_fn)(void *)GetProcAddress(m, "NtQueryObject") : NULL;
}

/* The object's name. A name query can wait on a synchronous pipe, so it runs on its own thread. */
static DWORD WINAPI nameq_main(void *p)
{
    nameq_t *nq = (nameq_t *)p;
    union {
        ustr_t u;
        WCHAR raw[400];
    } buf;
    ULONG got = 0;

    memset(&buf, 0, sizeof buf);
    nq->status = nq->q(nq->h, 1, &buf, sizeof buf - sizeof(WCHAR), &got);
    if (nq->status >= 0 && buf.u.Buffer && buf.u.Length) {
        size_t n = buf.u.Length / sizeof(WCHAR);
        if (n > 319)
            n = 319;
        memcpy(nq->out, buf.u.Buffer, n * sizeof(WCHAR));
        nq->out[n] = 0;
    }
    return 0;
}

static void slot_record(int i, void *value, const session *s, ntqo_fn q)
{
    HANDLE h = (HANDLE)value;
    DWORD flags = 0, ftype = 0;
    BOOL is_handle = value != NULL && GetHandleInformation(h, &flags);
    char type[64] = "";

    rec_begin("hpcon-slot");
    rec_int("slot", i);
    rec_bool("null", value == NULL);
    rec_bool("is_handle", is_handle);
    if (is_handle && q) {
        union {
            ustr_t u;
            WCHAR raw[300];
        } tb;
        struct {
            ULONG attributes, access, handles, pointers, reserved[10];
        } basic;
        ULONG got = 0;

        memset(&tb, 0, sizeof tb);
        memset(&basic, 0, sizeof basic);
        if (q(h, 2, &tb, sizeof tb - sizeof(WCHAR), &got) >= 0 && tb.u.Buffer)
            WideCharToMultiByte(CP_UTF8, 0, tb.u.Buffer, tb.u.Length / sizeof(WCHAR), type, sizeof type - 1, NULL, NULL);
        rec_str("type", type);
        if (q(h, 0, &basic, sizeof basic, &got) >= 0)
            rec_hex("access", basic.access);
    }
    if (is_handle && strcmp(type, "Process") == 0) {
        DWORD pid = GetProcessId(h);
        rec_bool("is_host", s->host.pid != 0 && pid == s->host.pid);
        rec_bool("is_self", pid == GetCurrentProcessId());
    }
    if (is_handle && strcmp(type, "File") == 0) {
        static nameq_t nq[SLOTS]; /* a thread that never returns keeps its own */
        HANDLE t;

        ftype = GetFileType(h);
        rec_int("file_type", ftype);
        nq[i].q = q;
        nq[i].h = h;
        nq[i].status = 1;
        nq[i].out[0] = 0;
        t = CreateThread(NULL, 0, nameq_main, &nq[i], 0, NULL);
        if (t && WaitForSingleObject(t, 1500) == WAIT_OBJECT_0) {
            rec_hex("name_status", (unsigned long)nq[i].status);
            rec_wstr("name", nq[i].out);
        } else {
            rec_bool("name_timeout", 1);
            if (t)
                TerminateThread(t, 0);
        }
        if (t)
            CloseHandle(t);
    }
    rec_end();
}

/* The busy heap block that starts at p, in any of the process's heaps. */
static int heap_block(void *p, SIZE_T *size, int *process_heap)
{
    HANDLE heaps[64];
    DWORD n = GetProcessHeaps(64, heaps), i;
    int found = 0;

    for (i = 0; i < n && i < 64 && !found; i++) {
        PROCESS_HEAP_ENTRY e;
        memset(&e, 0, sizeof e);
        if (!HeapLock(heaps[i]))
            continue;
        while (HeapWalk(heaps[i], &e)) {
            if ((e.wFlags & PROCESS_HEAP_ENTRY_BUSY) && e.lpData == p) {
                found = 1;
                *size = e.cbData;
                *process_heap = heaps[i] == GetProcessHeap();
                break;
            }
        }
        HeapUnlock(heaps[i]);
    }
    return found;
}

/* Reads and records the block; returns 1 where slot 0 is a pipe, slot 1 a handle and slot 2 the host. */
static int layout_record(session *s)
{
    void *slot[SLOTS];
    SIZE_T size = 0, got = 0, want;
    int process_heap = 0, in_heap, nslots, i, identified;
    ntqo_fn q = ntqo();
    DWORD flags = 0;

    memset(slot, 0, sizeof slot);
    in_heap = s->pc ? heap_block(s->pc, &size, &process_heap) : 0;
    want = in_heap && size < sizeof slot ? size - size % sizeof(void *) : (in_heap ? sizeof slot : 3 * sizeof(void *));
    if (!s->pc || !ReadProcessMemory(GetCurrentProcess(), s->pc, slot, want, &got))
        got = 0;
    nslots = (int)(got / sizeof(void *));
    rec_begin("hpcon-layout");
    rec_bool("handle_null", s->pc == NULL);
    rec_bool("in_heap", in_heap);
    if (in_heap) {
        rec_int("block_size", (long long)size);
        rec_bool("process_heap", process_heap);
    }
    rec_int("pointer_size", (long long)sizeof(void *));
    rec_int("slots_read", nslots);
    rec_bool("type_query", q != NULL);
    rec_end();
    for (i = 0; i < nslots; i++)
        slot_record(i, slot[i], s, q);
    identified = nslots >= 3 && slot[0] && slot[1] && slot[2] && s->host.pid &&
                 GetProcessId((HANDLE)slot[2]) == s->host.pid && GetFileType((HANDLE)slot[0]) == FILE_TYPE_PIPE &&
                 GetHandleInformation((HANDLE)slot[1], &flags);
    rec_begin("layout");
    rec_bool("identified", identified);
    rec_end();
    return identified;
}

int probe_hpcon(const char *arm)
{
    typedef HRESULT(WINAPI * k32_release_fn)(void *);
    arm_t a;
    sess_opts o;
    int refclose = strcmp(arm, "refclose") == 0, xrelease = strcmp(arm, "xrelease") == 0, identified;
    k32_release_fn k32_release = NULL;

    if (!refclose && !xrelease && strcmp(arm, "layout") != 0)
        return unsupported("bad arm");
    if (xrelease) {
        HMODULE k = GetModuleHandleW(L"kernel32.dll");
        if (!g_api.from_dll)
            return unsupported("not through a conpty.dll");
        k32_release = k ? (k32_release_fn)(void *)GetProcAddress(k, "ReleasePseudoConsole") : NULL;
        if (!k32_release)
            return unsupported("kernel32 has no ReleasePseudoConsole");
    }
    sess_default_opts(&o);
    if (!arm_start(&a, &o, "short", 1, FALSE)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    identified = layout_record(&a.s);
    if (refclose && !identified) {
        sess_close(&a.s, 10000);
        arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
        arm_finish(&a);
        return unsupported("layout not identified");
    }
    if (refclose) {
        HANDLE *layout = (HANDLE *)a.s.pc, ref = layout[1];
        LONG64 t0 = ticks();
        BOOL ok;
        layout[1] = NULL;
        ok = CloseHandle(ref);
        rec_op("refclose", 1, ok ? S_OK : HRESULT_FROM_WIN32(GetLastError()), t0, ticks(),
               "slot 1 set to NULL and its handle closed, right after spawn");
    } else if (xrelease) {
        LONG64 t0 = ticks();
        HRESULT hr = k32_release(a.s.pc);
        rec_op("k32-release", 1, hr, t0, ticks(), "kernel32's ReleasePseudoConsole on the DLL's handle, right after spawn");
    }
    /* no Close until the waits have ended */
    arm_wait3(&a, a.s.t_spawn, 5000, 0, "before-close");
    rec_sample("before-close", &a.s);
    if (refclose || xrelease)
        layout_record(&a.s);
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}
