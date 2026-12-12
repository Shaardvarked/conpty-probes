/* Nested pseudoconsoles (plan §5.5): a relay runs as the client of the outer pseudoconsole,
 * creates an inner one with an implementation chosen independently (idll=), and runs the
 * innermost client in it.
 *
 * The relay is declared here and is the same in every arm: it reads its console input with
 * ReadFile in VT input mode (processed input on or off per arm; no line input, no echo) and,
 * when bridging, writes what it reads to the inner input pipe unchanged; it reads the inner
 * output pipe and, when bridging, writes it unchanged with WriteFile to its console output in VT
 * mode with DISABLE_NEWLINE_AUTO_RETURN; both code pages are 65001. It neither answers nor
 * filters terminal requests: a request the inner host writes reaches the outer console as
 * output, and whatever comes back as input is forwarded. Every read is recorded at each hop, all
 * its bytes in parts of 80 (the inner output's after its first 4 KiB only as counts). When the innermost client exits, the relay closes the inner
 * pseudoconsole, as a terminal would. Unbridged, it drains the inner output and forwards nothing:
 * the negative control. */
#include "tree_host.h"

static int unsupported(const char *why)
{
    rec_begin("unsupported");
    rec_str("why", why);
    rec_end();
    return ST_UNSUPPORTED;
}

/* ---------- the relay (conprobe relay ...) ---------- */

typedef struct {
    PCON pc;
    HANDLE in_w, out_r, out_thread, child_thread;
    PROCESS_INFORMATION pi;
    int k;
} inner_t;

static ring_host g_rh;
static HANDLE g_conin = INVALID_HANDLE_VALUE, g_conout = INVALID_HANDLE_VALUE;
static inner_t g_in;
static int g_bridge, g_resize_watch, g_resize_forward, g_close_inner_on_close, g_exit_after_inner;
static CRITICAL_SECTION g_inlock, g_outlock;
static char g_cmdmap[160];

/* Every byte of one read, in records of at most 80 bytes: "WHAT n=N part=K t=T hex=..". */
static void emit_read_parts(const char *what, int k, const unsigned char *b, DWORD n, LONG64 t)
{
    static const char d[] = "0123456789abcdef";
    char hx[161];
    DWORD off, i;
    int part = 0;
    for (off = 0; off < n; off += 80, part++) {
        DWORD m = n - off < 80 ? n - off : 80;
        for (i = 0; i < m; i++) {
            hx[2 * i] = d[b[off + i] >> 4];
            hx[2 * i + 1] = d[b[off + i] & 15];
        }
        hx[2 * m] = 0;
        if (k)
            ring_emit(&g_rh, 4, "%s k=%d n=%lu part=%d t=%lld hex=%s", what, k, (unsigned long)n, part, t, hx);
        else
            ring_emit(&g_rh, 4, "%s n=%lu part=%d t=%lld hex=%s", what, (unsigned long)n, part, t, hx);
    }
}

static void relay_close_inner(const char *why)
{
    PCON pc = InterlockedExchangePointer(&g_in.pc, NULL);
    LONG64 t0, t1;
    DWORD w;

    if (!pc)
        return;
    t0 = ticks();
    g_api.close(pc);
    t1 = ticks();
    ring_emit(&g_rh, 4, "N inner-closed k=%d why=%s t0=%lld t1=%lld", g_in.k, why, t0, t1);
    EnterCriticalSection(&g_inlock);
    if (g_in.in_w) {
        CloseHandle(g_in.in_w);
        g_in.in_w = NULL;
    }
    LeaveCriticalSection(&g_inlock);
    w = g_in.out_thread ? WaitForSingleObject(g_in.out_thread, 5000) : WAIT_FAILED;
    ring_emit(&g_rh, 4, "N inner-drained k=%d ok=%d t=%lld", g_in.k, w == WAIT_OBJECT_0, ticks());
    if (g_exit_after_inner) {
        ring_emit(&g_rh, 4, "N exiting after-inner t=%lld", ticks());
        ExitProcess(0);
    }
}

static BOOL WINAPI relay_ctrl(DWORD type)
{
    ring_emit(&g_rh, 4, "N ctrl type=%lu t=%lld", (unsigned long)type, ticks());
    if (type == CTRL_CLOSE_EVENT && g_close_inner_on_close)
        relay_close_inner("ctrl-close");
    return TRUE;
}

