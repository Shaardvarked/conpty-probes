/* duplex: the transport reference arm (plan 5.1, R17). Outside the documented contract and
 * non-normative: CreatePseudoConsole documents synchronous handles.
 *
 * As Microsoft Terminal does (c6e40e9, src/types/utils.cpp CreateOverlappedPipe and
 * ConptyConnection.cpp): one unnamed duplex pipe created through ntdll with 128 KiB quotas, the
 * server end kept for overlapped I/O, the client end passed as both input and output. Recorded:
 * endpoint types, requested and actual buffer sizes, that half-close is impossible (one handle
 * carries both directions). Gates, in order; the first failure ends the arm as an unsupported
 * capability:
 *   create      the pseudoconsole is created
 *   roundtrip   the child starts; a key written reaches its read; its output reaches the host
 *   concurrent  a write completes while the host's read is pending (separate OVERLAPPED, events)
 *   cancel      CancelIoEx on the pending read completes it with ERROR_OPERATION_ABORTED
 *   liveness    after the cancellation, a key reaches the child and its output reaches the host
 *   close       ClosePseudoConsole returns within 10 s
 * The host answers start-up requests with the usual responder.
 *
 * Arms: ref (the above). split and split-ovl run the same gates over two named pipes, one for each
 * direction: the test program's ends are opened for overlapped I/O (the read end of the output pipe,
 * the write end of the input pipe); the ends passed to CreatePseudoConsole are opened without
 * FILE_FLAG_OVERLAPPED (split) or with it (split-ovl). With two pipes the gates say less than their names:
 * "concurrent" is a write to the input pipe while a read of the output pipe is pending, and "cancel" cancels
 * that read alone.
 *
 * After the close gate every arm closes its own pipe ends at once, without reading the output to its end.
 * split-drain and split-ovl-drain are split and split-ovl with the other order: they read on until the output
 * pipe ends (10 s at most) and close their ends after that. Every arm then records, as "duplex-host", when the
 * host process ended: its state 5 s after the ends were closed and, if it still runs, 25 s later, with its
 * thread count and processor time at both moments. A host that still runs then is ended by the probe. */
#include "common.h"

#include <tlhelp32.h>
#include <winternl.h>

typedef NTSTATUS(NTAPI *nt_create_file_fn)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER,
                                           ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
typedef NTSTATUS(NTAPI *nt_create_pipe_fn)(PHANDLE, ULONG, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, ULONG, ULONG, ULONG,
                                           ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, PLARGE_INTEGER);

#define DX_FILE_OPEN 1
#define DX_FILE_CREATE 2
#define DX_FILE_SYNCHRONOUS_IO_NONALERT 0x20
#define DX_FILE_NON_DIRECTORY_FILE 0x40
#define DX_OBJ_CASE_INSENSITIVE 0x40
#define DX_BUF (128 * 1024)

typedef struct {
    HANDLE rd, wr, rd_ev, stop_ev, thread; /* rd and wr are one handle in the ref arm */
    CRITICAL_SECTION lock;
    unsigned char *buf;
    size_t len, cap;
    struct responder_s resp;
    OVERLAPPED ovr;
    volatile LONG pending, cancelled, reads, failed;
    volatile LONG read_err;
} dx_t;

static int unsupported(const char *why)
{
    rec_begin("unsupported");
    rec_str("why", why);
    rec_end();
    return ST_UNSUPPORTED;
}

