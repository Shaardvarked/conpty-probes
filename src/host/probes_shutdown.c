/* shutdown: ClosePseudoConsole when I/O is blocked, and around attach.
 *
 * Arms (a -rel suffix calls ReleasePseudoConsole right after the child is created; unsupported
 * where the function does not exist):
 *   drain[-rel]     the control: the child floods output, the host keeps reading, then Close.
 *   full[-rel]      the child floods; the host parks its output reader until a child write has been
 *                   outstanding for 500 ms (the backlog in the pipe recorded), then Close with a 5 s
 *                   limit; if Close has not returned, the reader resumes (the drain rescue) and the
 *                   Close thread is given 10 s more.
 *   broken[-rel]    the child floods; the host parks its reader and closes its end of the output
 *                   pipe; 1 s later the child's write state, then Close.
 *   inblock         the child never reads input (it idles for 10 minutes); the host writes 64 KiB
 *                   blocks to the input pipe from its own thread until none completes for 1 s, or
 *                   64 MiB are written, or 60 s pass; cancels a blocked write; then Close. (The
 *                   child once held only 60 s, so its own exit could fall inside the arm.)
 *   both            the child floods and never reads input; the output reader parked and the input
 *                   writer blocked, then Close; the rescue resumes the reader and cancels the writer.
 *   noclient        Close with no child ever created.
 *   nego[-rel]      DA1 never answered; the child created; Close 200 ms later.
 *   spawnfail       creating the child fails (a missing executable); then Close.
 *   race            the child created on one thread while another calls Release at the same moment.
 *   handler[-rel]   the child's close handler writes a marker; Close with the reader running; handler
 *                   entry, the write and its result (child records) and the marker's arrival (output).
 *   lock, lockctl   follow-up: the child floods and a second child thread calls GetConsoleMode,
 *                   GetConsoleScreenBufferInfo and GetNumberOfConsoleInputEvents every 100 ms; the
 *                   host parks its reader for 3 s (lock) or keeps reading (lockctl), then reads again.
 *   relbefore       follow-up: ReleasePseudoConsole before the child is created; relready: after it
 *                   is ready. Both with an idle child; then Close.
 *   inflow-N        follow-up: the child never reads; 20 s of input (at most 64 MiB), N s idle, Close;
 *                   the host's commit and working set sampled each second (inblock samples too).
 *   inlong-SxM      task 9 follow-up to inblock: the same writer with a limit of M MiB against a child
 *                   that never reads, the same cancel and Close; then the child, the host and the end of
 *                   output are watched until S s after Close began (the other arms watch 5 s), and the
 *                   host's memory and processor time are sampled each second while it is still running.
 *   inend-SxM       task 9: inlong without its wait for the writer after Close (the watch starts when Close
 *                   returns), with M from 0 (nothing is written) to 64; the writer's own end is recorded;
 *                   and what the watch leaves running is then ended one step at a time (ladder): the
 *                   input end is closed, the output end is closed, the child is terminated, the host is
 *                   terminated, each step followed by 5 s of waiting and taken only if the child or the
 *                   host is still running.
 *   inwrite-SxT     task 9: the same with a writer that has no limit; Close comes after T s, with the
 *                   writer still writing, and the writer is left alone.
 *   incancel-SxT    task 9: inwrite, and 100 ms after Close returned the writer's handle gets CancelIoEx,
 *                   again every 20 ms until the writer thread has ended (at most 100 calls).
 *   sigfill-KIND    task 9: calls that signal the host, made one after another from one thread while the
 *                   host's output goes unread (the reader parked first), until one has not returned for 2 s
 *                   or every call has returned. A call that has not returned is watched 3 s more; if it
 *                   returned by itself the watching goes on. Then the reader resumes and the thread gets
 *                   10 s to return; one still inside its call is cancelled before Close.
 *                   KIND idle: an idle child on a screen full of text, up to 2,000 ResizePseudoConsole calls
 *                   between two sizes, 2 ms apart; flood: a flooding child with a write outstanding, up to
 *                   6,000 of the same resizes back to back; clear: flooding, ClearPseudoConsole; show:
 *                   flooding, ShowHidePseudoConsole hide and show in turn.
 * For every Close: its start and return (or the limit), the child's exit and the host's exit. */
#include "common.h"
#include "../common/wake.h"

typedef struct {
    HANDLE h;
    volatile LONG64 written, t_last, blocks, t_end;
    volatile LONG done, ok, err;
    LONG64 limit;
} inwriter_t;

static int unsupported(const char *why)
{
    rec_begin("unsupported");
    rec_str("why", why);
    rec_end();
    return ST_UNSUPPORTED;
}

/* The host's memory (commit and working set), sampled from the main thread. */
typedef struct {
    HANDLE h;
    LONG64 t0, next;
} memwatch;

typedef struct {
    DWORD cb, PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage,
        QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage;
} pmc_t;
typedef BOOL(WINAPI *pmi_fn)(HANDLE, pmc_t *, DWORD);

static void mem_open(memwatch *m, arm_t *a)
{
    memset(m, 0, sizeof *m);
    m->h = a->s.host.pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, a->s.host.pid)
                         : NULL;
    m->t0 = m->next = ticks();
}