static DWORD WINAPI relay_in_main(LPVOID unused)
{
    unsigned char b[256];
    DWORD n, w;
    BOOL ok;
    (void)unused;
    for (;;) {
        ok = ReadFile(g_conin, b, sizeof b, &n, NULL);
        if (!ok || !n) {
            ring_emit(&g_rh, 4, "N in-end ok=%d err=%lu t=%lld", ok, (unsigned long)(ok ? 0 : GetLastError()), ticks());
            return 0;
        }
        emit_read_parts("N in", 0, b, n, ticks());
        if (!g_bridge)
            continue;
        EnterCriticalSection(&g_inlock);
        if (g_in.in_w) {
            ok = WriteFile(g_in.in_w, b, n, &w, NULL);
            ring_emit(&g_rh, 4, "N fwd-in k=%d n=%lu ok=%d err=%lu", g_in.k, (unsigned long)w, ok,
                      (unsigned long)(ok ? 0 : GetLastError()));
        }
        LeaveCriticalSection(&g_inlock);
    }
}

static DWORD WINAPI relay_out_main(LPVOID p)
{
    inner_t *in = p;
    unsigned char b[4096];
    DWORD n, w;
    BOOL ok;
    unsigned long long total = 0;

    for (;;) {
        ok = ReadFile(in->out_r, b, sizeof b, &n, NULL);
        if (!ok || !n) {
            ring_emit(&g_rh, 4, "N iout-eof k=%d ok=%d err=%lu total=%llu t=%lld", in->k, ok,
                      (unsigned long)(ok ? 0 : GetLastError()), total, ticks());
            return 0;
        }
        total += n;
        if (total <= 4096) /* every byte of the start-up and the markers; counts after that */
            emit_read_parts("N iout", in->k, b, n, ticks());
        else
            ring_emit(&g_rh, 4, "N iout k=%d n=%lu part=-1 t=%lld", in->k, (unsigned long)n, ticks());
        if (!g_bridge)
            continue;
        EnterCriticalSection(&g_outlock);
        ok = WriteFile(g_conout, b, n, &w, NULL);
        LeaveCriticalSection(&g_outlock);
        if (!ok || w != n)
            ring_emit(&g_rh, 4, "N fwd-out-failed k=%d n=%lu of=%lu err=%lu", in->k, (unsigned long)w, (unsigned long)n,
                      (unsigned long)(ok ? 0 : GetLastError()));
    }
}

static DWORD WINAPI relay_child_main(LPVOID p)
{
    inner_t *in = p;
    DWORD code = 0;

    WaitForSingleObject(in->pi.hProcess, INFINITE);
    GetExitCodeProcess(in->pi.hProcess, &code);
    ring_emit(&g_rh, 4, "N child-exit k=%d code=0x%lx t=%lld", in->k, (unsigned long)code, ticks());
    relay_close_inner("child-exit");
    return 0;
}

static DWORD WINAPI relay_size_main(LPVOID unused)
{
    CONSOLE_SCREEN_BUFFER_INFO bi;
    int cols = -1, rows = -1;
    (void)unused;
    for (;;) {
        if (GetConsoleScreenBufferInfo(g_conout, &bi)) {
            int c = bi.srWindow.Right - bi.srWindow.Left + 1, r = bi.srWindow.Bottom - bi.srWindow.Top + 1;
            if (c != cols || r != rows) {
                LONG64 t = ticks();
                ring_emit(&g_rh, 4, "N size cols=%d rows=%d buf=%dx%d t=%lld", c, r, bi.dwSize.X, bi.dwSize.Y, t);
                if (cols >= 0 && g_resize_forward) {
                    PCON pc = g_in.pc;
                    COORD sz;
                    HRESULT hr = E_HANDLE;
                    LONG64 t0 = ticks();
                    sz.X = (SHORT)c;
                    sz.Y = (SHORT)r;
                    if (pc && g_api.resize)
                        hr = g_api.resize(pc, sz);
                    ring_emit(&g_rh, 4, "N resize-inner k=%d cols=%d rows=%d hr=0x%08lx t0=%lld t1=%lld", g_in.k, c, r,
                              (unsigned long)hr, t0, ticks());
                }
                cols = c;
                rows = r;
            }
        }
        Sleep(10);
    }
}