static LONG nt_pipe(HANDLE *server, HANDLE *client, LONG *st_dir, LONG *st_server, LONG *st_client)
{
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    nt_create_file_fn ncf = nt ? (nt_create_file_fn)(void *)GetProcAddress(nt, "NtCreateFile") : NULL;
    nt_create_pipe_fn ncp = nt ? (nt_create_pipe_fn)(void *)GetProcAddress(nt, "NtCreateNamedPipeFile") : NULL;
    UNICODE_STRING dirpath, empty;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    LARGE_INTEGER timeout;
    HANDLE dir = NULL;
    static WCHAR dirname[] = L"\\Device\\NamedPipe\\";

    *server = *client = NULL;
    if (!ncf || !ncp)
        return -1;
    dirpath.Buffer = dirname;
    dirpath.Length = (USHORT)(wcslen(dirname) * sizeof(WCHAR));
    dirpath.MaximumLength = (USHORT)(dirpath.Length + sizeof(WCHAR));
    memset(&oa, 0, sizeof oa);
    oa.Length = sizeof oa;
    oa.ObjectName = &dirpath;
    *st_dir = ncf(&dir, SYNCHRONIZE | GENERIC_READ, &oa, &io, NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, DX_FILE_OPEN,
                  DX_FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (*st_dir < 0)
        return *st_dir;
    memset(&empty, 0, sizeof empty);
    memset(&oa, 0, sizeof oa);
    oa.Length = sizeof oa;
    oa.ObjectName = &empty;
    oa.Attributes = DX_OBJ_CASE_INSENSITIVE;
    oa.RootDirectory = dir;
    timeout.QuadPart = -10000000LL; /* 1 s */
    *st_server = ncp(server, SYNCHRONIZE | GENERIC_READ | GENERIC_WRITE, &oa, &io, FILE_SHARE_READ | FILE_SHARE_WRITE,
                     DX_FILE_CREATE, 0, 0 /* byte stream */, 0 /* byte mode */, 0 /* queue operation */, 1, DX_BUF,
                     DX_BUF, &timeout);
    CloseHandle(dir);
    if (*st_server < 0)
        return *st_server;
    oa.RootDirectory = *server;
    *st_client = ncf(client, SYNCHRONIZE | GENERIC_READ | GENERIC_WRITE, &oa, &io, NULL, 0,
                     FILE_SHARE_READ | FILE_SHARE_WRITE, DX_FILE_OPEN, DX_FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (*st_client < 0) {
        CloseHandle(*server);
        *server = NULL;
    }
    return *st_client;
}

/* An overlapped write on its own OVERLAPPED and event; returns bytes written, -1 on failure. */
static long dx_write(dx_t *d, const void *b, DWORD n, DWORD *err, int *read_was_pending)
{
    OVERLAPPED ov;
    DWORD w = 0;
    BOOL ok;

    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) {
        *err = GetLastError();
        return -1;
    }
    if (read_was_pending)
        *read_was_pending = d->pending;
    ok = WriteFile(d->wr, b, n, NULL, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, 5000) != WAIT_OBJECT_0) {
            CancelIoEx(d->wr, &ov);
            GetOverlappedResult(d->wr, &ov, &w, TRUE);
            *err = WAIT_TIMEOUT;
            CloseHandle(ov.hEvent);
            return -1;
        }
        ok = GetOverlappedResult(d->wr, &ov, &w, FALSE);
    } else if (ok) {
        GetOverlappedResult(d->wr, &ov, &w, FALSE);
    }
    *err = ok ? 0 : GetLastError();
    CloseHandle(ov.hEvent);
    return ok ? (long)w : -1;
}

