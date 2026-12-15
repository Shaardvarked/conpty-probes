/* order: input from the pipe and from a helper's WriteConsoleInputW, alone and together.
 *
 * Arms: API.MODE-CASE (the child's read as in the input probe, always pending):
 *   pipe               20 keys A..T through the input pipe, each write completed before the next
 *   pipe-idle          the same with a helper attached and idle
 *   inject             20 keys a..t injected by the helper, each acknowledged before the next
 *   both-ack           alternating: a pipe key (write completed), then an injected key
 *                      (acknowledged), 20 of each
 *   both-unfenced      20 pipe keys queued and 20 injected keys in one burst, started together
 *   pipe-after-detach  one injected key, the helper detaches, then 20 pipe keys
 *   inject-mfp         the helper injects a mouse press, release and move, focus in and out, then x
 *   inject-keys        the helper injects key records of many kinds (conchild's inj_kinds), one
 *                      WriteConsoleInputW call an item, waiting after each until the child's reads stop;
 *                      the last items are runs of 16, 1,000 and 5,000 keys, each run one call
 *                      With mode cooked, every item is one line: the letter q, the item, then Enter (so an
 *                      item that edits the line shows as an edit); the two long runs are left out.
 *   inject-modes       the helper sets the console's input mode to each value of mode_plan in turn; after
 *                      each (and once before the first) the length of the output before the change and
 *                      400 ms after it is recorded (mode-step) and an SGR mouse press and release are
 *                      written to the input pipe
 *   child-modes        the same steps with no helper: the child sets each mode itself; then the child
 *                      exits and the output's length is recorded again (what the host writes at its exit)
 *   child-mouse-exit   the child sets mode 0x90 alone and exits with it in force
 *   child-mouse-kill   the same, and the child is ended with TerminateProcess
 * The helper starts without a console, attaches, records the console's process list and opens a
 * fresh CONIN$ before anything is sent. Per-source order, cross-source order and overtaking are
 * derived from the sends (order-send) and the child's reads. */
#include "common.h"

static int unsupported(const char *why)
{
    rec_begin("unsupported");
    rec_str("why", why);
    rec_end();
    return ST_UNSUPPORTED;
}

static void rec_send(const char *src, int i, const char *item, LONG64 t0, LONG64 t1, int acked)
{
    rec_begin("order-send");
    rec_str("src", src);
    rec_int("i", i);
    rec_str("item", item);
    rec_int("t0", t0);
    rec_int("t1", t1);
    rec_bool("acked", acked);
    rec_end();
}

static void pipe_key(arm_t *a, int i, int wait)
{
    char c[2] = {(char)('A' + i - 1), 0};
    LONG64 t0 = ticks();
    sess_write(&a->s, c, 1, "order", wait);
    rec_send("pipe", i, c, t0, ticks(), wait);
}

static int inject_next_within(arm_t *a, child_events *h, int i, const char *item, DWORD timeout_ms)
{
    char pre[32];
    LONG64 t0 = ticks(), idx;

    snprintf(pre, sizeof pre, "H inj i=%d ", i);
    SetEvent(h->go);
    idx = ring_wait(&a->rh, pre, 1, timeout_ms);
    rec_send("inject", i, item, t0, ticks(), idx != 0);
    return idx != 0;
}

static int inject_next(arm_t *a, child_events *h, int i, const char *item)
{
    return inject_next_within(a, h, i, item, 3000);
}

static LONG64 settle(arm_t *a, DWORD first_ms, DWORD quiet_ms)
{
    LONG64 idx = ring_wait(&a->rh, "rd ", 1, first_ms), last = 0;
    while (idx) {
        last = idx;
        idx = ring_wait(&a->rh, "rd ", last + 1, quiet_ms);
    }
    return last;
}

/* The records injected by inject-keys, in order. A plain key follows each record that may become a control
 * event, so that what it left is read. */
static const char *const key_plan[] = {
    "a",        "k-down",   "k-up",          "k-shift", "k-ctrl",  "k-alt",        "k-shift-a", "k-alt-x",
    "k-ctrl-d", "k-up-arrow", "k-ctrl-up",   "k-home",  "k-delete", "k-f1",        "k-f13",     "k-enter",
    "k-tab",    "k-bs",     "k-esc",         "k-rep3",  "k-dd-u",  "c-a",          "c-a-down",  "c-a-up",
    "c-up-seq", "c-up-seq-down", "c-euro",   "c-emoji", "c-emoji-down", "c-sgr",   "c-esc",     "x",
    "c-ctrl-c", "y",        "k-ctrl-c",      "z",        "r-16",    "r-1000",       "r-5000",
};
#define NKEYPLAN ((int)(sizeof key_plan / sizeof key_plan[0]))

