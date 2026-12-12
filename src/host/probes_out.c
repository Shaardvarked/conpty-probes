/* Phase 3: output under load (plan §5.6), old-style console calls in the child (§5.7), and resize
 * storms and reflow (§5.9). Screen reconstruction is deferred (phase 0): raw bytes are the
 * authority on what reached the terminal, and the child's own reads of its console buffer are the
 * authority on the console's cells. Every session is 120x50. */
#include "common.h"

static int unsupported(const char *why)
{
    rec_begin("unsupported");
    rec_str("why", why);
    rec_end();
    return ST_UNSUPPORTED;
}

static void opts120(sess_opts *o)
{
    sess_default_opts(o);
    o->cols = 120;
    o->rows = 50;
}

/* ---------- load ---------- */

/* Tokens of the lines and mixed workloads in the output: which item numbers appear (at least
 * once), how many appear more than once, and the first missing. */
static void load_tokens(session *s, char lead, int digits, int n)
{
    unsigned char *seen = calloc((size_t)n + 2, 1);
    size_t i;
    int present = 0, repeated = 0, first_missing = 0, max_seen = 0, v, k;

    if (!seen)
        return;
    EnterCriticalSection(&s->lock);
    for (i = 0; i + (size_t)digits < s->len; i++) {
        if (s->buf[i] != (unsigned char)lead)
            continue;
        for (v = 0, k = 1; k <= digits; k++) {
            unsigned char c = s->buf[i + k];
            if (c < '0' || c > '9')
                break;
            v = v * 10 + (c - '0');
        }
        if (k <= digits || v < 1 || v > n)
            continue;
        if (seen[v] < 255)
            seen[v]++;
        if (v > max_seen)
            max_seen = v;
    }
    LeaveCriticalSection(&s->lock);
    for (v = 1; v <= n; v++) {
        present += seen[v] != 0;
        repeated += seen[v] > 1;
        if (!seen[v] && !first_missing)
            first_missing = v;
    }
    rec_begin("load-tokens");
    rec_int("expected", n);
    rec_int("present", present);
    rec_int("repeated", repeated);
    rec_int("first_missing", first_missing);
    rec_int("max_seen", max_seen);
    rec_end();
    free(seen);
}

/* The offset of needle in the output at or after from, or (size_t)-1. */
static size_t output_find(session *s, const char *needle, size_t from)
{
    size_t k = strlen(needle), i, r = (size_t)-1;
    EnterCriticalSection(&s->lock);
    for (i = from; k && i + k <= s->len; i++)
        if (s->buf[i] == (unsigned char)needle[0] && memcmp(s->buf + i, needle, k) == 0) {
            r = i;
            break;
        }
    LeaveCriticalSection(&s->lock);
    return r;
}

/* Arms: WORK-PROD-READER[-sample] and overwrite-acked
 *   WORK   lines (10,000 numbered lines) | overwrite (one line, 10,000 counter states) |
 *          mixed (1,000 lines of mixed-width text) | region (2,000 rewrites of 20 fixed rows)
 *   PROD   prim (counters only) | timed (every write timed) | batch (64 items per write)
 *   READER fast (16 KiB reads, no sleep) | slow16 (16 KiB after 50 ms sleeps) | slow4 (4 KiB after
 *          10 ms sleeps)
 * overwrite-acked: 200 states, each written only after the previous one was seen in the output
 * (the preservation control). After the child exits, Close; EOF timed from Close. */