static DWORD WINAPI dx_reader(LPVOID p)
{
    dx_t *d = p;
    static unsigned char tmp[16384];
    resp_action acts[RESP_MAX_ACTIONS];

    for (;;) {
        HANDLE w2[2];
        DWORD n = 0, wr, e;
        BOOL ok;
        int na, i;

        memset(&d->ovr, 0, sizeof d->ovr);
        d->ovr.hEvent = d->rd_ev;
        ResetEvent(d->rd_ev);
        ok = ReadFile(d->rd, tmp, sizeof tmp, NULL, &d->ovr);
        if (!ok && GetLastError() != ERROR_IO_PENDING) {
            InterlockedExchange(&d->read_err, (LONG)GetLastError());
            InterlockedExchange(&d->failed, 1);
            return 0;
        }
        InterlockedExchange(&d->pending, 1);
        w2[0] = d->rd_ev;
        w2[1] = d->stop_ev;
        wr = WaitForMultipleObjects(2, w2, FALSE, INFINITE);
        if (wr != WAIT_OBJECT_0) {
            CancelIoEx(d->rd, &d->ovr);
            GetOverlappedResult(d->rd, &d->ovr, &n, TRUE);
            InterlockedExchange(&d->pending, 0);
            return 0;
        }
        ok = GetOverlappedResult(d->rd, &d->ovr, &n, FALSE);
        e = ok ? 0 : GetLastError();
        InterlockedExchange(&d->pending, 0);
        if (!ok && e == ERROR_OPERATION_ABORTED) {
            InterlockedIncrement(&d->cancelled);
            continue;
        }
        if (!ok) {
            InterlockedExchange(&d->read_err, (LONG)e);
            InterlockedExchange(&d->failed, 1);
            return 0;
        }
        InterlockedIncrement(&d->reads);
        EnterCriticalSection(&d->lock);
        if (d->len + n > d->cap) {
            size_t nc = (d->len + n) * 2;
            unsigned char *nb = realloc(d->buf, nc);
            if (nb) {
                d->buf = nb;
                d->cap = nc;
            }
        }
        if (d->len + n <= d->cap) {
            memcpy(d->buf + d->len, tmp, n);
            d->len += n;
        }
        responder_feed(&d->resp, tmp, n);
        na = d->resp.nactions;
        memcpy(acts, d->resp.actions, (size_t)na * sizeof *acts);
        d->resp.nactions = 0;
        LeaveCriticalSection(&d->lock);
        for (i = 0; i < na; i++)
            if (acts[i].reply_len > 0) {
                DWORD err;
                dx_write(d, acts[i].reply, (DWORD)acts[i].reply_len, &err, NULL);
            }
    }
}

static int dx_output_has(dx_t *d, const char *needle, size_t from)
{
    size_t k = strlen(needle), i;
    int found = 0;
    EnterCriticalSection(&d->lock);
    for (i = from; i + k <= d->len && !found; i++)
        found = memcmp(d->buf + i, needle, k) == 0;
    LeaveCriticalSection(&d->lock);
    return found;
}

static int wait_output(dx_t *d, const char *needle, size_t from, DWORD ms)
{
    LONG64 end = ticks() + (LONG64)ms * g_qpf.QuadPart / 1000;
    while (ticks() < end) {
        if (dx_output_has(d, needle, from))
            return 1;
        Sleep(5);
    }
    return dx_output_has(d, needle, from);
}

/* Waits until the child's latest read record ends with x=HEX (the key it read). */
static int wait_rd(ring_host *rh, const char *hex, DWORD ms)
{
    char txt[300], want[16];
    LONG64 end = ticks() + (LONG64)ms * g_qpf.QuadPart / 1000;
    size_t k;

    snprintf(want, sizeof want, " x=%s", hex);
    k = strlen(want);
    do {
        if (ring_find_last(rh, "rd ", txt, sizeof txt)) {
            size_t n = strlen(txt);
            if (n >= k && strcmp(txt + n - k, want) == 0)
                return 1;
        }
        Sleep(5);
    } while (ticks() < end);
    return 0;
}

static void gate(const char *name, int pass, const char *detail)
{
    rec_begin("duplex-gate");
    rec_str("gate", name);
    rec_bool("pass", pass);
    rec_str("detail", detail);
    rec_int("t", ticks());
    rec_end();
}

struct dx_closer {
    PCON pc;
    LONG64 t_end;
};

/* Two named pipes, one per direction. Ours: the server ends, overlapped (out_rd reads the host's output, in_wr
 * writes its input). The host's: the client ends, overlapped or not. Returns 0, or the failing step (1 to 4). */