static void relay_members(void)
{
    DWORD list[64], n = GetConsoleProcessList(list, 64), i;
    ring_emit(&g_rh, 4, "N outer-members n=%lu err=%lu", (unsigned long)n, (unsigned long)(n ? 0 : GetLastError()));
    for (i = 0; i < n && i < 64; i++)
        ring_emit(&g_rh, 4, "N outer-member k=%lu pid=%lu", (unsigned long)i, (unsigned long)list[i]);
}

static void relay_write(const char *what, const char *s)
{
    DWORD w = 0;
    BOOL ok;
    EnterCriticalSection(&g_outlock);
    ok = WriteFile(g_conout, s, (DWORD)strlen(s), &w, NULL);
    LeaveCriticalSection(&g_outlock);
    ring_emit(&g_rh, 4, "N write %s ok=%d n=%lu err=%lu t=%lld", what, ok, (unsigned long)w,
              (unsigned long)(ok ? 0 : GetLastError()), ticks());
}

static void relay_check(int label)
{
    DWORD mi = 0, mo = 0;
    char m[48];

    GetConsoleMode(g_conin, &mi);
    GetConsoleMode(g_conout, &mo);
    ring_emit(&g_rh, 4, "N check label=%d in_mode=0x%lx out_mode=0x%lx cp=%u ocp=%u", label, (unsigned long)mi,
              (unsigned long)mo, GetConsoleCP(), GetConsoleOutputCP());
    snprintf(m, sizeof m, "<<RELAY-%d>>", label);
    relay_write("marker", m);
    relay_write("cpr-request", "\x1b[6n");
    ring_emit(&g_rh, 4, "N check-ready label=%d t=%lld", label, ticks());
}

static void relay_start(int k, int kind)
{
    HANDLE in_r = NULL, out_w = NULL;
    CONSOLE_SCREEN_BUFFER_INFO bi;
    COORD size = {120, 50};
    DWORD old[64], err = 0, hostpid;
    int nold;
    HRESULT hr;
    proc_t host;
    char args[600];
    const WCHAR *base;
    char img[MAX_PATH];

    if (g_in.pc)
        relay_close_inner("restart");
    if (g_in.child_thread && WaitForSingleObject(g_in.child_thread, 10000) != WAIT_OBJECT_0)
        ring_emit(&g_rh, 4, "N previous-session-busy k=%d", g_in.k);
    if (g_in.out_thread)
        CloseHandle(g_in.out_thread);
    if (g_in.child_thread)
        CloseHandle(g_in.child_thread);
    if (g_in.pi.hProcess)
        CloseHandle(g_in.pi.hProcess);
    if (g_in.out_r)
        CloseHandle(g_in.out_r);
    memset(&g_in, 0, sizeof g_in);
    g_in.k = k;
    if (GetConsoleScreenBufferInfo(g_conout, &bi)) {
        size.X = (SHORT)(bi.srWindow.Right - bi.srWindow.Left + 1);
        size.Y = (SHORT)(bi.srWindow.Bottom - bi.srWindow.Top + 1);
    }
    if (!CreatePipe(&in_r, &g_in.in_w, NULL, 0) || !CreatePipe(&g_in.out_r, &out_w, NULL, 0)) {
        ring_emit(&g_rh, 4, "N inner k=%d pipes-failed err=%lu", k, (unsigned long)GetLastError());
        return;
    }
    nold = host_children(GetCurrentProcessId(), old, 64);
    hr = g_api.create(size, in_r, out_w, 0, &g_in.pc);
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (FAILED(hr)) {
        g_in.pc = NULL;
        ring_emit(&g_rh, 4, "N inner k=%d hr=0x%08lx", k, (unsigned long)hr);
        return;
    }
    hostpid = new_host(GetCurrentProcessId(), old, nold < 0 ? 0 : nold, 2000);
    memset(&host, 0, sizeof host);
    proc_open(&host, hostpid);
    base = wcsrchr(host.image, L'\\');
    WideCharToMultiByte(CP_UTF8, 0, base ? base + 1 : host.image, -1, img, sizeof img, NULL, NULL);
    proc_close(&host);
    ring_emit(&g_rh, 4, "N inner k=%d hr=0x%08lx host=%lu image=%s cols=%d rows=%d api=%s", k, (unsigned long)hr,
              (unsigned long)hostpid, img[0] ? img : "?", size.X, size.Y, g_api.from_dll ? "conpty.dll" : "kernel32");
    g_in.out_thread = CreateThread(NULL, 0, relay_out_main, &g_in, 0, NULL);
    if (kind == 2)
        snprintf(args, sizeof args, "watch kind=poll setup=lines ring=%s ev=-", g_rh.name);
    else
        snprintf(args, sizeof args, "tree role=N cmd=%s proc=on reader=%d ring=%s ev=-", g_cmdmap, kind == 0,
                 g_rh.name);
    if (!pc_spawn(g_in.pc, NULL, args, 0, 1, FALSE, &g_in.pi, &err)) {
        ring_emit(&g_rh, 4, "N spawned k=%d ok=0 err=%lu", k, (unsigned long)err);
        return;
    }
    CloseHandle(g_in.pi.hThread);
    g_in.pi.hThread = NULL;
    ring_emit(&g_rh, 4, "N spawned k=%d ok=1 pid=%lu", k, (unsigned long)g_in.pi.dwProcessId);
    g_in.child_thread = CreateThread(NULL, 0, relay_child_main, &g_in, 0, NULL);
}