static void mem_sample(memwatch *m, const char *phase, LONG64 written, int force)
{
    static pmi_fn pmi;
    pmc_t c;
    if (!m->h || (!force && ticks() < m->next))
        return;
    m->next = ticks() + g_qpf.QuadPart;
    if (!pmi)
        pmi = (pmi_fn)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "K32GetProcessMemoryInfo");
    memset(&c, 0, sizeof c);
    c.cb = sizeof c;
    rec_begin("mem");
    rec_str("phase", phase);
    rec_int("t", ticks());
    rec_int("written", written);
    if (pmi && pmi(m->h, &c, sizeof c)) {
        rec_int("commit", (long long)c.PagefileUsage);
        rec_int("peak_commit", (long long)c.PeakPagefileUsage);
        rec_int("working_set", (long long)c.WorkingSetSize);
    } else {
        rec_int("err", GetLastError());
    }
    rec_end();
}

static void mem_close(memwatch *m)
{
    if (m->h)
        CloseHandle(m->h);
    m->h = NULL;
}

static memwatch *g_mem; /* inblock: sampled while the writer runs */
static LONG64 g_inlimit = 64LL << 20; /* the input writer's limit; inlong and inend set their own */
static LONG64 g_inseconds = 60;       /* how long inwriter_block lets the writer run; inwrite sets its own */