static int split_pipes(int client_overlapped, HANDLE *out_rd, HANDLE *out_wr, HANDLE *in_wr, HANDLE *in_rd, DWORD *err)
{
    char u[160], name[200];
    WCHAR w[200];
    DWORD cf = client_overlapped ? FILE_FLAG_OVERLAPPED : 0;
    DWORD mode = PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;

    *out_rd = *out_wr = *in_wr = *in_rd = INVALID_HANDLE_VALUE;
    unique_name(u, sizeof u, "dxout");
    snprintf(name, sizeof name, "\\\\.\\pipe\\%s", strchr(u, '\\') ? strchr(u, '\\') + 1 : u);
    MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 200);
    *out_rd = CreateNamedPipeW(w, PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE, mode, 1,
                               DX_BUF, DX_BUF, 0, NULL);
    if (*out_rd == INVALID_HANDLE_VALUE) {
        *err = GetLastError();
        return 1;
    }
    /* the access CreatePipe gives a pipe's two ends: the writer may read attributes, the reader may set them */
    *out_wr = CreateFileW(w, GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, NULL, OPEN_EXISTING, cf, NULL);
    if (*out_wr == INVALID_HANDLE_VALUE) {
        *err = GetLastError();
        return 2;
    }
    unique_name(u, sizeof u, "dxin");
    snprintf(name, sizeof name, "\\\\.\\pipe\\%s", strchr(u, '\\') ? strchr(u, '\\') + 1 : u);
    MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 200);
    *in_wr = CreateNamedPipeW(w, PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE, mode, 1,
                              DX_BUF, DX_BUF, 0, NULL);
    if (*in_wr == INVALID_HANDLE_VALUE) {
        *err = GetLastError();
        return 3;
    }
    *in_rd = CreateFileW(w, GENERIC_READ | FILE_WRITE_ATTRIBUTES, 0, NULL, OPEN_EXISTING, cf, NULL);
    if (*in_rd == INVALID_HANDLE_VALUE) {
        *err = GetLastError();
        return 4;
    }
    *err = 0;
    return 0;
}

