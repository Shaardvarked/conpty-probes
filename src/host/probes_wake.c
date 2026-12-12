/* wake: does a single byte written while (or just before) a child reads its console reach that
 * read promptly, late, or not at all?
 *
 * Arms: API-REGIME-cN[-tT]: API rf | rc | ri; REGIME queue (written before the read, then go),
 * entry (written as soon as the child arms its read), offset (written at a random offset of up to
 * 1 ms either side of the read's entry; the offset achieved is recorded and binned), settled
 * (written 3 ms after the read began), cpr (no byte: on go the child writes ESC[6n and reads until
 * the reply's final R arrives);
 * cN is the chunk (a block of T trials in one session, default 5000).
 *
 * Each trial's reads come through the shared table of src/common/wake.h, not the record ring.
 * A trial is complete when its byte (for ri: its key-down and key-up; for cpr: a reply ending in
 * R) has been read. A trial not complete 100 ms after its write is a stall; it is assigned at
 * random either an extended wait (5 s, then a rescue byte) or a rescue byte 'Z' at once. Outcomes:
 * ok, delayed (complete during the extended wait), rescued-both, rescued-original (the original
 * completed and the rescue came after), original-lost (only the rescue arrived), unresolved (nothing
 * within 2 s of the rescue; the session is retired). Reads holding data of no trial are counted. */
#include "common.h"
#include "../common/wake.h"

enum { RG_QUEUE, RG_ENTRY, RG_OFFSET, RG_SETTLED, RG_CPR, RG_ENTRYX };
enum { O_OK, O_DELAYED, O_RESCUED_BOTH, O_RESCUED_ORIG, O_ORIG_LOST, O_UNRESOLVED, O_NOT_ARMED, O_RELEASED, O_N };
static const char *onames[O_N] = {"ok", "delayed", "rescued_both", "rescued_original", "original_lost", "unresolved",
                                  "not_armed", "released"};
/* entryx: what each stall is given (assign): 0 the 5 s wait, 1 a resize to 81x25 (back to 80x25 after),
 * 2 ESC[I (focus in), 3 ESC[0n (a status report), 4 the rescue byte Z at once. 1 to 3 are each given
 * 2 s; "released" means the original byte arrived then, without Z; otherwise Z follows as usual. */
#define N_ALT 5

#define D_MS 100
#define EXT_MS 5000
#define RESCUE_MS 2000
#define HOLD_US 1000
#define MAX_TRIAL_RECS 250

typedef struct {
    arm_t *a;
    wake_ctl *ctl;
    int api, regime;
    LONG64 consumed;
    int overruns;
    unsigned long long rng;
} wk_t;

typedef struct {
    int got_orig, got_down, got_up, got_rescue, foreign, nreads;
    LONG64 t_complete_return, t_complete_enter, t_first_enter, t_first_armed;
    wake_read reads[12];
} trial_t;

static unsigned long long rng_next(unsigned long long *s)
{
    *s ^= *s >> 12;
    *s ^= *s << 25;
    *s ^= *s >> 27;
    return *s * 2685821657736338717ULL;
}

static void spin_until(LONG64 t)
{
    while (ticks() < t)
        YieldProcessor();
}

