/* The operation probes: rendering, operations isolated per session, the timing of signals,
 * Clear's compatibility with what follows it, and Pack. */
#include "common.h"

#define OBSERVE 400 /* ms after every step, equal in every arm */

static int unsupported(const char *why)
{
    rec_begin("unsupported");
    rec_str("why", why);
    rec_end();
    return ST_UNSUPPORTED;
}

/* ---------- render ---------- */

/* Arms: item-NN (1-17), item-01-unanswered, emit-plain, emit-answer, emit-inherit-cursor,
 * scroll-da61, scroll-da61-28. The screen is 120x50. */
int probe_render(const char *arm)
{
    arm_t a;
    sess_opts o;
    char mode[48];
    int k = 0, scroll = strncmp(arm, "scroll", 6) == 0;

    sess_default_opts(&o);
    o.cols = 120;
    o.rows = 50;
    if (sscanf(arm, "item-%d", &k) == 1) {
        snprintf(mode, sizeof mode, "item k=%d", k);
        if (strstr(arm, "unanswered")) {
            o.start.da1 = o.app.da1 = DA1_SILENT;
            o.start.cpr = o.app.cpr = CPR_SILENT;
        }
    } else if (strncmp(arm, "emit", 4) == 0) {
        snprintf(mode, sizeof mode, "emit");
        if (strcmp(arm, "emit-plain") == 0) {
            o.start.da1 = o.app.da1 = DA1_SILENT;
            o.start.cpr = o.app.cpr = CPR_SILENT;
        }
        if (strcmp(arm, "emit-inherit-cursor") == 0)
            o.flags = FLAG_INHERIT_CURSOR;
    } else if (scroll) {
        const char *reply = strcmp(arm, "scroll-da61-28") == 0 ? "\x1b[?61;4;28c" : "\x1b[?61;4c";
        snprintf(mode, sizeof mode, "scroll");
        snprintf(o.start.da1_reply, sizeof o.start.da1_reply, "%s", reply);
        snprintf(o.app.da1_reply, sizeof o.app.da1_reply, "%s", reply);
    } else {
        return unsupported("bad arm");
    }
    if (!arm_start(&a, &o, mode, 1, FALSE)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    if (scroll) {
        LONG64 t;
        if (!arm_wait_ready(&a, 15000)) {
            arm_finish(&a);
            return ST_SETUP_FAILED;
        }
        sess_set_phase(&a.s, 1);
        /* the token follows any DA1 reply on the same input path */
        t = ticks();
        sess_write(&a.s, "ZQ7", 3, "token", 1);
        rec_op("token", 1, S_OK, t, ticks(), "ZQ7 after the DA1 reply, same pipe");
    }
    arm_wait_child(&a, 15000, 500, "child-run");
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}

/* ---------- vtout ---------- */

/* Arms: vt-NAME, NAME an entry of the child's catalogue (src/child/vtitems.h). One item per session at
 * 120x50: the child turns VT processing on, clears the screen, writes <<ITEM NAME>>, records the console state
 * (cursor, modes, title, colour table, rows and attributes), writes the item, records the state again, then
 * writes <<AFTER>>, any recovery bytes and <<END>>, 300 ms apart (see mode_vtitem). The terminal's bytes are the
 * session's output record; requests are answered as in the render probe. */
int probe_vtout(const char *arm)
{
    arm_t a;
    sess_opts o;
    char mode[64];

    if (strncmp(arm, "vt-", 3) != 0 || strlen(arm) < 4 || strlen(arm) > 48)
        return unsupported("bad arm");
    sess_default_opts(&o);
    o.cols = 120;
    o.rows = 50;
    snprintf(mode, sizeof mode, "vtitem name=%s", arm + 3);
    if (!arm_start(&a, &o, mode, 1, FALSE)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    arm_wait_child(&a, 15000, 500, "child-run");
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}

/* ---------- operations ---------- */

static int op_call(arm_t *a, const char *op, HWND window)
{
    LONG64 t0 = ticks(), t1;
    HRESULT hr = E_NOTIMPL;
    int avail = 1;
    char note[64] = "";

    if (strcmp(op, "hide") == 0 || strcmp(op, "show") == 0) {
        avail = api_has_showhide();
        if (avail)
            hr = api_showhide(a->s.pc, strcmp(op, "show") == 0);
        snprintf(note, sizeof note, "abi=%s", abi_name(g_api.showhide_abi));
    } else if (strcmp(op, "reparent") == 0 || strcmp(op, "reparent-null") == 0) {
        HWND w = strcmp(op, "reparent") == 0 ? window : NULL;
        avail = g_api.reparent != NULL;
        if (avail)
            hr = g_api.reparent(a->s.pc, w);
        snprintf(note, sizeof note, "hwnd=0x%llx", (unsigned long long)(ULONG_PTR)w);
    } else if (strcmp(op, "clear-keep") == 0 || strcmp(op, "clear-nokeep") == 0) {
        avail = g_api.clear != NULL;
        if (avail)
            hr = g_api.clear(a->s.pc, strcmp(op, "clear-keep") == 0);
    } else if (strncmp(op, "resize-", 7) == 0) {
        int c = 0, r = 0;
        sscanf(op + 7, "%dx%d", &c, &r);
        hr = sess_resize(&a->s, c, r, NULL, NULL);
    } else if (strcmp(op, "challenge-write") == 0) {
        avail = SetEvent(a->ev.challenge);
        hr = avail ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    } else if (strcmp(op, "snapshot") == 0) {
        avail = SetEvent(a->ev.snapshot);
        hr = avail ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    } else {
        avail = 0;
    }
    t1 = ticks();
    rec_op(op, avail, hr, t0, t1, note);
    return avail;
}

/* After the step: challenges that cannot pass by accident (sizes different from each other and
 * from every earlier size; words never 1, 2, 3 or 8), a child write that must arrive, and
 * both processes sampled. */
static void challenges(arm_t *a, HWND window)
{
    static const char *steps[] = {"resize-97x31", "resize-83x27", "challenge-write", "resize-101x33"};
    size_t i;

    for (i = 0; i < sizeof steps / sizeof *steps; i++) {
        op_call(a, steps[i], window);
        Sleep(OBSERVE);
    }
    rec_sample("after-challenges", &a->s);
}

static int stop_and_finish(arm_t *a)
{
    SetEvent(a->ev.stop);
    WaitForSingleObject(a->s.child.h, 2000);
    sess_close(&a->s, 10000);
    arm_wait3(a, a->s.t_close_start, 5000, 0, "after-close");
    owner_window_stop();
    return arm_finish(a);
}

static const char *setup_for(const char *op)
{
    if (strncmp(op, "clear-", 6) == 0) {
        if (strstr(op, "row0"))
            return "clear-row0";
        if (strstr(op, "blank"))
            return "clear-blank";
        return "clear-interior";
    }
    return "lines";
}

/* Arms: OP-opfirst | OP-resizefirst, control-untouched-SETUP, control-resize-SETUP,
 * validate-SETUP, chain.
 * OP: hide show hide-show show-hide reparent reparent-verify-null reparent-null
 *     clear-keep clear-nokeep clear-keep-row0 clear-nokeep-row0 clear-keep-blank clear-nokeep-blank */
int probe_ops(const char *arm)
{
    arm_t a;
    sess_opts o;
    char op[48] = "", mode[96], setup[24];
    const char *timing = NULL;
    HWND window = NULL;
    int control_untouched = 0, control_resize = 0, validate = 0, chain = strcmp(arm, "chain") == 0;

    if (strncmp(arm, "control-untouched-", 18) == 0) {
        control_untouched = 1;
        snprintf(setup, sizeof setup, "%s", arm + 18);
    } else if (strncmp(arm, "control-resize-", 15) == 0) {
        control_resize = 1;
        snprintf(setup, sizeof setup, "%s", arm + 15);
    } else if (strncmp(arm, "validate-", 9) == 0) {
        validate = 1;
        snprintf(setup, sizeof setup, "%s", arm + 9);
    } else if (chain) {
        snprintf(setup, sizeof setup, "lines");
    } else {
        const char *dash = strrchr(arm, '-');
        if (!dash || (strcmp(dash + 1, "opfirst") && strcmp(dash + 1, "resizefirst")))
            return unsupported("bad arm");
        timing = dash + 1;
        snprintf(op, sizeof op, "%.*s", (int)(dash - arm), arm);
        snprintf(setup, sizeof setup, "%s", setup_for(op));
    }
    if (strstr(op, "reparent") || chain)
        window = owner_window_start();
    sess_default_opts(&o);
    snprintf(mode, sizeof mode, "watch kind=%s setup=%s", chain ? "poll" : "window", setup);
    if (!arm_start(&a, &o, mode, 1, FALSE)) {
        owner_window_stop();
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    if (!arm_wait_ready(&a, 10000)) {
        owner_window_stop();
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    sess_set_phase(&a.s, 1);
    rec_begin("owner-window");
    rec_hex("hwnd", (unsigned long long)(ULONG_PTR)window);
    rec_end();
    rec_sample("ready", &a.s);
    Sleep(OBSERVE);

    if (validate) {
        op_call(&a, "snapshot", window);
        Sleep(OBSERVE);
        return stop_and_finish(&a);
    }
    if (chain) {
        static const char *seq[] = {"resize-100x30", "resize-60x20", "resize-0x0", "resize-80x25", "hide", "show",
                                    "resize-81x25", "reparent", "reparent-null", "resize-80x25", "clear-keep",
                                    "resize-81x25", "clear-nokeep", "resize-80x25"};
        size_t i;
        for (i = 0; i < sizeof seq / sizeof *seq; i++) {
            op_call(&a, seq[i], window);
            Sleep(OBSERVE);
        }
        return stop_and_finish(&a);
    }
    if (control_resize || (timing && strcmp(timing, "resizefirst") == 0)) {
        op_call(&a, "resize-86x27", window);
        Sleep(OBSERVE);
    }
    if (!control_untouched && !control_resize) {
        if (strcmp(op, "hide-show") == 0 || strcmp(op, "show-hide") == 0) {
            op_call(&a, op[0] == 'h' ? "hide" : "show", window);
            Sleep(OBSERVE);
            op_call(&a, op[0] == 'h' ? "show" : "hide", window);
        } else if (strcmp(op, "reparent-verify-null") == 0) {
            char last[200] = "", want[40];
            op_call(&a, "reparent", window);
            Sleep(OBSERVE);
            ring_find_last(&a.rh, "state window", last, sizeof last);
            snprintf(want, sizeof want, "owner=%p", (void *)window);
            rec_begin("verify-owner");
            rec_str("last_state", last);
            rec_bool("owner_is_window", window && strstr(last, want) != NULL);
            rec_end();
            op_call(&a, "reparent-null", window);
        } else if (strncmp(op, "clear-", 6) == 0) {
            op_call(&a, strncmp(op, "clear-keep", 10) == 0 ? "clear-keep" : "clear-nokeep", window);
        } else {
            op_call(&a, op, window);
        }
        Sleep(OBSERVE);
    }
    if (strncmp(op, "clear-", 6) == 0 || control_untouched || control_resize) {
        op_call(&a, "snapshot", window);
        Sleep(OBSERVE);
    }
    challenges(&a, window);
    return stop_and_finish(&a);
}

/* ---------- the timing of signals ---------- */

static void send_signal(arm_t *a, const char *sig, HWND window)
{
    if (strcmp(sig, "resize3") == 0) {
        op_call(a, "resize-70x20", window);
        op_call(a, "resize-85x26", window);
        op_call(a, "resize-91x29", window);
    } else if (strcmp(sig, "show") == 0) {
        op_call(a, "show", window);
    } else if (strcmp(sig, "reparent") == 0) {
        op_call(a, "reparent", window);
    } else if (strcmp(sig, "clearkeep") == 0) {
        op_call(a, "clear-keep", window);
    }
}

/* Arms: TIMING-SIGNAL, TIMING in preattach (before the child is launched), negotiation (while
 * the DA1 reply is held), postready, noclient (no child ever); SIGNAL in resize3 show reparent
 * clearkeep. */
int probe_signals(const char *arm)
{
    arm_t a;
    sess_opts o;
    char timing[24] = "", sig[24] = "";
    HWND window = NULL;
    const char *mode = "watch kind=window setup=lines";

    if (sscanf(arm, "%23[a-z]-%23[a-z0-9]", timing, sig) != 2)
        return unsupported("bad arm");
    if ((strcmp(sig, "show") == 0 && !api_has_showhide()) || (strcmp(sig, "reparent") == 0 && !g_api.reparent) ||
        (strcmp(sig, "clearkeep") == 0 && !g_api.clear))
        return unsupported("signal not available");
    if (strcmp(sig, "reparent") == 0)
        window = owner_window_start();
    sess_default_opts(&o);
    if (strcmp(timing, "negotiation") == 0)
        o.start.da1 = DA1_HOLD;
    if (!arm_start(&a, &o, NULL, 0, FALSE)) {
        owner_window_stop();
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    if (strcmp(timing, "noclient") == 0) {
        send_signal(&a, sig, window);
        Sleep(1000);
        rec_sample("no-client", &a.s);
        sess_close(&a.s, 10000);
        arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
        owner_window_stop();
        return arm_finish(&a);
    }
    if (strcmp(timing, "preattach") == 0)
        send_signal(&a, sig, window);
    if (!sess_spawn(&a.s, mode, &a.rh, a.ev.base, 1, FALSE)) {
        owner_window_stop();
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    if (strcmp(timing, "negotiation") == 0) {
        LONG64 end = ticks() + 3 * g_qpf.QuadPart;
        int held = 0;
        while (!held && ticks() < end) {
            EnterCriticalSection(&a.s.lock);
            held = a.s.resp.held_da1 > 0;
            LeaveCriticalSection(&a.s.lock);
            if (!held)
                Sleep(2);
        }
        rec_begin("negotiation");
        rec_bool("da1_held", held);
        rec_int("t", ticks());
        rec_end();
        send_signal(&a, sig, window);
        sess_release_held(&a.s);
    }
    if (!arm_wait_ready(&a, 10000)) {
        owner_window_stop();
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    sess_set_phase(&a.s, 1);
    if (strcmp(timing, "postready") == 0) {
        Sleep(OBSERVE);
        send_signal(&a, sig, window);
    }
    Sleep(OBSERVE);
    op_call(&a, "snapshot", window);
    Sleep(OBSERVE);
    op_call(&a, "challenge-write", window);
    Sleep(OBSERVE);
    rec_sample("end", &a.s);
    return stop_and_finish(&a);
}

/* ---------- Clear's compatibility with what follows it ---------- */

/* Arms: CLEAR-FOLLOWER, CLEAR in keep nokeep, FOLLOWER in none resize show hide reparent
 * clearkeep clearnokeep. The words each call writes come from the writer DLL's layout and are
 * reconstructed in the analysis from the op records (with the HWND recorded). */
int probe_clearcompat(const char *arm)
{
    arm_t a;
    sess_opts o;
    char clear[16] = "", follower[24] = "";
    HWND window = NULL;

    if (sscanf(arm, "%15[a-z]-%23[a-z]", clear, follower) != 2)
        return unsupported("bad arm");
    if (!g_api.clear)
        return unsupported("no Clear function");
    if ((strcmp(follower, "show") == 0 || strcmp(follower, "hide") == 0) && !api_has_showhide())
        return unsupported("no usable ShowHide");
    if (strcmp(follower, "reparent") == 0) {
        if (!g_api.reparent)
            return unsupported("no Reparent function");
        window = owner_window_start();
    }
    sess_default_opts(&o);
    if (!arm_start(&a, &o, "watch kind=window setup=lines", 1, FALSE) || !arm_wait_ready(&a, 10000)) {
        owner_window_stop();
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    sess_set_phase(&a.s, 1);
    rec_begin("owner-window");
    rec_hex("hwnd", (unsigned long long)(ULONG_PTR)window);
    rec_end();
    rec_sample("ready", &a.s);
    Sleep(OBSERVE);
    op_call(&a, strcmp(clear, "keep") == 0 ? "clear-keep" : "clear-nokeep", window);
    Sleep(OBSERVE);
    if (strcmp(follower, "resize") == 0)
        op_call(&a, "resize-97x31", window);
    else if (strcmp(follower, "show") == 0 || strcmp(follower, "hide") == 0)
        op_call(&a, follower, window);
    else if (strcmp(follower, "reparent") == 0)
        op_call(&a, "reparent", window);
    else if (strcmp(follower, "clearkeep") == 0)
        op_call(&a, "clear-keep", window);
    else if (strcmp(follower, "clearnokeep") == 0)
        op_call(&a, "clear-nokeep", window);
    Sleep(600);
    op_call(&a, "resize-83x27", window);
    Sleep(OBSERVE);
    op_call(&a, "challenge-write", window);
    Sleep(OBSERVE);
    rec_sample("end", &a.s);
    return stop_and_finish(&a);
}

/* ---------- Pack ---------- */

static HANDLE dup_handle(HANDLE h, const char *what)
{
    HANDLE d = NULL;
    BOOL ok = DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS);
    rec_begin("dup");
    rec_str("what", what);
    rec_bool("ok", ok);
    rec_int("err", ok ? 0 : GetLastError());
    rec_end();
    return ok ? d : NULL;
}

static void observe(arm_t *a, const char *label)
{
    arm_wait3(a, ticks(), 2000, 0, label);
}

/* Arms: control, dups-retained, packed-close-packed-first, packed-close-original-first.
 * Runs only where the HPCON's private layout {signal, reference, process} is identified: the
 * process slot is the host and the signal slot is a pipe. */
int probe_pack(const char *arm)
{
    arm_t a;
    sess_opts o;
    HANDLE *layout, d[3] = {NULL, NULL, NULL};
    PCON packed = NULL;
    int gate, i, control = strcmp(arm, "control") == 0;

    if (!g_api.from_dll || !g_api.pack)
        return unsupported("no ConptyPackPseudoConsole");
    sess_default_opts(&o);
    /* a watch child records the window-size events a resize through the packed handle causes */
    if (!arm_start(&a, &o, "watch kind=events setup=lines", 1, FALSE) || !arm_wait_ready(&a, 10000)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    sess_set_phase(&a.s, 1);
    layout = (HANDLE *)a.s.pc;
    gate = layout && a.s.host.pid && GetProcessId(layout[2]) == a.s.host.pid && GetFileType(layout[0]) == FILE_TYPE_PIPE;
    rec_begin("layout");
    rec_bool("identified", gate);
    rec_end();
    if (!gate && !control) {
        arm_finish(&a);
        return unsupported("layout not identified");
    }
    if (control) {
        sess_close(&a.s, 10000);
        observe(&a, "after-close-original");
        return arm_finish(&a);
    }
    d[0] = dup_handle(layout[0], "signal");
    d[1] = dup_handle(layout[1], "reference");
    d[2] = dup_handle(layout[2], "process");
    if (!d[0] || !d[1] || !d[2]) {
        for (i = 0; i < 3; i++)
            if (d[i])
                CloseHandle(d[i]);
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    if (strcmp(arm, "dups-retained") == 0) {
        sess_close(&a.s, 10000);
        observe(&a, "after-close-original-dups-open");
        for (i = 0; i < 3; i++)
            CloseHandle(d[i]);
        rec_op("close-dups", 1, S_OK, ticks(), ticks(), "");
        observe(&a, "after-close-dups");
        return arm_finish(&a);
    }
    {
        LONG64 t0 = ticks();
        HRESULT hr = g_api.pack(d[2], d[1], d[0], &packed);
        rec_op("pack", 1, hr, t0, ticks(), packed ? "packed" : "no handle");
        if (FAILED(hr) || !packed) {
            for (i = 0; i < 3; i++)
                CloseHandle(d[i]); /* ownership did not transfer */
            arm_finish(&a);
            return ST_SETUP_FAILED;
        }
    }
    {
        COORD c = {90, 28};
        LONG64 t0 = ticks();
        HRESULT hr = g_api.resize(packed, c);
        rec_op("resize-through-packed-90x28", 1, hr, t0, ticks(), "");
        Sleep(OBSERVE);
    }
    if (strcmp(arm, "packed-close-packed-first") == 0) {
        LONG64 t0 = ticks();
        g_api.close(packed);
        rec_op("close-packed", 1, S_OK, t0, ticks(), "");
        observe(&a, "after-close-packed");
        sess_close(&a.s, 10000);
        observe(&a, "after-close-original");
    } else {
        LONG64 t0;
        sess_close(&a.s, 10000);
        observe(&a, "after-close-original");
        t0 = ticks();
        g_api.close(packed);
        rec_op("close-packed", 1, S_OK, t0, ticks(), "");
        observe(&a, "after-close-packed");
    }
    return arm_finish(&a);
}