static void close_if(HANDLE h)
{
    if (h && h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
}

/* Kernel and user time of a process so far, in ms; -1 if it cannot be read. */
static long long cpu_ms(HANDLE h)
{
    FILETIME c, e, k, u;

    if (!h || !GetProcessTimes(h, &c, &e, &k, &u))
        return -1;
    return (long long)(((((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) +
                        (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 10000);
}

/* The number of threads of a process; -1 if the process is not listed. */
static long thread_count(DWORD pid)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe;
    long n = -1;

    if (snap == INVALID_HANDLE_VALUE)
        return -1;
    pe.dwSize = sizeof pe;
    if (Process32FirstW(snap, &pe))
        do {
            if (pe.th32ProcessID == pid) {
                n = (long)pe.cntThreads;
                break;
            }
        } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    return n;
}

static DWORD WINAPI dx_close_main(LPVOID p)
{
    struct dx_closer *c = p;
    g_api.close(c->pc);
    c->t_end = ticks();
    return 0;
}

int probe_duplex(const char *arm)
{
    HANDLE server = NULL, client = NULL, out_rd = NULL, out_wr = NULL, in_wr = NULL, in_rd = NULL;
    LONG st_dir = 0, st_server = 0, st_client = 0, st;
    DWORD flags = 0, outsz = 0, insz = 0, maxinst = 0, err = 0;
    COORD size = {80, 25};
    PCON pc = NULL;
    HRESULT hr;
    dx_t d;
    session s;
    ring_host rh;
    child_events ev;
    int ring_ok, ev_ok, step = 0, pend = 0, ok;
    int drain = strcmp(arm, "split-drain") == 0 || strcmp(arm, "split-ovl-drain") == 0;
    int split = drain || strcmp(arm, "split") == 0 || strcmp(arm, "split-ovl") == 0;
    int client_ovl = strcmp(arm, "split-ovl") == 0 || strcmp(arm, "split-ovl-drain") == 0;
    size_t mark;
    char detail[160];
    static struct dx_closer closer;
    HANDLE ct;
    DWORD code, old[64];
    int nold, eof = 0;
    LONG64 t_eof = 0, t_ends_closed;
    proc_t host;

    if (!split && strcmp(arm, "ref") != 0)
        return unsupported("bad arm");
    memset(&d, 0, sizeof d);
    memset(&s, 0, sizeof s);
    memset(&host, 0, sizeof host);
    nold = host_children(GetCurrentProcessId(), old, 64);
    if (split) {
        int failed = split_pipes(client_ovl, &out_rd, &out_wr, &in_wr, &in_rd, &err);
        rec_begin("duplex-pipe");
        rec_str("kind", arm);
        rec_int("failed_step", failed);
        rec_int("err", err);
        rec_bool("client_overlapped", client_ovl);
        if (!failed) {
            GetNamedPipeInfo(out_rd, &flags, &outsz, &insz, &maxinst);
            rec_int("server_type", GetFileType(out_rd));
            rec_int("client_type", GetFileType(out_wr));
            rec_hex("pipe_flags", flags);
            rec_int("requested_buffer", DX_BUF);
            rec_int("out_buffer", outsz);
            rec_int("in_buffer", insz);
            /* the input pipe (ours: the write end). Its server end is write-only and may not read the pipe's
             * attributes, so the pipe is asked through the end the host will read from */
            flags = outsz = insz = 0;
            rec_bool("input_info_ok", GetNamedPipeInfo(in_rd, &flags, &outsz, &insz, &maxinst));
            rec_int("input_server_type", GetFileType(in_wr));
            rec_int("input_client_type", GetFileType(in_rd));
            rec_hex("input_pipe_flags", flags);
            rec_int("input_out_buffer", outsz);
            rec_int("input_in_buffer", insz);
        }
        rec_bool("half_close_possible", TRUE);
        rec_end();
        if (failed) {
            close_if(out_rd);
            close_if(out_wr);
            close_if(in_wr);
            close_if(in_rd);
            return unsupported("pipes not created");
        }
        hr = g_api.create(size, in_rd, out_wr, 0, &pc);
    } else {
        st = nt_pipe(&server, &client, &st_dir, &st_server, &st_client);
        rec_begin("duplex-pipe");
        rec_hex("st_dir", (unsigned long)st_dir);
        rec_hex("st_server", (unsigned long)st_server);
        rec_hex("st_client", (unsigned long)st_client);
        if (server) {
            GetNamedPipeInfo(server, &flags, &outsz, &insz, &maxinst);
            rec_int("server_type", GetFileType(server));
            rec_int("client_type", GetFileType(client));
            rec_hex("pipe_flags", flags);
            rec_int("requested_buffer", DX_BUF);
            rec_int("out_buffer", outsz);
            rec_int("in_buffer", insz);
        }
        rec_bool("half_close_possible", FALSE);
        rec_end();
        if (st < 0 || !server)
            return unsupported("duplex pipe not created");
        hr = g_api.create(size, client, client, 0, &pc);
    }
    snprintf(detail, sizeof detail, "hr=0x%08lx", (unsigned long)hr);
    gate("create", hr == S_OK, detail);
    if (split) { /* the host's ends are not kept, as with CreatePipe */
        CloseHandle(in_rd);
        CloseHandle(out_wr);
    } else {
        CloseHandle(client); /* as Terminal: the client handle is not kept */
    }
    if (hr != S_OK) {
        if (split) {
            CloseHandle(out_rd);
            CloseHandle(in_wr);
        } else {
            CloseHandle(server);
        }
        return unsupported("gate create failed");
    }
    proc_open(&host, new_host(GetCurrentProcessId(), old, nold < 0 ? 0 : nold, 2000));
    InitializeCriticalSection(&d.lock);
    d.rd = split ? out_rd : server;
    d.wr = split ? in_wr : server;
    d.rd_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    d.stop_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    responder_init(&d.resp, 25, 80);
    {
        sess_opts o;
        sess_default_opts(&o);
        d.resp.policy[0] = o.start;
        d.resp.policy[1] = o.app;
    }
    d.thread = CreateThread(NULL, 0, dx_reader, &d, 0, NULL);
    ring_ok = ring_create(&rh);
    ev_ok = events_create(&ev);
    s.pc = pc;
    s.lock_ok = 0;
    ok = ring_ok && ev_ok && d.thread &&
         sess_spawn(&s, "read api=readfile mode=vt regime=pend vtout=1 qhex=3c3c44583e3e0d0a", &rh, ev.base, 1, FALSE);
    /* roundtrip */
    if (ok) {
        int ready = ring_wait(&rh, "READY", 1, 15000) != 0, key = 0, out = 0;
        long w;
        if (ready) {
            w = dx_write(&d, "a", 1, &err, &pend);
            key = w == 1 && wait_rd(&rh, "61", 3000);
            mark = 0;
            SetEvent(ev.snapshot);
            out = wait_output(&d, "<<DX>>", mark, 3000);
        }
        snprintf(detail, sizeof detail, "ready=%d key=%d output=%d write_err=%lu", ready, key, out, (unsigned long)err);
        ok = ready && key && out;
        gate("roundtrip", ok, detail);
        step = ok;
    } else {
        gate("roundtrip", 0, "spawn failed");
    }
    /* concurrent: a write while the read is pending */
    if (step == 1) {
        long w;
        LONG64 end = ticks() + g_qpf.QuadPart;
        while (!d.pending && ticks() < end)
            Sleep(1);
        w = dx_write(&d, "b", 1, &err, &pend);
        {
            int key = w == 1 && wait_rd(&rh, "62", 3000);
            ok = pend && key;
            snprintf(detail, sizeof detail, "read_pending=%d written=%ld err=%lu key_read=%d", pend, w,
                     (unsigned long)err, key);
        }
        gate("concurrent", ok, detail);
        step = ok ? 2 : step;
        if (!ok && pend && w == 1) {
            /* Follow-up (not a gate): does the key arrive later, or once the pending read is cancelled,
             * and does I/O work after that? */
            int later = wait_rd(&rh, "62", 2000), after_cancel = 0, out = 0, key2 = 0;
            LONG before = d.cancelled;
            BOOL c = FALSE;
            LONG64 t_cancel = 0;
            if (!later) {
                LONG64 end2;
                t_cancel = ticks();
                c = CancelIoEx(d.rd, &d.ovr);
                end2 = ticks() + 3 * g_qpf.QuadPart;
                while (d.cancelled == before && ticks() < end2)
                    Sleep(1);
                after_cancel = wait_rd(&rh, "62", 3000);
            }
            EnterCriticalSection(&d.lock);
            mark = d.len;
            LeaveCriticalSection(&d.lock);
            if (dx_write(&d, "c", 1, &err, &pend) == 1)
                key2 = wait_rd(&rh, "63", 3000);
            SetEvent(ev.snapshot);
            out = wait_output(&d, "<<DX>>", mark, 3000);
            rec_begin("duplex-followup");
            rec_bool("key_within_2s_more", later);
            rec_bool("cancel_issued", c);
            rec_int("t_cancel", t_cancel);
            rec_bool("cancel_completed", d.cancelled > before);
            rec_bool("key_after_cancel", after_cancel);
            rec_bool("next_key", key2);
            rec_bool("output_after", out);
            rec_int("t", ticks());
            rec_end();
        }
    }
    /* cancel the pending read */
    if (step == 2) {
        LONG before = d.cancelled;
        LONG64 end = ticks() + g_qpf.QuadPart;
        BOOL c;
        while (!d.pending && ticks() < end)
            Sleep(1);
        c = CancelIoEx(d.rd, &d.ovr);
        end = ticks() + 3 * g_qpf.QuadPart;
        while (d.cancelled == before && ticks() < end)
            Sleep(1);
        ok = c && d.cancelled > before && !d.failed;
        snprintf(detail, sizeof detail, "cancel_ok=%d err=%lu completed_aborted=%d reader_failed=%ld", c,
                 (unsigned long)(c ? 0 : GetLastError()), d.cancelled > before, (long)d.failed);
        gate("cancel", ok, detail);
        step = ok ? 3 : step;
    }
    /* liveness after the cancellation */
    if (step == 3) {
        long w;
        int out;
        EnterCriticalSection(&d.lock);
        mark = d.len;
        LeaveCriticalSection(&d.lock);
        w = dx_write(&d, "c", 1, &err, &pend);
        ok = w == 1 && wait_rd(&rh, "63", 3000);
        SetEvent(ev.snapshot);
        out = wait_output(&d, "<<DX>>", mark, 3000);
        snprintf(detail, sizeof detail, "key=%d output=%d", ok, out);
        ok = ok && out;
        gate("liveness", ok, detail);
        step = ok ? 4 : step;
    }
    rec_begin("duplex-io");
    rec_int("reads", d.reads);
    rec_int("cancelled", d.cancelled);
    rec_bool("reader_failed", d.failed);
    rec_int("read_err", d.read_err);
    rec_int("out_bytes", (long long)d.len);
    rec_end();
    /* close: the child is stopped first, as in the other probes */
    SetEvent(ev.stop);
    if (s.child.h)
        WaitForSingleObject(s.child.h, 5000);
    closer.pc = pc;
    closer.t_end = 0;
    {
        LONG64 t0 = ticks();
        ct = CreateThread(NULL, 0, dx_close_main, &closer, 0, NULL);
        ok = ct && WaitForSingleObject(ct, 10000) == WAIT_OBJECT_0;
        snprintf(detail, sizeof detail, "ms=%.1f", ok ? (double)(closer.t_end - t0) * 1000.0 / (double)g_qpf.QuadPart : -1.0);
        if (step == 4)
            gate("close", ok, detail);
        else
            gate("close-after-failure", ok, detail);
        if (ct && ok)
            CloseHandle(ct);
    }
    if (drain) { /* read on until the output pipe ends; both of our ends stay open meanwhile */
        LONG64 end = ticks() + 10 * g_qpf.QuadPart;
        while (!d.failed && ticks() < end)
            Sleep(1);
        t_eof = ticks();
        eof = d.failed != 0;
    }
    rec_begin("duplex");
    rec_int("gates_passed", step == 4 && ok ? 5 : step);
    rec_bool("supported", step == 4 && ok);
    rec_end();
    SetEvent(d.stop_ev);
    if (d.thread) {
        if (WaitForSingleObject(d.thread, 3000) != WAIT_OBJECT_0) {
            CancelIoEx(d.rd, NULL);
            WaitForSingleObject(d.thread, 2000);
        }
        CloseHandle(d.thread);
    }
    if (s.child.h) {
        if (proc_state(&s.child, 0, &code) == PS_LIVE)
            TerminateProcess(s.child.h, 99);
        proc_close(&s.child);
    }
    CloseHandle(d.rd);
    if (d.wr != d.rd)
        CloseHandle(d.wr);
    t_ends_closed = ticks();
    CloseHandle(d.rd_ev);
    CloseHandle(d.stop_ev);
    /* the host: when did it end, counted from the return of ClosePseudoConsole (t_close_end; 0: no return)? */
    rec_begin("duplex-host");
    rec_str("order", drain ? "read-to-end" : "close-ends");
    rec_int("t_close_end", closer.t_end);
    if (drain) {
        rec_bool("eof_seen", eof);
        rec_int("eof_err", d.read_err);
        rec_int("eof_t", t_eof);
    }
    rec_int("t_ends_closed", t_ends_closed);
    rec_int("host_pid", host.pid);
    rec_bool("host_handle", host.h != NULL);
    rec_proc("host", &host, 5000);
    if (host.h && proc_state(&host, 0, &code) == PS_LIVE) {
        int late;
        rec_int("host_threads", thread_count(host.pid));
        rec_int("host_cpu_ms", cpu_ms(host.h));
        late = proc_state(&host, 25000, &code);
        rec_str("host_late_state", ps_name(late));
        rec_int("host_late_t", ticks());
        if (late == PS_LIVE) {
            rec_int("host_late_threads", thread_count(host.pid));
            rec_int("host_late_cpu_ms", cpu_ms(host.h));
            rec_bool("host_ended_by_probe", TerminateProcess(host.h, 0xdea1));
            WaitForSingleObject(host.h, 5000);
        }
    }
    rec_end();
    proc_close(&host);
    if (ring_ok) {
        ring_export(&rh);
        ring_destroy(&rh);
    }
    if (ev_ok)
        events_destroy(&ev);
    DeleteCriticalSection(&d.lock);
    free(d.buf);
    return step == 4 && ok ? ST_OK : ST_UNSUPPORTED;
}