/* The processor time a process has used, as one record: kernel and user, in milliseconds. */
static void rec_cpu(HANDLE h, const char *phase)
{
    FILETIME c, e, k, u;
    rec_begin("hostcpu");
    rec_str("phase", phase);
    rec_int("t", ticks());
    if (h && GetProcessTimes(h, &c, &e, &k, &u)) {
        rec_int("kernel_ms", (long long)((((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) / 10000));
        rec_int("user_ms", (long long)((((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime) / 10000));
    } else {
        rec_int("err", h ? GetLastError() : 0);
    }
    rec_end();
}

static DWORD WINAPI inwriter_main(LPVOID p)
{
    inwriter_t *w = p;
    static unsigned char block[65536];
    DWORD n;

    memset(block, 'k', sizeof block);
    while (w->written < w->limit) {
        BOOL ok = WriteFile(w->h, block, sizeof block, &n, NULL);
        if (!ok) {
            InterlockedExchange(&w->err, (LONG)GetLastError());
            break;
        }
        InterlockedExchangeAdd64(&w->written, n);
        InterlockedIncrement64(&w->blocks);
        InterlockedExchange64(&w->t_last, ticks());
    }
    InterlockedExchange(&w->ok, w->written >= w->limit);
    InterlockedExchange64(&w->t_end, ticks());
    InterlockedExchange(&w->done, 1);
    return 0;
}

/* Starts the input writer and waits until no block completes for 1 s, or it finishes. Returns 1 if
 * the writer is blocked. */
static int inwriter_block(inwriter_t *w, HANDLE in_w, HANDLE *thread)
{
    LONG64 start = ticks();

    memset(w, 0, sizeof *w);
    w->h = in_w;
    w->limit = g_inlimit;
    w->t_last = start;
    *thread = CreateThread(NULL, 0, inwriter_main, w, 0, NULL);
    if (!*thread)
        return 0;
    for (;;) {
        Sleep(50);
        if (g_mem)
            mem_sample(g_mem, "writing", w->written, 0);
        if (w->done)
            return 0;
        if (ticks() - w->t_last > g_qpf.QuadPart)
            return 1;
        if (ticks() - start > g_inseconds * g_qpf.QuadPart)
            return 0;
    }
}

static void rec_inwriter(const char *what, inwriter_t *w, int blocked)
{
    rec_begin("inblock");
    rec_str("what", what);
    rec_bool("blocked", blocked);
    rec_int("written", w->written);
    rec_int("blocks", w->blocks);
    rec_bool("done", w->done);
    rec_bool("ok", w->ok);
    rec_int("err", w->err);
    rec_int("t_last", w->t_last);
    rec_int("t_end", w->t_end);
    rec_int("t", ticks());
    rec_end();
}

static void rec_flood(const char *what, flood_ctl *c)
{
    rec_begin("flood");
    rec_str("what", what);
    rec_int("k_begun", c ? c->k_begun : -1);
    rec_int("k_done", c ? c->k_done : -1);
    rec_int("t_begun", c ? c->t_begun : 0);
    rec_int("t_done", c ? c->t_done : 0);
    rec_int("last_ok", c ? c->last_ok : -1);
    rec_int("last_err", c ? c->last_err : -1);
    rec_int("t", ticks());
    rec_end();
}

/* Waits until a child write has been outstanding for 500 ms (up to 5 s). */
static int outstanding(flood_ctl *c)
{
    LONG64 end = ticks() + 5 * g_qpf.QuadPart;
    while (ticks() < end) {
        LONG64 kb = c->k_begun, kd = c->k_done, tb = c->t_begun;
        if (kb > kd && ticks() - tb > g_qpf.QuadPart / 2)
            return 1;
        Sleep(10);
    }
    return 0;
}

static void rec_procs(arm_t *a, const char *label)
{
    rec_begin("procs");
    rec_str("label", label);
    rec_proc("child", &a->s.child, 0);
    rec_proc("host", &a->s.host, 0);
    rec_int("t", ticks());
    rec_end();
}

static int still_running(arm_t *a)
{
    DWORD code;
    return (a->s.child.h && proc_state(&a->s.child, 0, &code) == PS_LIVE) ||
           (a->s.host.h && proc_state(&a->s.host, 0, &code) == PS_LIVE);
}

/* One step of the ladder, already taken at t0: what was done, then 5 s of waiting and the states. */
static void ladder_rec(arm_t *a, const char *step, int did, DWORD err, LONG64 t0)
{
    rec_begin("ladder");
    rec_str("step", step);
    rec_bool("did", did);
    rec_int("err", err);
    rec_int("t_start", t0);
    rec_int("t", ticks());
    rec_end();
    arm_wait3(a, t0, 5000, 0, step);
    rec_procs(a, step);
}

/* Ends what is still running after a watch, one step at a time: the input end closed (a writer thread
 * still inside a write is cancelled first), the output end closed, the child terminated, the host
 * terminated. A step is taken only while the child or the host is still running. */
static void ladder(arm_t *a, HANDLE writer)
{
    DWORD code, err;
    LONG64 t0;
    int did;

    if (!still_running(a))
        return;
    t0 = ticks();
    did = 1;
    if (writer && WaitForSingleObject(writer, 0) != WAIT_OBJECT_0) {
        CancelSynchronousIo(writer);
        did = WaitForSingleObject(writer, 2000) == WAIT_OBJECT_0;
    }
    if (did)
        sess_close_input(&a->s, 1);
    ladder_rec(a, "in-closed", did, 0, t0);
    if (!still_running(a))
        return;
    t0 = ticks();
    did = sess_park_reader(&a->s, 2000) && sess_break_output(&a->s);
    ladder_rec(a, "out-closed", did, 0, t0);
    if (!still_running(a))
        return;
    t0 = ticks();
    did = 0;
    err = 0;
    if (a->s.child.h && proc_state(&a->s.child, 0, &code) == PS_LIVE) {
        did = TerminateProcess(a->s.child.h, 98) != 0;
        err = did ? 0 : GetLastError();
    }
    ladder_rec(a, "child-killed", did, err, t0);
    if (!still_running(a))
        return;
    t0 = ticks();
    did = 0;
    err = 0;
    if (a->s.host.h && proc_state(&a->s.host, 0, &code) == PS_LIVE) {
        did = TerminateProcess(a->s.host.h, 97) != 0;
        err = did ? 0 : GetLastError();
    }
    ladder_rec(a, "host-killed", did, err, t0);
}

/* Close with a limit. With a rescue (the arms that block I/O): if Close has not returned, the rescue
 * runs and the Close thread gets 10 s more; if it returned but the child or the host is still running
 * 3 s after it began (waits "linger"), the rescue runs too. Either way, what follows the rescue is
 * recorded (waits "after-rescue"). */
static void close_and_rescue(arm_t *a, DWORD limit_ms, void (*rescue)(void *), void *ctx)
{
    int returned = sess_close(&a->s, limit_ms);
    LONG64 t0;
    DWORD w = WAIT_OBJECT_0, code;

    rec_procs(a, "after-close");
    if (!rescue)
        return;
    if (returned) {
        arm_wait3(a, a->s.t_close_start, 3000, 0, "linger");
        if (proc_state(&a->s.child, 0, &code) != PS_LIVE && proc_state(&a->s.host, 0, &code) != PS_LIVE)
            return;
    }
    t0 = ticks();
    rescue(ctx);
    if (!returned)
        w = a->s.close_thread ? WaitForSingleObject(a->s.close_thread, 10000) : WAIT_FAILED;
    rec_begin("rescue");
    rec_int("t_start", t0);
    rec_bool("close_was_blocked", !returned);
    rec_bool("close_returned", w == WAIT_OBJECT_0);
    rec_int("t", ticks());
    rec_end();
    arm_wait3(a, t0, 5000, 0, "after-rescue");
    rec_procs(a, "after-rescue");
}

typedef struct {
    session *s;
    HANDLE writer;
} rescue_ctx;

static void rescue_drain(void *p) { sess_resume_reader(((rescue_ctx *)p)->s); }

static void rescue_both(void *p)
{
    rescue_ctx *r = p;
    sess_resume_reader(r->s);
    if (r->writer)
        CancelSynchronousIo(r->writer);
}

static void do_release(arm_t *a, int rel)
{
    HRESULT hr;
    if (!rel)
        return;
    hr = g_api.release(a->s.pc);
    rec_begin("release");
    rec_hex("hr", (unsigned long)hr);
    rec_int("t", ticks());
    rec_end();
}

static int start_flood(arm_t *a, sess_opts *o, flood_ctl **ctl, HANDLE *map, int rel, const char *extra)
{
    char name[160], args[260];
    WCHAR wn[160];

    unique_name(name, sizeof name, "flood");
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wn, 160);
    *map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(flood_ctl), wn);
    *ctl = *map ? (flood_ctl *)MapViewOfFile(*map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(flood_ctl)) : NULL;
    if (!*ctl)
        return 0;
    InterlockedExchange(&(*ctl)->magic, FLOOD_MAGIC);
    snprintf(args, sizeof args, "flood wake=%s%s", name, extra ? extra : "");
    if (!arm_start(a, o, args, 1, FALSE))
        return 0;
    do_release(a, rel);
    return arm_wait_ready(a, 15000) != 0;
}

/* sigfill: one thread making the same kind of call again and again; the main thread reads its counters.
 * The thread holds the pseudoconsole handle and the size by value; the counters are read and written under
 * the lock. */
typedef struct {
    LONG started, returned, failed, first_fail_hr, first_fail_at, last_hr;
    LONG64 t_start_last, t_return_last;
} sigfill_counts;

typedef struct {
    PCON pc;
    COORD size;
    int op; /* 0 resize, 1 clear, 2 show and hide */
    LONG cap;
    DWORD pace_ms;
    volatile LONG stop;
    CRITICAL_SECTION lock;
    sigfill_counts c;
} sigfill_t;

static DWORD WINAPI sigfill_main(LPVOID p)
{
    sigfill_t *f = p;
    LONG k;

    for (k = 0; k < f->cap && !InterlockedCompareExchange(&f->stop, 0, 0); k++) {
        HRESULT hr;
        EnterCriticalSection(&f->lock);
        f->c.t_start_last = ticks();
        f->c.started++;
        LeaveCriticalSection(&f->lock);
        if (f->op == 0) {
            COORD c = f->size;
            if (k % 2 == 0) {
                c.X = (SHORT)(c.X + 1);
                c.Y = (SHORT)(c.Y + 1);
            }
            hr = g_api.resize(f->pc, c);
        } else if (f->op == 1) {
            hr = g_api.clear(f->pc, TRUE);
        } else {
            hr = api_showhide(f->pc, k % 2);
        }
        EnterCriticalSection(&f->lock);
        f->c.t_return_last = ticks();
        f->c.last_hr = (LONG)hr;
        if (FAILED(hr) && f->c.failed++ == 0) {
            f->c.first_fail_hr = (LONG)hr;
            f->c.first_fail_at = k + 1;
        }
        f->c.returned++;
        LeaveCriticalSection(&f->lock);
        if (f->pace_ms)
            Sleep(f->pace_ms);
    }
    return 0;
}

static sigfill_counts sigfill_read(sigfill_t *f)
{
    sigfill_counts c;
    EnterCriticalSection(&f->lock);
    c = f->c;
    LeaveCriticalSection(&f->lock);
    return c;
}

/* parked: the reader is parked, so the bytes waiting in the output pipe can be counted (backlog); otherwise
 * the output read so far is what can be said (out_len). */
static void rec_sigfill(const char *what, const sigfill_counts *c, session *s, int parked, int thread_returned)
{
    size_t len;

    EnterCriticalSection(&s->lock);
    len = s->len;
    LeaveCriticalSection(&s->lock);
    rec_begin("sigfill");
    rec_str("what", what);
    rec_int("started", c->started);
    rec_int("returned", c->returned);
    rec_bool("call_outstanding", c->started > c->returned);
    rec_bool("thread_returned", thread_returned);
    rec_int("failed", c->failed);
    if (c->failed) {
        rec_hex("first_fail_hr", (unsigned long)c->first_fail_hr);
        rec_int("first_fail_at", c->first_fail_at);
    }
    rec_hex("last_hr", (unsigned long)c->last_hr);
    rec_int("t_start_last", c->t_start_last);
    rec_int("t_return_last", c->t_return_last);
    if (parked)
        rec_int("backlog", sess_backlog(s));
    rec_int("out_len", (long long)len);
    rec_int("t", ticks());
    rec_end();
}

struct race_arg {
    session *s;
    const ring_host *rh;
    const char *base;
    HANDLE go;
    int ok;
    LONG64 t;
};

static DWORD WINAPI race_spawn(LPVOID p)
{
    struct race_arg *r = p;
    WaitForSingleObject(r->go, INFINITE);
    r->t = ticks();
    r->ok = sess_spawn(r->s, "idle", r->rh, r->base, 1, FALSE);
    return 0;
}

int probe_shutdown(const char *arm)
{
    char kind[16] = "", rel_s[8] = "";
    int rel, ret;
    arm_t a;
    sess_opts o;
    flood_ctl *ctl = NULL;
    HANDLE map = NULL;

    if (sscanf(arm, "%15[a-z]-%7s", kind, rel_s) < 1)
        return unsupported("bad arm");
    rel = strcmp(rel_s, "rel") == 0;
    if (rel && !g_api.release)
        return unsupported("no ReleasePseudoConsole");
    sess_default_opts(&o);
    rec_begin("shutdown-arm");
    rec_str("kind", kind);
    rec_bool("rel", rel);
    rec_end();

    if (strcmp(kind, "drain") == 0 || strcmp(kind, "full") == 0 || strcmp(kind, "broken") == 0 ||
        strcmp(kind, "both") == 0) {
        rescue_ctx rc = {0};
        inwriter_t iw;
        HANDLE iwt = NULL;
        int parked = 0, out = 0, blocked = 0;

        if (!start_flood(&a, &o, &ctl, &map, rel, NULL)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        Sleep(300);
        rec_flood("flooding", ctl);
        rc.s = &a.s;
        if (strcmp(kind, "drain") != 0) {
            parked = sess_pause_reader(&a.s, 2000);
            out = parked && outstanding(ctl);
            rec_begin("block");
            rec_bool("parked", parked);
            rec_bool("outstanding", out);
            rec_int("backlog", sess_backlog(&a.s));
            rec_int("t", ticks());
            rec_end();
            rec_flood("blocked", ctl);
        }
        if (strcmp(kind, "both") == 0) {
            blocked = inwriter_block(&iw, a.s.in_w, &iwt);
            rec_inwriter("before-close", &iw, blocked);
            rc.writer = iwt;
        }
        if (strcmp(kind, "broken") == 0) {
            rec_begin("break");
            rec_bool("closed", sess_break_output(&a.s));
            rec_int("t", ticks());
            rec_end();
            Sleep(1000);
            rec_flood("after-break", ctl);
            rec_procs(&a, "after-break");
            sess_resume_reader(&a.s); /* its next read fails at once: the handle is gone */
            close_and_rescue(&a, 5000, NULL, NULL);
        } else if (strcmp(kind, "drain") == 0) {
            close_and_rescue(&a, 10000, NULL, NULL);
        } else {
            close_and_rescue(&a, 5000, strcmp(kind, "both") == 0 ? rescue_both : rescue_drain, &rc);
        }
        rec_flood("end", ctl);
        if (iwt) {
            if (WaitForSingleObject(iwt, 3000) != WAIT_OBJECT_0) {
                CancelSynchronousIo(iwt);
                WaitForSingleObject(iwt, 3000);
            }
            rec_inwriter("end", &iw, blocked);
            CloseHandle(iwt);
        }
    } else if (strcmp(kind, "inblock") == 0) {
        inwriter_t iw;
        HANDLE iwt = NULL;
        int blocked;

        /* the idle child holds 10 minutes, so only Close can end it within the arm */
        if (!arm_start(&a, &o, "idle hold=600000", 1, FALSE) || !arm_wait_ready(&a, 15000)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        {
            memwatch mw;
            mem_open(&mw, &a);
            g_mem = &mw;
            blocked = inwriter_block(&iw, a.s.in_w, &iwt);
            g_mem = NULL;
            mem_sample(&mw, "stopped", iw.written, 1);
            mem_close(&mw);
        }
        rec_inwriter("blocked", &iw, blocked);
        if (blocked) {
            BOOL c = CancelSynchronousIo(iwt);
            DWORD w = WaitForSingleObject(iwt, 3000);
            rec_begin("cancel");
            rec_bool("cancel_ok", c);
            rec_int("cancel_err", c ? 0 : GetLastError());
            rec_bool("writer_returned", w == WAIT_OBJECT_0);
            rec_int("t", ticks());
            rec_end();
            rec_inwriter("after-cancel", &iw, blocked);
        }
        close_and_rescue(&a, 10000, NULL, NULL);
        if (iwt) {
            WaitForSingleObject(iwt, 3000);
            CloseHandle(iwt);
        }
    } else if (strcmp(kind, "inlong") == 0) {
        /* inblock with a limit of M MiB, then a watch of S s from the start of Close (inlong-SxM). */
        int watch_s = 0, mib = 0, blocked;
        inwriter_t iw;
        HANDLE iwt = NULL;
        memwatch mw;
        LONG64 end, next = 0;

        if (sscanf(rel_s, "%dx%d", &watch_s, &mib) != 2 || watch_s < 6 || watch_s > 300 || mib < 1 || mib > 64)
            return unsupported("bad arm");
        if (!arm_start(&a, &o, "idle hold=600000", 1, FALSE) || !arm_wait_ready(&a, 15000)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        mem_open(&mw, &a);
        g_mem = &mw;
        g_inlimit = (LONG64)mib << 20;
        blocked = inwriter_block(&iw, a.s.in_w, &iwt);
        g_inlimit = 64LL << 20;
        g_mem = NULL;
        mem_sample(&mw, "stopped", iw.written, 1);
        rec_cpu(mw.h, "stopped");
        rec_inwriter("blocked", &iw, blocked);
        if (blocked) {
            BOOL c = CancelSynchronousIo(iwt);
            DWORD w = WaitForSingleObject(iwt, 3000);
            rec_begin("cancel");
            rec_bool("cancel_ok", c);
            rec_int("cancel_err", c ? 0 : GetLastError());
            rec_bool("writer_returned", w == WAIT_OBJECT_0);
            rec_int("t", ticks());
            rec_end();
            rec_inwriter("after-cancel", &iw, blocked);
        }
        close_and_rescue(&a, 10000, NULL, NULL);
        if (iwt) {
            WaitForSingleObject(iwt, 3000);
            CloseHandle(iwt);
        }
        rec_cpu(mw.h, "after-close");
        end = a.s.t_close_start + (LONG64)watch_s * g_qpf.QuadPart;
        while (ticks() < end && a.s.host.h && WaitForSingleObject(a.s.host.h, 0) != WAIT_OBJECT_0) {
            if (ticks() >= next) {
                next = ticks() + g_qpf.QuadPart;
                mem_sample(&mw, "watching", iw.written, 1);
                rec_cpu(mw.h, "watching");
            }
            Sleep(20);
        }
        mem_sample(&mw, "watched", iw.written, 1);
        rec_cpu(mw.h, "watched");
        mem_close(&mw);
        arm_wait3(&a, a.s.t_close_start, (DWORD)watch_s * 1000, 0, "long");
        rec_procs(&a, "after-long");
    } else if (strcmp(kind, "inend") == 0 || strcmp(kind, "inwrite") == 0 || strcmp(kind, "incancel") == 0) {
        /* inend-SxM: a writer limit of M MiB (0: nothing written), Close when the writer is done or 60 s have
         * passed. inwrite-SxT and incancel-SxT: no limit, Close after T s with the writer still writing.
         * The watch runs from the return of Close until S s after its start; then the ladder. */
        int timed = strcmp(kind, "inend") != 0, cancel = strcmp(kind, "incancel") == 0;
        int watch_s = 0, arg = -1, blocked = 0;
        inwriter_t iw;
        HANDLE iwt = NULL;
        memwatch mw;
        LONG64 end, next = 0;

        memset(&iw, 0, sizeof iw);
        if (sscanf(rel_s, "%dx%d", &watch_s, &arg) != 2 || watch_s < 6 || watch_s > 300 ||
            arg < (timed ? 1 : 0) || arg > (timed ? 60 : 64))
            return unsupported("bad arm");
        if (!arm_start(&a, &o, "idle hold=600000", 1, FALSE) || !arm_wait_ready(&a, 15000)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        mem_open(&mw, &a);
        if (timed || arg > 0) {
            g_mem = &mw;
            g_inlimit = timed ? 1LL << 40 : (LONG64)arg << 20;
            g_inseconds = timed ? arg : 60;
            blocked = inwriter_block(&iw, a.s.in_w, &iwt);
            g_inlimit = 64LL << 20;
            g_inseconds = 60;
            g_mem = NULL;
        }
        mem_sample(&mw, "stopped", iw.written, 1);
        rec_cpu(mw.h, "stopped");
        rec_inwriter("blocked", &iw, blocked);
        if (blocked) {
            BOOL c = CancelSynchronousIo(iwt);
            DWORD w = WaitForSingleObject(iwt, 3000);
            rec_begin("cancel");
            rec_bool("cancel_ok", c);
            rec_int("cancel_err", c ? 0 : GetLastError());
            rec_bool("writer_returned", w == WAIT_OBJECT_0);
            rec_int("t", ticks());
            rec_end();
            rec_inwriter("after-cancel", &iw, blocked);
        }
        close_and_rescue(&a, 10000, NULL, NULL);
        rec_inwriter("closed", &iw, blocked);
        rec_cpu(mw.h, "after-close");
        if (cancel && iwt) {
            LONG64 t_c0;
            int calls = 0, hits = 0;
            DWORD first_err = 0, w;

            Sleep(100);
            rec_inwriter("before-cancel", &iw, blocked);
            t_c0 = ticks();
            while ((w = WaitForSingleObject(iwt, 0)) != WAIT_OBJECT_0 && calls < 100) {
                BOOL c = CancelIoEx(a.s.in_w, NULL);
                if (calls == 0)
                    first_err = c ? 0 : GetLastError();
                hits += c != 0;
                calls++;
                if (WaitForSingleObject(iwt, 20) == WAIT_OBJECT_0) {
                    w = WAIT_OBJECT_0;
                    break;
                }
            }
            rec_begin("incancel");
            rec_int("calls", calls);
            rec_int("hits", hits);
            rec_int("first_err", first_err);
            rec_bool("writer_returned", w == WAIT_OBJECT_0);
            rec_int("t_start", t_c0);
            rec_int("t", ticks());
            rec_end();
            rec_inwriter("after-incancel", &iw, blocked);
        }
        end = a.s.t_close_start + (LONG64)watch_s * g_qpf.QuadPart;
        while (ticks() < end && a.s.host.h && WaitForSingleObject(a.s.host.h, 0) != WAIT_OBJECT_0) {
            if (ticks() >= next) {
                next = ticks() + g_qpf.QuadPart;
                mem_sample(&mw, "watching", iw.written, 1);
                rec_cpu(mw.h, "watching");
            }
            Sleep(20);
        }
        mem_sample(&mw, "watched", iw.written, 1);
        rec_cpu(mw.h, "watched");
        arm_wait3(&a, a.s.t_close_start, (DWORD)watch_s * 1000, 0, "long");
        rec_procs(&a, "after-long");
        rec_inwriter("watched", &iw, blocked);
        ladder(&a, iwt);
        rec_cpu(mw.h, "end");
        mem_close(&mw);
        rec_procs(&a, "end");
        if (iwt) {
            WaitForSingleObject(iwt, 3000);
            rec_inwriter("final", &iw, blocked);
            CloseHandle(iwt);
        }
    } else if (strcmp(kind, "lock") == 0 || strcmp(kind, "lockctl") == 0) {
        /* Follow-up: while the output pipe is full, do the child's console calls return? lockctl keeps
         * the reader running (the control). The child's second thread records each call (pq). */
        int control = strcmp(kind, "lockctl") == 0;
        if (!start_flood(&a, &o, &ctl, &map, 0, " probe=1")) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        Sleep(300);
        rec_flood("flooding", ctl);
        if (!control) {
            int parked = sess_pause_reader(&a.s, 2000), out = parked && outstanding(ctl);
            rec_begin("block");
            rec_bool("parked", parked);
            rec_bool("outstanding", out);
            rec_int("backlog", sess_backlog(&a.s));
            rec_int("t", ticks());
            rec_end();
        }
        rec_begin("lock-phase");
        rec_str("what", "observe");
        rec_int("t", ticks());
        rec_end();
        Sleep(3000);
        rec_flood("observed", ctl);
        rec_begin("lock-phase");
        rec_str("what", "resume");
        rec_int("t", ticks());
        rec_end();
        if (!control)
            sess_resume_reader(&a.s);
        Sleep(1500);
        rec_flood("after-resume", ctl);
        close_and_rescue(&a, 10000, NULL, NULL);
    } else if (strcmp(kind, "sigfill") == 0) {
        static sigfill_t f; /* a thread that never returns must not be left with a dead stack frame */
        sigfill_counts c, c2;
        HANDLE th;
        int idle = strcmp(rel_s, "idle") == 0, parked, out = 0, done = 0, stalled = 0, episodes = 0;
        LONG64 end;

        memset(&f, 0, sizeof f);
        f.op = strcmp(rel_s, "clear") == 0 ? 1 : strcmp(rel_s, "show") == 0 ? 2 : 0;
        if (!idle && f.op == 0 && strcmp(rel_s, "flood") != 0)
            return unsupported("bad arm");
        if (f.op == 0 && !g_api.resize)
            return unsupported("no ResizePseudoConsole");
        if (f.op == 1 && !g_api.clear)
            return unsupported("no ClearPseudoConsole");
        if (f.op == 2 && !api_has_showhide())
            return unsupported("no ShowHidePseudoConsole");
        if (idle ? !(arm_start(&a, &o, "idle hold=600000 mark=1 fill=24", 1, FALSE) && arm_wait_ready(&a, 15000))
                 : !start_flood(&a, &o, &ctl, &map, 0, NULL)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        /* idle: the host has nothing more to write, so the reader's pending read is cancelled to park it */
        Sleep(idle ? 1000 : 300);
        if (!idle)
            rec_flood("flooding", ctl);
        parked = idle ? sess_park_reader(&a.s, 2000) : sess_pause_reader(&a.s, 2000);
        if (!idle)
            out = parked && outstanding(ctl);
        rec_begin("block");
        rec_bool("parked", parked);
        rec_bool("outstanding", out);
        rec_int("backlog", sess_backlog(&a.s));
        rec_int("t", ticks());
        rec_end();
        if (!parked) { /* without a parked reader the arm would measure nothing it claims to */
            sess_resume_reader(&a.s);
            ret = ST_SETUP_FAILED;
            goto done;
        }
        InitializeCriticalSection(&f.lock);
        f.pc = a.s.pc;
        f.size = a.s.size;
        f.cap = idle ? 2000 : 6000;
        f.pace_ms = idle ? 2 : 0; /* one resize for each frame the host draws, roughly, not thousands */
        f.c.t_start_last = ticks();
        rec_begin("sigfill-plan");
        rec_int("op", f.op);
        rec_int("call_cap", f.cap);
        rec_int("pace_ms", f.pace_ms);
        rec_int("cols", f.size.X);
        rec_int("rows", f.size.Y);
        rec_end();
        th = CreateThread(NULL, 0, sigfill_main, &f, 0, NULL);
        if (!th) {
            sess_resume_reader(&a.s);
            ret = ST_SETUP_FAILED;
            goto done;
        }
        end = ticks() + 90 * g_qpf.QuadPart;
        for (;;) {
            stalled = 0;
            do {
                done = WaitForSingleObject(th, 20) == WAIT_OBJECT_0;
                c = sigfill_read(&f);
                stalled = !done && c.started > c.returned && ticks() - c.t_start_last > 2 * g_qpf.QuadPart;
            } while (!done && !stalled && ticks() < end);
            if (!stalled) {
                rec_sigfill(done ? "all-returned" : "slow", &c, &a.s, 1, done);
                break;
            }
            rec_sigfill("blocked", &c, &a.s, 1, 0);
            Sleep(3000);
            done = WaitForSingleObject(th, 0) == WAIT_OBJECT_0;
            c2 = sigfill_read(&f);
            rec_sigfill("held-3s", &c2, &a.s, 1, done);
            /* the same call still outstanding: blocked. Otherwise it was a pause, and the watching goes on */
            if (done || c2.returned == c.returned || ++episodes >= 5)
                break;
        }
        InterlockedExchange(&f.stop, 1);
        rec_begin("lock-phase");
        rec_str("what", "resume");
        rec_int("t", ticks());
        rec_end();
        sess_resume_reader(&a.s);
        if (!done)
            done = WaitForSingleObject(th, 10000) == WAIT_OBJECT_0;
        c = sigfill_read(&f);
        rec_sigfill("after-resume", &c, &a.s, 0, done);
        if (!done) {
            /* still inside its call with the output being read: the call is cancelled, so that Close never
             * runs while another thread is using the handle */
            BOOL ok = CancelSynchronousIo(th);
            DWORD e = ok ? 0 : GetLastError();
            done = WaitForSingleObject(th, 5000) == WAIT_OBJECT_0;
            rec_begin("cancel");
            rec_bool("cancel_ok", ok);
            rec_int("cancel_err", e);
            rec_bool("thread_returned", done);
            rec_int("t", ticks());
            rec_end();
            c = sigfill_read(&f);
            rec_sigfill("after-cancel", &c, &a.s, 0, done);
        }
        Sleep(1000);
        if (!idle)
            rec_flood("after-resume", ctl);
        rec_procs(&a, "before-close");
        if (done) {
            close_and_rescue(&a, 10000, NULL, NULL);
            c = sigfill_read(&f);
            rec_sigfill("after-close", &c, &a.s, 0, 1);
            CloseHandle(th);
            DeleteCriticalSection(&f.lock);
        } else {
            /* the thread is still inside a call on the handle: Close is not called; the session is left to
             * the supervisor, which reports the host it finds still running */
            rec_begin("sigfill-stuck");
            rec_str("why", "a call on the handle never returned; ClosePseudoConsole not called");
            rec_end();
            a.s.pc = NULL;
        }
    } else if (strcmp(kind, "relbefore") == 0 || strcmp(kind, "relready") == 0) {
        /* Follow-up to race: Release before the child exists (relbefore), or after it is ready
         * (relready); an idle child that records every control event; then Close. */
        int before = strcmp(kind, "relbefore") == 0, ready;
        if (!g_api.release)
            return unsupported("no ReleasePseudoConsole");
        if (!arm_start(&a, &o, before ? NULL : "idle hold=600000 mark=1", 1, FALSE)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        if (before) {
            do_release(&a, 1);
            Sleep(300);
            rec_procs(&a, "after-release");
            sess_spawn(&a.s, "idle hold=600000 mark=1", &a.rh, a.ev.base, 1, FALSE);
        }
        ready = arm_wait_ready(&a, 5000) != 0;
        if (!before)
            do_release(&a, 1);
        rec_begin("relorder");
        rec_bool("release_first", before);
        rec_bool("spawn_ok", a.s.spawned);
        rec_bool("child_ready", ready);
        rec_int("t", ticks());
        rec_end();
        Sleep(300);
        {
            size_t off = 0;
            LONG64 tm = 0;
            rec_begin("idle-mark");
            rec_bool("in_output", sess_output_has(&a.s, "<<IDLE-MARK>>", &off, &tm));
            rec_int("t", ticks());
            rec_end();
        }
        rec_procs(&a, "before-close");
        close_and_rescue(&a, 10000, NULL, NULL);
    } else if (strcmp(kind, "inflow") == 0) {
        /* Follow-up to inblock: the child never reads; the host writes input for 20 s (or 64 MiB),
         * stops, idles N s (inflow-N), then Close; the host's memory sampled each second. */
        int idle_s = atoi(rel_s);
        inwriter_t iw;
        HANDLE iwt;
        memwatch mw;
        LONG64 end;

        if (!arm_start(&a, &o, "idle hold=600000", 1, FALSE) || !arm_wait_ready(&a, 15000)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        mem_open(&mw, &a);
        mem_sample(&mw, "before", 0, 1);
        memset(&iw, 0, sizeof iw);
        iw.h = a.s.in_w;
        iw.limit = 64LL << 20;
        iw.t_last = ticks();
        iwt = CreateThread(NULL, 0, inwriter_main, &iw, 0, NULL);
        end = ticks() + 20 * g_qpf.QuadPart;
        while (iwt && !iw.done && ticks() < end) {
            Sleep(50);
            mem_sample(&mw, "writing", iw.written, 0);
        }
        InterlockedExchange64(&iw.limit, iw.written);
        if (iwt) {
            WaitForSingleObject(iwt, 5000);
            CloseHandle(iwt);
        }
        rec_inwriter("stopped", &iw, 0);
        end = ticks() + (LONG64)idle_s * g_qpf.QuadPart;
        mem_sample(&mw, "idle", iw.written, 1);
        while (ticks() < end) {
            Sleep(50);
            mem_sample(&mw, "idle", iw.written, 0);
        }
        mem_sample(&mw, "before-close", iw.written, 1);
        close_and_rescue(&a, 10000, NULL, NULL);
        mem_sample(&mw, "after-close", iw.written, 1);
        mem_close(&mw);
    } else if (strcmp(kind, "noclient") == 0) {
        if (!arm_start(&a, &o, NULL, 1, FALSE)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        Sleep(300);
        close_and_rescue(&a, 10000, NULL, NULL);
    } else if (strcmp(kind, "nego") == 0) {
        o.start.da1 = DA1_SILENT;
        if (!arm_start(&a, &o, "idle", 1, FALSE)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        do_release(&a, rel);
        Sleep(200);
        rec_procs(&a, "before-close");
        close_and_rescue(&a, 10000, NULL, NULL);
    } else if (strcmp(kind, "spawnfail") == 0) {
        a.s.exe = NULL;
        if (!arm_start(&a, &o, NULL, 1, FALSE)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        a.s.exe = L"C:\\conprobe-missing\\missing.exe";
        sess_spawn(&a.s, "idle", &a.rh, a.ev.base, 1, FALSE);
        a.s.exe = NULL;
        Sleep(300);
        rec_procs(&a, "after-spawn");
        close_and_rescue(&a, 10000, NULL, NULL);
    } else if (strcmp(kind, "race") == 0) {
        struct race_arg ra;
        HANDLE th;
        HRESULT hr = 0;
        LONG64 t_rel = 0;
        int ready;

        if (!g_api.release)
            return unsupported("no ReleasePseudoConsole");
        if (!arm_start(&a, &o, NULL, 1, FALSE)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        memset(&ra, 0, sizeof ra);
        ra.s = &a.s;
        ra.rh = &a.rh;
        ra.base = a.ev.base;
        ra.go = CreateEventW(NULL, TRUE, FALSE, NULL);
        th = ra.go ? CreateThread(NULL, 0, race_spawn, &ra, 0, NULL) : NULL;
        if (!th) {
            if (ra.go)
                CloseHandle(ra.go);
            ret = ST_SETUP_FAILED;
            goto done;
        }
        Sleep(50);
        SetEvent(ra.go);
        t_rel = ticks();
        hr = g_api.release(a.s.pc);
        WaitForSingleObject(th, 10000);
        CloseHandle(th);
        CloseHandle(ra.go);
        ready = arm_wait_ready(&a, 5000) != 0; /* writes its own record: never inside another */
        rec_begin("race");
        rec_bool("spawn_ok", ra.ok);
        rec_int("t_spawn_call", ra.t);
        rec_hex("release_hr", (unsigned long)hr);
        rec_int("t_release_call", t_rel);
        rec_bool("child_ready", ready);
        rec_end();
        rec_procs(&a, "after-race");
        close_and_rescue(&a, 10000, NULL, NULL);
    } else if (strcmp(kind, "handler") == 0) {
        size_t off = 0;
        LONG64 t_marker = 0;
        int seen;

        if (!arm_start(&a, &o, "handler hold=1000", 1, FALSE)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        do_release(&a, rel);
        if (!arm_wait_ready(&a, 15000)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        Sleep(300);
        close_and_rescue(&a, 10000, NULL, NULL);
        arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
        seen = sess_output_has(&a.s, "<<CLOSE-MARKER>>", &off, &t_marker);
        rec_begin("marker");
        rec_bool("seen", seen);
        rec_int("offset", (long long)off);
        rec_int("t", t_marker);
        rec_end();
    } else {
        return unsupported("bad arm");
    }
    arm_wait3(&a, a.s.t_close_start ? a.s.t_close_start : ticks(), 5000, 0, "end");
    ret = arm_finish(&a);
    if (ctl)
        UnmapViewOfFile(ctl);
    if (map)
        CloseHandle(map);
    return ret;
done:
    arm_finish(&a);
    if (ctl)
        UnmapViewOfFile(ctl);
    if (map)
        CloseHandle(map);
    return ret;
}
