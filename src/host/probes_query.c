/* query: requests a child sends to its terminal, and requests the host sends at start-up.
 *
 * Arms:
 *   q-NAME-RESP      the child (VT input and output, ReadFile, a read always pending) writes one
 *                    query after the negotiation checkpoint; the terminal's application-phase
 *                    policy RESP is silent, a or b (two distinct valid replies, see other_reply in
 *                    responder.c; CPR a 5;7 and b 9;11, DA1 a ?61;4c and b ?62;22c). q-none-a writes
 *                    nothing: the baseline. Recorded: what the terminal saw (the action log), what it
 *                    wrote, and every read the child made.
 *   s-DA1-CPR-iN[-dup]  start-up negotiation with the terminal's DA1 and CPR answered (ans),
 *                    answered 700 ms late (late) or never (silent), cursor inheritance off (i0) or on
 *                    (i1), each answer sent once or twice (dup). The child only reads.
 *   st-CASE          stale cursor reports: resize-silent-late, resize-silent-f3,
 *                    resize-answered-late, noresize-late, noresize-f3 (a resize with CPR unanswered or
 *                    answered, then 3 s later a CPR ESC[3;4R or a Shift+F3 ESC[1;2R typed); and
 *                    two-outstanding, two-successive (two CPRs from the child, back to back or the
 *                    second after the first's reply, answered 5;7 then 7;7).
 *   sh-HOW           follow-up: CPR never answered with the cursor inherited, Close after 3 s, then
 *                    answer (a late CPR written to the input pipe), kill (the child terminated), ineof
 *                    (the input pipe closed), outeof (the output pipe's read end closed) or wait;
 *                    whether and when the host exits.
 * Outcomes (local, forwarded, transformed, doubled, intercepted, absent) are derived in analysis. */
#include "common.h"

static const struct {
    const char *name, *bytes;
} queries[] = {
    {"none", ""},
    {"cpr", "\x1b[6n"},
    {"da1", "\x1b[c"},
    {"da2", "\x1b[>c"},
    {"da3", "\x1b[=c"},
    {"dsr5", "\x1b[5n"},
    {"decrqm25", "\x1b[?25$p"},
    {"decrqm2004", "\x1b[?2004$p"},
    {"decrqm4", "\x1b[4$p"},
    {"xtversion", "\x1b[>q"},
    {"osc10", "\x1b]10;?\x1b\\"},
    {"osc11", "\x1b]11;?\x1b\\"},
    {"osc11bel", "\x1b]11;?\x07"},
    {"kitty", "\x1b[?u"},
    {"decrqss", "\x1bP$qm\x1b\\"},
    {"xtgettcap", "\x1bP+q544e\x1b\\"},
    /* task 6 */
    {"decxcpr", "\x1b[?6n"},
    {"winops14", "\x1b[14t"},
    {"winops16", "\x1b[16t"},
    {"winops18", "\x1b[18t"},
    {"winops19", "\x1b[19t"},
    {"decrqpsr1", "\x1b[1$w"},
    {"decrqpsr2", "\x1b[2$w"},
    {"decrqm1", "\x1b[?1$p"},
    {"decrqm7", "\x1b[?7$p"},
    {"decrqm67", "\x1b[?67$p"},
    {"decrqm1000", "\x1b[?1000$p"},
    {"decrqm1004", "\x1b[?1004$p"},
    {"decrqm1006", "\x1b[?1006$p"},
    {"decrqm1049", "\x1b[?1049$p"},
    {"decrqm2026", "\x1b[?2026$p"},
    {"decrqm2027", "\x1b[?2027$p"},
    {"decrqm9001", "\x1b[?9001$p"},
    {"setdecrqm1", "\x1b[?1h\x1b[?1$p"},
    {"setdecrqm1004", "\x1b[?1004h\x1b[?1004$p"},
    {"setdecrqm2004", "\x1b[?2004h\x1b[?2004$p"},
    {"setdecrqm2026", "\x1b[?2026h\x1b[?2026$p"},
    {"setdecrqm9001", "\x1b[?9001h\x1b[?9001$p"},
    {"rstdecrqm7", "\x1b[?7l\x1b[?7$p"},
    {"setdecrqm67", "\x1b[?67h\x1b[?67$p"},
    {"setdecrqm1000", "\x1b[?1000h\x1b[?1000$p"},
    {"setdecrqm1006", "\x1b[?1006h\x1b[?1006$p"},
    {"setdecrqm1049", "\x1b[?1049h\x1b[?1049$p"},
    {"decrqssr", "\x1bP$qr\x1b\\"},
    {"decrqsscur", "\x1bP$q q\x1b\\"},
    {"decrqssdecsca", "\x1bP$q\"q\x1b\\"},
    {"decrqsss", "\x1bP$qs\x1b\\"},
    {"osc4", "\x1b]4;1;?\x1b\\"},
    {"osc12", "\x1b]12;?\x1b\\"},
    {"dsr996", "\x1b[?996n"},
    {"xtgettcapco", "\x1bP+q436f\x1b\\"},
    {"xtgettcaprgb", "\x1bP+q524742\x1b\\"},
    {"da1x3", "\x1b[c\x1b[c\x1b[c"},
};
#define NQUERIES ((int)(sizeof queries / sizeof queries[0]))

