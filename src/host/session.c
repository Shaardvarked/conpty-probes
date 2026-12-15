/* session: one pseudoconsole with its pipes, reader and writer threads, child and host.
 *
 * Ownership: every handle the session acquires is counted in handles_open and released by
 * sess_end, which reports whether the count returned to zero. The reader only reads; replies
 * to the host's requests go through the writer's queue, so no lock is held across a blocking
 * write. Errors are saved at the failing call. */
#include "common.h"

static void ledger(session *s, int d) { InterlockedExchangeAdd((volatile LONG *)&s->handles_open, d); }

void sess_default_opts(sess_opts *o)
{
    memset(o, 0, sizeof *o);
    o->cols = 80;
    o->rows = 25;
    o->start.cpr = o->app.cpr = CPR_TRACKED;
    o->start.cpr_fallback = o->app.cpr_fallback = CPR_SILENT;
    o->start.da1 = o->app.da1 = DA1_ANSWER;
    /* the reply runs 1-7 used, so that unchanged probes stay comparable */
    snprintf(o->start.da1_reply, sizeof o->start.da1_reply, "\x1b[?1;0c");
    snprintf(o->app.da1_reply, sizeof o->app.da1_reply, "\x1b[?1;0c");
}

static int grow(void **p, size_t *cap, size_t need, size_t elem)
{
    size_t nc;
    void *np;

    if (need <= *cap)
        return 1;
    nc = *cap ? *cap * 2 : 64;
    while (nc < need)
        nc *= 2;
    np = realloc(*p, nc * elem);
    if (!np)
        return 0;
    *p = np;
    *cap = nc;
    return 1;
}

/* ---------- writer ---------- */

static DWORD WINAPI writer_main(LPVOID p)
{
    session *s = p;

    for (;;) {
        wq_item *it;
        wlog_t w;

        EnterCriticalSection(&s->lock);
        it = s->wq_head;
        if (it) {
            s->wq_head = it->next;
            if (!s->wq_head)
                s->wq_tail = NULL;
        }
        LeaveCriticalSection(&s->lock);
        if (!it) {
            if (s->writer_stop)
                return 0;
            WaitForSingleObject(s->wq_event, 50);
            continue;
        }
        memset(&w, 0, sizeof w);
        w.t_queued = it->t_queued;
        w.n = it->n;
        w.is_close = it->is_close;
        snprintf(w.tag, sizeof w.tag, "%s", it->tag);
        w.t_start = ticks();
        if (it->is_close) {
            if (s->in_w) {
                w.ok = CloseHandle(s->in_w);
                w.err = w.ok ? 0 : GetLastError();
                s->in_w = NULL;
                ledger(s, -1);
            } else {
                w.err = ERROR_INVALID_HANDLE;
            }
            s->input_closed = 1;
        } else if (!s->in_w) {
            w.err = ERROR_INVALID_HANDLE;
        } else {
            DWORD written = 0;
            w.ok = WriteFile(s->in_w, it->data, (DWORD)it->n, &written, NULL);
            w.err = w.ok ? 0 : GetLastError();
            w.written = written;
        }
        w.t_end = ticks();
        EnterCriticalSection(&s->lock);
        if (grow((void **)&s->wlog, &s->wlog_cap, s->nwlog + 1, sizeof *s->wlog))
            s->wlog[s->nwlog++] = w;
        LeaveCriticalSection(&s->lock);
        if (it->done)
            SetEvent(it->done);
        free(it);
    }
}