/* conprobe relay cmd=NAME ring=NAME [dll=PATH showhide_abi=...] proc=on|off bridge=0|1
 *       resize=forward|watch|none onclose=closeinner|none exitafter=0|1
 * dll= selects the inner implementation (none: kernel32). Commanded as role R (tree.h). */
int run_relay(void)
{
    tree_cmds *tc;
    tree_slot *slot;
    HANDLE map, ev;
    WCHAR w[200];
    char name[200];
    DWORD mi = 0, mo = 0, want_in, want_out;
    BOOL si, so, cps, cpo;
    LONG last = 0;
    int loaded;

    rec_set_output(NULL);
    InitializeCriticalSection(&g_inlock);
    InitializeCriticalSection(&g_outlock);
    if (!ring_attach_writer(&g_rh, arg("ring", "")))
        return 2;
    snprintf(g_cmdmap, sizeof g_cmdmap, "%s", arg("cmd", ""));
    g_bridge = strcmp(arg("bridge", "1"), "1") == 0;
    g_resize_forward = strcmp(arg("resize", "none"), "forward") == 0;
    g_resize_watch = strcmp(arg("resize", "none"), "none") != 0;
    g_close_inner_on_close = strcmp(arg("onclose", "none"), "closeinner") == 0;
    g_exit_after_inner = strcmp(arg("exitafter", "0"), "1") == 0;
    loaded = api_load();
    ring_emit(&g_rh, 4, "N api loaded=%d from_dll=%d err=%lu has_release=%d has_resize=%d", loaded, g_api.from_dll,
              (unsigned long)g_api.load_err, g_api.release != NULL, g_api.resize != NULL);
    g_conin = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                          OPEN_EXISTING, 0, NULL);
    g_conout = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    GetConsoleMode(g_conin, &mi);
    GetConsoleMode(g_conout, &mo);
    want_in = ENABLE_VIRTUAL_TERMINAL_INPUT | (strcmp(arg("proc", "on"), "on") == 0 ? ENABLE_PROCESSED_INPUT : 0);
    want_out = ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN;
    si = SetConsoleMode(g_conin, want_in);
    so = SetConsoleMode(g_conout, want_out);
    cps = SetConsoleCP(65001);
    cpo = SetConsoleOutputCP(65001);
    ring_emit(&g_rh, 4, "N console in_ok=%d out_ok=%d in_before=0x%lx out_before=0x%lx in_set=%d out_set=%d cp_set=%d ocp_set=%d",
              g_conin != INVALID_HANDLE_VALUE, g_conout != INVALID_HANDLE_VALUE, (unsigned long)mi, (unsigned long)mo, si,
              so, cps, cpo);
    SetConsoleCtrlHandler(relay_ctrl, TRUE);
    MultiByteToWideChar(CP_UTF8, 0, g_cmdmap, -1, w, 200);
    map = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, w);
    tc = map ? (tree_cmds *)MapViewOfFile(map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof *tc) : NULL;
    snprintf(name, sizeof name, "%s-R", g_cmdmap);
    MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 200);
    ev = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, w);
    if (!loaded || !tc || !ev) {
        ring_emit(&g_rh, 4, "N setup-failed loaded=%d map=%d ev=%d", loaded, tc != NULL, ev != NULL);
        return 3;
    }
    slot = &tc->slot[0];
    CreateThread(NULL, 0, relay_in_main, NULL, 0, NULL);
    if (g_resize_watch) /* polls a console getter: only in the resize arms */
        CreateThread(NULL, 0, relay_size_main, NULL, 0, NULL);
    ring_emit(&g_rh, 4, "READY role=R pid=%lu", (unsigned long)GetCurrentProcessId());
    for (;;) {
        LONG seq, cmd, a, b;

        if (WaitForSingleObject(ev, 120000) != WAIT_OBJECT_0) {
            ring_emit(&g_rh, 4, "N timeout");
            return 0;
        }
        seq = InterlockedCompareExchange(&slot->seq, 0, 0);
        if (seq == last)
            continue;
        last = seq;
        cmd = slot->cmd;
        a = slot->a;
        b = slot->b;
        ring_emit(&g_rh, 4, "done role=R seq=%ld cmd=%ld", (long)seq, (long)cmd);
        switch (cmd) {
        case TC_EXIT:
            ring_emit(&g_rh, 4, "N exiting code=%ld t=%lld", (long)a, ticks());
            ExitProcess((UINT)a);
            break;
        case TC_MEMBERS:
            relay_members();
            break;
        case TC_R_CHECK:
            relay_check((int)a);
            break;
        case TC_R_START:
            relay_start((int)a, (int)b);
            break;
        case TC_R_CLOSE:
            relay_close_inner("command");
            break;
        case TC_R_RELEASE: {
            LONG64 t0 = ticks();
            HRESULT hr = g_in.pc && g_api.release ? g_api.release(g_in.pc) : E_NOTIMPL;
            ring_emit(&g_rh, 4, "N inner-released k=%d hr=0x%08lx t0=%lld t1=%lld", g_in.k, (unsigned long)hr, t0, ticks());
            break;
        }
        default:
            ring_emit(&g_rh, 4, "N unknown-cmd %ld", (long)cmd);
        }
    }
}

