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
 *   inject-modes       the helper sets the console's input mode to each value of mode_plan in turn; after
 *                      each (and once before the first) the length of the output so far is recorded
 *                      (mode-step) and an SGR mouse press and release are written to the input pipe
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

static int inject_next(arm_t *a, child_events *h, int i, const char *item)
{
    char pre[32];
    LONG64 t0 = ticks(), idx;

    snprintf(pre, sizeof pre, "H inj i=%d ", i);
    SetEvent(h->go);
    idx = ring_wait(&a->rh, pre, 1, 3000);
    rec_send("inject", i, item, t0, ticks(), idx != 0);
    return idx != 0;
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

int probe_order(const char *arm)
{
    char api[8] = "", mode[12] = "", cs[24] = "", args[200], plan[700] = "";
    const char *apin;
    arm_t a;
    sess_opts o;
    child_events h;
    int helper, burst = 0, i, hev_ok = 0;
    PROCESS_INFORMATION hp;
    LONG64 attached = 0;

    memset(&hp, 0, sizeof hp);
    if (sscanf(arm, "%7[a-z].%11[a-z]-%23s", api, mode, cs) != 3)
        return unsupported("bad arm");
    apin = strcmp(api, "rf") == 0 ? "readfile" : strcmp(api, "rc") == 0 ? "readconsole" : "readinput";
    helper = strcmp(cs, "pipe") != 0;
    if (strcmp(cs, "inject") == 0 || strcmp(cs, "both-ack") == 0 || strcmp(cs, "both-unfenced") == 0) {
        for (i = 0; i < 20; i++)
            snprintf(plan + strlen(plan), sizeof plan - strlen(plan), "%s%c", i ? "," : "", 'a' + i);
        burst = strcmp(cs, "both-unfenced") == 0;
    } else if (strcmp(cs, "pipe-after-detach") == 0) {
        snprintf(plan, sizeof plan, "z");
    } else if (strcmp(cs, "inject-mfp") == 0) {
        snprintf(plan, sizeof plan, "M1,M0,MV,F1,F0,x");
    } else if (strcmp(cs, "inject-keys") == 0) {
        for (i = 0; i < NKEYPLAN; i++)
            snprintf(plan + strlen(plan), sizeof plan - strlen(plan), "%s%s", i ? "," : "", key_plan[i]);
    } else if (strcmp(cs, "inject-modes") == 0) {
        for (i = 0; i < NMODEPLAN; i++)
            snprintf(plan + strlen(plan), sizeof plan - strlen(plan), "%s%s", i ? "," : "", mode_plan[i]);
    } else if (strcmp(cs, "pipe-idle") != 0 && strcmp(cs, "pipe") != 0) {
        return unsupported("bad arm");
    }
    snprintf(args, sizeof args, "read api=%s mode=%s regime=pend", apin, mode);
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
        WCHAR cmd[1600], wa[1300];
        char a8[1300];
        STARTUPINFOW si;
        BOOL ok;

        hev_ok = events_create(&h);
        snprintf(a8, sizeof a8, "inject pid=%lu plan=%s burst=%d ring=%s ev=%s", (unsigned long)a.s.pi.dwProcessId,
                 *plan ? plan : "-", burst, a.rh.name, h.base);
        MultiByteToWideChar(CP_UTF8, 0, a8, -1, wa, 1300);
        swprintf(cmd, 1600, L"\"%ls\" %ls", g_child_exe, wa);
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
        settle_from(&a, &cursor, 100, 100);
        for (i = 1; i <= NKEYPLAN; i++) {
            inject_next(&a, &h, i, key_plan[i - 1]);
            settle_from(&a, &cursor, 600, 200);
        }
    } else if (attached && strcmp(cs, "inject-modes") == 0) {
        static const char sgr[] = "\x1b[<0;10;5M\x1b[<0;10;5m";
        LONG64 cursor = 1;
        settle_from(&a, &cursor, 100, 100);
        for (i = 0; i <= NMODEPLAN; i++) { /* step 0: the child's own mode, before the helper sets any */
            size_t len;
            LONG64 t0;
            if (i)
                inject_next(&a, &h, i, mode_plan[i - 1]);
            Sleep(400);
            EnterCriticalSection(&a.s.lock);
            len = a.s.len;
            LeaveCriticalSection(&a.s.lock);
            rec_begin("mode-step");
            rec_int("i", i);
            rec_str("item", i ? mode_plan[i - 1] : "start");
            rec_int("out_len", (long long)len);
            rec_int("t", ticks());
            rec_end();
            t0 = ticks();
            sess_write(&a.s, sgr, sizeof sgr - 1, "order", 1);
            rec_send("pipe", i, "sgr-press-release", t0, ticks(), 1);
            settle_from(&a, &cursor, 400, 200);
        }
    }
    settle(&a, 1500, 500);
    Sleep(300);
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
    SetEvent(a.ev.stop);
    arm_wait_child(&a, 5000, 300, "child-run");
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}