static void enqueue(session *s, const void *data, size_t n, const char *tag, int is_close, int wait_done)
{
    wq_item *it = malloc(sizeof *it + n);
    HANDLE done = NULL;

    if (!it) {
        rec_begin("error");
        rec_str("what", "write queue allocation failed");
        rec_str("tag", tag);
        rec_end();
        return;
    }
    memset(it, 0, sizeof *it);
    it->is_close = is_close;
    it->n = n;
    it->t_queued = ticks();
    snprintf(it->tag, sizeof it->tag, "%s", tag);
    if (n)
        memcpy(it->data, data, n);
    if (wait_done) {
        done = CreateEventW(NULL, TRUE, FALSE, NULL);
        it->done = done;
    }
    EnterCriticalSection(&s->lock);
    if (s->wq_tail)
        s->wq_tail->next = it;
    else
        s->wq_head = it;
    s->wq_tail = it;
    LeaveCriticalSection(&s->lock);
    SetEvent(s->wq_event);
    if (done) {
        if (WaitForSingleObject(done, 10000) == WAIT_OBJECT_0) {
            CloseHandle(done);
        } else {
            /* the writer is stuck; the event stays open so its SetEvent stays valid */
            rec_begin("error");
            rec_str("what", "write did not complete within 10 s");
            rec_str("tag", tag);
            rec_end();
        }
    }
}

void sess_write(session *s, const void *data, size_t n, const char *tag, int wait_done)
{
    enqueue(s, data, n, tag, 0, wait_done);
}

void sess_close_input(session *s, int wait_done) { enqueue(s, NULL, 0, "close-input", 1, wait_done); }

/* ---------- reader ---------- */

static DWORD WINAPI reader_main(LPVOID p)
{
    session *s = p;
    unsigned char tmp[16384];
    resp_action acts[RESP_MAX_ACTIONS];

    for (;;) {
        DWORD n = 0, err, want;
        BOOL ok;
        LONG64 t, t_sleep = 0, t_read;
        int na, i;

        while (InterlockedCompareExchange(&s->reader_pause, 0, 0)) {
            InterlockedExchange(&s->reader_parked, 1);
            Sleep(1);
        }
        InterlockedExchange(&s->reader_parked, 0);
        if (s->read_sleep_ms) {
            t_sleep = ticks();
            Sleep(s->read_sleep_ms);
        }
        t_read = ticks();
        want = s->read_cap && s->read_cap < sizeof tmp ? s->read_cap : (DWORD)sizeof tmp;
        ok = ReadFile(s->out_r, tmp, want, &n, NULL);

        err = ok ? 0 : GetLastError();
        t = ticks();
        /* sess_park_reader cancelled this read so that the thread parks: nothing was read, nothing is lost */
        if (!ok && err == ERROR_OPERATION_ABORTED && InterlockedCompareExchange(&s->reader_pause, 0, 0))
            continue;
        if ((s->read_cap || s->read_sleep_ms) && s->nrlog < 200000) {
            EnterCriticalSection(&s->lock);
            if (grow((void **)&s->rlog, &s->rlog_cap, s->nrlog + 1, sizeof *s->rlog)) {
                rlog_t *r = &s->rlog[s->nrlog++];
                r->req = want;
                r->got = ok ? n : 0;
                r->t_sleep = t_sleep;
                r->t_start = t_read;
                r->t_end = t;
            }
            LeaveCriticalSection(&s->lock);
        }
        if (!ok) {
            EnterCriticalSection(&s->lock);
            s->eof = 1;
            s->eof_t = t;
            s->eof_err = err;
            LeaveCriticalSection(&s->lock);
            return 0;
        }
        EnterCriticalSection(&s->lock);
        if (n == 0) {
            s->zero_reads++;
            LeaveCriticalSection(&s->lock);
            continue;
        }
        if (s->len + n <= s->cap_limit && grow((void **)&s->buf, &s->cap, s->len + n, 1)) {
            memcpy(s->buf + s->len, tmp, n);
            if (grow((void **)&s->chunks, &s->chunk_cap, s->nchunks + 1, sizeof *s->chunks)) {
                s->chunks[s->nchunks].off = s->len;
                s->chunks[s->nchunks].len = n;
                s->chunks[s->nchunks].t = t;
                s->nchunks++;
            }
            s->len += n;
        } else {
            s->overflow_bytes += n;
        }
        responder_feed(&s->resp, tmp, n);
        na = s->resp.nactions;
        memcpy(acts, s->resp.actions, (size_t)na * sizeof *acts);
        s->resp.nactions = 0;
        for (i = 0; i < na; i++)
            if (grow((void **)&s->alog, &s->alog_cap, s->nalog + 1, sizeof *s->alog)) {
                s->alog[s->nalog].a = acts[i];
                s->alog[s->nalog].t = t;
                s->nalog++;
            }
        LeaveCriticalSection(&s->lock);
        for (i = 0; i < na; i++)
            if (acts[i].reply_len > 0) {
                enqueue(s, acts[i].reply, (size_t)acts[i].reply_len, req_name(acts[i].kind), 0, 0);
                if (acts[i].twice)
                    enqueue(s, acts[i].reply, (size_t)acts[i].reply_len, req_name(acts[i].kind), 0, 0);
            }
    }
}