static int unsupported(const char *why)
{
    rec_begin("unsupported");
    rec_str("why", why);
    rec_end();
    return ST_UNSUPPORTED;
}

static void hexs(char *out, const char *b, size_t n)
{
    static const char d[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        out[2 * i] = d[(unsigned char)b[i] >> 4];
        out[2 * i + 1] = d[(unsigned char)b[i] & 15];
    }
    out[2 * n] = 0;
}

/* Waits for the child's reads after cursor (a ring index): the first within first_ms, then until
 * quiet_ms pass without one. Returns the ring index after the last read seen (or cursor). */
static LONG64 settle(arm_t *a, LONG64 cursor, DWORD first_ms, DWORD quiet_ms, int *nreads)
{
    LONG64 idx = ring_wait(&a->rh, "rd ", cursor, first_ms), last = 0;
    int n = 0;

    while (idx) {
        n++;
        last = idx;
        idx = ring_wait(&a->rh, "rd ", last + 1, quiet_ms);
    }
    if (nreads)
        *nreads += n;
    return last ? last + 1 : cursor;
}

static void app_policy(phase_policy *p, const char *resp)
{
    int v = strcmp(resp, "a") == 0 ? 1 : strcmp(resp, "b") == 0 ? 2 : 0;

    p->other = v;
    p->cpr = v ? CPR_FIXED : CPR_SILENT;
    p->cpr_row = v == 1 ? 5 : 9;
    p->cpr_col = v == 1 ? 7 : 11;
    p->da1 = v ? DA1_ANSWER : DA1_SILENT;
    snprintf(p->da1_reply, sizeof p->da1_reply, "%s", v == 1 ? "\x1b[?61;4c" : "\x1b[?62;22c");
}

/* Snapshot: the child records its cursor, writes its query (if any) and records the cursor again. */
static LONG64 child_query(arm_t *a, LONG64 from)
{
    SetEvent(a->ev.snapshot);
    return ring_wait(&a->rh, "cursor after", from, 3000);
}

