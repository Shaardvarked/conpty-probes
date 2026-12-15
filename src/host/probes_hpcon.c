/* hpcon: what a pseudoconsole handle points at, and ending the host's hold on the session by hand.
 *
 * Arms (the child is conchild's short mode, as in eof; nothing calls Close until the waits have ended).
 * The block is read and recorded before the child is spawned (label before-spawn), so that the call
 * under test comes right after the spawn, as eof's release arm does:
 *   layout    records the heap block behind the handle and what each pointer-sized slot of it holds
 *             (a handle or not, the object's type, a file's type and name, whether a process handle
 *             is the host's), then waits as eof's control arm does
 *   refclose  only where slot 0 is a pipe, slot 1 a file handle and slot 2 the host process: right
 *             after the spawn, slot 1 is set to NULL and the handle it held is closed; then the same
 *             waits, and the block again (label after)
 *   xrelease  through a conpty.dll only, and only where kernel32 exports ReleasePseudoConsole: that
 *             function is called on the DLL's handle right after the spawn; then the same waits, and
 *             the block again (label after)
 * Each arm runs in its own process, so a wrong read or a refused call ends that arm alone. A risk
 * record is written before refclose's and xrelease's call: a process that ends without an arm-end
 * after it died in or after that call (validate.py counts such a row as crashed, not as incomplete). */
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

/* Records one slot; type (64 bytes) receives the object's type name, or "" if it is not a handle. */
static void slot_record(const char *label, int i, void *value, const session *s, ntqo_fn q, char *type)
{
    HANDLE h = (HANDLE)value;
    DWORD flags = 0, ftype = 0;
    BOOL is_handle = value != NULL && GetHandleInformation(h, &flags);

    type[0] = 0;
    rec_begin("hpcon-slot");
    rec_str("label", label);
    rec_int("slot", i);
    rec_bool("null", value == NULL);
    rec_bool("is_handle", is_handle);
    if (is_handle && q) {
        union {
            ustr_t u;
            WCHAR raw[300];
        } tb;
        union { /* the basic information is 56 bytes and ends with a 64-bit time */
            struct {
                ULONG attributes, access, handles, pointers, reserved[10];
            } f;
            ULONGLONG align;
        } basic;
        ULONG got = 0;
        int n;

        memset(&tb, 0, sizeof tb);
        memset(&basic, 0, sizeof basic);
        if (q(h, 2, &tb, sizeof tb - sizeof(WCHAR), &got) >= 0 && tb.u.Buffer) {
            n = WideCharToMultiByte(CP_UTF8, 0, tb.u.Buffer, tb.u.Length / sizeof(WCHAR), type, 63, NULL, NULL);
            type[n > 0 ? n : 0] = 0;
        }
        rec_str("type", type);
        if (q(h, 0, &basic, sizeof basic.f, &got) >= 0)
            rec_hex("access", basic.f.access);
    }
    if (is_handle && strcmp(type, "Process") == 0) {
        DWORD pid = GetProcessId(h);
        rec_bool("is_host", s->host.pid != 0 && pid == s->host.pid);
        rec_bool("is_self", pid == GetCurrentProcessId());
    }
    if (is_handle && strcmp(type, "File") == 0) {
        /* one request per query: a thread that has not returned in time is left alone with its own (it
         * cannot be stopped safely, and the process ends at the arm's end) */
        nameq_t *nq = (nameq_t *)calloc(1, sizeof *nq);
        HANDLE t = NULL;

        ftype = GetFileType(h);
        rec_int("file_type", ftype);
        if (nq) {
            nq->q = q;
            nq->h = h;
            nq->status = 1;
            t = CreateThread(NULL, 0, nameq_main, nq, 0, NULL);
        }
        if (t && WaitForSingleObject(t, 1500) == WAIT_OBJECT_0) {
            /* a pipe's or the console driver's name is recorded whole; any other name only up to its device
             * (\Device\NAME), since a file's path could name the account */
            int pipe = wcsncmp(nq->out, L"\\Device\\NamedPipe", 17) == 0 && (nq->out[17] == 0 || nq->out[17] == L'\\');
            int con = wcsncmp(nq->out, L"\\Device\\ConDrv", 14) == 0 && (nq->out[14] == 0 || nq->out[14] == L'\\');
            int cut_made = 0;
            if (!pipe && !con && nq->out[0]) {
                WCHAR *cut = nq->out[0] == L'\\' ? wcschr(nq->out + 1, L'\\') : NULL;
                cut = cut ? wcschr(cut + 1, L'\\') : NULL;
                if (cut) {
                    *cut = 0;
                    cut_made = 1;
                } else if (wcsncmp(nq->out, L"\\Device\\", 8) != 0) {
                    nq->out[0] = 0;
                    cut_made = 1;
                }
            }
            rec_hex("name_status", (unsigned long)nq->status);
            rec_wstr("name", nq->out);
            rec_bool("name_cut", cut_made);
            free(nq);
        } else {
            rec_bool("name_timeout", 1);
        }
        if (t)
            CloseHandle(t);
    }
    rec_end();
}

/* The busy heap entry that p belongs to, in any of the process's heaps: 1 if the entry starts at p, 2 if p
 * lies inside it (offset bytes in), 0 if none. size is the entry's size. */