/* ---------- open, spawn ---------- */

int sess_open(session *s, const sess_opts *o)
{
    HANDLE in_r = NULL, out_w = NULL;
    COORD size;
    DWORD old[64];
    int nold;

    memset(s, 0, sizeof *s);
    InitializeCriticalSection(&s->lock);
    s->lock_ok = 1;
    s->cap_limit = 8u << 20;
    size.X = (SHORT)o->cols;
    size.Y = (SHORT)o->rows;
    s->size = size;
    s->flags = o->flags | g_extra_flags;
    s->read_cap = o->read_cap;
    s->read_sleep_ms = o->read_sleep_ms;
    responder_init(&s->resp, o->rows, o->cols);
    s->resp.policy[0] = o->start;
    s->resp.policy[1] = o->app;
    s->wq_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!s->wq_event) {
        s->create_err = GetLastError();
        return 0;
    }
    ledger(s, 1);
    if (!CreatePipe(&in_r, &s->in_w, NULL, 0)) {
        s->create_err = GetLastError();
        return 0;
    }
    ledger(s, 1);
    if (!CreatePipe(&s->out_r, &out_w, NULL, 0)) {
        s->create_err = GetLastError();
        CloseHandle(in_r);
        return 0;
    }
    ledger(s, 1);
    nold = host_children(GetCurrentProcessId(), old, 64);
    s->t_create_start = ticks();
    s->create_hr = o->use_asuser ? (g_api.asuser ? g_api.asuser(o->token, size, in_r, out_w, s->flags, &s->pc)
                                                 : E_NOTIMPL)
                                 : g_api.create(size, in_r, out_w, s->flags, &s->pc);
    s->t_create_end = ticks();
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (FAILED(s->create_hr)) {
        s->pc = NULL;
        return 0;
    }
    sess_host_find(s, old, nold < 0 ? 0 : nold);
    s->reader = CreateThread(NULL, 0, reader_main, s, 0, NULL);
    if (!s->reader) {
        s->create_err = GetLastError();
        return 0;
    }
    ledger(s, 1);
    s->writer = CreateThread(NULL, 0, writer_main, s, 0, NULL);
    if (!s->writer) {
        s->create_err = GetLastError();
        return 0;
    }
    ledger(s, 1);
    return 1;
}

int sess_host_find(session *s, const DWORD *old, int nold)
{
    DWORD pid = new_host(GetCurrentProcessId(), old, nold, 2000);
    if (proc_open(&s->host, pid))
        ledger(s, 1);
    return pid != 0;
}

void sess_rec_create(session *s)
{
    rec_begin("create");
    rec_int("cols", s->size.X);
    rec_int("rows", s->size.Y);
    rec_hex("flags", s->flags);
    rec_hex("hresult", (unsigned long)s->create_hr);
    rec_int("err", s->create_err);
    rec_int("t_start", s->t_create_start);
    rec_int("t_end", s->t_create_end);
    rec_int("host_pid", s->host.pid);
    rec_bool("host_handle", s->host.h != NULL);
    if (s->host.pid && !s->host.h)
        rec_int("host_open_err", s->host.open_err);
    rec_wstr("host_image", s->host.image);
    rec_end();
}