/* ---------- the outer side ---------- */

typedef struct {
    tree_t t;
    proc_t ihost;
    int k_inner;
} nest_t;

/* The inner host of session k, from the relay's record; opened once. */
static void open_inner_host(nest_t *n, int k)
{
    char prefix[32], line[RING_DATA + 1];
    unsigned long pid = 0;

    snprintf(prefix, sizeof prefix, "N inner k=%d ", k);
    if (ring_wait(&n->t.a.rh, prefix, 1, 5000) && ring_find_last(&n->t.a.rh, prefix, line, sizeof line)) {
        const char *h = strstr(line, " host=");
        if (h)
            sscanf(h + 6, "%lu", &pid);
    }
    proc_close(&n->ihost);
    if (pid)
        proc_open(&n->ihost, (DWORD)pid);
}

/* After TC_R_CHECK: the terminal sends a focus report, a win32-input-mode key and a plain key. */
static void outer_stimuli(nest_t *n, int label)
{
    char prefix[48];
    LONG64 idx;

    snprintf(prefix, sizeof prefix, "N check-ready label=%d", label);
    idx = ring_wait(&n->t.a.rh, prefix, 1, 3000);
    rec_begin("check");
    rec_int("label", label);
    rec_bool("ready", idx != 0);
    rec_end();
    Sleep(300);
    sess_write(&n->t.a.s, "\x1b[I", 3, "focus-in", 1);
    Sleep(100);
    sess_write(&n->t.a.s, "\x1b[75;37;107;1;0;1_", 18, "w32-k-down", 1);
    Sleep(100);
    sess_write(&n->t.a.s, "q", 1, "plain-q", 1);
    Sleep(500);
}

static int nest_watch(nest_t *n, LONG64 t0, DWORD deadline_ms, int until_all, const char *label)
{
    watch_t w[4];
    int k = 0;
    w[k].name = "relay", w[k].p = &n->t.p[0], k++;
    w[k].name = "ihost", w[k].p = &n->ihost, k++;
    w[k].name = "inner", w[k].p = &n->t.p[3], k++;
    w[k].name = "host", w[k].p = &n->t.a.s.host, k++;
    watch(&n->t.a.s, w, k, t0, deadline_ms, until_all, label);
    return 0;
}