/* Folds one published read into the trial. */
static void absorb(wk_t *w, trial_t *tr, const wake_read *rd, unsigned char c)
{
    int i, mine = 0;

    if (tr->nreads < 12)
        tr->reads[tr->nreads] = *rd;
    tr->nreads++;
    if (!tr->t_first_enter) {
        tr->t_first_enter = rd->t_enter;
        tr->t_first_armed = rd->t_armed;
    }
    if (!rd->ok)
        return;
    if (w->api == 2) {
        for (i = 0; i + 4 <= rd->len; i += 4) {
            unsigned ch = rd->data[i + 2] | (rd->data[i + 3] << 8);
            if (rd->data[i] != KEY_EVENT)
                continue;
            if (w->regime == RG_CPR)
                mine = 1; /* the reply's other characters */
            if (ch == c) {
                mine = 1;
                if (rd->data[i + 1])
                    tr->got_down = 1;
                else
                    tr->got_up = 1;
            } else if (ch == 'Z') {
                mine = 1;
                tr->got_rescue = 1;
            }
        }
        if (tr->got_down && !tr->got_orig) {
            tr->got_orig = 1;
            tr->t_complete_return = rd->t_return;
            tr->t_complete_enter = rd->t_enter;
        }
    } else if (w->regime == RG_CPR) {
        int step = w->api == 1 ? 2 : 1;
        for (i = 0; i < rd->len; i += step)
            if (rd->data[i] == 'R' && !tr->got_orig) {
                tr->got_orig = 1;
                tr->t_complete_return = rd->t_return;
                tr->t_complete_enter = rd->t_enter;
            } else if (rd->data[i] == 'Z') {
                tr->got_rescue = 1;
            }
        mine = 1;
    } else {
        int step = w->api == 1 ? 2 : 1;
        for (i = 0; i < rd->len; i += step) {
            if (rd->data[i] == c && !tr->got_orig) {
                mine = 1;
                tr->got_orig = 1;
                tr->t_complete_return = rd->t_return;
                tr->t_complete_enter = rd->t_enter;
            } else if (rd->data[i] == 'Z') {
                mine = 1;
                tr->got_rescue = 1;
            }
        }
    }
    if (!mine && rd->n > 0)
        tr->foreign++;
}

static int complete(wk_t *w, trial_t *tr)
{
    return tr->got_orig && (w->api != 2 || w->regime == RG_CPR || tr->got_up);
}

/* Takes every published read not yet consumed. */
static void take(wk_t *w, trial_t *tr, unsigned char c)
{
    LONG64 last = InterlockedCompareExchange64(&w->ctl->last_r, 0, 0);
    if (last - w->consumed > WAKE_SLOTS) {
        w->overruns++;
        w->consumed = last - WAKE_SLOTS;
    }
    while (w->consumed < last) {
        wake_read rd;
        w->consumed++;
        rd = w->ctl->reads[w->consumed % WAKE_SLOTS];
        absorb(w, tr, &rd, c);
    }
}

/* Waits until the trial is complete or the time is up; in regime queue, asks for a follow-up read
 * after each read that leaves it incomplete. Returns 1 if complete. */
static int await(wk_t *w, trial_t *tr, unsigned char c, LONG64 until, int want_rescue)
{
    for (;;) {
        int before = tr->nreads;
        LONG64 now = ticks();
        take(w, tr, c);
        if (complete(w, tr) && (!want_rescue || tr->got_rescue))
            return 1;
        if (w->regime == RG_QUEUE && tr->nreads > before)
            SetEvent(w->a->ev.go);
        if (now >= until)
            return complete(w, tr);
        WaitForSingleObject(w->a->ev.snapshot, 1); /* "done" */
    }
}

static int write_byte(wk_t *w, unsigned char b)
{
    DWORD n = 0;
    return WriteFile(w->a->s.in_w, &b, 1, &n, NULL) && n == 1;
}

static int write_bytes(wk_t *w, const char *b, DWORD len)
{
    DWORD n = 0;
    return WriteFile(w->a->s.in_w, b, len, &n, NULL) && n == len;
}