int probe_load(const char *arm)
{
    char work[16] = "", prod[16] = "", reader[16] = "", rest[16] = "", mode[200], marker[64];
    int acked = strcmp(arm, "overwrite-acked") == 0, sample, n, i, missed = 0;
    unsigned long tok = (unsigned long)(ticks() & 0xffffffff);
    arm_t a;
    sess_opts o;
    LONG64 t_go, t_exit = 0, t_mark = 0, end;
    size_t off;
    int found;

    if (acked) {
        strcpy(work, "overwrite");
        strcpy(prod, "prim");
        strcpy(reader, "fast");
    } else if (sscanf(arm, "%15[a-z]-%15[a-z]-%15[a-z0-9]-%15s", work, prod, reader, rest) < 3) {
        return unsupported("bad arm");
    }
    sample = strcmp(rest, "sample") == 0;
    n = acked ? 200 : strcmp(work, "mixed") == 0 ? 1000 : strcmp(work, "region") == 0 ? 2000 : 10000;
    opts120(&o);
    if (strcmp(reader, "slow16") == 0)
        o.read_cap = 16384, o.read_sleep_ms = 50;
    else if (strcmp(reader, "slow4") == 0)
        o.read_cap = 4096, o.read_sleep_ms = 10;
    snprintf(mode, sizeof mode, "load work=%s prod=%s n=%d tok=%08lx%s%s", work, prod, n, tok,
             sample ? " sample=1" : "", acked ? " acked=1" : "");
    if (!arm_start(&a, &o, mode, 1, FALSE)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    a.s.export_cap = 20000;
    if (strcmp(work, "lines") == 0)
        a.s.export_bytes_cap = 65536;
    if (!arm_wait_ready(&a, 15000)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    sess_set_phase(&a.s, 1);
    Sleep(200);
    t_go = ticks();
    SetEvent(a.ev.go);
    if (acked) {
        /* state i is acknowledged once its eight letters appear after the previous state's */
        size_t from = 0;
        for (i = 1; i <= n; i++) {
            char c[9];
            int j;
            LONG64 until = ticks() + 2 * g_qpf.QuadPart;
            for (j = 0; j < 8; j++)
                c[j] = (char)('A' + (i * 7 + j * 3) % 26);
            c[8] = 0;
            while ((off = output_find(&a.s, c, from)) == (size_t)-1 && ticks() < until)
                Sleep(1);
            found = off != (size_t)-1;
            missed += !found;
            if (found)
                from = off + 8;
            SetEvent(a.ev.go);
        }
    }
    if (WaitForSingleObject(a.s.child.h, 90000) == WAIT_OBJECT_0)
        t_exit = ticks();
    snprintf(marker, sizeof marker, "<<LOAD-END-%08lx>>", tok);
    end = ticks() + 20 * g_qpf.QuadPart;
    while (!(found = sess_output_has(&a.s, marker, &off, &t_mark)) && ticks() < end)
        Sleep(5);
    rec_begin("load-run");
    rec_str("work", work);
    rec_str("prod", prod);
    rec_str("reader", reader);
    rec_int("items", n);
    rec_bool("sample", sample);
    rec_bool("acked", acked);
    rec_int("acks_missed", missed);
    rec_int("t_go", t_go);
    rec_bool("child_exited", t_exit != 0);
    rec_int("t_child_exit_seen", t_exit);
    rec_bool("marker_in_output", found);
    if (found) {
        rec_int("marker_offset", (long long)off);
        rec_int("t_marker_read", t_mark);
    }
    rec_bool("reconstruction", 0); /* deferred in phase 0: no screen endpoint */
    rec_end();
    if (strcmp(work, "lines") == 0)
        load_tokens(&a.s, 'L', 5, n);
    else if (strcmp(work, "mixed") == 0)
        load_tokens(&a.s, 'M', 4, n);
    sess_close(&a.s, 15000);
    arm_wait3(&a, a.s.t_close_start, 10000, 0, "after-close");
    return arm_finish(&a);
}

/* ---------- legacy ---------- */

/* Arms: attr, cursorpos, wcout, fill, cursorinfo, altbuf, altbuf-resize, titlea-inI-outO, titlew,
 * wca-inI-outO, wcw, width-0|graphemes|wcswidth|console, scroll-V-da61|da6128[-ic] (V: basic fill clipl
 * clipr clipt clipb clip2 overlap noop; -ic: PSEUDOCONSOLE_INHERIT_CURSOR, the start-up CPR answered). One item
 * per session. */
int probe_legacy(const char *arm)
{
    arm_t a;
    sess_opts o;
    char mode[160], item[32] = "", v[16] = "", da[16] = "";
    int in = 0, oc = 0, scroll = strncmp(arm, "scroll-", 7) == 0, width = strncmp(arm, "width-", 6) == 0;

    opts120(&o);
    if (scroll) {
        const char *reply;
        if (sscanf(arm, "scroll-%15[a-z0-9]-%15[a-z0-9]", v, da) != 2)
            return unsupported("bad arm");
        if (strcmp(arm + strlen(arm) - 3, "-ic") == 0)
            o.flags = FLAG_INHERIT_CURSOR;
        else if (strlen(arm) != 7 + strlen(v) + 1 + strlen(da))
            return unsupported("bad arm");
        reply = strcmp(da, "da6128") == 0 ? "\x1b[?61;4;28c" : "\x1b[?61;4c";
        snprintf(o.start.da1_reply, sizeof o.start.da1_reply, "%s", reply);
        snprintf(o.app.da1_reply, sizeof o.app.da1_reply, "%s", reply);
        snprintf(mode, sizeof mode, "legacy item=scroll-%s", v);
    } else if (width) {
        const char *f = arm + 6;
        o.flags = strcmp(f, "graphemes") == 0 ? 0x08 : strcmp(f, "wcswidth") == 0 ? 0x10 : strcmp(f, "console") == 0 ? 0x18 : 0;
        snprintf(mode, sizeof mode, "legacy item=width");
    } else if (sscanf(arm, "%31[a-z]-in%d-out%d", item, &in, &oc) == 3) {
        snprintf(mode, sizeof mode, "legacy item=%s incp=%d outcp=%d", item, in, oc);
    } else {
        snprintf(mode, sizeof mode, "legacy item=%s", arm);
    }
    rec_begin("legacy-arm");
    rec_str("mode", mode);
    rec_hex("flags", o.flags);
    rec_end();
    if (!arm_start(&a, &o, mode, 1, FALSE)) {
        int st = width && o.flags && FAILED(a.s.create_hr) ? ST_UNSUPPORTED : ST_SETUP_FAILED;
        arm_finish(&a);
        if (st == ST_UNSUPPORTED)
            return unsupported("creation flags refused");
        return st;
    }
    if (scroll || strcmp(arm, "altbuf-resize") == 0) {
        LONG64 t;
        if (!arm_wait_ready(&a, 15000)) {
            arm_finish(&a);
            return ST_SETUP_FAILED;
        }
        sess_set_phase(&a.s, 1);
        if (scroll) {
            t = ticks();
            sess_write(&a.s, "ZQ7", 3, "token", 1);
            rec_op("token", 1, S_OK, t, ticks(), "ZQ7 after the DA1 reply, same pipe");
        } else {
            LONG64 t1;
            HRESULT hr = sess_resize(&a.s, 100, 40, &t, &t1);
            rec_op("resize", g_api.resize != NULL, hr, t, t1, "100x40 with the alternate buffer active");
            Sleep(500);
            SetEvent(a.ev.go);
        }
    }
    arm_wait_child(&a, 15000, 500, "child-run");
    Sleep(300);
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}

/* ---------- resize ---------- */

static LONG64 ring_top(ring_host *rh) { return InterlockedCompareExchange64(&rh->r->reserve, 0, 0); }

static int challenge(arm_t *a, int k)
{
    char m[32];
    LONG64 t0 = ticks(), t = 0, end = t0 + 5 * g_qpf.QuadPart;
    int found;

    snprintf(m, sizeof m, "CHALLENGE-%d", k);
    SetEvent(a->ev.challenge);
    while (!(found = sess_output_has(&a->s, m, NULL, &t)) && ticks() < end)
        Sleep(5);
    rec_begin("challenge");
    rec_int("k", k);
    rec_int("t0", t0);
    rec_bool("in_output", found);
    if (found)
        rec_int("t", t);
    rec_end();
    return found;
}

static void snapshot(arm_t *a, int k)
{
    char p[32];
    LONG64 t0 = ticks(), idx;

    snprintf(p, sizeof p, "snap-end s=%d ", k);
    SetEvent(a->ev.snapshot);
    idx = ring_wait(&a->rh, p, 1, 5000);
    rec_begin("snapshot");
    rec_int("k", k);
    rec_int("t0", t0);
    rec_bool("seen", idx != 0);
    rec_end();
}

static void resize_rec(const char *label, int cols, int rows, HRESULT hr, LONG64 t0, LONG64 t1)
{
    rec_begin("resize");
    rec_str("label", label);
    rec_int("cols", cols);
    rec_int("rows", rows);
    rec_hex("hresult", (unsigned long)hr);
    rec_int("t0", t0);
    rec_int("t1", t1);
    rec_end();
}

/* Arms: paced, storm, reflow-main-wrap, reflow-main-nowrap, reflow-alt-wrap, reflow-wide-wrap. */
int probe_resize(const char *arm)
{
    static const int sizes[4][2] = {{100, 40}, {120, 50}, {80, 24}, {132, 43}};
    arm_t a;
    sess_opts o;
    char mode[96], kind[16] = "", wrap[16] = "";
    int i;
    LONG64 t0, t1;
    HRESULT hr;

    if (!g_api.resize)
        return unsupported("no resize function");
    opts120(&o);
    if (strcmp(arm, "paced") == 0)
        snprintf(mode, sizeof mode, "watch kind=events setup=lines");
    else if (strcmp(arm, "storm") == 0)
        snprintf(mode, sizeof mode, "watch kind=poll setup=lines");
    else if (sscanf(arm, "reflow-%15[a-z]-%15s", kind, wrap) == 2)
        snprintf(mode, sizeof mode, "reflow kind=%s wrap=%d", kind, strcmp(wrap, "wrap") == 0);
    else
        return unsupported("bad arm");
    if (!arm_start(&a, &o, mode, 1, FALSE)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    if (!arm_wait_ready(&a, 15000)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    sess_set_phase(&a.s, 1);
    Sleep(300);
    if (strcmp(arm, "paced") == 0) {
        for (i = 0; i < 20; i++) {
            int c = sizes[i % 4][0], r = sizes[i % 4][1];
            char p[48];
            LONG64 from = ring_top(&a.rh) + 1, idx, t_ack;
            snprintf(p, sizeof p, "event winsize %dx", c); /* the width: the buffer's height may differ */
            hr = sess_resize(&a.s, c, r, &t0, &t1);
            idx = ring_wait(&a.rh, p, from, 2000);
            t_ack = ticks();
            rec_begin("resize-step");
            rec_int("i", i);
            rec_int("cols", c);
            rec_int("rows", r);
            rec_hex("hresult", (unsigned long)hr);
            rec_int("t0", t0);
            rec_int("t1", t1);
            rec_bool("ack_seen", idx != 0);
            rec_int("t_ack", idx ? t_ack : 0);
            rec_end();
        }
        challenge(&a, 1);
    } else if (strcmp(arm, "storm") == 0) {
        sbuf b;
        LONG64 tmax = 0, ts0 = ticks(), stable_since = 0, last_idx = 0, end;
        int fails = 0, stable = 0;
        char line[RING_DATA + 1];

        sb_init(&b);
        sb_puts(&b, "[");
        for (i = 0; i < 1000; i++) {
            int c = i % 2 ? 120 : 100, r = i % 2 ? 50 : 40;
            hr = sess_resize(&a.s, c, r, &t0, &t1);
            fails += FAILED(hr);
            if (t1 - t0 > tmax)
                tmax = t1 - t0;
            sb_printf(&b, "%s[%lld,%lld,%lu]", i ? "," : "", (long long)t0, (long long)t1, (unsigned long)hr);
        }
        sb_puts(&b, "]");
        rec_begin("storm");
        rec_int("resizes", 1000);
        rec_int("t_start", ts0);
        rec_int("t_end", ticks());
        rec_int("max_call_ticks", tmax);
        rec_int("failures", fails);
        rec_raw("calls", b.failed ? "null" : b.p);
        rec_end();
        sb_free(&b);
        hr = sess_resize(&a.s, 90, 30, &t0, &t1);
        resize_rec("final", 90, 30, hr, t0, t1);
        /* stable: the child's last buffer state shows 90x30 and nothing newer for 500 ms */
        end = ticks() + 10 * g_qpf.QuadPart;
        while (ticks() < end) {
            LONG64 idx = ring_find_last(&a.rh, "state buffer", line, sizeof line);
            const char *w = strstr(line, "window=");
            int l, tp, rt, bt;
            if (idx && w && sscanf(w, "window=%d,%d,%d,%d", &l, &tp, &rt, &bt) == 4 && rt - l + 1 == 90 &&
                bt - tp + 1 == 30) {
                if (idx != last_idx) {
                    last_idx = idx;
                    stable_since = ticks();
                } else if (ticks() - stable_since >= g_qpf.QuadPart / 2) {
                    stable = 1;
                    break;
                }
            } else {
                last_idx = 0;
            }
            Sleep(10);
        }
        rec_begin("storm-settle");
        rec_bool("stable", stable);
        rec_int("t_stable_since", stable ? stable_since : 0);
        rec_int("t", ticks());
        rec_end();
        challenge(&a, 1);
        {
            LONG64 from = ring_top(&a.rh) + 1, t_snap = ticks();
            SetEvent(a.ev.snapshot); /* watch mode records the buffer, rows 0-15 and the window */
            rec_begin("snapshot");
            rec_int("k", 0);
            rec_int("t0", t_snap);
            rec_bool("seen", ring_wait(&a.rh, "snapshot window", from, 5000) != 0);
            rec_end();
        }
    } else {
        static const int steps[3][2] = {{60, 50}, {160, 50}, {120, 50}};
        snapshot(&a, 0);
        for (i = 0; i < 3; i++) {
            hr = sess_resize(&a.s, steps[i][0], steps[i][1], &t0, &t1);
            resize_rec("reflow", steps[i][0], steps[i][1], hr, t0, t1);
            Sleep(800);
            snapshot(&a, i + 1);
        }
        if (strcmp(kind, "alt") == 0) {
            SetEvent(a.ev.go);
            Sleep(500);
            snapshot(&a, 4);
        }
    }
    SetEvent(a.ev.stop);
    arm_wait_child(&a, 5000, 300, "child-run");
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}