int pc_spawn(PCON pc, const WCHAR *exe, const char *args8, DWORD flags, int null_std, BOOL inherit,
             PROCESS_INFORMATION *pi, DWORD *err)
{
    STARTUPINFOEXW si;
    SIZE_T size = 0;
    WCHAR cmd[2048], wargs[1024];
    BOOL ok;

    memset(pi, 0, sizeof *pi);
    *err = 0;
    MultiByteToWideChar(CP_UTF8, 0, args8, -1, wargs, 1024);
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    if (null_std)
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    si.lpAttributeList = HeapAlloc(GetProcessHeap(), 0, size);
    if (!si.lpAttributeList) {
        *err = ERROR_NOT_ENOUGH_MEMORY;
        return 0;
    }
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size)) {
        *err = GetLastError();
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        return 0;
    }
    if (!UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, pc, sizeof pc, NULL,
                                   NULL)) {
        *err = GetLastError();
        DeleteProcThreadAttributeList(si.lpAttributeList);
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        return 0;
    }
    swprintf(cmd, 2048, L"\"%ls\" %ls", exe ? exe : g_child_exe, wargs);
    ok = CreateProcessW(NULL, cmd, NULL, NULL, inherit, EXTENDED_STARTUPINFO_PRESENT | flags, NULL, NULL,
                        &si.StartupInfo, pi);
    *err = ok ? 0 : GetLastError();
    DeleteProcThreadAttributeList(si.lpAttributeList);
    HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
    return ok;
}

int sess_spawn(session *s, const char *mode_args, const ring_host *rh, const char *ev_base, int null_std,
               BOOL inherit)
{
    char args8[1024];

    snprintf(args8, sizeof args8, "%s ring=%s ev=%s", mode_args, rh && rh->name[0] ? rh->name : "-",
             ev_base && ev_base[0] ? ev_base : "-");
    s->spawned = pc_spawn(s->pc, s->exe, args8, s->spawn_flags, null_std, inherit, &s->pi, &s->spawn_err);
    s->t_spawn = ticks();
    if (s->spawned) {
        if (!(s->spawn_flags & CREATE_SUSPENDED)) {
            CloseHandle(s->pi.hThread);
            s->pi.hThread = NULL;
        }
        proc_adopt(&s->child, s->pi.hProcess, s->pi.dwProcessId);
        ledger(s, 1);
    }
    rec_begin("spawn");
    rec_str("args", args8);
    rec_bool("ok", s->spawned);
    rec_int("err", s->spawn_err);
    rec_bool("null_std", null_std);
    rec_bool("inherit", inherit);
    rec_int("t", s->t_spawn);
    rec_int("pid", s->spawned ? (long long)s->pi.dwProcessId : 0);
    rec_end();
    return s->spawned;
}

/* ---------- operations ---------- */

int sess_pause_reader(session *s, DWORD timeout_ms)
{
    LONG64 end = ticks() + (LONG64)timeout_ms * g_qpf.QuadPart / 1000;

    InterlockedExchange(&s->reader_pause, 1);
    while (!InterlockedCompareExchange(&s->reader_parked, 0, 0) && ticks() < end)
        Sleep(1);
    return InterlockedCompareExchange(&s->reader_parked, 0, 0) != 0;
}

/* As sess_pause_reader, for a session whose host may be writing nothing: a read that is pending is cancelled
 * (the bytes not yet read stay in the pipe), so the reader parks without waiting for output. */
int sess_park_reader(session *s, DWORD timeout_ms)
{
    LONG64 end = ticks() + (LONG64)timeout_ms * g_qpf.QuadPart / 1000;

    InterlockedExchange(&s->reader_pause, 1);
    while (!InterlockedCompareExchange(&s->reader_parked, 0, 0) && ticks() < end) {
        if (s->reader)
            CancelSynchronousIo(s->reader);
        Sleep(2);
    }
    return InterlockedCompareExchange(&s->reader_parked, 0, 0) != 0;
}

void sess_resume_reader(session *s) { InterlockedExchange(&s->reader_pause, 0); }

long sess_backlog(session *s)
{
    DWORD avail = 0;
    if (!s->out_r || !InterlockedCompareExchange(&s->reader_parked, 0, 0))
        return -1;
    return PeekNamedPipe(s->out_r, NULL, 0, NULL, &avail, NULL) ? (long)avail : -1;
}