static void rec_trial(int t, unsigned char c, int outcome, int assign, LONG64 tw0, LONG64 tw1, long long delta_us,
                      const trial_t *tr)
{
    sbuf b;
    int i;

    sb_init(&b);
    sb_puts(&b, "[");
    for (i = 0; i < tr->nreads && i < 12; i++) {
        const wake_read *rd = &tr->reads[i];
        int j;
        sb_printf(&b, "%s[%lld,%lld,%lld,%ld,%ld,%ld,\"", i ? "," : "", (long long)rd->r, (long long)rd->t_enter,
                  (long long)rd->t_return, (long)rd->ok, (long)rd->err, (long)rd->n);
        for (j = 0; j < rd->len; j++)
            sb_printf(&b, "%02x", rd->data[j]);
        sb_puts(&b, "\"]");
    }
    sb_puts(&b, "]");
    rec_begin("wake-trial");
    rec_int("trial", t);
    rec_int("payload", c);
    rec_str("outcome", onames[outcome]);
    rec_int("assign", assign);
    rec_int("t_w0", tw0);
    rec_int("t_w1", tw1);
    rec_int("delta_us", delta_us);
    rec_int("reads", tr->nreads);
    rec_int("foreign", tr->foreign);
    rec_raw("read_list", b.failed ? "null" : b.p);
    rec_end();
    sb_free(&b);
}

static int cmp_ll(const void *x, const void *y)
{
    long long a = *(const long long *)x, b = *(const long long *)y;
    return a < b ? -1 : a > b;
}

static void rec_dist(const char *k, long long *v, int n)
{
    char key[48];
    static const double q[] = {0, .5, .9, .99, .999, 1};
    static const char *qn[] = {"min", "p50", "p90", "p99", "p999", "max"};
    int i;

    if (n <= 0)
        return;
    qsort(v, (size_t)n, sizeof *v, cmp_ll);
    for (i = 0; i < 6; i++) {
        int idx = (int)(q[i] * (n - 1));
        snprintf(key, sizeof key, "%s_%s_us", k, qn[i]);
        rec_int(key, v[idx]);
    }
}