/* The input modes the helper sets in inject-modes, in order (m-HEX: the value SetConsoleMode is given). 0x10 is
 * the mouse bit, 0x40 Quick Edit, 0x80 the extended flags, 0x200 VT input; 0x1f7 is the default mode. 0x10
 * comes twice: after the default mode, and after modes that turned Quick Edit off. */
static const char *const mode_plan[] = {
    "m-1f7", "m-10", "m-90", "m-80", "m-98", "m-d0", "m-290", "m-200", "m-10", "m-1f7",
};
#define NMODEPLAN ((int)(sizeof mode_plan / sizeof mode_plan[0]))

/* Waits until no read has been recorded for quiet_ms (the first within first_ms), from ring index *cursor on. */
static void settle_from(arm_t *a, LONG64 *cursor, DWORD first_ms, DWORD quiet_ms)
{
    LONG64 idx = ring_wait(&a->rh, "rd ", *cursor, first_ms);
    while (idx) {
        *cursor = idx + 1;
        idx = ring_wait(&a->rh, "rd ", *cursor, quiet_ms);
    }
}

static size_t out_len(arm_t *a)
{
    size_t n;
    EnterCriticalSection(&a->s.lock);
    n = a->s.len;
    LeaveCriticalSection(&a->s.lock);
    return n;
}

static void rec_mode_step(arm_t *a, int i, const char *item, size_t before)
{
    rec_begin("mode-step");
    rec_int("i", i);
    rec_str("item", item);
    rec_int("out_len_before", (long long)before);
    rec_int("out_len", (long long)out_len(a));
    rec_int("t", ticks());
    rec_end();
}

/* One step of inject-modes or child-modes, once the mode has been set (step 0: nothing was set): waits 400 ms,
 * records the output's length before the change and now, then writes an SGR press and release to the input
 * pipe and waits for the child's reads to stop. */
static void mode_step(arm_t *a, LONG64 *cursor, int i, const char *item, size_t before)
{
    static const char sgr[] = "\x1b[<0;10;5M\x1b[<0;10;5m";
    LONG64 t0;

    Sleep(400);
    rec_mode_step(a, i, item, before);
    t0 = ticks();
    sess_write(&a->s, sgr, sizeof sgr - 1, "order", 1);
    rec_send("pipe", i, "sgr-press-release", t0, ticks(), 1);
    settle_from(a, cursor, 400, 200);
}