int sess_break_output(session *s)
{
    if (!s->out_r || !InterlockedCompareExchange(&s->reader_parked, 0, 0))
        return 0;
    CloseHandle(s->out_r);
    s->out_r = NULL;
    ledger(s, -1);
    return 1;
}

HRESULT sess_resize(session *s, int cols, int rows, LONG64 *t0, LONG64 *t1)
{
    COORD c;
    HRESULT hr;

    c.X = (SHORT)cols;
    c.Y = (SHORT)rows;
    if (t0)
        *t0 = ticks();
    hr = g_api.resize ? g_api.resize(s->pc, c) : E_NOTIMPL;
    if (t1)
        *t1 = ticks();
    EnterCriticalSection(&s->lock);
    responder_resize(&s->resp, rows, cols);
    LeaveCriticalSection(&s->lock);
    return hr;
}

/* The closer writes only into its own block: if Close outlives the timeout, the session may be
 * gone by the time it returns, so the block is then deliberately never freed. */
typedef struct {
    PCON pc;
    LONG64 t_end;
} closer_arg;

static DWORD WINAPI closer_main(LPVOID p)
{
    closer_arg *a = p;
    g_api.close(a->pc);
    a->t_end = ticks();
    return 0;
}

int sess_close(session *s, DWORD timeout_ms)
{
    closer_arg *a;
    HANDLE th;

    if (!s->pc)
        return 1;
    a = malloc(sizeof *a);
    s->t_close_start = ticks();
    if (!a) {
        g_api.close(s->pc);
        s->t_close_end = ticks();
        s->pc = NULL;
        s->closed = 1;
        return 1;
    }
    a->pc = s->pc;
    a->t_end = 0;
    th = CreateThread(NULL, 0, closer_main, a, 0, NULL);
    if (!th) {
        free(a);
        g_api.close(s->pc);
        s->t_close_end = ticks();
    } else if (WaitForSingleObject(th, timeout_ms) == WAIT_OBJECT_0) {
        CloseHandle(th);
        s->t_close_end = a->t_end;
        free(a);
    } else {
        s->close_timed_out = 1;
        s->close_thread = th; /* kept: the call has not returned */
    }
    s->pc = NULL;
    s->closed = 1;
    rec_begin("close");
    rec_int("t_start", s->t_close_start);
    rec_int("t_end", s->close_timed_out ? 0 : s->t_close_end);
    rec_bool("timed_out", s->close_timed_out);
    rec_end();
    return !s->close_timed_out;
}

int sess_wait_eof(session *s, DWORD timeout_ms)
{
    return s->reader && WaitForSingleObject(s->reader, timeout_ms) == WAIT_OBJECT_0;
}

void sess_set_phase(session *s, int phase)
{
    EnterCriticalSection(&s->lock);
    responder_set_phase(&s->resp, phase);
    LeaveCriticalSection(&s->lock);
}

void sess_release_held(session *s)
{
    resp_action acts[RESP_MAX_ACTIONS];
    int na, i;
    LONG64 t = ticks();

    EnterCriticalSection(&s->lock);
    responder_release_held(&s->resp);
    na = s->resp.nactions;
    memcpy(acts, s->resp.actions, (size_t)na * sizeof *acts);
    s->resp.nactions = 0;
    for (i = 0; i < na; i++)
        if (grow((void **)&s->alog, &s->alog_cap, s->nalog + 1, sizeof *s->alog)) {
            s->alog[s->nalog].a = acts[i];
            s->alog[s->nalog].t = t;
            s->nalog++;
        }
    LeaveCriticalSection(&s->lock);
    for (i = 0; i < na; i++)
        if (acts[i].reply_len > 0) {
            const char *tag = acts[i].kind == REQ_CPR ? "cpr-released" : "da1-released";
            enqueue(s, acts[i].reply, (size_t)acts[i].reply_len, tag, 0, 0);
            if (acts[i].twice)
                enqueue(s, acts[i].reply, (size_t)acts[i].reply_len, tag, 0, 0);
        }
}