int probe_wake(const char *arm)
{
    char api[4] = "", regime[12] = "", args[300], name[160];
    int chunk = 0, trials = 5000, t, counts[O_N] = {0}, foreign = 0, nlat = 0, retired = 0, nrec = 0, i;
    static const char *apin[] = {"readfile", "readconsole", "readinput"};
    static const char *rgn[] = {"queue", "entry", "offset", "settled", "cpr", "entryx"};
    arm_t a;
    sess_opts o;
    wk_t w;
    HANDLE map;
    long long *lat_w, *lat_e, hist[24] = {0};
    long long off_n[20] = {0}, off_stall[20] = {0}, off_before[20] = {0}, off_out = 0;
    LONG64 hold = (LONG64)HOLD_US * g_qpf.QuadPart / 1000000, t_start;
    unsigned long long seed = 1469598103934665603ULL;
    const char *p;

    if (sscanf(arm, "%3[a-z]-%11[a-z]-c%d-t%d", api, regime, &chunk, &trials) < 3) {
        rec_begin("unsupported");
        rec_str("why", "bad arm");
        rec_end();
        return ST_UNSUPPORTED;
    }
    memset(&w, 0, sizeof w);
    w.api = strcmp(api, "rc") == 0 ? 1 : strcmp(api, "ri") == 0 ? 2 : 0;
    for (w.regime = 0; w.regime < 6 && strcmp(rgn[w.regime], regime) != 0; w.regime++)
        ;
    if (w.regime == 6 || trials <= 0) {
        rec_begin("unsupported");
        rec_str("why", "bad arm");
        rec_end();
        return ST_UNSUPPORTED;
    }
    for (p = arm; *p; p++)
        seed = (seed ^ (unsigned char)*p) * 1099511628211ULL;
    w.rng = seed | 1;
    lat_w = calloc((size_t)trials, sizeof *lat_w);
    lat_e = calloc((size_t)trials, sizeof *lat_e);
    unique_name(name, sizeof name, "wake");
    {
        WCHAR wn[160];
        MultiByteToWideChar(CP_UTF8, 0, name, -1, wn, 160);
        map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(wake_ctl), wn);
    }
    w.ctl = map ? (wake_ctl *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(wake_ctl)) : NULL;
    if (!w.ctl || !lat_w || !lat_e) {
        rec_begin("error");
        rec_str("what", "wake table");
        rec_int("err", GetLastError());
        rec_end();
        free(lat_w);
        free(lat_e);
        if (map)
            CloseHandle(map);
        return ST_SETUP_FAILED;
    }
    w.ctl->api = w.api;
    InterlockedExchange(&w.ctl->magic, WAKE_MAGIC);
    snprintf(args, sizeof args, "wake api=%s regime=%s wake=%s hold_us=%d", apin[w.api], regime, name, HOLD_US);
    sess_default_opts(&o);
    w.a = &a;
    if (!arm_start(&a, &o, args, 1, FALSE) || !arm_wait_ready(&a, 10000)) {
        arm_finish(&a);
        UnmapViewOfFile(w.ctl);
        CloseHandle(map);
        free(lat_w);
        free(lat_e);
        return ST_SETUP_FAILED;
    }
    a.s.export_cap = 200;
    sess_set_phase(&a.s, 1);
    Sleep(100);
    t_start = ticks();
    for (t = 1; t <= trials && !retired; t++) {
        unsigned char c = w.regime == RG_CPR ? 'R' : (unsigned char)('a' + t % 26);
        trial_t tr;
        LONG64 tw0, tw1, ta, delta = 0;
        int outcome = O_OK, assign = -1, done;

        memset(&tr, 0, sizeof tr);
        if (w.regime != RG_QUEUE && w.regime != RG_CPR) {
            LONG64 until = ticks() + 2 * g_qpf.QuadPart;
            while (InterlockedCompareExchange64(&w.ctl->armed_r, 0, 0) < w.consumed + 1 && ticks() < until)
                WaitForSingleObject(a.ev.challenge, 1); /* "armed" */
            if (InterlockedCompareExchange64(&w.ctl->armed_r, 0, 0) < w.consumed + 1) {
                counts[O_NOT_ARMED]++;
                rec_trial(t, c, O_NOT_ARMED, -1, 0, 0, 0, &tr);
                retired = 1;
                break;
            }
        }
        ta = InterlockedCompareExchange64(&w.ctl->t_armed, 0, 0);
        if (w.regime == RG_OFFSET) {
            delta = (LONG64)(rng_next(&w.rng) % (unsigned long long)(2 * hold + 1)) - hold;
            spin_until(ta + hold + delta);
        } else if (w.regime == RG_SETTLED) {
            spin_until(ta + 3 * g_qpf.QuadPart / 1000);
        }
        tw0 = ticks();
        if (w.regime != RG_CPR)
            write_byte(&w, c);
        tw1 = ticks();
        if (w.regime == RG_OFFSET)
            delta = tw0 - (ta + hold); /* achieved, not intended */
        if (w.regime == RG_QUEUE || w.regime == RG_CPR)
            SetEvent(a.ev.go);
        done = await(&w, &tr, c, tw1 + (LONG64)D_MS * g_qpf.QuadPart / 1000, 0);
        if (!done) {
            int alt_done = 0;
            assign = w.regime == RG_ENTRYX ? (int)(rng_next(&w.rng) % N_ALT) : (int)(rng_next(&w.rng) & 1);
            if (w.regime == RG_ENTRYX && assign >= 1 && assign <= 3) {
                LONG64 r0, r1;
                if (assign == 1)
                    sess_resize(&a.s, 81, 25, &r0, &r1);
                else if (assign == 2)
                    write_bytes(&w, "\x1b[I", 3);
                else
                    write_bytes(&w, "\x1b[0n", 4);
                alt_done = await(&w, &tr, c, ticks() + 2 * g_qpf.QuadPart, 0);
                if (assign == 1)
                    sess_resize(&a.s, 80, 25, &r0, &r1);
            }
            if (alt_done) {
                outcome = O_RELEASED;
            } else if (assign == 0 && await(&w, &tr, c, tw1 + (LONG64)(D_MS + EXT_MS) * g_qpf.QuadPart / 1000, 0)) {
                outcome = O_DELAYED;
            } else {
                write_byte(&w, 'Z');
                if (w.regime == RG_QUEUE)
                    SetEvent(a.ev.go);
                await(&w, &tr, c, ticks() + (LONG64)RESCUE_MS * g_qpf.QuadPart / 1000, 1);
                outcome = complete(&w, &tr) && tr.got_rescue ? O_RESCUED_BOTH
                          : complete(&w, &tr)                 ? O_RESCUED_ORIG
                          : tr.got_rescue                     ? O_ORIG_LOST
                                                              : O_UNRESOLVED;
                if (outcome == O_RESCUED_ORIG) /* the follow-up read: where did the rescue go */
                    await(&w, &tr, c, ticks() + 200 * g_qpf.QuadPart / 1000, 1);
                if (outcome == O_UNRESOLVED)
                    retired = 1;
            }
        }
        counts[outcome]++;
        foreign += tr.foreign;
        if (outcome == O_OK || outcome == O_DELAYED) {
            long long lw = (tr.t_complete_return - tw1) * 1000000 / g_qpf.QuadPart;
            long long le = (tr.t_complete_return - tr.t_complete_enter) * 1000000 / g_qpf.QuadPart;
            int bkt = 0;
            if (w.regime == RG_CPR) /* from just before the query write */
                lw = (tr.t_complete_return - tr.t_first_armed) * 1000000 / g_qpf.QuadPart;
            lat_w[nlat] = lw;
            lat_e[nlat] = le;
            nlat++;
            while (bkt < 23 && (1LL << bkt) <= (lw > 0 ? lw : 0))
                bkt++;
            hist[bkt]++;
        }
        if (w.regime == RG_OFFSET && (delta < -hold || delta > hold)) {
            off_out++;
        } else if (w.regime == RG_OFFSET) {
            int bin = (int)((delta + hold) * 20 / (2 * hold + 1));
            off_n[bin]++;
            if (outcome != O_OK)
                off_stall[bin]++;
            if (tr.t_complete_enter && tw0 < tr.t_complete_enter)
                off_before[bin]++;
        }
        if (nrec < MAX_TRIAL_RECS && (t <= 20 || outcome != O_OK || tr.foreign)) {
            rec_trial(t, c, outcome, assign, tw0, tw1,
                      (long long)(delta * 1000000 / g_qpf.QuadPart), &tr);
            nrec++;
        }
    }
    rec_begin("wake-chunk");
    rec_str("api", apin[w.api]);
    rec_str("regime", regime);
    rec_int("chunk", chunk);
    rec_int("trials_planned", trials);
    rec_int("trials_run", t - 1);
    rec_bool("retired", retired);
    for (i = 0; i < O_N; i++)
        rec_int(onames[i], counts[i]);
    rec_int("foreign_reads", foreign);
    rec_int("overruns", w.overruns);
    rec_int("elapsed_ms", (ticks() - t_start) * 1000 / g_qpf.QuadPart);
    rec_dist("lat_w", lat_w, nlat);
    rec_dist("lat_e", lat_e, nlat);
    {
        sbuf b;
        sb_init(&b);
        sb_puts(&b, "[");
        for (i = 0; i < 24; i++)
            sb_printf(&b, "%s%lld", i ? "," : "", hist[i]);
        sb_puts(&b, "]");
        rec_raw("hist_log2_us", b.failed ? "null" : b.p);
        sb_free(&b);
    }
    if (w.regime == RG_OFFSET) {
        sbuf b;
        sb_init(&b);
        sb_puts(&b, "[");
        for (i = 0; i < 20; i++)
            sb_printf(&b, "%s[%lld,%lld,%lld]", i ? "," : "", off_n[i], off_stall[i], off_before[i]);
        sb_puts(&b, "]");
        rec_raw("offset_bins", b.failed ? "null" : b.p);
        sb_free(&b);
        rec_int("offset_outside", off_out);
    }
    rec_end();
    SetEvent(a.ev.stop);
    arm_wait_child(&a, 5000, 300, "child-run");
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    i = arm_finish(&a);
    UnmapViewOfFile(w.ctl);
    CloseHandle(map);
    free(lat_w);
    free(lat_e);
    return i;
}