static int heap_block(void *p, SIZE_T *size, SIZE_T *offset, int *process_heap)
{
    HANDLE heaps[64];
    DWORD n = GetProcessHeaps(64, heaps), i;
    int found = 0;

    if (n > 64) /* more heaps than the array holds: the function filled none of it */
        return 0;
    for (i = 0; i < n && found != 1; i++) {
        PROCESS_HEAP_ENTRY e;
        memset(&e, 0, sizeof e);
        if (!HeapLock(heaps[i]))
            continue;
        while (HeapWalk(heaps[i], &e)) {
            ULONG_PTR d = (ULONG_PTR)e.lpData, q = (ULONG_PTR)p;
            if (!(e.wFlags & PROCESS_HEAP_ENTRY_BUSY))
                continue;
            if (q == d || (!found && q > d && q - d < e.cbData)) {
                found = q == d ? 1 : 2;
                *size = e.cbData;
                *offset = (SIZE_T)(q - d);
                *process_heap = heaps[i] == GetProcessHeap();
                if (found == 1)
                    break;
            }
        }
        HeapUnlock(heaps[i]);
    }
    return found;
}

/* Reads and records the block; returns 1 where slot 0 is a pipe, slot 1 a file handle and slot 2 the host. */
static int layout_record(session *s, const char *label)
{
    void *slot[SLOTS];
    char type[SLOTS][64];
    SIZE_T size = 0, offset = 0, got = 0, want, room;
    int process_heap = 0, in_heap, nslots, i, identified;
    ntqo_fn q = ntqo();

    memset(slot, 0, sizeof slot);
    memset(type, 0, sizeof type);
    in_heap = s->pc ? heap_block(s->pc, &size, &offset, &process_heap) : 0;
    room = in_heap ? size - offset : 3 * sizeof(void *);
    want = room < sizeof slot ? room - room % sizeof(void *) : sizeof slot;
    if (!s->pc || !ReadProcessMemory(GetCurrentProcess(), s->pc, slot, want, &got))
        got = 0;
    nslots = (int)(got / sizeof(void *));
    rec_begin("hpcon-layout");
    rec_str("label", label);
    rec_bool("handle_null", s->pc == NULL);
    rec_bool("in_heap", in_heap == 1);
    rec_bool("inside_entry", in_heap == 2);
    if (in_heap) {
        rec_int("block_size", (long long)size);
        rec_int("block_offset", (long long)offset);
        rec_bool("process_heap", process_heap);
    }
    rec_int("pointer_size", (long long)sizeof(void *));
    rec_int("slots_read", nslots);
    rec_bool("type_query", q != NULL);
    rec_end();
    for (i = 0; i < nslots; i++)
        slot_record(label, i, slot[i], s, q, type[i]);
    identified = nslots >= 3 && slot[0] && slot[1] && slot[2] && s->host.pid &&
                 strcmp(type[2], "Process") == 0 && GetProcessId((HANDLE)slot[2]) == s->host.pid &&
                 strcmp(type[0], "File") == 0 && GetFileType((HANDLE)slot[0]) == FILE_TYPE_PIPE &&
                 strcmp(type[1], "File") == 0;
    rec_begin("layout");
    rec_str("label", label);
    rec_bool("identified", identified);
    rec_end();
    return identified;
}

static void rec_risk(const char *what)
{
    rec_begin("risk");
    rec_str("what", what);
    rec_int("t", ticks());
    rec_end();
}

typedef HRESULT(WINAPI *k32_release_fn)(void *);

/* kernel32's function on a handle it did not make: a fault inside it is caught and its code returned
 * (compilers without structured exception handling make the call unguarded). */
static int guarded_release(k32_release_fn f, void *pc, HRESULT *hr, DWORD *code)
{
    int returned = 1;

    *code = 0;
#if defined(_MSC_VER) || defined(PROBE_SEH)
    __try {
        *hr = f(pc);
    } __except (*code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        returned = 0;
    }
#else
    *hr = f(pc);
#endif
    return returned;
}

int probe_hpcon(const char *arm)
{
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
    if (!arm_start(&a, &o, NULL, 1, FALSE)) { /* the session alone: the child is spawned below */
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    identified = layout_record(&a.s, "before-spawn");
    if (refclose && !identified) {
        sess_close(&a.s, 10000);
        arm_finish(&a);
        return unsupported("layout not identified");
    }
    if (!sess_spawn(&a.s, "short", &a.rh, a.ev.base, 1, FALSE)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    if (refclose) {
        HANDLE *layout = (HANDLE *)a.s.pc, ref;
        LONG64 t0;
        BOOL ok;
        rec_risk("refclose");
        t0 = ticks();
        ref = layout[1];
        layout[1] = NULL;
        ok = CloseHandle(ref);
        rec_op("refclose", 1, ok ? S_OK : HRESULT_FROM_WIN32(GetLastError()), t0, ticks(),
               "slot 1 set to NULL and its handle closed, right after spawn");
    } else if (xrelease) {
        LONG64 t0;
        HRESULT hr = 0;
        DWORD code = 0;
        int returned;
        rec_risk("k32-release");
        t0 = ticks();
        returned = guarded_release(k32_release, a.s.pc, &hr, &code);
        rec_op("k32-release", 1, returned ? hr : (HRESULT)code, t0, ticks(),
               returned ? "kernel32's ReleasePseudoConsole on the DLL's handle, right after spawn"
                        : "kernel32's ReleasePseudoConsole on the DLL's handle raised this exception");
        rec_begin("k32-release");
        rec_bool("returned", returned);
        rec_hex("exception", code);
        rec_end();
    }
    /* no Close until the waits have ended */
    arm_wait3(&a, a.s.t_spawn, 5000, 0, "before-close");
    rec_sample("before-close", &a.s);
    if (refclose || xrelease)
        layout_record(&a.s, "after");
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}