int sess_output_has(session *s, const char *needle, size_t *offset, LONG64 *t)
{
    size_t k = strlen(needle), i, c;
    int found = 0;

    EnterCriticalSection(&s->lock);
    for (i = 0; k && i + k <= s->len; i++)
        if (memcmp(s->buf + i, needle, k) == 0) {
            found = 1;
            if (offset)
                *offset = i;
            if (t)
                for (c = 0; c < s->nchunks; c++)
                    if (s->chunks[c].off + s->chunks[c].len >= i + k) {
                        *t = s->chunks[c].t;
                        break;
                    }
            break;
        }
    LeaveCriticalSection(&s->lock);
    return found;
}

/* ---------- export and teardown ---------- */

void sess_export(session *s, const char *what)
{
    size_t i, cap = s->export_cap ? s->export_cap : (size_t)-1;
    sbuf b;

    EnterCriticalSection(&s->lock);
    rec_begin("output");
    rec_str("what", what);
    if (s->export_bytes_cap && s->len > s->export_bytes_cap) {
        size_t half = s->export_bytes_cap / 2;
        rec_bytes("bytes", s->buf, half);
        rec_bytes("tail", s->buf + s->len - half, half);
        rec_int("bytes_total", (long long)s->len);
    } else {
        rec_bytes("bytes", s->buf ? s->buf : (const unsigned char *)"", s->len);
    }
    rec_int("overflow_bytes", (long long)s->overflow_bytes);
    sb_init(&b);
    sb_puts(&b, "[");
    for (i = 0; i < s->nchunks && i < cap; i++)
        sb_printf(&b, "%s[%llu,%llu,%lld]", i ? "," : "", (unsigned long long)s->chunks[i].off,
                  (unsigned long long)s->chunks[i].len, (long long)s->chunks[i].t);
    sb_puts(&b, "]");
    rec_raw("chunks", b.failed ? "null" : b.p);
    sb_free(&b);
    rec_bool("eof", s->eof);
    if (s->eof) {
        rec_int("eof_t", s->eof_t);
        rec_int("eof_err", s->eof_err);
    }
    rec_int("zero_reads", (long long)s->zero_reads);
    rec_bool("model_valid", s->resp.valid);
    rec_str("model_invalid_reason", s->resp.invalid_reason);
    rec_int("unknown_sequences", (long long)s->resp.unknown_sequences);
    rec_int("dropped_actions", s->resp.dropped_actions);
    if (s->export_cap) {
        rec_int("chunks_total", (long long)s->nchunks);
        rec_int("actions_total", (long long)s->nalog);
        rec_int("writes_total", (long long)s->nwlog);
        rec_int("export_cap", (long long)s->export_cap);
    }
    rec_end();
    if (s->nrlog) {
        sb_init(&b);
        sb_puts(&b, "[");
        for (i = 0; i < s->nrlog && i < 20000; i++)
            sb_printf(&b, "%s[%lu,%lu,%lld,%lld,%lld]", i ? "," : "", (unsigned long)s->rlog[i].req,
                      (unsigned long)s->rlog[i].got, (long long)s->rlog[i].t_sleep, (long long)s->rlog[i].t_start,
                      (long long)s->rlog[i].t_end);
        sb_puts(&b, "]");
        rec_begin("reads");
        rec_int("read_cap", s->read_cap);
        rec_int("read_sleep_ms", s->read_sleep_ms);
        rec_int("reads_total", (long long)s->nrlog);
        rec_raw("reads", b.failed ? "null" : b.p);
        rec_end();
        sb_free(&b);
    }
    for (i = 0; i < s->nalog && i < cap; i++) {
        resp_action *a = &s->alog[i].a;
        rec_begin("action");
        rec_str("req", req_name(a->kind));
        rec_int("nth", a->nth);
        rec_int("offset", (long long)a->offset);
        rec_int("phase", a->phase);
        rec_str("decision", decision_name(a->decision));
        rec_bool("model_valid", a->model_valid);
        if (a->reply_len) {
            rec_int("row_answered", a->row);
            rec_int("col_answered", a->col);
            rec_bytes("reply", (const unsigned char *)a->reply, (size_t)a->reply_len);
        }
        rec_int("t", s->alog[i].t);
        rec_end();
    }
    for (i = 0; i < s->nwlog && i < cap; i++) {
        wlog_t *w = &s->wlog[i];
        rec_begin("write");
        rec_str("tag", w->tag);
        rec_bool("is_close", w->is_close);
        rec_int("size", (long long)w->n);
        rec_int("written", (long long)w->written);
        rec_bool("ok", w->ok);
        rec_int("err", w->err);
        rec_int("t_queued", w->t_queued);
        rec_int("t_start", w->t_start);
        rec_int("t_end", w->t_end);
        rec_end();
    }
    LeaveCriticalSection(&s->lock);
}