static int start_inner(nest_t *n, int k, int kind)
{
    /* only records published after the command count: an earlier session's READY is older */
    LONG64 from = InterlockedCompareExchange64(&n->t.a.rh.r->reserve, 0, 0) + 1, idx;
    const char *prefix = kind == 2 ? "READY kind=poll" : "READY role=N ";
    char line[RING_DATA + 1];
    unsigned long pid = 0;

    tree_cmd(&n->t, 'R', TC_R_START, k, kind, 0, 5000);
    open_inner_host(n, k);
    proc_close(&n->t.p[3]);
    memset(&n->t.p[3], 0, sizeof n->t.p[3]);
    idx = ring_wait(&n->t.a.rh, prefix, from, 15000);
    if (idx && kind == 2 && ring_find_last(&n->t.a.rh, "start pid=", line, sizeof line))
        sscanf(line, "start pid=%lu", &pid);
    else if (idx && ring_find_last(&n->t.a.rh, prefix, line, sizeof line))
        sscanf(line + strlen(prefix), "pid=%lu", &pid);
    if (pid)
        proc_open(&n->t.p[3], (DWORD)pid);
    rec_begin("inner-start");
    rec_int("k", k);
    rec_int("kind", kind);
    rec_bool("ready", idx != 0);
    rec_bool("ihost_handle", n->ihost.h != NULL);
    rec_bool("inner_handle", n->t.p[3].h != NULL);
    rec_end();
    return idx != 0 && n->t.p[3].h != NULL;
}

static void nest_cleanup_procs(nest_t *n)
{
    proc_t *ps[3];
    int i, forced = 0;
    ps[0] = &n->t.p[3];
    ps[1] = &n->ihost;
    ps[2] = &n->t.p[0];
    for (i = 0; i < 3; i++)
        if (ps[i]->h && proc_state(ps[i], 0, NULL) == PS_LIVE) {
            TerminateProcess(ps[i]->h, 98);
            WaitForSingleObject(ps[i]->h, 2000);
            forced |= 1 << i;
        }
    rec_begin("nest-end");
    rec_int("forced_mask", forced);
    rec_end();
}

/* Arms: bridge, unbridged, ctrlc-proc, ctrlc-raw, close-in, close-out, close-out-closeinner,
 * resize-noforward, resize-forward. The inner implementation comes from idll= (empty: inbox). */