static int arm_q(const char *name, const char *resp)
{
    char args[700], hx[520];
    int qi, nreads = 0;
    arm_t a;
    sess_opts o;
    LONG64 cur, t_q;

    for (qi = 0; qi < NQUERIES && strcmp(queries[qi].name, name) != 0; qi++)
        ;
    if (qi == NQUERIES || (strcmp(resp, "silent") && strcmp(resp, "a") && strcmp(resp, "b")))
        return unsupported("bad arm");
    hexs(hx, queries[qi].bytes, strlen(queries[qi].bytes));
    snprintf(args, sizeof args, "read api=readfile mode=vt regime=pend vtout=1 qhex=%s", hx);
    sess_default_opts(&o);
    app_policy(&o.app, resp);
    if (!arm_start(&a, &o, args, 1, FALSE) || !arm_wait_ready(&a, 15000)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    /* the negotiation checkpoint: READY seen, then the output quiet for 300 ms */
    cur = settle(&a, 1, 300, 300, &nreads);
    Sleep(300);
    sess_set_phase(&a.s, 1);
    rec_begin("query-arm");
    rec_str("query", name);
    rec_str("resp", resp);
    rec_bytes("bytes", (const unsigned char *)queries[qi].bytes, strlen(queries[qi].bytes));
    rec_int("reads_before", nreads);
    rec_int("t_phase", ticks());
    rec_end();
    t_q = ticks();
    child_query(&a, cur);
    nreads = 0;
    cur = settle(&a, cur, 2000, 500, &nreads);
    Sleep(1000); /* delayed or duplicate replies */
    cur = settle(&a, cur, 1, 300, &nreads);
    rec_begin("query-end");
    rec_int("t_query", t_q);
    rec_int("reads", nreads);
    rec_end();
    SetEvent(a.ev.stop);
    arm_wait_child(&a, 5000, 300, "child-run");
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}

static int start_policy(phase_policy *p, const char *da1, const char *cpr)
{
    if (strcmp(da1, "ans") == 0)
        p->da1 = DA1_ANSWER;
    else if (strcmp(da1, "late") == 0)
        p->da1 = DA1_HOLD;
    else if (strcmp(da1, "silent") == 0)
        p->da1 = DA1_SILENT;
    else
        return 0;
    p->cpr_row = 4;
    p->cpr_col = 6;
    if (strcmp(cpr, "ans") == 0)
        p->cpr = CPR_FIXED;
    else if (strcmp(cpr, "late") == 0)
        p->cpr = CPR_HOLD;
    else if (strcmp(cpr, "silent") == 0)
        p->cpr = CPR_SILENT;
    else
        return 0;
    return 1;
}

static int arm_s(const char *arm)
{
    char da1[12] = "", cpr[12] = "", dup[8] = "";
    int inherit = 0, nreads = 0, late, held = 0;
    arm_t a;
    sess_opts o;
    LONG64 t_open, ready;

    if (sscanf(arm, "s-%11[a-z]-%11[a-z]-i%d-%7s", da1, cpr, &inherit, dup) < 3)
        return unsupported("bad arm");
    sess_default_opts(&o);
    if (!start_policy(&o.start, da1, cpr))
        return unsupported("bad arm");
    o.start.twice = strcmp(dup, "dup") == 0;
    o.flags = inherit ? 1 /* PSEUDOCONSOLE_INHERIT_CURSOR */ : 0;
    late = o.start.da1 == DA1_HOLD || o.start.cpr == CPR_HOLD;
    t_open = ticks();
    if (!arm_start(&a, &o, "read api=readfile mode=vt regime=pend vtout=1", 1, FALSE)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    if (late) {
        LONG64 end = ticks() + 3 * g_qpf.QuadPart;
        while (ticks() < end) {
            EnterCriticalSection(&a.s.lock);
            held = a.s.resp.held_da1 + a.s.resp.held_cpr;
            LeaveCriticalSection(&a.s.lock);
            if (held)
                break;
            Sleep(1);
        }
        Sleep(700);
        rec_begin("release");
        rec_int("held", held);
        rec_int("t", ticks());
        rec_end();
        sess_release_held(&a.s);
    }
    ready = arm_wait_ready(&a, 15000);
    rec_begin("startup-arm");
    rec_str("da1", da1);
    rec_str("cpr", cpr);
    rec_int("inherit", inherit);
    rec_bool("dup", o.start.twice);
    rec_int("t_open", t_open);
    rec_bool("child_ready", ready != 0);
    rec_end();
    if (ready) {
        LONG64 cur = settle(&a, 1, 1000, 500, &nreads);
        child_query(&a, cur); /* the child's cursor, no query */
        Sleep(1000);
        settle(&a, cur, 1, 300, &nreads);
    }
    rec_begin("startup-end");
    rec_int("reads", nreads);
    rec_end();
    SetEvent(a.ev.stop);
    arm_wait_child(&a, 5000, 300, "child-run");
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}

/* Follow-up: the start-up CPR never answered with the cursor inherited (the inbox host then waits for
 * it); Close after 3 s; then HOW: answer (ESC[1;1R written to the input pipe), kill (the child
 * terminated) or wait (nothing); the host's exit watched for 10 s (60 s for wait). */
static int arm_sh(const char *how)
{
    arm_t a;
    sess_opts o;
    int ready, st;
    LONG64 t_act;
    DWORD code = 0, wr = 0;
    BOOL wok = FALSE;

    if (strcmp(how, "answer") != 0 && strcmp(how, "kill") != 0 && strcmp(how, "wait") != 0 &&
        strcmp(how, "ineof") != 0 && strcmp(how, "outeof") != 0)
        return unsupported("bad arm");
    sess_default_opts(&o);
    if (!start_policy(&o.start, "ans", "silent"))
        return unsupported("bad arm");
    o.flags = 1; /* PSEUDOCONSOLE_INHERIT_CURSOR */
    if (!arm_start(&a, &o, "read api=readfile mode=vt regime=pend vtout=1", 1, FALSE)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    ready = arm_wait_ready(&a, 3000) != 0;
    rec_begin("hold-arm");
    rec_str("how", how);
    rec_bool("child_ready", ready);
    rec_int("t", ticks());
    rec_end();
    sess_close(&a.s, 5000);
    arm_wait3(&a, a.s.t_close_start, 2000, 0, "after-close");
    t_act = ticks();
    if (strcmp(how, "answer") == 0)
        wok = WriteFile(a.s.in_w, "\x1b[1;1R", 6, &wr, NULL);
    else if (strcmp(how, "kill") == 0 && a.s.spawned)
        wok = TerminateProcess(a.s.pi.hProcess, 99);
    else if (strcmp(how, "ineof") == 0) {
        sess_close_input(&a.s, 1);
        wok = TRUE;
    } else if (strcmp(how, "outeof") == 0)
        wok = sess_pause_reader(&a.s, 2000) && sess_break_output(&a.s);
    st = proc_state(&a.s.host, strcmp(how, "wait") == 0 ? 60000 : 10000, &code);
    rec_begin("hold-end");
    rec_str("how", how);
    rec_int("t_action", t_act);
    rec_bool("action_ok", wok);
    rec_int("t", ticks());
    rec_str("host_after", ps_name(st));
    if (st == PS_EXITED)
        rec_hex("host_exit_code", code);
    rec_proc("child", &a.s.child, 0);
    rec_end();
    return arm_finish(&a);
}

static int arm_st(const char *c)
{
    int resize = strncmp(c, "resize-", 7) == 0, two = strncmp(c, "two-", 4) == 0, nreads = 0;
    int answered = strstr(c, "-answered-") != NULL, f3 = strstr(c, "-f3") != NULL;
    const char *qhex = two ? (strcmp(c, "two-outstanding") == 0 ? "1b5b366e1b5b366e" : "1b5b366e") : "";
    char args[200];
    arm_t a;
    sess_opts o;
    LONG64 cur, t0 = 0, t1 = 0;
    HRESULT hr = 0;

    if (!resize && !two && strncmp(c, "noresize-", 9) != 0)
        return unsupported("bad arm");
    snprintf(args, sizeof args, "read api=readfile mode=vt regime=pend vtout=1%s%s", *qhex ? " qhex=" : "", qhex);
    sess_default_opts(&o);
    o.app.cpr = answered || two ? CPR_FIXED : CPR_SILENT;
    o.app.cpr_row = 5;
    o.app.cpr_col = 7;
    o.app.cpr_step = two ? 2 : 0;
    if (!arm_start(&a, &o, args, 1, FALSE) || !arm_wait_ready(&a, 15000)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    cur = settle(&a, 1, 300, 300, NULL);
    Sleep(300);
    sess_set_phase(&a.s, 1);
    child_query(&a, cur); /* cursor before anything; for two-*, the first query */
    if (two) {
        cur = settle(&a, cur, 2000, 500, &nreads);
        if (strcmp(c, "two-successive") == 0) {
            child_query(&a, cur);
            cur = settle(&a, cur, 2000, 500, &nreads);
        }
    } else {
        if (resize)
            hr = sess_resize(&a.s, 100, 30, &t0, &t1);
        rec_begin("st-resize");
        rec_bool("done", resize);
        rec_hex("hr", (unsigned long)hr);
        rec_int("t0", t0);
        rec_int("t1", t1);
        rec_end();
        cur = settle(&a, cur, 3000, 500, &nreads); /* anything the host sends the child after the resize */
        Sleep(3000);
        sess_write(&a.s, f3 ? "\x1b[1;2R" : "\x1b[3;4R", 6, f3 ? "f3" : "late-cpr", 1);
        cur = settle(&a, cur, 2000, 500, &nreads);
        child_query(&a, cur); /* cursor after */
    }
    Sleep(1000);
    settle(&a, cur, 1, 300, &nreads);
    rec_begin("st-end");
    rec_str("case", c);
    rec_int("reads", nreads);
    rec_end();
    SetEvent(a.ev.stop);
    arm_wait_child(&a, 5000, 300, "child-run");
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}

int probe_query(const char *arm)
{
    char name[24] = "", resp[12] = "";

    if (strncmp(arm, "q-", 2) == 0) {
        const char *dash = strrchr(arm, '-');
        if (dash == arm + 1 || (size_t)(dash - arm - 2) >= sizeof name)
            return unsupported("bad arm");
        memcpy(name, arm + 2, (size_t)(dash - arm - 2));
        name[dash - arm - 2] = 0;
        snprintf(resp, sizeof resp, "%s", dash + 1);
        return arm_q(name, resp);
    }
    if (strncmp(arm, "s-", 2) == 0)
        return arm_s(arm);
    if (strncmp(arm, "st-", 3) == 0)
        return arm_st(arm + 3);
    if (strncmp(arm, "sh-", 3) == 0)
        return arm_sh(arm + 3);
    return unsupported("bad arm");
}