int sess_end(session *s)
{
    int child_terminated = 0, writer_cancelled = 0, reader_cancelled = 0, reader_abandoned = 0;
    int writer_abandoned = 0;
    DWORD code;

    if (!s->lock_ok)
        return 1;
    InterlockedExchange(&s->reader_pause, 0); /* a parked reader must be able to finish */
    /* the child's state as teardown begins, before anything here changes it */
    rec_begin("teardown");
    rec_proc("child", &s->child, 0);
    rec_proc("host", &s->host, 0);
    rec_end();
    if (s->child.h && proc_state(&s->child, 0, &code) == PS_LIVE) {
        TerminateProcess(s->child.h, 99);
        WaitForSingleObject(s->child.h, 2000);
        child_terminated = 1;
    }
    if (s->pc)
        sess_close(s, 5000);
    if (s->writer) {
        InterlockedExchange(&s->writer_stop, 1);
        SetEvent(s->wq_event);
        if (WaitForSingleObject(s->writer, 3000) != WAIT_OBJECT_0) {
            CancelSynchronousIo(s->writer);
            writer_cancelled = 1;
            writer_abandoned = WaitForSingleObject(s->writer, 2000) != WAIT_OBJECT_0;
        }
    }
    if (s->in_w && !writer_abandoned) {
        CloseHandle(s->in_w);
        s->in_w = NULL;
        ledger(s, -1);
    }
    if (s->reader && WaitForSingleObject(s->reader, 3000) != WAIT_OBJECT_0) {
        CancelSynchronousIo(s->reader);
        reader_cancelled = 1;
        reader_abandoned = WaitForSingleObject(s->reader, 2000) != WAIT_OBJECT_0;
    }
    if (s->reader && !reader_abandoned) {
        CloseHandle(s->reader);
        s->reader = NULL;
        ledger(s, -1);
    }
    if (s->writer && !writer_abandoned) {
        CloseHandle(s->writer);
        s->writer = NULL;
        ledger(s, -1);
    }
    if (s->out_r && !reader_abandoned) {
        CloseHandle(s->out_r);
        s->out_r = NULL;
        ledger(s, -1);
    }
    if (s->wq_event && !writer_abandoned) {
        CloseHandle(s->wq_event);
        s->wq_event = NULL;
        ledger(s, -1);
    }
    if (s->child.h) {
        proc_close(&s->child);
        s->pi.hProcess = NULL;
        ledger(s, -1);
    }
    if (s->host.h) {
        proc_close(&s->host);
        ledger(s, -1);
    }
    if (s->close_thread && WaitForSingleObject(s->close_thread, 0) == WAIT_OBJECT_0) {
        CloseHandle(s->close_thread);
        s->close_thread = NULL;
    }
    rec_begin("cleanup");
    rec_bool("child_terminated", child_terminated);
    rec_bool("writer_cancelled", writer_cancelled);
    rec_bool("writer_abandoned", writer_abandoned);
    rec_bool("reader_cancelled", reader_cancelled);
    rec_bool("reader_abandoned", reader_abandoned);
    rec_bool("close_thread_left", s->close_thread != NULL);
    rec_int("handles_left", s->handles_open);
    rec_bool("ok", s->handles_open == 0 && !s->close_thread && !reader_abandoned && !writer_abandoned);
    rec_end();
    if (!reader_abandoned && !writer_abandoned) {
        while (s->wq_head) {
            wq_item *n = s->wq_head->next;
            free(s->wq_head);
            s->wq_head = n;
        }
        free(s->buf);
        free(s->chunks);
        free(s->alog);
        free(s->wlog);
        free(s->rlog);
        DeleteCriticalSection(&s->lock);
        s->lock_ok = 0;
    }
    return s->handles_open == 0 && !s->close_thread && !reader_abandoned && !writer_abandoned;
}