int probe_nest(const char *arm)
{
    nest_t n;
    sess_opts o;
    char args[1200];
    int st, ok, bridge = strcmp(arm, "unbridged") != 0, resize = strncmp(arm, "resize", 6) == 0;
    LONG64 t0;

    if (strcmp(arm, "close-in") == 0 && !g_api.release)
        return unsupported("no release function for the outer pseudoconsole");
    memset(&n, 0, sizeof n);
    if (!tree_setup(&n.t)) {
        tree_destroy(&n.t);
        return ST_SETUP_FAILED;
    }
    sess_default_opts(&o);
    if (!arm_start(&n.t.a, &o, NULL, 1, FALSE)) {
        arm_finish(&n.t.a);
        tree_destroy(&n.t);
        return ST_SETUP_FAILED;
    }
    snprintf(args, sizeof args,
             "relay cmd=%s dll=%s showhide_abi=%s proc=%s bridge=%d resize=%s onclose=%s exitafter=%d",
             n.t.name, arg("idll", ""), arg("iabi", ""), strcmp(arm, "ctrlc-raw") == 0 ? "off" : "on", bridge,
             strcmp(arm, "resize-forward") == 0 ? "forward" : resize ? "watch" : "none",
             strcmp(arm, "close-out-closeinner") == 0 ? "closeinner" : "none", strcmp(arm, "close-in") == 0);
    n.t.a.s.exe = g_self_exe;
    rec_begin("nest");
    rec_str("inner", arg("inner", "-"));
    rec_bool("inner_from_dll", arg("idll", "")[0] != 0);
    rec_end();
    if (!sess_spawn(&n.t.a.s, args, &n.t.a.rh, NULL, 1, FALSE) || !tree_ready(&n.t, 'R', 15000)) {
        st = arm_finish(&n.t.a);
        tree_destroy(&n.t);
        return st == ST_OK ? ST_SETUP_FAILED : st;
    }
    sess_set_phase(&n.t.a.s, 1);
    tree_cmd(&n.t, 'R', TC_MEMBERS, 0, 0, 0, 3000);
    if (strcmp(arm, "bridge") == 0 || strcmp(arm, "unbridged") == 0) {
        tree_cmd(&n.t, 'R', TC_R_CHECK, 0, 0, 0, 3000);
        outer_stimuli(&n, 0);
        ok = start_inner(&n, 1, 0);
        tree_cmd(&n.t, 'R', TC_MEMBERS, 0, 0, 0, 3000);
        if (ok) {
            tree_cmd(&n.t, 'N', TC_MEMBERS, 0, 0, 0, 3000);
            sess_write(&n.t.a.s, "abc\r", 4, "typed", 1);
            Sleep(500);
            tree_cmd(&n.t, 'N', TC_MARK, 1, 0, 0, 3000);
            check_mark(&n.t, 'N', 1, 3000);
            t0 = ticks();
            tree_cmd(&n.t, 'N', TC_EXIT, 31, 0, 0, 0);
            nest_watch(&n, t0, 3000, 0, "after-inner-exit-1");
        }
        if (bridge) {
            tree_cmd(&n.t, 'R', TC_R_CHECK, 1, 0, 0, 3000);
            outer_stimuli(&n, 1);
            if (start_inner(&n, 2, 0)) {
                tree_cmd(&n.t, 'N', TC_MARK, 2, 0, 0, 3000);
                check_mark(&n.t, 'N', 2, 3000);
                t0 = ticks();
                tree_cmd(&n.t, 'N', TC_EXIT, 32, 0, 0, 0);
                nest_watch(&n, t0, 3000, 0, "after-inner-exit-2");
            }
            tree_cmd(&n.t, 'R', TC_R_CHECK, 2, 0, 0, 3000);
            outer_stimuli(&n, 2);
        }
    } else if (strncmp(arm, "ctrlc", 5) == 0) {
        if (start_inner(&n, 1, 1)) {
            Sleep(300);
            t0 = ticks();
            sess_write(&n.t.a.s, "\x03", 1, "ctrl-c", 1);
            rec_op("type-ctrl-c", 1, S_OK, t0, ticks(), "");
            nest_watch(&n, t0, 1500, 0, "after-ctrl-c");
            tree_cmd(&n.t, 'N', TC_MARK, 1, 0, 0, 3000);
            check_mark(&n.t, 'N', 1, 3000);
        }
    } else if (strcmp(arm, "close-in") == 0) {
        tree_release(&n.t);
        if (start_inner(&n, 1, 1)) {
            tree_cmd(&n.t, 'N', TC_MARK, 1, 0, 0, 3000);
            check_mark(&n.t, 'N', 1, 3000);
            t0 = ticks();
            tree_cmd(&n.t, 'N', TC_EXIT, 31, 0, 0, 0);
            nest_watch(&n, t0, 8000, 1, "after-inner-exit");
        }
    } else if (strncmp(arm, "close-out", 9) == 0) {
        if (start_inner(&n, 1, 1)) {
            tree_cmd(&n.t, 'N', TC_MARK, 1, 0, 0, 3000);
            check_mark(&n.t, 'N', 1, 3000);
        }
        sess_close(&n.t.a.s, 10000);
        nest_watch(&n, n.t.a.s.t_close_start, 8000, 1, "after-outer-close");
    } else if (resize) {
        if (start_inner(&n, 1, 2)) {
            LONG64 r0, r1;
            Sleep(500);
            sess_resize(&n.t.a.s, 100, 40, &r0, &r1);
            Sleep(1500);
            sess_resize(&n.t.a.s, 132, 43, &r0, &r1);
            Sleep(1500);
        }
    } else {
        rec_begin("error");
        rec_str("what", "unknown arm");
        rec_end();
        nest_cleanup_procs(&n);
        st = arm_finish(&n.t.a);
        tree_destroy(&n.t);
        proc_close(&n.ihost);
        return 4;
    }
    if (n.t.p[0].h && proc_state(&n.t.p[0], 0, NULL) == PS_LIVE) {
        if (n.t.p[3].h && proc_state(&n.t.p[3], 0, NULL) == PS_LIVE && !resize)
            tree_cmd(&n.t, 'N', TC_EXIT, 39, 0, 0, 0);
        Sleep(300);
        t0 = ticks();
        tree_cmd(&n.t, 'R', TC_EXIT, 30, 0, 0, 0);
        nest_watch(&n, t0, 3000, 0, "after-relay-exit");
    }
    if (!n.t.a.s.closed) {
        rec_sample("before-close", &n.t.a.s);
        sess_close(&n.t.a.s, 10000);
        nest_watch(&n, n.t.a.s.t_close_start, 3000, 1, "after-close");
    }
    nest_cleanup_procs(&n);
    st = arm_finish(&n.t.a);
    tree_destroy(&n.t);
    proc_close(&n.ihost);
    return st;
}
