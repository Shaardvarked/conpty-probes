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
 *   sigfill-KIND    task 9: calls that signal the host, made back to back from one thread while the host's
 *                   output goes unread, until one has not returned for 2 s or 6,000 have returned. Then 3 s
 *                   more with the reader parked, the reader resumes, and the thread gets 10 s to return.
 *                   KIND idle: an idle child, ResizePseudoConsole between two sizes; flood: a flooding child
 *                   with a write outstanding, the same resizes; clear: flooding, ClearPseudoConsole; show:
 *                   flooding, ShowHidePseudoConsole hide and show in turn.
 * For every Close: its start and return (or the limit), the child's exit and the host's exit. */
#include "common.h"
#include "../common/wake.h"

typedef struct {
    HANDLE h;
    volatile LONG64 written, t_last, blocks;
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
    w->limit = 64LL << 20;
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
        if (ticks() - start > 60 * g_qpf.QuadPart)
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

/* sigfill: one thread making the same kind of call back to back; the main thread watches its counters. */
typedef struct {
    session *s;
    int op; /* 0 resize, 1 clear, 2 show and hide */
    LONG cap;
    volatile LONG started, returned, stop, failed, first_fail_hr, first_fail_at, last_hr;
    volatile LONG64 t_start_last, t_return_last;
} sigfill_t;

static DWORD WINAPI sigfill_main(LPVOID p)
{
    sigfill_t *f = p;
    LONG k;

    for (k = 0; k < f->cap && !InterlockedCompareExchange(&f->stop, 0, 0); k++) {
        HRESULT hr;
        InterlockedExchange64(&f->t_start_last, ticks());
        InterlockedIncrement(&f->started);
        if (f->op == 0) {
            COORD c = f->s->size;
            if (k % 2 == 0) {
                c.X = (SHORT)(c.X + 1);
                c.Y = (SHORT)(c.Y + 1);
            }
            hr = g_api.resize(f->s->pc, c);
        } else if (f->op == 1) {
            hr = g_api.clear(f->s->pc, TRUE);
        } else {
            hr = api_showhide(f->s->pc, k % 2);
        }
        InterlockedExchange64(&f->t_return_last, ticks());
        InterlockedExchange(&f->last_hr, (LONG)hr);
        if (FAILED(hr) && InterlockedIncrement(&f->failed) == 1) {
            InterlockedExchange(&f->first_fail_hr, (LONG)hr);
            InterlockedExchange(&f->first_fail_at, k + 1);
        }
        InterlockedIncrement(&f->returned);
    }
    return 0;
}

static void rec_sigfill(const char *what, sigfill_t *f, session *s, int thread_returned)
{
    LONG st = f->started, rt = f->returned;

    rec_begin("sigfill");
    rec_str("what", what);
    rec_int("started", st);
    rec_int("returned", rt);
    rec_bool("call_outstanding", st > rt);
    rec_bool("thread_returned", thread_returned);
    rec_int("failed", f->failed);
    if (f->failed) {
        rec_hex("first_fail_hr", (unsigned long)f->first_fail_hr);
        rec_int("first_fail_at", f->first_fail_at);
    }
    rec_hex("last_hr", (unsigned long)f->last_hr);
    rec_int("t_start_last", f->t_start_last);
    rec_int("t_return_last", f->t_return_last);
    rec_int("backlog", sess_backlog(s));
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
        static sigfill_t f; /* the thread may outlive this function's frame */
        HANDLE th;
        int idle = strcmp(rel_s, "idle") == 0, parked, out = 0, done = 0, blocked = 0;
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
        if (idle ? !(arm_start(&a, &o, "idle hold=600000 mark=1", 1, FALSE) && arm_wait_ready(&a, 15000))
                 : !start_flood(&a, &o, &ctl, &map, 0, NULL)) {
            ret = ST_SETUP_FAILED;
            goto done;
        }
        Sleep(300);
        if (!idle)
            rec_flood("flooding", ctl);
        parked = sess_pause_reader(&a.s, 2000);
        if (!idle)
            out = parked && outstanding(ctl);
        rec_begin("block");
        rec_bool("parked", parked);
        rec_bool("outstanding", out);
        rec_int("backlog", sess_backlog(&a.s));
        rec_int("t", ticks());
        rec_end();
        f.s = &a.s;
        f.cap = 6000;
        f.t_start_last = ticks();
        th = CreateThread(NULL, 0, sigfill_main, &f, 0, NULL);
        end = ticks() + 60 * g_qpf.QuadPart;
        while (th && !done && !blocked && ticks() < end) {
            done = WaitForSingleObject(th, 20) == WAIT_OBJECT_0;
            blocked = !done && f.started > f.returned && ticks() - f.t_start_last > 2 * g_qpf.QuadPart;
        }
        rec_sigfill(done ? "all-returned" : blocked ? "blocked" : "slow", &f, &a.s, done);
        if (!done) {
            Sleep(3000);
            done = th && WaitForSingleObject(th, 0) == WAIT_OBJECT_0;
            rec_sigfill("held-3s", &f, &a.s, done);
        }
        InterlockedExchange(&f.stop, 1);
        rec_begin("lock-phase");
        rec_str("what", "resume");
        rec_int("t", ticks());
        rec_end();
        sess_resume_reader(&a.s);
        if (th && !done)
            done = WaitForSingleObject(th, 10000) == WAIT_OBJECT_0;
        rec_sigfill("after-resume", &f, &a.s, done);
        Sleep(1000);
        if (!idle)
            rec_flood("after-resume", ctl);
        rec_procs(&a, "before-close");
        close_and_rescue(&a, 10000, NULL, NULL);
        if (th) {
            if (!done)
                done = WaitForSingleObject(th, 5000) == WAIT_OBJECT_0;
            rec_sigfill("after-close", &f, &a.s, done);
            CloseHandle(th);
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