/* ---------- helpers ---------- */

int events_create(child_events *e)
{
    char name[200];
    WCHAR w[200];
    HANDLE *slots[4];
    const char *suffix[4] = {"go", "challenge", "snapshot", "stop"};
    int i;

    memset(e, 0, sizeof *e);
    unique_name(e->base, sizeof e->base, "ev");
    slots[0] = &e->go;
    slots[1] = &e->challenge;
    slots[2] = &e->snapshot;
    slots[3] = &e->stop;
    for (i = 0; i < 4; i++) {
        snprintf(name, sizeof name, "%s-%s", e->base, suffix[i]);
        MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 200);
        *slots[i] = CreateEventW(NULL, FALSE, FALSE, w);
        if (!*slots[i])
            return 0;
    }
    return 1;
}

void events_destroy(child_events *e)
{
    HANDLE *slots[4];
    int i, reopenable = 0;
    char name[200];
    WCHAR w[200];

    slots[0] = &e->go;
    slots[1] = &e->challenge;
    slots[2] = &e->snapshot;
    slots[3] = &e->stop;
    for (i = 0; i < 4; i++)
        if (*slots[i]) {
            CloseHandle(*slots[i]);
            *slots[i] = NULL;
        }
    if (e->base[0]) {
        HANDLE again;
        snprintf(name, sizeof name, "%s-stop", e->base);
        MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 200);
        again = OpenEventW(SYNCHRONIZE, FALSE, w);
        if (again) {
            reopenable = 1;
            CloseHandle(again);
        }
        rec_begin("cleanup-events");
        rec_bool("reopenable_after_teardown", reopenable);
        rec_end();
    }
}

void sleep_ms(DWORD ms) { Sleep(ms); }

void rec_sample(const char *label, session *s)
{
    rec_begin("sample");
    rec_str("label", label);
    rec_int("t", ticks());
    rec_proc("child", &s->child, 0);
    rec_proc("host", &s->host, 0);
    EnterCriticalSection(&s->lock);
    rec_bool("eof", s->eof);
    rec_int("output_len", (long long)s->len);
    LeaveCriticalSection(&s->lock);
    rec_end();
}

/* A hidden top-level window on its own thread, pumping its messages. */
static HWND owner_hwnd;
static HANDLE owner_thread;

static DWORD WINAPI window_main(LPVOID ready)
{
    WNDCLASSW wc;
    MSG msg;

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"conprobe-owner";
    RegisterClassW(&wc);
    owner_hwnd = CreateWindowExW(0, L"conprobe-owner", L"conprobe owner", WS_OVERLAPPEDWINDOW, 0, 0, 200, 100, NULL,
                                 NULL, wc.hInstance, NULL);
    SetEvent((HANDLE)ready);
    while (GetMessageW(&msg, NULL, 0, 0) > 0)
        DispatchMessageW(&msg);
    return 0;
}

HWND owner_window_start(void)
{
    HANDLE ready = CreateEventW(NULL, TRUE, FALSE, NULL);

    if (!ready)
        return NULL;
    owner_thread = CreateThread(NULL, 0, window_main, ready, 0, NULL);
    if (owner_thread)
        WaitForSingleObject(ready, 5000);
    CloseHandle(ready);
    return owner_hwnd;
}

void owner_window_stop(void)
{
    if (owner_hwnd)
        PostMessageW(owner_hwnd, WM_QUIT, 0, 0);
    if (owner_thread) {
        WaitForSingleObject(owner_thread, 2000);
        CloseHandle(owner_thread);
    }
    owner_thread = NULL;
    owner_hwnd = NULL;
}