int probe_order(const char *arm)
{
    static const char *const mouse_exit_plan[] = {"m-90"};
    char api[8] = "", mode[12] = "", cs[24] = "", args[400], plan[1400] = "";
    const char *apin, *seq[128];
    const char *const *child_plan = NULL;
    arm_t a;
    sess_opts o;
    child_events h;
    int helper, burst = 0, i, hev_ok = 0, nseq = 0, nchild = 0, stopped = 0;
    PROCESS_INFORMATION hp;
    LONG64 attached = 0;

    memset(&hp, 0, sizeof hp);
    if (sscanf(arm, "%7[a-z].%11[a-z]-%23s", api, mode, cs) != 3)
        return unsupported("bad arm");
    apin = strcmp(api, "rf") == 0 ? "readfile" : strcmp(api, "rc") == 0 ? "readconsole" : "readinput";
    if (strcmp(cs, "child-modes") == 0) {
        child_plan = mode_plan;
        nchild = NMODEPLAN;
    } else if (strcmp(cs, "child-mouse-exit") == 0 || strcmp(cs, "child-mouse-kill") == 0) {
        child_plan = mouse_exit_plan;
        nchild = 1;
    }
    helper = strcmp(cs, "pipe") != 0 && !child_plan;
    if (strcmp(cs, "inject") == 0 || strcmp(cs, "both-ack") == 0 || strcmp(cs, "both-unfenced") == 0) {
        for (i = 0; i < 20; i++)
            snprintf(plan + strlen(plan), sizeof plan - strlen(plan), "%s%c", i ? "," : "", 'a' + i);
        burst = strcmp(cs, "both-unfenced") == 0;
    } else if (strcmp(cs, "pipe-after-detach") == 0) {
        snprintf(plan, sizeof plan, "z");
    } else if (strcmp(cs, "inject-mfp") == 0) {
        snprintf(plan, sizeof plan, "M1,M0,MV,F1,F0,x");
    } else if (strcmp(cs, "inject-keys") == 0) {
        /* a line reader gets nothing until Enter: each item is the line "q", the item, Enter (the q shows whether
         * the item edited the line, cleared it or did nothing), and the long runs are left out */
        int cooked = strcmp(mode, "cooked") == 0;
        for (i = 0; i < NKEYPLAN; i++) {
            if (cooked && (strcmp(key_plan[i], "r-1000") == 0 || strcmp(key_plan[i], "r-5000") == 0))
                continue;
            if (cooked)
                seq[nseq++] = "q";
            seq[nseq++] = key_plan[i];
            if (cooked && strcmp(key_plan[i], "k-enter") != 0)
                seq[nseq++] = "k-enter";
        }
        for (i = 0; i < nseq; i++)
            snprintf(plan + strlen(plan), sizeof plan - strlen(plan), "%s%s", i ? "," : "", seq[i]);
    } else if (strcmp(cs, "inject-modes") == 0) {
        for (i = 0; i < NMODEPLAN; i++)
            snprintf(plan + strlen(plan), sizeof plan - strlen(plan), "%s%s", i ? "," : "", mode_plan[i]);
    } else if (strcmp(cs, "pipe-idle") != 0 && strcmp(cs, "pipe") != 0 && !child_plan) {
        return unsupported("bad arm");
    }
    snprintf(args, sizeof args, "read api=%s mode=%s regime=pend", apin, mode);
    if (strcmp(cs, "inject-keys") == 0) /* the runs: larger reads, a small detail budget, thinned read records */
        snprintf(args + strlen(args), sizeof args - strlen(args), " cap=256 detail=600 quiet=3000");
    if (child_plan) {
        snprintf(args + strlen(args), sizeof args - strlen(args), " modes=");
        for (i = 0; i < nchild; i++)
            snprintf(args + strlen(args), sizeof args - strlen(args), "%s%s", i ? "," : "", child_plan[i] + 2);
    }
    sess_default_opts(&o);
    if (!arm_start(&a, &o, args, 1, FALSE) || !arm_wait_ready(&a, 10000)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    sess_set_phase(&a.s, 1);
    Sleep(100);
    rec_begin("order-arm");
    rec_str("api", apin);
    rec_str("mode", mode);
    rec_str("case", cs);
    rec_end();
    if (helper) {
        WCHAR cmd[2300], wa[2000];
        char a8[2000];
        STARTUPINFOW si;
        BOOL ok;

        hev_ok = events_create(&h);
        snprintf(a8, sizeof a8, "inject pid=%lu plan=%s burst=%d ring=%s ev=%s", (unsigned long)a.s.pi.dwProcessId,
                 *plan ? plan : "-", burst, a.rh.name, h.base);
        MultiByteToWideChar(CP_UTF8, 0, a8, -1, wa, 2000);
        swprintf(cmd, 2300, L"\"%ls\" %ls", g_child_exe, wa);
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        ok = hev_ok && CreateProcessW(NULL, cmd, NULL, NULL, FALSE, DETACHED_PROCESS, NULL, NULL, &si, &hp);
        rec_begin("helper");
        rec_bool("spawned", ok);
        rec_int("err", ok ? 0 : GetLastError());
        rec_end();
        if (ok) {
            CloseHandle(hp.hThread);
            hp.hThread = NULL;
            ring_wait(&a.rh, "H start", 1, 5000);
            SetEvent(h.go);
            attached = ring_wait(&a.rh, "H attached ok=1", 1, 5000);
        }
        rec_begin("helper-attach");
        rec_bool("attached", attached != 0);
        rec_int("t", ticks());
        rec_end();
        if (!attached) {
            rec_begin("unsupported");
            rec_str("why", "helper could not attach");
            rec_end();
        }
    }
    if (strcmp(cs, "pipe") == 0 || strcmp(cs, "pipe-idle") == 0) {
        for (i = 1; i <= 20; i++) {
            pipe_key(&a, i, 1);
            Sleep(20);
        }
    } else if (attached && strcmp(cs, "inject") == 0) {
        for (i = 1; i <= 20; i++) {
            char it[2] = {(char)('a' + i - 1), 0};
            inject_next(&a, &h, i, it);
            Sleep(20);
        }
    } else if (attached && strcmp(cs, "both-ack") == 0) {
        for (i = 1; i <= 20; i++) {
            char it[2] = {(char)('a' + i - 1), 0};
            pipe_key(&a, i, 1);
            inject_next(&a, &h, i, it);
            Sleep(20);
        }
    } else if (attached && strcmp(cs, "both-unfenced") == 0) {
        LONG64 t0 = ticks();
        SetEvent(h.go); /* the helper injects all 20 back to back */
        for (i = 1; i <= 20; i++)
            pipe_key(&a, i, 0);
        rec_send("inject-burst", 0, "a-t", t0, ticks(), ring_wait(&a.rh, "H inj i=20 ", 1, 5000) != 0);
    } else if (attached && strcmp(cs, "pipe-after-detach") == 0) {
        inject_next(&a, &h, 1, "z");
        Sleep(100);
        SetEvent(h.challenge);
        rec_begin("helper-detach");
        rec_bool("detached", ring_wait(&a.rh, "H detached ok=1", 1, 3000) != 0);
        rec_int("t", ticks());
        rec_end();
        for (i = 1; i <= 20; i++) {
            pipe_key(&a, i, 1);
            Sleep(20);
        }
    } else if (attached && strcmp(cs, "inject-mfp") == 0) {
        static const char *mfp[6] = {"M1", "M0", "MV", "F1", "F0", "x"};
        for (i = 1; i <= 6; i++) {
            inject_next(&a, &h, i, mfp[i - 1]);
            Sleep(50);
        }
    } else if (attached && strcmp(cs, "inject-keys") == 0) {
        LONG64 cursor = 1;
        int cooked = strcmp(mode, "cooked") == 0;
        settle_from(&a, &cursor, 100, 100);
        for (i = 1; i <= nseq; i++) {
            /* a run of thousands of records is one call: give its acknowledgement longer */
            inject_next_within(&a, &h, i, seq[i - 1], seq[i - 1][0] == 'r' && seq[i - 1][1] == '-' ? 10000 : 3000);
            /* a line reader reads at Enter: the parts of a line before it get a short wait only */
            if (cooked && strcmp(seq[i - 1], "k-enter") != 0)
                settle_from(&a, &cursor, 80, 80);
            else
                settle_from(&a, &cursor, 600, 200);
        }
    } else if (attached && strcmp(cs, "inject-modes") == 0) {
        LONG64 cursor = 1;
        settle_from(&a, &cursor, 100, 100);
        for (i = 0; i <= NMODEPLAN; i++) { /* step 0: the child's own mode, before the helper sets any */
            size_t before = out_len(&a);
            if (i)
                inject_next(&a, &h, i, mode_plan[i - 1]);
            mode_step(&a, &cursor, i, i ? mode_plan[i - 1] : "start", before);
        }
    } else if (child_plan) {
        LONG64 cursor = 1;
        size_t before;
        settle_from(&a, &cursor, 100, 100);
        for (i = 0; i <= nchild; i++) { /* step 0: the mode the child started with */
            before = out_len(&a);
            if (i) {
                char pre[24];
                LONG64 t0 = ticks(), idx;
                snprintf(pre, sizeof pre, "cm i=%d ", i);
                SetEvent(a.ev.snapshot);
                idx = ring_wait(&a.rh, pre, 1, 3000);
                rec_send("child-mode", i, child_plan[i - 1], t0, ticks(), idx != 0);
            }
            mode_step(&a, &cursor, i, i ? child_plan[i - 1] : "start", before);
        }
        /* the child exits with its last mode in force; the session stays open until Close */
        before = out_len(&a);
        if (strcmp(cs, "child-mouse-kill") == 0) {
            LONG64 t0 = ticks();
            BOOL k = a.s.child.h && TerminateProcess(a.s.child.h, 77);
            rec_op("terminate-child", 1, k ? S_OK : HRESULT_FROM_WIN32(GetLastError()), t0, ticks(), "");
        } else {
            SetEvent(a.ev.stop);
        }
        arm_wait_child(&a, 5000, 300, "child-run");
        Sleep(700);
        rec_mode_step(&a, nchild + 1, "after-exit", before);
        stopped = 1;
    }
    if (!stopped) {
        settle(&a, 1500, 500);
        Sleep(300);
    }
    rec_begin("order-end");
    rec_int("t", ticks());
    rec_end();
    if (hp.hProcess) {
        SetEvent(h.stop);
        if (WaitForSingleObject(hp.hProcess, 3000) != WAIT_OBJECT_0)
            TerminateProcess(hp.hProcess, 98);
        CloseHandle(hp.hProcess);
    }
    if (hev_ok)
        events_destroy(&h);
    if (!stopped) {
        SetEvent(a.ev.stop);
        arm_wait_child(&a, 5000, 300, "child-run");
    }
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}
