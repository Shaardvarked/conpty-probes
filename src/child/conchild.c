/* conchild: the program conprobe runs inside a pseudoconsole.
 *
 * Usage: conchild MODE ring=NAME [ev=BASE] [key=value ...]
 *
 * Every observation goes to the host's shared-memory record ring (src/common/ring.h) as it
 * happens, so it survives the child being killed. Times are raw QueryPerformanceCounter ticks.
 * The host signals the child through auto-reset named events BASE-go, BASE-challenge,
 * BASE-snapshot and BASE-stop.
 *
 * Modes:
 *   short              write SHORT-MARKER, exit 0
 *   linger ms=N        write QUICK-MARKER, wait N ms, exit 0
 *   payload lines=N    write N numbered lines QX00000.. and QX-END, exit 0
 *   stdio              record what the three standard handles are; write STDOUT-MARK and
 *                      STDERR-MARK to the standard output and error handles as received; exit 0
 *   item k=N           write catalogue item N (1 to 17) between markers, exit 7
 *   emit               write the catalogue twice (console mode as found, then VT on), exit 7
 *   scroll             write labelled rows, wait for the input token ZQ7, then move a region
 *                      with ScrollConsoleScreenBuffer, exit 9
 *   idle               READY, then sleep 60 s; exit 4
 *   stdin api=readfile|readconsole
 *                      READY, then read input until end or error; exit 0 at end, 3 on error
 *   ctrl               READY, then wait 10 s for control events; exit 5
 *   alive              READY, then a tick every 100 ms for 60 s; exit 6
 *   watch kind=events|window|poll|polllate setup=lines|clear-interior|clear-row0|clear-blank
 *         [delay=ms]   write the setup rows, READY, then record console input events, and
 *                      (window) window state and rows 0-1, (poll) also the screen buffer info,
 *                      every 25 ms; on BASE-challenge write CHALLENGE-n; on BASE-snapshot record
 *                      the screen buffer info and rows 0-15; exit 8 on BASE-stop or after 60 s
 *   read api=readfile|readconsole|readinput mode=raw|vt|proc|cooked|rec|recmw|recvt [regime=pend|queue]
 *        [cp=N|keep] [cap=N]
 *                      READY, then record every read: always one pending (pend) or one per
 *                      BASE-go (queue); BASE-challenge cancels the pending read; exit 0 on BASE-stop
 *   wake api=readfile|readconsole|readinput regime=queue|entry|offset|settled|cpr wake=NAME [hold_us=N]
 *                      single reads published in a shared table for the host's wake trials
 *                      (see mode_wake and src/common/wake.h); exit 0 on BASE-stop
 *   flood wake=NAME [chunk=N]
 *                      writes output as fast as the console takes it, each write published in a
 *                      shared table (see mode_flood); never reads input
 *   handler [hold=ms]  idle; its close handler writes <<CLOSE-MARKER>> and records the write
 *   inject pid=N plan=ITEMS [burst=1]
 *                      a helper without a console: attaches to process N's console and injects
 *                      input records on BASE-go (see mode_inject)
 *   load work=lines|overwrite|mixed|region prod=prim|timed|batch [n=N] [sample=1] [acked=1] tok=HEX
 *                      output under load (see mode_load)
 *   legacy item=ITEM [incp=N outcp=N]
 *                      one old-style console call checked with its getter (see mode_legacy)
 *   reflow kind=main|alt|wide wrap=1|0
 *                      indexed lines, then snapshots of the console's cells on BASE-snapshot
 *   envcheck           report ring access, handles, integrity level and AppContainer through the
 *                      console, then echo one cooked line (see mode_envcheck)
 *   tree role=R|D|G|N|A cmd=NAME [kids=LETTERS] [goptin=1] [optin=1] [proc=on|off|keep] [reader=1] [attach=PID]
 *                      one process of a process-tree arm, commanded through src/common/tree.h (see
 *                      mode_tree)
 *   shmtest n=N [die=POINT:K]
 *                      write N records; with die, kill itself at POINT of record K (points:
 *                      before-reserve after-reserve mid-payload before-publish); exit 0
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../common/ring.h"
#include "../common/tree.h"
#include "../common/wake.h"
#include "vtitems.h"

static ring_header *ring;
static volatile LONG pseq[8];
static HANDLE con_in, con_out;
static const char *in_src = "std", *out_src = "std";
static char ev_base[200];
static const char *die_point;
static LONG die_at;
static volatile LONG records_made;
static int nargs;
static char **args;

static const char *arg(const char *key, const char *dflt)
{
    size_t k = strlen(key);
    int i;
    for (i = 2; i < nargs; i++)
        if (strncmp(args[i], key, k) == 0 && args[i][k] == '=')
            return args[i] + k + 1;
    return dflt;
}

static void die_here(const char *point, LONG nth)
{
    if (die_point && nth == die_at && strcmp(point, die_point) == 0)
        TerminateProcess(GetCurrentProcess(), 77);
}

/* One record: reserve, write, publish (see ring.h). */
static void emit(int producer, const char *fmt, ...)
{
    LONG64 idx;
    ring_slot *slot;
    LARGE_INTEGER t;
    va_list ap;
    int n;
    LONG nth;

    QueryPerformanceCounter(&t);
    if (!ring)
        return;
    nth = InterlockedIncrement(&records_made);
    die_here("before-reserve", nth);
    idx = InterlockedIncrement64(&ring->reserve);
    if (idx > ring->capacity) {
        InterlockedExchange(&ring->overflow, 1);
        InterlockedIncrement64(&ring->dropped);
        return;
    }
    die_here("after-reserve", nth);
    slot = &ring->slots[idx - 1];
    slot->ticks = t.QuadPart;
    slot->producer = producer;
    slot->pseq = InterlockedIncrement(&pseq[producer & 7]);
    slot->kind = RK_TEXT;
    die_here("mid-payload", nth);
    va_start(ap, fmt);
    n = vsnprintf(slot->data, RING_DATA, fmt, ap);
    va_end(ap);
    if (n < 0)
        n = 0;
    slot->len = n < RING_DATA ? n : RING_DATA - 1;
    die_here("before-publish", nth);
    InterlockedExchange64(&slot->seq, idx);
}

static int ring_attach(const char *name)
{
    WCHAR w[256];
    HANDLE m;

    MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 256);
    m = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, w);
    if (!m)
        return 0;
    ring = (ring_header *)MapViewOfFile(m, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(ring_header));
    CloseHandle(m); /* the view keeps the mapping */
    if (!ring || ring->magic != RING_MAGIC || ring->version != RING_VERSION) {
        ring = NULL;
        return 0;
    }
    return 1;
}

static HANDLE open_ev(const char *suffix)
{
    char name[256];
    WCHAR w[256];

    if (!ev_base[0])
        return NULL;
    snprintf(name, sizeof name, "%s-%s", ev_base, suffix);
    MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 256);
    return OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, w);
}

static BOOL WINAPI on_ctrl(DWORD type)
{
    emit(3, "ctrl %lu", (unsigned long)type);
    return TRUE;
}

static void open_console(void)
{
    DWORD m, e1 = 0, e2 = 0;
    int ok_out, ok_in;

    con_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleMode(con_out, &m)) {
        con_out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_EXISTING, 0, NULL);
        e1 = con_out == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        out_src = "CONOUT$";
    }
    con_in = GetStdHandle(STD_INPUT_HANDLE);
    if (!GetConsoleMode(con_in, &m)) {
        con_in = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                             OPEN_EXISTING, 0, NULL);
        e2 = con_in == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        in_src = "CONIN$";
    }
    ok_out = GetConsoleMode(con_out, &m);
    ok_in = GetConsoleMode(con_in, &m);
    emit(1, "console out=%s out_ok=%d out_err=%lu in=%s in_ok=%d in_err=%lu", out_src, ok_out, (unsigned long)e1,
         in_src, ok_in, (unsigned long)e2);
}

static int out_n(const char *s, size_t n)
{
    DWORD w = 0, err;
    BOOL ok = WriteFile(con_out, s, (DWORD)n, &w, NULL);
    err = ok ? 0 : GetLastError();
    if (!ok || w != n)
        emit(1, "write-failed ok=%d n=%lu of=%lu err=%lu", ok, (unsigned long)w, (unsigned long)n,
             (unsigned long)err);
    return ok && w == n;
}

static int out(const char *s) { return out_n(s, strlen(s)); }

static void out_logged(const char *what, const char *s)
{
    DWORD w = 0, err;
    BOOL ok = WriteFile(con_out, s, (DWORD)strlen(s), &w, NULL);
    err = ok ? 0 : GetLastError();
    emit(1, "write %s ok=%d n=%lu err=%lu", what, ok, (unsigned long)w, (unsigned long)err);
}

/* ---------- the render catalogue ---------- */

static void item(int k)
{
    int i;

    switch (k) {
    case 1: out("hello\r\n"); break;
    case 2: out("\x1b[31mred\x1b[0m plain\r\n"); break;
    case 3: out("\x1b]0;osc-title\x07" "after\r\n"); break;
    case 4: SetConsoleTitleW(L"api-title"); out("after\r\n"); break;
    case 5: out("\x1b]8;;https://example.com/\x1b\\link\x1b]8;;\x1b\\\r\n"); break;
    case 6: out("\x1b]1337;probe=1\x07" "after\r\n"); break;
    case 7: out("\x1b[?2027hafter\r\n"); break;
    case 8: out("e\xcc\x81|\r\n"); break;
    case 9: out("\xf0\x9f\x98\x80|\r\n"); break;
    case 10: out("\xe4\xb8\xad|\r\n"); break;
    case 11: out("\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7|\r\n"); break;
    case 12: out("\x07" "after\r\n"); break;
    case 13: for (i = 0; i < 200; i++) out("x"); out("\r\n"); break;
    case 14: out("abc\rX\r\n"); break;
    case 15: out("\x1b[5;5Hpos\r\n"); break;
    case 16: out("\x1b[?1049hinalt\x1b[?1049l" "after\r\n"); break;
    case 17: out("\x1b[?1004hafter\r\n"); break;
    }
}

static void vt_on(char *line, size_t n)
{
    DWORD mode = 0;
    BOOL cp = SetConsoleOutputCP(65001);
    BOOL got = GetConsoleMode(con_out, &mode);
    BOOL set = SetConsoleMode(con_out, mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);

    emit(1, "vt cp_ok=%d get_ok=%d mode=0x%lx set_ok=%d", cp, got, (unsigned long)mode, set);
    snprintf(line, n, "<<MODE src=%s cp_ok=%d mode_ok=%d out=0x%lx vt_ok=%d>>\r\n", out_src, cp, got,
             (unsigned long)mode, set);
}

static int mode_item(int k)
{
    char line[128];

    vt_on(line, sizeof line);
    out(line);
    snprintf(line, sizeof line, "<<ITEM %02d>>", k);
    out(line);
    item(k);
    out("<<END>>\r\n");
    emit(1, "item %d done", k);
    Sleep(200);
    return 7;
}

static int mode_emit(void)
{
    char m[32], line[128];
    DWORD mode = 0;
    BOOL cp = SetConsoleOutputCP(65001), got = GetConsoleMode(con_out, &mode), set;
    int k;

    snprintf(line, sizeof line, "<<MODE src=%s cp_ok=%d mode_ok=%d out=0x%lx>>\r\n", out_src, cp, got,
             (unsigned long)mode);
    out(line);
    for (k = 1; k <= 17; k++) {
        snprintf(m, sizeof m, "<<A%02d>>", k);
        out(m);
        item(k);
    }
    set = SetConsoleMode(con_out, mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    snprintf(line, sizeof line, "<<VT set_ok=%d>>\r\n", set);
    out(line);
    for (k = 1; k <= 17; k++) {
        snprintf(m, sizeof m, "<<B%02d>>", k);
        out(m);
        item(k);
    }
    out("<<END>>\r\n");
    Sleep(200);
    return 7;
}

/* ---------- modes ---------- */

static int mode_payload(int lines)
{
    char line[32];
    int i, failures = 0;

    for (i = 0; i < lines; i++) {
        snprintf(line, sizeof line, "QX%05d\r\n", i);
        failures += !out(line);
    }
    snprintf(line, sizeof line, "QX-END %d\r\n", lines);
    failures += !out(line);
    emit(1, "payload lines=%d failures=%d", lines, failures);
    return 0;
}

static void std_report(const char *name, DWORD which, const char *mark)
{
    HANDLE h = GetStdHandle(which);
    DWORD mode = 0, type, w = 0, err = 0;
    BOOL is_con, ok = FALSE;
    char text[64];

    SetLastError(0);
    type = h && h != INVALID_HANDLE_VALUE ? GetFileType(h) : 0;
    is_con = h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode);
    if (mark) {
        snprintf(text, sizeof text, "%s-%lu\r\n", mark, (unsigned long)GetCurrentProcessId());
        ok = h && h != INVALID_HANDLE_VALUE && WriteFile(h, text, (DWORD)strlen(text), &w, NULL);
        err = ok ? 0 : GetLastError();
    }
    emit(1, "std %s handle=%s console=%d type=%lu write_ok=%d n=%lu err=%lu", name,
         !h ? "null" : h == INVALID_HANDLE_VALUE ? "invalid" : "set", is_con, (unsigned long)type, ok,
         (unsigned long)w, (unsigned long)err);
}

static int mode_stdio(void)
{
    std_report("in", STD_INPUT_HANDLE, NULL);
    std_report("out", STD_OUTPUT_HANDLE, "STDOUT-MARK");
    std_report("err", STD_ERROR_HANDLE, "STDERR-MARK");
    return 0;
}

static void set_raw_input(void)
{
    DWORD before = 0, after = 0, want;
    BOOL got = GetConsoleMode(con_in, &before), set;

    want = (before | ENABLE_EXTENDED_FLAGS) &
           ~(DWORD)(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT | ENABLE_QUICK_EDIT_MODE);
    set = SetConsoleMode(con_in, want);
    GetConsoleMode(con_in, &after);
    emit(1, "inmode get_ok=%d before=0x%lx set_ok=%d err=%lu after=0x%lx", got, (unsigned long)before, set,
         (unsigned long)(set ? 0 : GetLastError()), (unsigned long)after);
}

static int mode_scroll(void)
{
    char line[128], seen[16] = "";
    int i, got_token = 0;
    DWORD start = GetTickCount();
    SMALL_RECT src = {4, 2, 12, 5};
    COORD dst = {1, 7};
    CHAR_INFO fill;
    BOOL ok;

    vt_on(line, sizeof line);
    out(line);
    for (i = 0; i < 10; i++) {
        snprintf(line, sizeof line, "r%02d ABCDEFGHIJKLMNOP\r\n", i);
        out(line);
    }
    set_raw_input();
    emit(1, "READY");
    while (!got_token && GetTickCount() - start < 10000) {
        WCHAR w[16];
        DWORD n = 0, k;
        if (WaitForSingleObject(con_in, 100) != WAIT_OBJECT_0)
            continue;
        if (!ReadConsoleW(con_in, w, 16, &n, NULL)) {
            emit(1, "read-error %lu", (unsigned long)GetLastError());
            break;
        }
        for (k = 0; k < n; k++) {
            size_t l = strlen(seen);
            if (l >= sizeof seen - 1) {
                memmove(seen, seen + 1, l);
                l--;
            }
            seen[l] = (char)(w[k] < 128 ? w[k] : '?');
            seen[l + 1] = 0;
            if (strstr(seen, "ZQ7"))
                got_token = 1;
        }
    }
    emit(1, "token seen=%d after_ms=%lu", got_token, (unsigned long)(GetTickCount() - start));
    fill.Char.UnicodeChar = L'#';
    fill.Attributes = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE;
    ok = ScrollConsoleScreenBufferW(con_out, &src, NULL, dst, &fill);
    emit(1, "scrolled ok=%d err=%lu", ok, (unsigned long)(ok ? 0 : GetLastError()));
    out("\x1b[12;1H<<SCROLLED>>\r\n");
    Sleep(300);
    return 9;
}

static int mode_stdin(int use_console)
{
    char buf[256];
    WCHAR wbuf[256];
    DWORD n = 0, m = 0;
    BOOL ok;

    GetConsoleMode(con_in, &m);
    emit(1, "inmode mode=0x%lx", (unsigned long)m);
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    emit(1, "READY %s", use_console ? "readconsole" : "readfile");
    for (;;) {
        if (use_console)
            ok = ReadConsoleW(con_in, wbuf, 256, &n, NULL);
        else
            ok = ReadFile(con_in, buf, sizeof buf, &n, NULL);
        if (!ok) {
            emit(1, "read-error %lu", (unsigned long)GetLastError());
            return 3;
        }
        if (n == 0) {
            emit(1, "read-eof");
            return 0;
        }
        emit(1, "read n=%lu", (unsigned long)n);
    }
}

/* ---------- watch ---------- */

static DWORD WINAPI input_main(LPVOID unused)
{
    INPUT_RECORD rec[16];
    DWORD n, i;

    for (;;) {
        if (!ReadConsoleInputW(con_in, rec, 16, &n)) {
            emit(2, "input-error %lu", (unsigned long)GetLastError());
            return 0;
        }
        for (i = 0; i < n; i++) {
            INPUT_RECORD *r = &rec[i];
            switch (r->EventType) {
            case WINDOW_BUFFER_SIZE_EVENT:
                emit(2, "event winsize %dx%d", r->Event.WindowBufferSizeEvent.dwSize.X,
                     r->Event.WindowBufferSizeEvent.dwSize.Y);
                break;
            case FOCUS_EVENT:
                emit(2, "event focus %d", r->Event.FocusEvent.bSetFocus);
                break;
            case MENU_EVENT:
                emit(2, "event menu %u", r->Event.MenuEvent.dwCommandId);
                break;
            case KEY_EVENT:
                emit(2, "event key down=%d rep=%u vk=0x%x sc=0x%x ch=0x%x cks=0x%lx", r->Event.KeyEvent.bKeyDown,
                     r->Event.KeyEvent.wRepeatCount, r->Event.KeyEvent.wVirtualKeyCode,
                     r->Event.KeyEvent.wVirtualScanCode, r->Event.KeyEvent.uChar.UnicodeChar,
                     (unsigned long)r->Event.KeyEvent.dwControlKeyState);
                break;
            case MOUSE_EVENT:
                emit(2, "event mouse x=%d y=%d buttons=0x%lx cks=0x%lx flags=0x%lx",
                     r->Event.MouseEvent.dwMousePosition.X, r->Event.MouseEvent.dwMousePosition.Y,
                     (unsigned long)r->Event.MouseEvent.dwButtonState,
                     (unsigned long)r->Event.MouseEvent.dwControlKeyState,
                     (unsigned long)r->Event.MouseEvent.dwEventFlags);
                break;
            default:
                emit(2, "event type=%u", r->EventType);
            }
        }
    }
}

static void row_text(SHORT row, char *outp, size_t n, BOOL *ok, DWORD *err)
{
    WCHAR w[41];
    DWORD got = 0;
    COORD at;
    int i;

    at.X = 0;
    at.Y = row;
    *ok = ReadConsoleOutputCharacterW(con_out, w, 40, at, &got);
    *err = *ok ? 0 : GetLastError();
    if (!*ok)
        got = 0;
    w[got] = 0;
    for (i = (int)got - 1; i >= 0 && w[i] == L' '; i--)
        w[i] = 0;
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, outp, (int)n, NULL, NULL))
        outp[0] = 0;
}

static void window_state(char *s, size_t n)
{
    HWND w = GetConsoleWindow();
    DWORD werr = w ? 0 : GetLastError();

    if (!w) {
        snprintf(s, n, "hwnd=none err=%lu", (unsigned long)werr);
        return;
    }
    if (!IsWindow(w)) {
        snprintf(s, n, "hwnd=%p iswindow=0", (void *)w);
        return;
    }
    snprintf(s, n, "hwnd=%p iswindow=1 visible=%d iconic=%d style=0x%llx owner=%p parent=%p", (void *)w,
             IsWindowVisible(w) ? 1 : 0, IsIconic(w) ? 1 : 0, (unsigned long long)GetWindowLongPtrW(w, GWL_STYLE),
             (void *)GetWindow(w, GW_OWNER), (void *)GetAncestor(w, GA_PARENT));
}

static void buffer_info(char *s, size_t n)
{
    CONSOLE_SCREEN_BUFFER_INFO bi;
    BOOL ok;

    memset(&bi, 0, sizeof bi);
    ok = GetConsoleScreenBufferInfo(con_out, &bi);
    if (!ok)
        snprintf(s, n, "ok=0 err=%lu", (unsigned long)GetLastError());
    else
        snprintf(s, n, "ok=1 window=%d,%d,%d,%d buffer=%dx%d cursor=%d,%d", bi.srWindow.Left, bi.srWindow.Top,
                 bi.srWindow.Right, bi.srWindow.Bottom, bi.dwSize.X, bi.dwSize.Y, bi.dwCursorPosition.X,
                 bi.dwCursorPosition.Y);
}

static void rows_state(int from, int to, char *s, size_t n)
{
    int r;
    size_t len = 0;

    s[0] = 0;
    for (r = from; r <= to && len + 60 < n; r++) {
        char t[96];
        BOOL ok;
        DWORD err;
        row_text((SHORT)r, t, sizeof t, &ok, &err);
        if (ok)
            len += (size_t)snprintf(s + len, n - len, "%s%d='%s'", r == from ? "" : " ", r, t);
        else
            len += (size_t)snprintf(s + len, n - len, "%s%d=!%lu", r == from ? "" : " ", r, (unsigned long)err);
    }
}

static void watch_setup(const char *setup)
{
    char line[64];
    int i;
    COORD c;
    BOOL ok;

    if (strcmp(setup, "lines") == 0) {
        for (i = 1; i <= 5; i++) {
            snprintf(line, sizeof line, "line%d\r\n", i);
            out(line);
        }
        emit(1, "setup lines");
        return;
    }
    for (i = 0; i < 10; i++) {
        snprintf(line, sizeof line, "row%02d-%c%c%c%c\r\n", i, 'a' + i, 'a' + i, 'a' + i, 'a' + i);
        out(line);
    }
    c.X = 3;
    c.Y = strcmp(setup, "clear-row0") == 0 ? 0 : strcmp(setup, "clear-blank") == 0 ? 14 : 4;
    if (strcmp(setup, "clear-blank") == 0)
        c.X = 0;
    ok = SetConsoleCursorPosition(con_out, c);
    emit(1, "setup %s cursor=%d,%d set_ok=%d err=%lu", setup, c.X, c.Y, ok, (unsigned long)(ok ? 0 : GetLastError()));
}

static int mode_watch(void)
{
    const char *kind = arg("kind", "events"), *setup = arg("setup", "lines");
    DWORD delay = (DWORD)atoi(arg("delay", "0")), before = 0, after = 0, start;
    HANDLE ev[3];
    int challenge = 0, nev = 0, poll_window, poll_buffer, i;
    char last_w[256] = "", last_b[160] = "", last_r[256] = "", now[256];
    BOOL got, set;

    watch_setup(setup);
    got = GetConsoleMode(con_in, &before);
    set = SetConsoleMode(con_in, (before | ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS) & ~(DWORD)ENABLE_QUICK_EDIT_MODE);
    GetConsoleMode(con_in, &after);
    emit(1, "inmode get_ok=%d before=0x%lx set_ok=%d after=0x%lx", got, (unsigned long)before, set,
         (unsigned long)after);
    if (!CreateThread(NULL, 0, input_main, NULL, 0, NULL))
        emit(1, "input-thread-failed %lu", (unsigned long)GetLastError());
    ev[0] = open_ev("challenge");
    ev[1] = open_ev("snapshot");
    ev[2] = open_ev("stop");
    for (i = 0; i < 3; i++)
        nev += ev[i] != NULL;
    emit(1, "events opened=%d", nev);
    poll_window = strcmp(kind, "events") != 0;
    poll_buffer = strcmp(kind, "poll") == 0 || strcmp(kind, "polllate") == 0;
    emit(1, "READY kind=%s setup=%s", kind, setup);
    start = GetTickCount();
    while (GetTickCount() - start < 60000) {
        DWORD w = nev == 3 ? WaitForMultipleObjects(3, ev, FALSE, 25) : (Sleep(25), WAIT_TIMEOUT);

        if (w == WAIT_OBJECT_0) {
            char m[48];
            snprintf(m, sizeof m, "CHALLENGE-%d\r\n", ++challenge);
            out_logged(m, m);
            continue;
        }
        if (w == WAIT_OBJECT_0 + 1) {
            char b[160], r[600];
            buffer_info(b, sizeof b);
            emit(1, "snapshot buffer %s", b);
            rows_state(0, 7, r, sizeof r);
            emit(1, "snapshot rows %.*s", RING_DATA - 24, r);
            rows_state(8, 15, r, sizeof r);
            emit(1, "snapshot rows %.*s", RING_DATA - 24, r);
            window_state(b, sizeof b);
            emit(1, "snapshot window %s", b);
            continue;
        }
        if (w == WAIT_OBJECT_0 + 2) {
            emit(1, "stop");
            return 8;
        }
        if (poll_window) {
            window_state(now, sizeof now);
            if (strcmp(now, last_w)) {
                emit(1, "state window %s", now);
                strcpy(last_w, now);
            }
            rows_state(0, 1, now, sizeof now);
            if (strcmp(now, last_r)) {
                emit(1, "state rows %s", now);
                strcpy(last_r, now);
            }
        }
        if (poll_buffer && (strcmp(kind, "poll") == 0 || GetTickCount() - start >= delay)) {
            buffer_info(now, sizeof now);
            if (strcmp(now, last_b)) {
                emit(1, "state buffer %s", now);
                strcpy(last_b, now);
            }
        }
    }
    emit(1, "timeout");
    return 8;
}

/* ---------- read: what each read API returns for terminal input ---------- */

enum { API_READFILE = 0, API_READCONSOLE, API_READINPUT };

typedef struct {
    int api, pend;
    DWORD cap, unit;
    unsigned char *buf;
    HANDLE go;
    unsigned long hash;      /* running FNV-1a over everything read */
    unsigned long long total; /* units read */
    volatile LONG detail;     /* records left for data detail (rx, ev) */
    int quiet;                /* after this many reads, record only every 64th (0: all) */
    int tail;                 /* record the last 64 bytes of reads over 64 bytes (rt) */
    volatile LONG nreads;
    HANDLE cancel_done;       /* sync=1: set when CancelSynchronousIo returns */
    volatile LONG cancelling; /* sync=1: 1 while the main thread is inside CancelSynchronousIo */
} reader_t;

static unsigned long fnv(unsigned long h, const void *p, size_t n)
{
    const unsigned char *b = p;
    while (n--)
        h = ((h ^ *b++) * 16777619UL) & 0xffffffffUL;
    return h;
}

static void hexs(char *out, size_t cap, const unsigned char *b, size_t n)
{
    static const char d[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n && 2 * i + 2 < cap; i++) {
        out[2 * i] = d[b[i] >> 4];
        out[2 * i + 1] = d[b[i] & 15];
    }
    out[2 * i] = 0;
}

static int take_detail(reader_t *r)
{
    return InterlockedDecrement(&r->detail) >= 0;
}

static void emit_record(int k, int i, const INPUT_RECORD *r)
{
    switch (r->EventType) {
    case KEY_EVENT:
        emit(1, "ev k=%d i=%d key d=%d r=%u vk=0x%x sc=0x%x ch=0x%x cks=0x%lx", k, i, r->Event.KeyEvent.bKeyDown,
             r->Event.KeyEvent.wRepeatCount, r->Event.KeyEvent.wVirtualKeyCode, r->Event.KeyEvent.wVirtualScanCode,
             r->Event.KeyEvent.uChar.UnicodeChar, (unsigned long)r->Event.KeyEvent.dwControlKeyState);
        break;
    case MOUSE_EVENT:
        emit(1, "ev k=%d i=%d mouse x=%d y=%d b=0x%lx cks=0x%lx f=0x%lx", k, i, r->Event.MouseEvent.dwMousePosition.X,
             r->Event.MouseEvent.dwMousePosition.Y, (unsigned long)r->Event.MouseEvent.dwButtonState,
             (unsigned long)r->Event.MouseEvent.dwControlKeyState, (unsigned long)r->Event.MouseEvent.dwEventFlags);
        break;
    case WINDOW_BUFFER_SIZE_EVENT:
        emit(1, "ev k=%d i=%d size %dx%d", k, i, r->Event.WindowBufferSizeEvent.dwSize.X,
             r->Event.WindowBufferSizeEvent.dwSize.Y);
        break;
    case FOCUS_EVENT:
        emit(1, "ev k=%d i=%d focus %d", k, i, r->Event.FocusEvent.bSetFocus);
        break;
    case MENU_EVENT:
        emit(1, "ev k=%d i=%d menu %u", k, i, r->Event.MenuEvent.dwCommandId);
        break;
    default:
        emit(1, "ev k=%d i=%d type=%u", k, i, r->EventType);
    }
}

/* What a record contributes to the hash: the fields that carry input. */
static unsigned long record_hash(unsigned long h, const INPUT_RECORD *r)
{
    WORD t = r->EventType;
    h = fnv(h, &t, sizeof t);
    if (t == KEY_EVENT) {
        const KEY_EVENT_RECORD *k = &r->Event.KeyEvent;
        h = fnv(h, &k->bKeyDown, sizeof k->bKeyDown);
        h = fnv(h, &k->wRepeatCount, sizeof k->wRepeatCount);
        h = fnv(h, &k->wVirtualKeyCode, sizeof k->wVirtualKeyCode);
        h = fnv(h, &k->uChar.UnicodeChar, sizeof k->uChar.UnicodeChar);
        h = fnv(h, &k->dwControlKeyState, sizeof k->dwControlKeyState);
    } else if (t == MOUSE_EVENT) {
        h = fnv(h, &r->Event.MouseEvent, sizeof r->Event.MouseEvent);
    } else if (t == FOCUS_EVENT) {
        h = fnv(h, &r->Event.FocusEvent.bSetFocus, sizeof r->Event.FocusEvent.bSetFocus);
    }
    return h;
}

/* One read's record: rd with the read's own hash h, the running hash H and total, and its first
 * 64 bytes (32 UTF-16 units) as hex; then rx records of 96 bytes each for reads up to 512 bytes,
 * or ev records (at most 128) for input records, while the detail budget lasts. */
static void emit_read(reader_t *r, int k, BOOL ok, DWORD n, DWORD err, LONG64 t0, LONG64 t1)
{
    char hx[200];
    size_t nbytes = ok && r->api != API_READINPUT ? (size_t)n * r->unit : 0, off, first;
    unsigned long h = 2166136261UL;
    DWORD i;

    if (ok && r->api != API_READINPUT) {
        h = fnv(h, r->buf, nbytes);
        r->hash = fnv(r->hash, r->buf, nbytes);
        r->total += n;
    } else if (ok) {
        for (i = 0; i < n; i++) {
            h = record_hash(h, (INPUT_RECORD *)r->buf + i);
            r->hash = record_hash(r->hash, (INPUT_RECORD *)r->buf + i);
        }
        r->total += n;
    }
    InterlockedIncrement(&r->nreads);
    if (r->quiet && k > r->quiet && k % 64)
        return;
    first = nbytes < 64 ? nbytes : 64;
    hexs(hx, sizeof hx, r->buf, first);
    emit(1, "rd k=%d ok=%d n=%lu err=%lu t0=%lld t1=%lld h=%08lx H=%08lx tot=%llu x=%s", k, ok, (unsigned long)n,
         (unsigned long)err, t0, t1, h, r->hash, r->total, hx);
    if (r->tail && nbytes > 64 && take_detail(r)) {
        hexs(hx, sizeof hx, r->buf + nbytes - 64, 64);
        emit(1, "rt k=%d o=%lu x=%s", k, (unsigned long)(nbytes - 64), hx);
    }
    if (nbytes <= 512)
        for (off = first; off < nbytes && take_detail(r); off += 96) {
            size_t m = nbytes - off < 96 ? nbytes - off : 96;
            hexs(hx, sizeof hx, r->buf + off, m);
            emit(1, "rx k=%d o=%lu x=%s", k, (unsigned long)off, hx);
        }
    if (ok && r->api == API_READINPUT)
        for (i = 0; i < n && i < 128 && take_detail(r); i++)
            emit_record(k, (int)i, (INPUT_RECORD *)r->buf + i);
}

static DWORD WINAPI reader_thread(LPVOID p)
{
    reader_t *r = p;
    int k, bad = 0;

    for (k = 1;; k++) {
        LARGE_INTEGER t0, t1;
        DWORD n = 0, err;
        BOOL ok;

        if (!r->pend)
            WaitForSingleObject(r->go, INFINITE);
        QueryPerformanceCounter(&t0);
        if (r->api == API_READFILE)
            ok = ReadFile(con_in, r->buf, r->cap, &n, NULL);
        else if (r->api == API_READCONSOLE)
            ok = ReadConsoleW(con_in, r->buf, r->cap, &n, NULL);
        else
            ok = ReadConsoleInputW(con_in, (INPUT_RECORD *)r->buf, r->cap, &n);
        QueryPerformanceCounter(&t1);
        err = ok ? 0 : GetLastError();
        emit_read(r, k, ok, n, err, t0.QuadPart, t1.QuadPart);
        if (r->cancel_done && InterlockedCompareExchange(&r->cancelling, 0, 0)) {
            /* sync=1: while a CancelSynchronousIo is in progress, the next read waits for it to return
             * (whatever this read returned: a cancelled ReadConsoleW succeeds with 0 characters) */
            LARGE_INTEGER w0, w1;
            DWORD wr;
            QueryPerformanceCounter(&w0);
            wr = WaitForSingleObject(r->cancel_done, 5000);
            QueryPerformanceCounter(&w1);
            emit(1, "sync-wait k=%d got=%d t0=%lld t1=%lld", k, wr == WAIT_OBJECT_0, w0.QuadPart, w1.QuadPart);
        }
        bad = ok && n > 0 ? 0 : bad + 1;
        if (bad >= 200) {
            emit(1, "reader-stopped k=%d", k);
            return 0;
        }
        if (bad >= 20)
            Sleep(50);
    }
}

static DWORD read_mode_bits(const char *mode, DWORD dflt)
{
    const DWORD base = ENABLE_EXTENDED_FLAGS; /* QuickEdit off */
    if (strcmp(mode, "raw") == 0 || strcmp(mode, "rec") == 0)
        return base;
    if (strcmp(mode, "vt") == 0 || strcmp(mode, "recvt") == 0)
        return base | ENABLE_VIRTUAL_TERMINAL_INPUT;
    if (strcmp(mode, "proc") == 0)
        return base | ENABLE_PROCESSED_INPUT;
    if (strcmp(mode, "cooked") == 0)
        return (dflt & ~(DWORD)(ENABLE_QUICK_EDIT_MODE | ENABLE_VIRTUAL_TERMINAL_INPUT)) | base | ENABLE_PROCESSED_INPUT |
               ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT;
    if (strcmp(mode, "recmw") == 0)
        return base | ENABLE_MOUSE_INPUT | ENABLE_WINDOW_INPUT;
    return dflt;
}

static size_t unhex(const char *h, unsigned char *out, size_t cap)
{
    size_t n = 0;
    while (h[0] && h[1] && n < cap) {
        unsigned v = 0;
        int i;
        for (i = 0; i < 2; i++) {
            char c = h[i];
            v = v * 16 + (unsigned)(c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0);
        }
        out[n++] = (unsigned char)v;
        h += 2;
    }
    return n;
}

static void emit_cursor(const char *what)
{
    CONSOLE_SCREEN_BUFFER_INFO bi;
    BOOL ok = GetConsoleScreenBufferInfo(con_out, &bi);
    emit(1, "cursor %s ok=%d x=%d y=%d w=%d h=%d top=%d", what, ok, ok ? bi.dwCursorPosition.X : -1,
         ok ? bi.dwCursorPosition.Y : -1, ok ? bi.srWindow.Right - bi.srWindow.Left + 1 : -1,
         ok ? bi.srWindow.Bottom - bi.srWindow.Top + 1 : -1, ok ? bi.srWindow.Top : -1);
}

/* read api=readfile|readconsole|readinput mode=raw|vt|proc|cooked|rec|recmw|recvt
 *      [regime=pend|queue] [cp=65001|keep] [ocp=N] [cap=N] [vtout=1] [qhex=HEX] [detail=N] [quiet=N]
 *      [tail=1] [modes=HEX,HEX,...]
 * A reader thread records every read (rd, with rx or ev detail). In regime pend it re-enters the
 * read as soon as one returns, so a read is always pending when the host writes; in regime queue
 * it does one read per BASE-go. BASE-challenge cancels the pending read with CancelSynchronousIo
 * (only the cancellation arms use it); BASE-stop records the totals and exits. vtout=1 sets UTF-8
 * output with VT processing. On each BASE-snapshot the child records its cursor, writes the qhex
 * bytes (if any) to its output, checks the write and records the cursor again. With modes, each
 * BASE-snapshot instead sets the console's input mode to the next value of the list and records the
 * mode read back (cm), until the list is used up. detail limits the rx and ev records; after quiet
 * reads only every 64th read is recorded (the totals stay exact). */
static int mode_read(void)
{
    const char *apis = arg("api", "readfile"), *mode = arg("mode", "raw"), *regime = arg("regime", "pend");
    const char *cps = arg("cp", "65001");
    DWORD dflt = 0, want, after = 0;
    UINT cp0 = GetConsoleCP(), ocp0 = GetConsoleOutputCP();
    BOOL got, set, cpset = TRUE;
    static reader_t r;
    HANDLE ev[3], thread;
    unsigned char q[256];
    size_t nq;
    DWORD modes[32];
    int nmodes = 0, mode_i = 0;
    char modes_arg[256], *mtok;

    snprintf(modes_arg, sizeof modes_arg, "%s", arg("modes", ""));
    for (mtok = strtok(modes_arg, ","); mtok && nmodes < 32; mtok = strtok(NULL, ","))
        modes[nmodes++] = (DWORD)strtoul(mtok, NULL, 16);
    memset(&r, 0, sizeof r);
    r.api = strcmp(apis, "readconsole") == 0 ? API_READCONSOLE
            : strcmp(apis, "readinput") == 0 ? API_READINPUT
                                             : API_READFILE;
    r.pend = strcmp(regime, "pend") == 0;
    r.unit = r.api == API_READFILE ? 1 : r.api == API_READCONSOLE ? sizeof(WCHAR) : sizeof(INPUT_RECORD);
    r.cap = (DWORD)atoi(arg("cap", r.api == API_READINPUT ? "64" : "256"));
    r.buf = calloc(r.cap ? r.cap : 1, r.unit);
    r.hash = 2166136261UL;
    r.detail = atoi(arg("detail", "6000"));
    r.quiet = atoi(arg("quiet", "0"));
    r.tail = atoi(arg("tail", "0"));
    r.go = open_ev("go");
    if (strcmp(arg("sync", "0"), "1") == 0)
        r.cancel_done = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (strcmp(cps, "keep") != 0)
        cpset = SetConsoleCP((UINT)atoi(cps));
    if (atoi(arg("ocp", "0")))
        emit(1, "ocp set=%s set_ok=%d now=%u", arg("ocp", "0"), SetConsoleOutputCP((UINT)atoi(arg("ocp", "0"))),
             GetConsoleOutputCP());
    if (atoi(arg("vtout", "0"))) {
        DWORD om = 0, oa = 0;
        BOOL ocp = SetConsoleOutputCP(65001), og = GetConsoleMode(con_out, &om), os;
        os = SetConsoleMode(con_out, om | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        GetConsoleMode(con_out, &oa);
        emit(1, "outmode get_ok=%d default=0x%lx set_ok=%d err=%lu after=0x%lx ocp_ok=%d ocp=%u", og,
             (unsigned long)om, os, (unsigned long)(os ? 0 : GetLastError()), (unsigned long)oa, ocp,
             GetConsoleOutputCP());
    }
    nq = unhex(arg("qhex", ""), q, sizeof q);
    got = GetConsoleMode(con_in, &dflt);
    want = read_mode_bits(mode, dflt);
    set = SetConsoleMode(con_in, want);
    GetConsoleMode(con_in, &after);
    emit(1, "inmode api=%s mode=%s regime=%s get_ok=%d default=0x%lx want=0x%lx set_ok=%d err=%lu after=0x%lx", apis,
         mode, regime, got, (unsigned long)dflt, (unsigned long)want, set, (unsigned long)(set ? 0 : GetLastError()),
         (unsigned long)after);
    emit(1, "cp default=%u out_default=%u set=%s set_ok=%d now=%u cap=%lu kl=%08lx acp=%u oemcp=%u", cp0, ocp0, cps,
         cpset, GetConsoleCP(), (unsigned long)r.cap, (unsigned long)(ULONG_PTR)GetKeyboardLayout(0), GetACP(),
         GetOEMCP());
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    ev[0] = open_ev("stop");
    ev[1] = open_ev("challenge");
    ev[2] = open_ev("snapshot");
    if (!r.buf || !r.go || !ev[0] || !ev[1] || !ev[2]) {
        emit(1, "read-setup-failed err=%lu", (unsigned long)GetLastError());
        return 11;
    }
    thread = CreateThread(NULL, 0, reader_thread, &r, 0, NULL);
    if (!thread) {
        emit(1, "read-setup-failed err=%lu", (unsigned long)GetLastError());
        return 11;
    }
    emit(1, "READY read");
    for (;;) {
        DWORD w = WaitForMultipleObjects(3, ev, FALSE, 300000);
        if (w == WAIT_OBJECT_0 + 2 && mode_i < nmodes) {
            LARGE_INTEGER t0, t1;
            DWORD now = 0, e;
            BOOL ok, g;
            QueryPerformanceCounter(&t0);
            ok = SetConsoleMode(con_in, modes[mode_i]);
            e = ok ? 0 : GetLastError();
            QueryPerformanceCounter(&t1);
            g = GetConsoleMode(con_in, &now);
            mode_i++;
            emit(1, "cm i=%d want=0x%lx ok=%d err=%lu mode_ok=%d mode=0x%lx t0=%lld t1=%lld", mode_i,
                 (unsigned long)modes[mode_i - 1], ok, (unsigned long)e, g, (unsigned long)now, t0.QuadPart,
                 t1.QuadPart);
            continue;
        }
        if (w == WAIT_OBJECT_0 + 2) {
            LARGE_INTEGER t0, t1;
            DWORD wr = 0;
            BOOL ok = TRUE;
            emit_cursor("before");
            QueryPerformanceCounter(&t0);
            if (nq)
                ok = WriteFile(con_out, q, (DWORD)nq, &wr, NULL);
            QueryPerformanceCounter(&t1);
            emit(1, "qw ok=%d n=%lu written=%lu err=%lu t0=%lld t1=%lld", ok, (unsigned long)nq, (unsigned long)wr,
                 (unsigned long)(ok ? 0 : GetLastError()), t0.QuadPart, t1.QuadPart);
            emit_cursor("after");
            continue;
        }
        if (w == WAIT_OBJECT_0 + 1) {
            LARGE_INTEGER t;
            BOOL c;
            if (r.cancel_done) {
                ResetEvent(r.cancel_done);
                InterlockedExchange(&r.cancelling, 1);
            }
            QueryPerformanceCounter(&t);
            c = CancelSynchronousIo(thread);
            if (r.cancel_done) {
                InterlockedExchange(&r.cancelling, 0);
                SetEvent(r.cancel_done);
            }
            emit(1, "cancel ok=%d err=%lu t=%lld", c, (unsigned long)(c ? 0 : GetLastError()), t.QuadPart);
            continue;
        }
        emit(1, "%s total=%llu H=%08lx reads=%ld", w == WAIT_OBJECT_0 ? "stop" : "timeout", r.total, r.hash,
             (long)r.nreads);
        ExitProcess(w == WAIT_OBJECT_0 ? 0 : 12);
    }
}

/* ---------- wake: single-byte reads, timed by the host ---------- */

static HANDLE wake_stop;

static DWORD WINAPI wake_watch(LPVOID unused)
{
    (void)unused;
    WaitForSingleObject(wake_stop, INFINITE);
    emit(1, "stop");
    ExitProcess(0);
}

/* wake api=readfile|readconsole|readinput regime=queue|entry|offset|settled|cpr wake=NAME [hold_us=N]
 * Reads one at a time and publishes each in the shared table (src/common/wake.h). Before each read
 * it stores the read number and time in armed_r and t_armed and sets BASE-challenge ("armed");
 * after it, fills the slot, publishes last_r and sets BASE-snapshot ("done"). Regime queue: one
 * read per BASE-go. Regime offset: enters the read hold_us after arming. Regime cpr (VT input and
 * output on): on each BASE-go writes ESC[6n, then reads until a read holds the reply's final R
 * (or the host's rescue byte Z). Exits on BASE-stop. */
static int mode_wake(void)
{
    const char *apis = arg("api", "readfile"), *regime = arg("regime", "entry");
    WCHAR wname[200];
    HANDLE m, armed, done, go;
    wake_ctl *ctl;
    int api = strcmp(apis, "readconsole") == 0 ? API_READCONSOLE : strcmp(apis, "readinput") == 0 ? API_READINPUT
                                                                                                    : API_READFILE;
    int queue = strcmp(regime, "queue") == 0, offset = strcmp(regime, "offset") == 0, cpr = strcmp(regime, "cpr") == 0;
    int need_query = 1;
    LARGE_INTEGER qpf;
    LONG64 hold, r;
    DWORD want, after = 0, omode = 0;
    BOOL set, oset = TRUE;
    static unsigned char buf[64 * sizeof(INPUT_RECORD)];

    QueryPerformanceFrequency(&qpf);
    hold = (LONG64)atoi(arg("hold_us", "1000")) * qpf.QuadPart / 1000000;
    MultiByteToWideChar(CP_UTF8, 0, arg("wake", ""), -1, wname, 200);
    m = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, wname);
    ctl = m ? (wake_ctl *)MapViewOfFile(m, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(wake_ctl)) : NULL;
    armed = open_ev("challenge");
    done = open_ev("snapshot");
    go = open_ev("go");
    wake_stop = open_ev("stop");
    if (!ctl || ctl->magic != WAKE_MAGIC || !armed || !done || !go || !wake_stop) {
        emit(1, "wake-setup-failed err=%lu", (unsigned long)GetLastError());
        return 11;
    }
    SetConsoleCP(65001);
    want = ENABLE_EXTENDED_FLAGS | (cpr ? ENABLE_VIRTUAL_TERMINAL_INPUT : 0);
    set = SetConsoleMode(con_in, want);
    GetConsoleMode(con_in, &after);
    if (cpr) {
        SetConsoleOutputCP(65001);
        GetConsoleMode(con_out, &omode);
        oset = SetConsoleMode(con_out, omode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
    emit(1, "wakemode api=%s regime=%s set_ok=%d after=0x%lx out_set_ok=%d hold=%lld", apis, regime, set,
         (unsigned long)after, oset, hold);
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    CreateThread(NULL, 0, wake_watch, NULL, 0, NULL);
    emit(1, "READY wake");
    for (r = 1;; r++) {
        LARGE_INTEGER ta, t0, t1, now;
        DWORD n = 0, err, i;
        BOOL ok;
        wake_read *w = &ctl->reads[r % WAKE_SLOTS];

        if (queue || (cpr && need_query))
            WaitForSingleObject(go, INFINITE);
        QueryPerformanceCounter(&ta);
        InterlockedExchange64(&ctl->t_armed, ta.QuadPart);
        InterlockedExchange64(&ctl->armed_r, r);
        SetEvent(armed);
        if (offset)
            do
                QueryPerformanceCounter(&now);
            while (now.QuadPart < ta.QuadPart + hold);
        if (cpr && need_query) {
            DWORD wr = 0;
            WriteFile(con_out, "\x1b[6n", 4, &wr, NULL);
            need_query = 0;
        }
        QueryPerformanceCounter(&t0);
        if (api == API_READFILE)
            ok = ReadFile(con_in, buf, 64, &n, NULL);
        else if (api == API_READCONSOLE)
            ok = ReadConsoleW(con_in, buf, 32, &n, NULL);
        else
            ok = ReadConsoleInputW(con_in, (INPUT_RECORD *)buf, 16, &n);
        QueryPerformanceCounter(&t1);
        err = ok ? 0 : GetLastError();
        w->r = r;
        w->t_armed = ta.QuadPart;
        w->t_enter = t0.QuadPart;
        w->t_return = t1.QuadPart;
        w->ok = ok;
        w->err = (LONG)err;
        w->n = (LONG)n;
        if (!ok) {
            w->len = 0;
        } else if (api == API_READINPUT) {
            for (i = 0; i < n && 4 * i + 4 <= WAKE_DATA; i++) {
                INPUT_RECORD *ir = (INPUT_RECORD *)buf + i;
                w->data[4 * i] = (unsigned char)ir->EventType;
                w->data[4 * i + 1] = ir->EventType == KEY_EVENT ? (unsigned char)ir->Event.KeyEvent.bKeyDown : 0;
                w->data[4 * i + 2] = ir->EventType == KEY_EVENT ? (unsigned char)(ir->Event.KeyEvent.uChar.UnicodeChar & 0xff) : 0;
                w->data[4 * i + 3] = ir->EventType == KEY_EVENT ? (unsigned char)(ir->Event.KeyEvent.uChar.UnicodeChar >> 8) : 0;
            }
            w->len = (LONG)(4 * i);
        } else {
            DWORD nb = api == API_READCONSOLE ? 2 * n : n;
            w->len = (LONG)(nb < WAKE_DATA ? nb : WAKE_DATA);
            memcpy(w->data, buf, (size_t)w->len);
        }
        if (cpr && ok)
            for (i = 0; i < (DWORD)w->len; i++) {
                unsigned char ch = w->data[i];
                if (api == API_READINPUT && ((i & 3) != 2 || !w->data[i - 1]))
                    continue; /* records: the character of a key-down */
                if (api == API_READCONSOLE && (i & 1))
                    continue;
                if (ch == 'R' || ch == 'Z')
                    need_query = 1;
            }
        InterlockedExchange64(&ctl->last_r, r);
        SetEvent(done);
        if (!ok && err != ERROR_OPERATION_ABORTED)
            Sleep(20);
    }
}

/* ---------- flood and handler: for the shutdown probe ---------- */

/* flood wake=NAME [chunk=N]
 * Writes lines of text in chunks of N bytes (default 4096) as fast as the console takes them,
 * never reading input. Each write is published in the shared flood_ctl (src/common/wake.h)
 * before and after it; ring records only for the first four writes, every 1024th and failures.
 * After 50 failed writes in a row it records flood-stop and waits. */
/* flood probe=1: a second thread calls console functions every 100 ms and records each call's entry
 * and return ("pq"), so a call that does not return while the output is blocked shows as an entry
 * with no return. */
static DWORD WINAPI console_probe_thread(LPVOID unused)
{
    static const char *names[3] = {"GetConsoleMode", "GetConsoleScreenBufferInfo", "GetNumberOfConsoleInputEvents"};
    int k;
    (void)unused;
    for (k = 1;; k++) {
        int which = (k - 1) % 3;
        DWORD m = 0;
        CONSOLE_SCREEN_BUFFER_INFO bi;
        BOOL ok;
        emit(4, "pq k=%d api=%s enter", k, names[which]);
        if (which == 0)
            ok = GetConsoleMode(con_in, &m);
        else if (which == 1)
            ok = GetConsoleScreenBufferInfo(con_out, &bi);
        else
            ok = GetNumberOfConsoleInputEvents(con_in, &m);
        emit(4, "pq k=%d api=%s ret ok=%d err=%lu", k, names[which], ok, (unsigned long)(ok ? 0 : GetLastError()));
        Sleep(100);
    }
}

static int mode_flood(void)
{
    WCHAR wname[200];
    HANDLE m;
    flood_ctl *c;
    DWORD chunk = (DWORD)atoi(arg("chunk", "4096")), i;
    char *buf;
    LONG64 k;
    int fails = 0;

    MultiByteToWideChar(CP_UTF8, 0, arg("wake", ""), -1, wname, 200);
    m = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, wname);
    c = m ? (flood_ctl *)MapViewOfFile(m, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(flood_ctl)) : NULL;
    buf = malloc(chunk ? chunk : 1);
    if (!c || c->magic != FLOOD_MAGIC || !buf || chunk < 2) {
        emit(1, "flood-setup-failed err=%lu", (unsigned long)GetLastError());
        return 11;
    }
    for (i = 0; i < chunk; i++)
        buf[i] = (char)('0' + i % 10);
    for (i = 78; i < chunk; i += 80) {
        buf[i] = '\r';
        buf[i + 1 < chunk ? i + 1 : i] = '\n';
    }
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    if (strcmp(arg("probe", "0"), "1") == 0)
        CloseHandle(CreateThread(NULL, 0, console_probe_thread, NULL, 0, NULL));
    emit(1, "READY flood chunk=%lu", (unsigned long)chunk);
    for (k = 1;; k++) {
        LARGE_INTEGER t0, t1;
        DWORD wr = 0, err;
        BOOL ok;

        QueryPerformanceCounter(&t0);
        InterlockedExchange64(&c->t_begun, t0.QuadPart);
        InterlockedExchange64(&c->k_begun, k);
        ok = WriteFile(con_out, buf, chunk, &wr, NULL);
        err = ok ? 0 : GetLastError();
        QueryPerformanceCounter(&t1);
        InterlockedExchange(&c->last_ok, ok);
        InterlockedExchange(&c->last_err, (LONG)err);
        InterlockedExchange64(&c->t_done, t1.QuadPart);
        InterlockedExchange64(&c->k_done, k);
        if (k <= 4 || k % 1024 == 0 || !ok)
            emit(1, "fw k=%lld ok=%d wr=%lu err=%lu t0=%lld t1=%lld", k, ok, (unsigned long)wr, (unsigned long)err,
                 t0.QuadPart, t1.QuadPart);
        fails = ok ? 0 : fails + 1;
        if (fails >= 50) {
            emit(1, "flood-stop k=%lld err=%lu", k, (unsigned long)err);
            Sleep(INFINITE);
        }
    }
}

static BOOL WINAPI on_close_marker(DWORD type)
{
    static const char marker[] = "<<CLOSE-MARKER>>\r\n";
    LARGE_INTEGER t0, t1;
    DWORD wr = 0;
    BOOL ok;

    QueryPerformanceCounter(&t0);
    emit(3, "handler-enter type=%lu t=%lld", (unsigned long)type, t0.QuadPart);
    if (type != CTRL_CLOSE_EVENT)
        return TRUE;
    ok = WriteFile(con_out, marker, sizeof marker - 1, &wr, NULL);
    QueryPerformanceCounter(&t1);
    emit(3, "handler-write ok=%d wr=%lu err=%lu t0=%lld t1=%lld", ok, (unsigned long)wr,
         (unsigned long)(ok ? 0 : GetLastError()), t0.QuadPart, t1.QuadPart);
    Sleep((DWORD)atoi(arg("hold", "1000")));
    emit(3, "handler-return");
    return TRUE;
}

/* ---------- inject: a helper outside the pseudoconsole ---------- */

/* Key records by name (plan items k-NAME and c-NAME). k-: records with a virtual-key code, the scan code the
 * keyboard layout gives it, and the control-key state shown; c-: character-only records, virtual-key code and
 * scan code 0. Each item goes in one WriteConsoleInputW call. */
typedef struct {
    char down;
    WORD vk;
    WCHAR ch;
    DWORD state;
    WORD repeat;
} injrec_t;

typedef struct {
    const char *name;
    int n;
    injrec_t r[12];
} injkind_t;

#define KD(vk, ch, st) {1, vk, ch, st, 1}
#define KU(vk, ch, st) {0, vk, ch, st, 1}
#define CD(ch) {1, 0, ch, 0, 1}
#define CU(ch) {0, 0, ch, 0, 1}

static const injkind_t inj_kinds[] = {
    {"k-down", 1, {KD('B', 'b', 0)}},
    {"k-up", 1, {KU('C', 'c', 0)}},
    {"k-shift", 2, {KD(VK_SHIFT, 0, SHIFT_PRESSED), KU(VK_SHIFT, 0, 0)}},
    {"k-ctrl", 2, {KD(VK_CONTROL, 0, LEFT_CTRL_PRESSED), KU(VK_CONTROL, 0, 0)}},
    {"k-alt", 2, {KD(VK_MENU, 0, LEFT_ALT_PRESSED), KU(VK_MENU, 0, 0)}},
    {"k-shift-a", 4,
     {KD(VK_SHIFT, 0, SHIFT_PRESSED), KD('A', 'A', SHIFT_PRESSED), KU('A', 'A', SHIFT_PRESSED), KU(VK_SHIFT, 0, 0)}},
    {"k-alt-x", 4,
     {KD(VK_MENU, 0, LEFT_ALT_PRESSED), KD('X', 'x', LEFT_ALT_PRESSED), KU('X', 'x', LEFT_ALT_PRESSED),
      KU(VK_MENU, 0, 0)}},
    {"k-ctrl-d", 4,
     {KD(VK_CONTROL, 0, LEFT_CTRL_PRESSED), KD('D', 4, LEFT_CTRL_PRESSED), KU('D', 4, LEFT_CTRL_PRESSED),
      KU(VK_CONTROL, 0, 0)}},
    {"k-up-arrow", 2, {KD(VK_UP, 0, ENHANCED_KEY), KU(VK_UP, 0, ENHANCED_KEY)}},
    {"k-ctrl-up", 4,
     {KD(VK_CONTROL, 0, LEFT_CTRL_PRESSED), KD(VK_UP, 0, ENHANCED_KEY | LEFT_CTRL_PRESSED),
      KU(VK_UP, 0, ENHANCED_KEY | LEFT_CTRL_PRESSED), KU(VK_CONTROL, 0, 0)}},
    {"k-home", 2, {KD(VK_HOME, 0, ENHANCED_KEY), KU(VK_HOME, 0, ENHANCED_KEY)}},
    {"k-delete", 2, {KD(VK_DELETE, 0, ENHANCED_KEY), KU(VK_DELETE, 0, ENHANCED_KEY)}},
    {"k-f1", 2, {KD(VK_F1, 0, 0), KU(VK_F1, 0, 0)}},
    {"k-f13", 2, {KD(VK_F13, 0, 0), KU(VK_F13, 0, 0)}},
    {"k-enter", 2, {KD(VK_RETURN, 13, 0), KU(VK_RETURN, 13, 0)}},
    {"k-tab", 2, {KD(VK_TAB, 9, 0), KU(VK_TAB, 9, 0)}},
    {"k-bs", 2, {KD(VK_BACK, 8, 0), KU(VK_BACK, 8, 0)}},
    {"k-esc", 2, {KD(VK_ESCAPE, 27, 0), KU(VK_ESCAPE, 27, 0)}},
    {"k-rep3", 2, {{1, 'D', 'd', 0, 3}, KU('D', 'd', 0)}},
    {"k-dd-u", 3, {KD('E', 'e', 0), KD('E', 'e', 0), KU('E', 'e', 0)}},
    {"c-a", 2, {CD('f'), CU('f')}},
    {"c-a-down", 1, {CD('g')}},
    {"c-a-up", 1, {CU('h')}},
    {"c-up-seq", 6, {CD(27), CU(27), CD('['), CU('['), CD('A'), CU('A')}},
    {"c-up-seq-down", 3, {CD(27), CD('['), CD('A')}},
    {"c-euro", 2, {CD(0x20AC), CU(0x20AC)}},
    {"c-emoji", 4, {CD(0xD83D), CU(0xD83D), CD(0xDE00), CU(0xDE00)}},
    {"c-emoji-down", 2, {CD(0xD83D), CD(0xDE00)}},
    {"c-sgr", 11,
     {CD(27), CD('['), CD('<'), CD('0'), CD(';'), CD('1'), CD('0'), CD(';'), CD('5'), CD('M'), CD('i')}},
    {"c-esc", 2, {CD(27), CU(27)}},
    {"c-ctrl-c", 2, {CD(3), CU(3)}},
    {"k-ctrl-c", 4,
     {KD(VK_CONTROL, 0, LEFT_CTRL_PRESSED), KD('C', 3, LEFT_CTRL_PRESSED), KU('C', 3, LEFT_CTRL_PRESSED),
      KU(VK_CONTROL, 0, 0)}},
};

static const injkind_t *inj_kind(const char *item)
{
    size_t k;
    for (k = 0; k < sizeof inj_kinds / sizeof inj_kinds[0]; k++)
        if (strcmp(inj_kinds[k].name, item) == 0)
            return &inj_kinds[k];
    return NULL;
}

static BOOL WINAPI inject_ctrl_handler(DWORD type)
{
    emit(6, "H ctrl type=%lu", (unsigned long)type);
    return TRUE; /* the helper is attached to the console too: stay alive when a record becomes a control event */
}

static int inject_item(HANDLE conin, const char *item, int i)
{
    INPUT_RECORD r[12];
    const injkind_t *kind = inj_kind(item);
    DWORD n = 0, w = 0;
    LARGE_INTEGER t0, t1;
    BOOL ok;

    memset(r, 0, sizeof r);
    if (item[0] == 'm' && item[1] == '-') { /* m-HEX: set the console's input mode and read it back */
        DWORD want = (DWORD)strtoul(item + 2, NULL, 16), got = 0, e;
        BOOL g;
        QueryPerformanceCounter(&t0);
        ok = SetConsoleMode(conin, want);
        e = ok ? 0 : GetLastError();
        QueryPerformanceCounter(&t1);
        g = GetConsoleMode(conin, &got);
        emit(5, "H inj i=%d item=%s ok=%d n=0 written=0 err=%lu t0=%lld t1=%lld mode_ok=%d mode=0x%lx", i, item, ok,
             (unsigned long)e, t0.QuadPart, t1.QuadPart, g, (unsigned long)got);
        return ok;
    }
    if (item[0] == 'r' && item[1] == '-') { /* r-N: N keys (a to z, again and again), pressed and released, in one call */
        int chars = atoi(item + 2), k;
        INPUT_RECORD *run;
        DWORD e;
        if (chars < 1 || chars > 100000)
            chars = 1;
        run = calloc((size_t)chars * 2, sizeof *run);
        if (!run) {
            emit(5, "H inj i=%d item=%s ok=0 n=%d written=0 err=8 t0=0 t1=0", i, item, chars * 2);
            return 0;
        }
        for (k = 0; k < chars * 2; k++) {
            WORD vk = (WORD)('A' + (k / 2) % 26);
            run[k].EventType = KEY_EVENT;
            run[k].Event.KeyEvent.bKeyDown = k % 2 == 0;
            run[k].Event.KeyEvent.wRepeatCount = 1;
            run[k].Event.KeyEvent.wVirtualKeyCode = vk;
            run[k].Event.KeyEvent.wVirtualScanCode = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
            run[k].Event.KeyEvent.uChar.UnicodeChar = (WCHAR)(L'a' + (k / 2) % 26);
        }
        n = (DWORD)chars * 2;
        QueryPerformanceCounter(&t0);
        ok = WriteConsoleInputW(conin, run, n, &w);
        e = ok ? 0 : GetLastError();
        QueryPerformanceCounter(&t1);
        emit(5, "H inj i=%d item=%s ok=%d n=%lu written=%lu err=%lu t0=%lld t1=%lld", i, item, ok, (unsigned long)n,
             (unsigned long)w, (unsigned long)e, t0.QuadPart, t1.QuadPart);
        free(run);
        return ok;
    }
    if (kind) {
        int k;
        for (k = 0; k < kind->n; k++) {
            const injrec_t *s = &kind->r[k];
            r[k].EventType = KEY_EVENT;
            r[k].Event.KeyEvent.bKeyDown = s->down;
            r[k].Event.KeyEvent.wRepeatCount = s->repeat;
            r[k].Event.KeyEvent.wVirtualKeyCode = s->vk;
            r[k].Event.KeyEvent.wVirtualScanCode = s->vk ? (WORD)MapVirtualKeyW(s->vk, MAPVK_VK_TO_VSC) : 0;
            r[k].Event.KeyEvent.uChar.UnicodeChar = s->ch;
            r[k].Event.KeyEvent.dwControlKeyState = s->state;
        }
        n = (DWORD)kind->n;
    } else if (strcmp(item, "M1") == 0 || strcmp(item, "M0") == 0 || strcmp(item, "MV") == 0) {
        r[0].EventType = MOUSE_EVENT;
        r[0].Event.MouseEvent.dwMousePosition.X = item[1] == 'V' ? 12 : 10;
        r[0].Event.MouseEvent.dwMousePosition.Y = item[1] == 'V' ? 6 : 5;
        r[0].Event.MouseEvent.dwButtonState = item[1] == '1' ? FROM_LEFT_1ST_BUTTON_PRESSED : 0;
        r[0].Event.MouseEvent.dwEventFlags = item[1] == 'V' ? MOUSE_MOVED : 0;
        n = 1;
    } else if (strcmp(item, "F1") == 0 || strcmp(item, "F0") == 0) {
        r[0].EventType = FOCUS_EVENT;
        r[0].Event.FocusEvent.bSetFocus = item[1] == '1';
        n = 1;
    } else {
        WCHAR c = (WCHAR)(unsigned char)item[0];
        SHORT vk = VkKeyScanW(c);
        int k;
        for (k = 0; k < 2; k++) {
            r[k].EventType = KEY_EVENT;
            r[k].Event.KeyEvent.bKeyDown = k == 0;
            r[k].Event.KeyEvent.wRepeatCount = 1;
            r[k].Event.KeyEvent.wVirtualKeyCode = (WORD)(vk & 0xff);
            r[k].Event.KeyEvent.wVirtualScanCode = (WORD)MapVirtualKeyW((UINT)(vk & 0xff), MAPVK_VK_TO_VSC);
            r[k].Event.KeyEvent.uChar.UnicodeChar = c;
            r[k].Event.KeyEvent.dwControlKeyState = (vk >> 8) & 1 ? SHIFT_PRESSED : 0;
        }
        n = 2;
    }
    QueryPerformanceCounter(&t0);
    ok = WriteConsoleInputW(conin, r, n, &w);
    QueryPerformanceCounter(&t1);
    emit(5, "H inj i=%d item=%s ok=%d n=%lu written=%lu err=%lu t0=%lld t1=%lld", i, item, ok, (unsigned long)n,
         (unsigned long)w, (unsigned long)(ok ? 0 : GetLastError()), t0.QuadPart, t1.QuadPart);
    return ok;
}

/* inject pid=N plan=ITEMS [burst=1]
 * A helper started without a console. On the first BASE-go it attaches to process N's console,
 * records the console's process list and opens a fresh CONIN$ (H attached); each further BASE-go
 * injects the next plan item (all the rest with burst=1) with WriteConsoleInputW and records it
 * (H inj, the acknowledgement). BASE-challenge detaches (H detached); BASE-stop exits. Plan items,
 * comma-separated: a character (its key press and release), M1 or M0 (left button pressed or
 * released at 10,5), MV (a move to 12,6), F1 or F0 (focus in or out), a name from inj_kinds, r-N (a run of
 * N keys in one call) or m-HEX (no input: SetConsoleMode on the console's input with that value, and the
 * mode read back). With a name from inj_kinds in the plan, the helper takes control events itself and
 * records them (H ctrl); its handler is installed once it has attached (H attached handler=1). */
static int mode_inject(void)
{
    DWORD pid = (DWORD)atoi(arg("pid", "0")), list[64], n;
    char plan[2048], *items[128], *tok;
    int burst = atoi(arg("burst", "0")), attached = 0, i = 0, nitems = 0, k, named = 0;
    HANDLE ev[3], conin = INVALID_HANDLE_VALUE;

    snprintf(plan, sizeof plan, "%s", arg("plan", ""));
    for (tok = strtok(plan, ","); tok && nitems < 128; tok = strtok(NULL, ","))
        items[nitems++] = tok;
    for (k = 0; k < nitems; k++)
        named |= inj_kind(items[k]) != NULL;
    ev[0] = open_ev("go");
    ev[1] = open_ev("challenge");
    ev[2] = open_ev("stop");
    FreeConsole();
    emit(5, "H start pid=%lu target=%lu items=%d", (unsigned long)GetCurrentProcessId(), (unsigned long)pid, nitems);
    if (!ev[0] || !ev[1] || !ev[2])
        return 11;
    for (;;) {
        DWORD w = WaitForMultipleObjects(3, ev, FALSE, 120000);
        if (w != WAIT_OBJECT_0 && w != WAIT_OBJECT_0 + 1) { /* stop, timeout or failure */
            emit(5, "H exit");
            return 0;
        }
        if (w == WAIT_OBJECT_0 + 1) {
            BOOL f;
            if (conin != INVALID_HANDLE_VALUE)
                CloseHandle(conin);
            conin = INVALID_HANDLE_VALUE;
            f = FreeConsole();
            emit(5, "H detached ok=%d err=%lu", f, (unsigned long)(f ? 0 : GetLastError()));
            attached = 0;
            continue;
        }
        if (!attached) {
            BOOL a = AttachConsole(pid);
            DWORD e = a ? 0 : GetLastError(), ce = 0;
            int has_child = 0, has_self = 0, handler = -1;
            n = a ? GetConsoleProcessList(list, 64) : 0;
            for (k = 0; k < (int)n && k < 64; k++) {
                has_child |= list[k] == pid;
                has_self |= list[k] == GetCurrentProcessId();
            }
            if (a) {
                conin = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                    OPEN_EXISTING, 0, NULL);
                ce = conin == INVALID_HANDLE_VALUE ? GetLastError() : 0;
                /* after attaching: a handler installed before FreeConsole and AttachConsole no longer runs */
                if (named)
                    handler = SetConsoleCtrlHandler(inject_ctrl_handler, TRUE) ? 1 : 0;
            }
            attached = a;
            emit(5, "H attached ok=%d err=%lu members=%lu has_child=%d has_self=%d conin=%d conin_err=%lu handler=%d",
                 a, (unsigned long)e, (unsigned long)n, has_child, has_self, conin != INVALID_HANDLE_VALUE,
                 (unsigned long)ce, handler);
            continue;
        }
        do {
            if (i < nitems)
                inject_item(conin, items[i], i + 1);
            i++;
        } while (burst && i < nitems);
    }
}

/* ---------- screen snapshots (load, legacy, reflow) ---------- */

/* Rows from..to of buffer h as UTF-8, trailing blanks trimmed, in records of at most 60 cells:
 * "snap s=S r=ROW c=CHUNK text=...". Blank rows are not recorded; "snap-end" closes the set. */
static void snap_rows(HANDLE h, int s, int from, int to)
{
    CONSOLE_SCREEN_BUFFER_INFO bi;
    WCHAR w[512];
    char u[256];
    int r, nonblank = 0;

    if (!GetConsoleScreenBufferInfo(h, &bi)) {
        emit(1, "snap-end s=%d ok=0 err=%lu", s, (unsigned long)GetLastError());
        return;
    }
    if (to >= bi.dwSize.Y)
        to = bi.dwSize.Y - 1;
    for (r = from; r <= to; r++) {
        DWORD got = 0, width = (DWORD)(bi.dwSize.X < 512 ? bi.dwSize.X : 512), c;
        COORD at;
        int len;
        at.X = 0;
        at.Y = (SHORT)r;
        if (!ReadConsoleOutputCharacterW(h, w, width, at, &got)) {
            emit(1, "snap s=%d r=%d err=%lu", s, r, (unsigned long)GetLastError());
            continue;
        }
        len = (int)got;
        while (len > 0 && w[len - 1] == L' ')
            len--;
        if (!len)
            continue;
        nonblank++;
        for (c = 0; (int)c * 60 < len; c++) {
            int m = len - (int)c * 60 < 60 ? len - (int)c * 60 : 60, k;
            k = WideCharToMultiByte(CP_UTF8, 0, w + c * 60, m, u, (int)sizeof u - 1, NULL, NULL);
            u[k > 0 ? k : 0] = 0;
            emit(1, "snap s=%d r=%d c=%lu n=%d text=%s", s, r, (unsigned long)c, m, u);
        }
    }
    emit(1, "snap-end s=%d ok=1 window=%d,%d,%d,%d buffer=%dx%d cursor=%d,%d nonblank=%d", s, bi.srWindow.Left,
         bi.srWindow.Top, bi.srWindow.Right, bi.srWindow.Bottom, bi.dwSize.X, bi.dwSize.Y, bi.dwCursorPosition.X,
         bi.dwCursorPosition.Y, nonblank);
}

/* ---------- the vtout catalogue (vtitems.h) ---------- */

/* Attribute runs of rows from..to, for rows with any attribute other than 0x0007: "vtattr r=R c=K runs=..."
 * with runs as ATTR*COUNT (hex attribute, decimal count) joined by '.', at most 24 runs per record. Rows whose
 * every cell is 0x0007 are left out; their text, if any, is in the snap records. */
static void snap_attrs(HANDLE h, int from, int to)
{
    CONSOLE_SCREEN_BUFFER_INFO bi;
    WORD at[512];
    int r;

    if (!GetConsoleScreenBufferInfo(h, &bi))
        return;
    if (to >= bi.dwSize.Y)
        to = bi.dwSize.Y - 1;
    for (r = from; r <= to; r++) {
        DWORD got = 0, width = (DWORD)(bi.dwSize.X < 512 ? bi.dwSize.X : 512), i = 0;
        COORD c0;
        char runs[200];
        int len = 0, nruns = 0, chunk = 0, plain = 1;
        c0.X = 0;
        c0.Y = (SHORT)r;
        if (!ReadConsoleOutputAttribute(h, at, width, c0, &got)) {
            emit(1, "vtattr r=%d err=%lu", r, (unsigned long)GetLastError());
            continue;
        }
        for (i = 0; i < got; i++)
            if (at[i] != 0x0007)
                plain = 0;
        if (plain)
            continue;
        runs[0] = 0;
        for (i = 0; i < got;) {
            DWORD j = i;
            while (j < got && at[j] == at[i])
                j++;
            len += snprintf(runs + len, sizeof runs - (size_t)len, "%s%04x*%lu", nruns ? "." : "", at[i],
                            (unsigned long)(j - i));
            nruns++;
            i = j;
            if (nruns == 24 || i == got || len > 170) {
                emit(1, "vtattr r=%d c=%d runs=%s", r, chunk++, runs);
                runs[0] = 0;
                len = 0;
                nruns = 0;
            }
        }
    }
}

/* The console state after an item: cursor and modes, title, colour table, rows and their attributes. */
static void vt_state(void)
{
    CONSOLE_SCREEN_BUFFER_INFOEX x;
    CONSOLE_CURSOR_INFO ci;
    DWORD om = 0, im = 0;
    static WCHAR tw[8200];
    static char tu[1024];
    char tx[200];
    HWND hw = GetConsoleWindow();
    int i, j, tn, xn = 0;

    memset(&x, 0, sizeof x);
    x.cbSize = sizeof x;
    if (GetConsoleScreenBufferInfoEx(con_out, &x)) {
        BOOL okc = GetConsoleCursorInfo(con_out, &ci);
        GetConsoleMode(con_out, &om);
        GetConsoleMode(con_in, &im);
        emit(1, "vtstate ok=1 cursor=%d,%d attr=0x%04x window=%d,%d,%d,%d buffer=%dx%d outmode=0x%lx inmode=0x%lx "
                "cursor_size=%lu visible=%d cp=%u,%u hwnd=%d iconic=%d shown=%d",
             x.dwCursorPosition.X, x.dwCursorPosition.Y, x.wAttributes, x.srWindow.Left, x.srWindow.Top,
             x.srWindow.Right, x.srWindow.Bottom, x.dwSize.X, x.dwSize.Y, (unsigned long)om, (unsigned long)im,
             okc ? (unsigned long)ci.dwSize : 0UL, okc ? (int)ci.bVisible : -1, GetConsoleCP(), GetConsoleOutputCP(),
             hw != NULL, hw ? (int)IsIconic(hw) : -1, hw ? (int)IsWindowVisible(hw) : -1);
        for (i = 0; i < 16; i += 8)
            emit(1, "vtcolors from=%d table=%06lx.%06lx.%06lx.%06lx.%06lx.%06lx.%06lx.%06lx", i,
                 (unsigned long)x.ColorTable[i], (unsigned long)x.ColorTable[i + 1], (unsigned long)x.ColorTable[i + 2],
                 (unsigned long)x.ColorTable[i + 3], (unsigned long)x.ColorTable[i + 4],
                 (unsigned long)x.ColorTable[i + 5], (unsigned long)x.ColorTable[i + 6],
                 (unsigned long)x.ColorTable[i + 7]);
    } else {
        emit(1, "vtstate ok=0 err=%lu", (unsigned long)GetLastError());
    }
    /* the whole title's length (up to 8,199 characters), and its first 256 characters as text */
    tw[0] = 0;
    tn = (int)GetConsoleTitleW(tw, 8200);
    for (i = 0; i < tn && i < 8199 && tw[i]; i++)
        ;
    tn = tn > 0 ? i : 0;
    i = tn > 0 ? WideCharToMultiByte(CP_UTF8, 0, tw, tn < 256 ? tn : 256, tu, (int)sizeof tu, NULL, NULL) : 0;
    /* as text, not hex, so publication rewrites paths and scans it like any other child text; controls escaped */
    for (j = 0; j < i && xn < 150; j++) {
        unsigned char c = (unsigned char)tu[j];
        if (c < 0x20 || c == 0x7f)
            xn += snprintf(tx + xn, sizeof tx - (size_t)xn, "\\x%02x", c);
        else
            tx[xn++] = (char)c;
    }
    tx[xn] = 0;
    emit(1, "vttitle chars=%d cut=%d text=%s", tn, tn > 256 || j < i, tx);
    snap_rows(con_out, 1, 0, 15);
    snap_attrs(con_out, 0, 15);
    if (x.dwCursorPosition.Y > 15) { /* the cursor's row too, when the item left it lower */
        snap_rows(con_out, 2, x.dwCursorPosition.Y, x.dwCursorPosition.Y);
        snap_attrs(con_out, x.dwCursorPosition.Y, x.dwCursorPosition.Y);
    }
}

/* vtitem name=NAME. ConPTY paints frames, so the steps are 300 ms apart and each reaches the terminal in its own
 * paint: VT processing on (and the item's output mode bits); a clear and home; <<ITEM NAME>> and CR LF (the item
 * starts on row 2, column 1); the state before; the item; the state after; <<AFTER>> at wherever the cursor is;
 * the item's recovery bytes, if any; CR LF and <<END>>, so <<END>> lands at a line start even with autowrap off. */
static int mode_vtitem(const char *name)
{
    char line[128];
    const vtitem_t *it = NULL;
    int i, okw;

    for (i = 0; i < NVTITEMS; i++)
        if (strcmp(vtitems[i].name, name) == 0)
            it = &vtitems[i];
    if (!it) {
        emit(1, "vtitem unknown name=%s", name);
        return 2;
    }
    vt_on(line, sizeof line); /* recorded in the ring; the line itself is not written, the clear would erase it */
    if (it->outmode) {
        DWORD m = 0;
        BOOL g = GetConsoleMode(con_out, &m), ok = SetConsoleMode(con_out, m | (DWORD)it->outmode);
        emit(1, "vtoutmode get_ok=%d before=0x%lx set_ok=%d err=%lu", g, (unsigned long)m, ok,
             (unsigned long)(ok ? 0 : GetLastError()));
    }
    out("\x1b[2J\x1b[H");
    snprintf(line, sizeof line, "<<ITEM %s>>\r\n", name);
    out(line);
    Sleep(300);
    emit(1, "vtphase before");
    vt_state();
    emit(1, "vtphase item");
    if (it->gen == 1) {
        static char big[8016];
        memcpy(big, "\x1b]0;", 4);
        memset(big + 4, 'x', 8000);
        big[8004] = '\x07';
        okw = out_n(big, 8005);
    } else if (it->split > 0 && it->split < it->n) {
        okw = out_n(it->b, (size_t)it->split);
        Sleep(50);
        okw &= out_n(it->b + it->split, (size_t)(it->n - it->split));
    } else {
        okw = out_n(it->b, (size_t)it->n);
    }
    emit(1, "vtwrite ok=%d n=%d split=%d", okw, it->gen == 1 ? 8005 : it->n, it->split);
    Sleep(300);
    emit(1, "vtphase after");
    vt_state();
    out("<<AFTER>>");
    Sleep(300);
    if (it->recover) {
        emit(1, "vtrecover ok=%d", out(it->recover));
        Sleep(300);
    }
    out("\r\n<<END>>\r\n");
    emit(1, "vtitem done name=%s", name);
    Sleep(200);
    return 7;
}

static void hex16(char *out, size_t cap, const WCHAR *w, int n)
{
    size_t k = 0;
    int i;
    out[0] = 0;
    for (i = 0; i < n && k + 6 < cap; i++)
        k += (size_t)snprintf(out + k, cap - k, "%s%04x", i ? "." : "", (unsigned)w[i]);
}

/* ---------- load: output under load (plan §5.6) ---------- */

/* load work=lines|overwrite|mixed|region prod=prim|timed|batch [n=N] [sample=1] [acked=1] tok=HEX
 * Items: lines "L00001 abc...0123" CRLF; overwrite CR "C00001:" and eight letters, letter j of state
 * i being 'A' + (7i + 3j) mod 26; mixed "M0001" with CJK, a combining mark, an emoji and Greek;
 * region CUP to row 3 + i mod 20 and "Rrr-iiiii". READY, then on BASE-go writes the workload as fast as the console takes it (one item per
 * WriteFile; batch: 64 per WriteFile; acked: waits for BASE-go after each item), then the final
 * marker <<LOAD-END-tok>>. prim keeps counters only; timed also times every write into a
 * preallocated array and publishes a histogram and the slowest writes at the end. sample=1 reads
 * the console's own last rows after the marker. Exit 0. */
static int mode_load(void)
{
    const char *work = arg("work", "lines"), *prod = arg("prod", "prim"), *tok = arg("tok", "0");
    int timed = strcmp(prod, "timed") == 0, per = strcmp(prod, "batch") == 0 ? 64 : 1;
    int acked = strcmp(arg("acked", "0"), "1") == 0, sample = strcmp(arg("sample", "0"), "1") == 0;
    int n = atoi(arg("n", "0")), i, fails = 0, first_fail = -1, nw = 0, acks_missed = 0, k;
    DWORD first_err = 0;
    unsigned long long bytes = 0;
    LONG64 *wt = NULL;
    LARGE_INTEGER t0, t1, m0, m1, q0, q1, f;
    char *buf, line[160], fin[64];
    HANDLE go = open_ev("go");
    BOOL ok;

    if (!n)
        n = strcmp(work, "mixed") == 0 ? 1000 : strcmp(work, "region") == 0 ? 2000 : 10000;
    vt_on(line, sizeof line);
    buf = (char *)malloc((size_t)per * 160 + 1);
    if (timed)
        wt = (LONG64 *)calloc((size_t)n / per + 2, sizeof *wt);
    if (!buf || (timed && !wt) || !go) {
        emit(1, "load-setup-failed");
        return 3;
    }
    emit(1, "READY load work=%s prod=%s n=%d per=%d acked=%d", work, prod, n, per, acked);
    WaitForSingleObject(go, 15000);
    QueryPerformanceCounter(&t0);
    for (i = 0; i < n;) {
        size_t len = 0;
        DWORD w = 0;
        for (k = 0; k < per && i < n; k++, i++) {
            if (strcmp(work, "overwrite") == 0) {
                /* every letter differs from the previous state's, so each state repaints all eight */
                int j;
                len += (size_t)sprintf(buf + len, "\rC%05d:", i + 1);
                for (j = 0; j < 8; j++)
                    buf[len++] = (char)('A' + ((i + 1) * 7 + j * 3) % 26);
                buf[len] = 0;
            }
            else if (strcmp(work, "mixed") == 0)
                len += (size_t)sprintf(buf + len, "M%04d ab\xe6\xbc\xa2\xe5\xad\x97" "cd e\xcc\x81 \xf0\x9f\x98\x80 "
                                                  "\xce\xb1\xce\xb2 end\r\n", i + 1);
            else if (strcmp(work, "region") == 0)
                len += (size_t)sprintf(buf + len, "\x1b[%d;1HR%02d-%05d", 3 + i % 20, i % 20, i + 1);
            else
                len += (size_t)sprintf(buf + len, "L%05d abcdefghijklmnopqrstuvwxyz0123\r\n", i + 1);
        }
        if (timed)
            QueryPerformanceCounter(&q0);
        ok = WriteFile(con_out, buf, (DWORD)len, &w, NULL);
        if (timed) {
            QueryPerformanceCounter(&q1);
            wt[nw] = q1.QuadPart - q0.QuadPart;
        }
        nw++;
        bytes += w;
        if ((!ok || w != len) && !fails++) {
            first_fail = i;
            first_err = ok ? 0 : GetLastError();
        }
        if (acked && WaitForSingleObject(go, 2000) != WAIT_OBJECT_0)
            acks_missed++;
    }
    QueryPerformanceCounter(&t1);
    snprintf(fin, sizeof fin, "\r\n<<LOAD-END-%s>>\r\n", tok);
    QueryPerformanceCounter(&m0);
    ok = WriteFile(con_out, fin, (DWORD)strlen(fin), (DWORD *)&k, NULL);
    QueryPerformanceCounter(&m1);
    emit(1, "load done writes=%d bytes=%llu fails=%d first_fail=%d first_err=%lu acks_missed=%d t0=%lld t1=%lld "
            "marker_ok=%d m0=%lld m1=%lld",
         nw, bytes, fails, first_fail, (unsigned long)first_err, acks_missed, t0.QuadPart, t1.QuadPart, ok,
         m0.QuadPart, m1.QuadPart);
    if (timed) {
        int hist[24], b, top[8];
        char h[200];
        size_t hl = 0;
        QueryPerformanceFrequency(&f);
        memset(hist, 0, sizeof hist);
        for (b = 0; b < 8; b++)
            top[b] = -1;
        for (i = 0; i < nw; i++) {
            LONG64 us = wt[i] * 1000000 / f.QuadPart;
            for (b = 0; b < 23 && (1LL << b) <= us; b++)
                ;
            hist[b]++;
            for (b = 0; b < 8; b++)
                if (top[b] < 0 || wt[i] > wt[top[b]]) {
                    memmove(top + b + 1, top + b, (size_t)(7 - b) * sizeof *top);
                    top[b] = i;
                    break;
                }
        }
        for (b = 0; b < 24; b++)
            hl += (size_t)snprintf(h + hl, sizeof h - hl, "%s%d", b ? "," : "", hist[b]);
        emit(1, "load hist-us-log2 %s", h);
        for (b = 0; b < 8 && top[b] >= 0; b++)
            emit(1, "load slow i=%d us=%lld", top[b], wt[top[b]] * 1000000 / f.QuadPart);
    }
    if (sample) {
        CONSOLE_SCREEN_BUFFER_INFO bi;
        if (GetConsoleScreenBufferInfo(con_out, &bi))
            snap_rows(con_out, 0, bi.dwCursorPosition.Y > 3 ? bi.dwCursorPosition.Y - 3 : 0, bi.dwCursorPosition.Y);
        if (strcmp(work, "region") == 0)
            snap_rows(con_out, 1, 2, 22);
    }
    Sleep(200);
    return 0;
}

/* ---------- legacy: old-style console calls (plan §5.7) ---------- */

static void read_cells(HANDLE h, int x, int y, int n, char *out, size_t cap)
{
    WCHAR w[64];
    DWORD got = 0;
    COORD at;
    at.X = (SHORT)x;
    at.Y = (SHORT)y;
    if (n > 64)
        n = 64;
    if (!ReadConsoleOutputCharacterW(h, w, (DWORD)n, at, &got)) {
        snprintf(out, cap, "err%lu", (unsigned long)GetLastError());
        return;
    }
    hex16(out, cap, w, (int)got);
}

static void legacy_scroll(const char *v)
{
    CONSOLE_SCREEN_BUFFER_INFO bi;
    SMALL_RECT src = {4, 2, 12, 5}, clip;
    COORD dst = {1, 7};
    CHAR_INFO fill;
    int W = 120, H = 50, use_clip = 0, i;
    char line[128];
    BOOL ok;

    if (GetConsoleScreenBufferInfo(con_out, &bi)) {
        W = bi.srWindow.Right - bi.srWindow.Left + 1;
        H = bi.srWindow.Bottom - bi.srWindow.Top + 1;
    }
    out("\x1b[H");
    for (i = 0; i < 20; i++) {
        snprintf(line, sizeof line, "r%02d ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789\r\n", i);
        out(line);
    }
    fill.Char.UnicodeChar = L'#';
    fill.Attributes = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE;
    if (strcmp(v, "fill") == 0) {
        src.Left = 0, src.Top = 0, src.Right = (SHORT)(W - 1), src.Bottom = (SHORT)(H - 1);
        dst.X = 0, dst.Y = (SHORT)-H;
        fill.Char.UnicodeChar = L' ';
    } else if (strcmp(v, "clipl") == 0) {
        dst.X = -3;
    } else if (strcmp(v, "clipr") == 0) {
        dst.X = (SHORT)(W - 5);
    } else if (strcmp(v, "clipt") == 0) {
        dst.Y = -2;
    } else if (strcmp(v, "clipb") == 0) {
        dst.Y = (SHORT)(H - 2);
    } else if (strcmp(v, "clip2") == 0) {
        src.Left = 0, src.Right = 30;
        clip.Left = 5, clip.Top = 0, clip.Right = 20, clip.Bottom = (SHORT)(H - 1);
        dst.X = 3, dst.Y = 8;
        use_clip = 1;
    } else if (strcmp(v, "overlap") == 0) {
        src.Right = 20, src.Bottom = 9;
        dst.X = 6, dst.Y = 4;
    } else if (strcmp(v, "noop") == 0) {
        dst.X = 4, dst.Y = 2;
    }
    snap_rows(con_out, 0, 0, 21);
    set_raw_input();
    emit(1, "READY legacy scroll=%s", v);
    {
        char seen[16] = "";
        DWORD start = GetTickCount();
        int got = 0;
        while (!got && GetTickCount() - start < 10000) {
            WCHAR w[16];
            DWORD n = 0, k;
            if (WaitForSingleObject(con_in, 100) != WAIT_OBJECT_0 || !ReadConsoleW(con_in, w, 16, &n, NULL))
                continue;
            for (k = 0; k < n; k++) {
                size_t l = strlen(seen);
                if (l >= sizeof seen - 1) {
                    memmove(seen, seen + 1, l);
                    l--;
                }
                seen[l] = (char)(w[k] < 128 ? w[k] : '?');
                seen[l + 1] = 0;
                got |= strstr(seen, "ZQ7") != NULL;
            }
        }
        emit(1, "token seen=%d", got);
    }
    ok = ScrollConsoleScreenBufferW(con_out, &src, use_clip ? &clip : NULL, dst, &fill);
    emit(1, "scrolled v=%s ok=%d err=%lu src=%d,%d,%d,%d dst=%d,%d clip=%d", v, ok, (unsigned long)(ok ? 0 : GetLastError()),
         src.Left, src.Top, src.Right, src.Bottom, dst.X, dst.Y, use_clip);
    Sleep(300);
    snap_rows(con_out, 1, 0, H - 1);
    out("\x1b[23;1H<<SCROLLED>>\r\n");
}

static int mode_legacy(void)
{
    const char *it = arg("item", "attr");
    char line[160], hx[400];
    int i;

    vt_on(line, sizeof line);
    if (strncmp(it, "scroll-", 7) == 0) {
        legacy_scroll(it + 7);
        Sleep(300);
        return 0;
    }
    if (strcmp(it, "attr") == 0) {
        static const WORD at[] = {0x07, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D,
                                  0x0E, 0x0F, 0x70, 0x1F, 0x4E, 0x07 | COMMON_LVB_REVERSE_VIDEO,
                                  0x07 | COMMON_LVB_UNDERSCORE, 0x07 | COMMON_LVB_GRID_HORIZONTAL, 0x07};
        for (i = 0; i < (int)(sizeof at / sizeof *at); i++) {
            COORD c;
            WORD rd[3] = {0, 0, 0};
            DWORD got = 0, wr = 0;
            BOOL s1, s2, s3;
            WCHAR t[8];
            c.X = 0;
            c.Y = (SHORT)(1 + i);
            s1 = SetConsoleCursorPosition(con_out, c);
            s2 = SetConsoleTextAttribute(con_out, at[i]);
            swprintf(t, 8, L"A%02d", i);
            WriteConsoleW(con_out, t, 3, &wr, NULL);
            s3 = ReadConsoleOutputAttribute(con_out, rd, 3, c, &got);
            emit(1, "attr k=%d set=0x%x pos_ok=%d set_ok=%d read_ok=%d read=0x%x,0x%x,0x%x", i, at[i], s1, s2, s3, rd[0],
                 rd[1], rd[2]);
        }
        SetConsoleTextAttribute(con_out, 0x07);
    } else if (strcmp(it, "cursorpos") == 0) {
        static const short pos[][2] = {{0, 0}, {10, 5}, {119, 49}, {60, 25}, {0, 49}, {119, 0}, {120, 10}, {5, 50}, {5, 5}};
        for (i = 0; i < (int)(sizeof pos / sizeof *pos); i++) {
            COORD c;
            CONSOLE_SCREEN_BUFFER_INFO bi;
            BOOL ok, gi;
            DWORD err, wr = 0;
            WCHAR t[4];
            c.X = pos[i][0];
            c.Y = pos[i][1];
            ok = SetConsoleCursorPosition(con_out, c);
            err = ok ? 0 : GetLastError();
            gi = GetConsoleScreenBufferInfo(con_out, &bi);
            t[0] = L'P';
            t[1] = (WCHAR)(L'0' + i);
            WriteConsoleW(con_out, t, 2, &wr, NULL);
            read_cells(con_out, c.X, c.Y, 2, hx, sizeof hx);
            emit(1, "cursorpos k=%d x=%d y=%d ok=%d err=%lu info_ok=%d cursor=%d,%d cells=%s", i, c.X, c.Y, ok,
                 (unsigned long)err, gi, gi ? bi.dwCursorPosition.X : -1, gi ? bi.dwCursorPosition.Y : -1, hx);
        }
    } else if (strcmp(it, "wcout") == 0) {
        CHAR_INFO b[3][12], rb[3][12];
        COORD bs = {12, 3}, bc = {0, 0};
        SMALL_RECT r = {5, 5, 16, 7}, rr = {5, 5, 16, 7}, r2 = {115, 48, 126, 50};
        BOOL ok, ok2, ok3;
        int x, y, mism = 0;
        for (y = 0; y < 3; y++)
            for (x = 0; x < 12; x++) {
                b[y][x].Char.UnicodeChar = (WCHAR)(L'a' + (y * 12 + x) % 26);
                b[y][x].Attributes = (WORD)(((y * 12 + x) % 15 + 1) | (y == 1 ? BACKGROUND_BLUE : 0));
            }
        ok = WriteConsoleOutputW(con_out, &b[0][0], bs, bc, &r);
        ok2 = ReadConsoleOutputW(con_out, &rb[0][0], bs, bc, &rr);
        for (y = 0; y < 3; y++)
            for (x = 0; x < 12; x++)
                mism += ok2 && (rb[y][x].Char.UnicodeChar != b[y][x].Char.UnicodeChar ||
                                rb[y][x].Attributes != b[y][x].Attributes);
        emit(1, "wcout ok=%d rect=%d,%d,%d,%d read_ok=%d read_rect=%d,%d,%d,%d mismatches=%d", ok, r.Left, r.Top, r.Right,
             r.Bottom, ok2, rr.Left, rr.Top, rr.Right, rr.Bottom, mism);
        ok3 = WriteConsoleOutputW(con_out, &b[0][0], bs, bc, &r2);
        emit(1, "wcout-clipped ok=%d err=%lu rect=%d,%d,%d,%d", ok3, (unsigned long)(ok3 ? 0 : GetLastError()), r2.Left,
             r2.Top, r2.Right, r2.Bottom);
    } else if (strcmp(it, "fill") == 0) {
        COORD c = {3, 8}, c2 = {100, 10};
        DWORD n1 = 0, n2 = 0, n3 = 0;
        WORD rd[32];
        DWORD got = 0;
        BOOL a1 = FillConsoleOutputCharacterW(con_out, L'F', 30, c, &n1);
        BOOL a2 = FillConsoleOutputAttribute(con_out, 0x1E, 30, c, &n2);
        BOOL a3;
        read_cells(con_out, 2, 8, 32, hx, sizeof hx);
        a3 = ReadConsoleOutputAttribute(con_out, rd, 32, (COORD){2, 8}, &got);
        emit(1, "fill char_ok=%d n=%lu attr_ok=%d n=%lu cells=%s", a1, (unsigned long)n1, a2, (unsigned long)n2, hx);
        emit(1, "fill attrs_ok=%d first=0x%x inside=0x%x last=0x%x after=0x%x", a3, rd[0], rd[1], rd[30], rd[31]);
        a1 = FillConsoleOutputCharacterW(con_out, L'G', 50, c2, &n3);
        read_cells(con_out, 100, 10, 20, hx, sizeof hx);
        emit(1, "fill-wrap ok=%d n=%lu row10=%s", a1, (unsigned long)n3, hx);
        read_cells(con_out, 0, 11, 32, hx, sizeof hx);
        emit(1, "fill-wrap row11=%s", hx);
    } else if (strcmp(it, "cursorinfo") == 0) {
        CONSOLE_CURSOR_INFO ci, back;
        BOOL g0 = GetConsoleCursorInfo(con_out, &ci), s1, g1, s2, g2;
        emit(1, "cursorinfo before ok=%d size=%lu visible=%d", g0, (unsigned long)ci.dwSize, ci.bVisible);
        ci.bVisible = FALSE;
        ci.dwSize = 25;
        s1 = SetConsoleCursorInfo(con_out, &ci);
        g1 = GetConsoleCursorInfo(con_out, &back);
        emit(1, "cursorinfo hide set_ok=%d get_ok=%d size=%lu visible=%d", s1, g1, (unsigned long)back.dwSize, back.bVisible);
        out("hidden\r\n");
        Sleep(300);
        ci.bVisible = TRUE;
        ci.dwSize = 100;
        s2 = SetConsoleCursorInfo(con_out, &ci);
        g2 = GetConsoleCursorInfo(con_out, &back);
        emit(1, "cursorinfo show set_ok=%d get_ok=%d size=%lu visible=%d", s2, g2, (unsigned long)back.dwSize, back.bVisible);
        out("shown\r\n");
    } else if (strncmp(it, "altbuf", 6) == 0) {
        HANDLE alt = CreateConsoleScreenBuffer(GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                               CONSOLE_TEXTMODE_BUFFER, NULL);
        HANDLE fresh, fresh2;
        DWORD wr = 0;
        char a[300], b[300], c[300];
        BOOL s1, s2;
        out("\x1b[HMAIN-ROW0\r\n");
        if (alt == INVALID_HANDLE_VALUE) {
            emit(1, "altbuf create-failed err=%lu", (unsigned long)GetLastError());
            return 3;
        }
        WriteConsoleOutputCharacterW(alt, L"ALT-ROW0", 8, (COORD){0, 0}, &wr);
        s1 = SetConsoleActiveScreenBuffer(alt);
        emit(1, "altbuf activate-alt ok=%d err=%lu", s1, (unsigned long)(s1 ? 0 : GetLastError()));
        Sleep(300);
        fresh = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                            OPEN_EXISTING, 0, NULL);
        read_cells(fresh, 0, 0, 9, a, sizeof a);
        WriteConsoleOutputCharacterW(fresh, L"FRESH-W", 7, (COORD){0, 1}, &wr);
        read_cells(alt, 0, 1, 7, b, sizeof b);
        read_cells(con_out, 0, 1, 7, c, sizeof c);
        emit(1, "altbuf fresh_ok=%d fresh_row0=%s alt_row1=%s main_row1=%s", fresh != INVALID_HANDLE_VALUE, a, b, c);
        if (strcmp(it, "altbuf-resize") == 0) {
            HANDLE go = open_ev("go");
            CONSOLE_SCREEN_BUFFER_INFO bi;
            emit(1, "READY alt");
            if (go)
                WaitForSingleObject(go, 10000);
            Sleep(300);
            if (GetConsoleScreenBufferInfo(alt, &bi))
                emit(1, "altbuf alt-info buffer=%dx%d window=%d,%d,%d,%d", bi.dwSize.X, bi.dwSize.Y, bi.srWindow.Left,
                     bi.srWindow.Top, bi.srWindow.Right, bi.srWindow.Bottom);
            if (GetConsoleScreenBufferInfo(con_out, &bi))
                emit(1, "altbuf main-info buffer=%dx%d window=%d,%d,%d,%d", bi.dwSize.X, bi.dwSize.Y, bi.srWindow.Left,
                     bi.srWindow.Top, bi.srWindow.Right, bi.srWindow.Bottom);
        }
        s2 = SetConsoleActiveScreenBuffer(con_out);
        Sleep(300);
        fresh2 = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                             OPEN_EXISTING, 0, NULL);
        read_cells(fresh2, 0, 0, 9, a, sizeof a);
        read_cells(con_out, 0, 0, 9, b, sizeof b);
        emit(1, "altbuf back ok=%d fresh_row0=%s main_row0=%s", s2, a, b);
        snap_rows(con_out, 0, 0, 3);
    } else if (strncmp(it, "title", 5) == 0 || strcmp(it, "wca") == 0 || strcmp(it, "wcw") == 0) {
        UINT in = (UINT)atoi(arg("incp", "0")), oc = (UINT)atoi(arg("outcp", "0"));
        BOOL c1 = in ? SetConsoleCP(in) : TRUE, c2 = oc ? SetConsoleOutputCP(oc) : TRUE, ok;
        static const char bytes[] = "XA-\xC3\xA9-\xE9-\x80-end";
        WCHAR tw[64];
        DWORD wr = 0, nt;
        emit(1, "cp in_set=%d out_set=%d in=%u out=%u", c1, c2, GetConsoleCP(), GetConsoleOutputCP());
        if (strcmp(it, "titlea") == 0 || strcmp(it, "titlew") == 0) {
            char ta[64];
            ok = strcmp(it, "titlea") == 0 ? SetConsoleTitleA(bytes) : SetConsoleTitleW(L"XW-\x00e9-\x20ac-end");
            nt = GetConsoleTitleW(tw, 64);
            hex16(hx, sizeof hx, tw, (int)nt);
            emit(1, "title set_ok=%d err=%lu w=%s", ok, (unsigned long)(ok ? 0 : GetLastError()), hx);
            nt = GetConsoleTitleA(ta, sizeof ta);
            {
                char h2[200];
                size_t k = 0;
                DWORD j;
                for (j = 0; j < nt && k + 4 < sizeof h2; j++)
                    k += (size_t)snprintf(h2 + k, sizeof h2 - k, "%02x", (unsigned char)ta[j]);
                h2[k] = 0;
                emit(1, "title a=%s", h2);
            }
            Sleep(400);
        } else {
            COORD c = {0, 2};
            SetConsoleCursorPosition(con_out, c);
            ok = strcmp(it, "wca") == 0 ? WriteConsoleA(con_out, bytes, (DWORD)strlen(bytes), &wr, NULL)
                                        : WriteConsoleW(con_out, L"XW-\x00e9-\x20ac-end", 11, &wr, NULL);
            read_cells(con_out, 0, 2, 16, hx, sizeof hx);
            emit(1, "write ok=%d written=%lu err=%lu cells=%s", ok, (unsigned long)wr,
                 (unsigned long)(ok ? 0 : GetLastError()), hx);
        }
    } else if (strcmp(it, "width") == 0) {
        static const WCHAR i0[] = {0x6f22, 0}, i1[] = {0x03b1, 0}, i2[] = {0xD83D, 0xDE00, 0},
                           i3[] = {0xD83D, 0xDC4D, 0xD83C, 0xDFFD, 0}, i4[] = {L'e', 0x0301, 0},
                           i5[] = {0xD83C, 0xDDFA, 0xD83C, 0xDDF8, 0},
                           i6[] = {0xD83D, 0xDC68, 0x200D, 0xD83D, 0xDC69, 0x200D, 0xD83D, 0xDC67, 0},
                           i7[] = {0x2500, 0}, i8[] = {0xFF21, 0};
        static const WCHAR *items[] = {i0, i1, i2, i3, i4, i5, i6, i7, i8};
        for (i = 0; i < 9; i++) {
            COORD c;
            CONSOLE_SCREEN_BUFFER_INFO bi;
            DWORD wr = 0;
            BOOL ok, gi;
            c.X = 0;
            c.Y = (SHORT)(2 + i);
            SetConsoleCursorPosition(con_out, c);
            ok = WriteConsoleW(con_out, items[i], (DWORD)wcslen(items[i]), &wr, NULL);
            gi = GetConsoleScreenBufferInfo(con_out, &bi);
            read_cells(con_out, 0, 2 + i, 10, hx, sizeof hx);
            emit(1, "width k=%d ok=%d units=%u x=%d cells=%s", i, ok, (unsigned)wcslen(items[i]),
                 gi ? bi.dwCursorPosition.X : -1, hx);
        }
    } else {
        emit(1, "unknown-item %s", it);
        return 2;
    }
    out("\r\n<<LEGACY-END>>\r\n");
    Sleep(300);
    return 0;
}

/* ---------- reflow: the console's cells across resizes (plan §5.9) ---------- */

/* reflow kind=main|alt|wide wrap=1|0
 * Writes eight hard-broken lines of indexed characters (line k: "kk:" then "abc...789" cycling,
 * lengths 10, 60, 119, 120, 121, 180, 250, 30; wide: every fifth character is U+6F22) with the
 * console's wrap-at-EOL mode set by wrap; alt: inside the VT alternate screen. READY; then each
 * BASE-snapshot records a snapshot (snap_rows), BASE-go leaves the alternate screen, BASE-stop
 * exits 0. */
static int mode_reflow(void)
{
    static const int lens[] = {10, 60, 119, 120, 121, 180, 250, 30};
    static const char cyc[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    const char *kind = arg("kind", "main");
    int wrap = strcmp(arg("wrap", "1"), "1") == 0, wide = strcmp(kind, "wide") == 0, k, i, s = 0;
    char line[1200];
    DWORD m = 0;
    BOOL got, set;
    HANDLE ev[3];

    vt_on(line, sizeof line);
    got = GetConsoleMode(con_out, &m);
    set = SetConsoleMode(con_out, wrap ? m | ENABLE_WRAP_AT_EOL_OUTPUT : m & ~(DWORD)ENABLE_WRAP_AT_EOL_OUTPUT);
    emit(1, "reflow wrap=%d get_ok=%d before=0x%lx set_ok=%d", wrap, got, (unsigned long)m, set);
    if (strcmp(kind, "alt") == 0)
        out("\x1b[?1049h");
    out("\x1b[H");
    for (k = 0; k < 8; k++) {
        size_t len = (size_t)sprintf(line, "%02d:", k);
        for (i = 3; i < lens[k]; i++) {
            if (wide && i % 5 == 0)
                len += (size_t)sprintf(line + len, "\xe6\xbc\xa2");
            else
                line[len++] = cyc[i % 36];
        }
        line[len++] = '\r';
        line[len++] = '\n';
        line[len] = 0;
        out(line);
    }
    ev[0] = open_ev("snapshot");
    ev[1] = open_ev("go");
    ev[2] = open_ev("stop");
    emit(1, "READY reflow kind=%s", kind);
    for (;;) {
        DWORD w = ev[0] && ev[1] && ev[2] ? WaitForMultipleObjects(3, ev, FALSE, 60000) : WAIT_FAILED;
        if (w == WAIT_OBJECT_0)
            snap_rows(con_out, s++, 0, 59);
        else if (w == WAIT_OBJECT_0 + 1) {
            out("\x1b[?1049l");
            emit(1, "reflow left-alt");
        } else
            return 0;
    }
}

/* ---------- envcheck: a client with a restricted token (plan §5.8) ---------- */

/* envcheck: reports through the console itself, since a restricted client may be unable to open
 * the record ring: "<<ENV ring=0|1 out=.. in=.. il=0x.. appc=0|1>>", then reads one cooked line
 * and writes "<<ECHO line>>". Exit 0. */
static int mode_envcheck(void)
{
    HANDLE tok = NULL;
    union {
        TOKEN_MANDATORY_LABEL l;
        char pad[128];
    } b;
    DWORD len = 0, isac = 0, il = 0, n = 0, i;
    char line[200], in[128];
    BOOL ok;

    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        if (GetTokenInformation(tok, TokenIntegrityLevel, &b, sizeof b, &len))
            il = *GetSidSubAuthority(b.l.Label.Sid, *GetSidSubAuthorityCount(b.l.Label.Sid) - 1);
        GetTokenInformation(tok, TokenIsAppContainer, &isac, sizeof isac, &len);
        CloseHandle(tok);
    }
    snprintf(line, sizeof line, "<<ENV ring=%d out=%s in=%s il=0x%lx appc=%lu>>\r\n", ring != NULL, out_src, in_src,
             (unsigned long)il, (unsigned long)isac);
    ok = out(line);
    emit(1, "envcheck written=%d il=0x%lx appc=%lu", ok, (unsigned long)il, (unsigned long)isac);
    ok = ReadFile(con_in, in, sizeof in - 1, &n, NULL);
    if (!ok)
        n = 0;
    for (i = 0; i < n; i++)
        if (in[i] == '\r' || in[i] == '\n' || (unsigned char)in[i] < 32)
            in[i] = '.';
    in[n] = 0;
    snprintf(line, sizeof line, "<<ECHO ok=%d %s>>\r\n", ok, in);
    out(line);
    emit(1, "envcheck read ok=%d n=%lu", ok, (unsigned long)n);
    Sleep(200);
    return 0;
}

/* ---------- tree: lifetime, process groups, jobs (see src/common/tree.h) ---------- */

static char tree_role = 'R';
static int tree_producer = 1;
static HANDLE tree_kids[TREE_NROLES];

static BOOL WINAPI tree_ctrl(DWORD type)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    emit(tree_producer, "ctrl role=%c type=%lu t=%lld", tree_role, (unsigned long)type, t.QuadPart);
    return TRUE;
}

static void tree_members(void)
{
    DWORD small[4], *list = small, cap = 4, n, i, err;

    /* retried with an array as large as the count reported, so no member is cut off */
    for (;;) {
        n = GetConsoleProcessList(list, cap);
        err = n ? 0 : GetLastError();
        if (n <= cap || n > 4096)
            break;
        if (list != small)
            free(list);
        cap = n + 8;
        list = (DWORD *)malloc(cap * sizeof *list);
        if (!list) {
            emit(tree_producer, "members role=%c n=-1 err=8", tree_role);
            return;
        }
    }
    emit(tree_producer, "members role=%c n=%lu err=%lu", tree_role, (unsigned long)n, (unsigned long)err);
    for (i = 0; i < n && i < cap; i++)
        emit(tree_producer, "member role=%c k=%lu pid=%lu", tree_role, (unsigned long)i, (unsigned long)list[i]);
    if (list != small)
        free(list);
}

static void tree_spawn(char role, const char *cmdmap, const char *extra)
{
    WCHAR self[MAX_PATH], cmd[1024];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    LARGE_INTEGER t;
    DWORD flags = role == 'G' ? CREATE_NEW_PROCESS_GROUP : 0;
    BOOL ok;
    int k = tree_role_index(role);

    GetModuleFileNameW(NULL, self, MAX_PATH);
    swprintf(cmd, 1024, L"\"%ls\" tree role=%hc cmd=%hs ring=%hs ev=- %hs", self, role, cmdmap, arg("ring", "-"),
             extra);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    QueryPerformanceCounter(&t);
    ok = CreateProcessW(NULL, cmd, NULL, NULL, FALSE, flags, NULL, NULL, &si, &pi);
    emit(tree_producer, "spawned role=%c pid=%lu ok=%d err=%lu new_group=%d t=%lld", role,
         (unsigned long)(ok ? pi.dwProcessId : 0), ok, (unsigned long)(ok ? 0 : GetLastError()), flags != 0,
         t.QuadPart);
    if (ok) {
        CloseHandle(pi.hThread);
        if (k >= 0)
            tree_kids[k] = pi.hProcess;
        else
            CloseHandle(pi.hProcess);
    }
}

static DWORD WINAPI tree_reader(LPVOID unused)
{
    unsigned char b[64];
    char hx[140];
    DWORD n;
    (void)unused;
    for (;;) {
        BOOL ok = ReadFile(con_in, b, sizeof b, &n, NULL);
        if (!ok || !n) {
            emit(tree_producer, "rx-end role=%c ok=%d n=%lu err=%lu", tree_role, ok, (unsigned long)n,
                 (unsigned long)(ok ? 0 : GetLastError()));
            return 0;
        }
        hexs(hx, sizeof hx, b, n);
        emit(tree_producer, "rx role=%c n=%lu hex=%s", tree_role, (unsigned long)n, hx);
    }
}

static void tree_set_input(const char *proc)
{
    DWORD m = 0, after = 0, want;
    BOOL got, set = FALSE;

    if (strcmp(proc, "keep") == 0)
        return;
    got = GetConsoleMode(con_in, &m);
    want = m & ~(DWORD)(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT);
    want = strcmp(proc, "on") == 0 ? want | ENABLE_PROCESSED_INPUT : want & ~(DWORD)ENABLE_PROCESSED_INPUT;
    if (got)
        set = SetConsoleMode(con_in, want);
    GetConsoleMode(con_in, &after);
    emit(tree_producer, "inmode role=%c proc=%s get_ok=%d before=0x%lx set_ok=%d after=0x%lx", tree_role, proc, got,
         (unsigned long)m, set, (unsigned long)after);
}

/* tree role=R|D|G|N|A cmd=NAME [kids=LETTERS] [goptin=1] [optin=1] [proc=on|off|keep] [reader=1]
 *      [attach=PID]
 * One process of a process-tree arm. The root starts its kids (G with CREATE_NEW_PROCESS_GROUP,
 * given optin=1 when goptin=1); optin=1 calls SetConsoleCtrlHandler(NULL, FALSE) so Ctrl+C reaches
 * a new group; A starts without a console and attaches to process PID. Every control event is
 * recorded and handled. Then each command from the host is carried out (see tree.h); exit 0
 * after 120 s without one. */
static int mode_tree(void)
{
    const char *cmdmap = arg("cmd", ""), *kids = arg("kids", "");
    char name[256];
    WCHAR w[256];
    HANDLE map, ev;
    tree_cmds *tc;
    tree_slot *slot;
    LONG last = 0;
    int k;

    tree_role = arg("role", "R")[0];
    k = tree_role_index(tree_role);
    tree_producer = tree_role == 'R' ? 1 : tree_role == 'D' ? 2 : tree_role == 'G' ? 6 : tree_role == 'N' ? 7 : 5;
    if (k < 0)
        return 12;
    if (tree_role == 'A') {
        DWORD pid = (DWORD)atoi(arg("attach", "0"));
        BOOL f = FreeConsole(), a = AttachConsole(pid);
        emit(tree_producer, "attach role=A free_ok=%d ok=%d err=%lu", f, a, (unsigned long)(a ? 0 : GetLastError()));
        open_console();
    }
    SetConsoleCtrlHandler(tree_ctrl, TRUE);
    if (strcmp(arg("optin", "0"), "1") == 0) {
        BOOL ok = SetConsoleCtrlHandler(NULL, FALSE);
        emit(tree_producer, "optin role=%c ok=%d err=%lu", tree_role, ok, (unsigned long)(ok ? 0 : GetLastError()));
    }
    tree_set_input(arg("proc", "keep"));
    MultiByteToWideChar(CP_UTF8, 0, cmdmap, -1, w, 256);
    map = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, w);
    tc = map ? (tree_cmds *)MapViewOfFile(map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof *tc) : NULL;
    snprintf(name, sizeof name, "%s-%c", cmdmap, tree_role);
    MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 256);
    ev = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, w);
    if (!tc || !ev) {
        emit(tree_producer, "tree-setup-failed role=%c map=%d ev=%d", tree_role, tc != NULL, ev != NULL);
        return 11;
    }
    slot = &tc->slot[k];
    for (; *kids; kids++)
        tree_spawn(*kids, cmdmap, *kids == 'G' && strcmp(arg("goptin", "0"), "1") == 0 ? "optin=1" : "");
    if (strcmp(arg("reader", "0"), "1") == 0 && !CreateThread(NULL, 0, tree_reader, NULL, 0, NULL))
        emit(tree_producer, "reader-failed role=%c err=%lu", tree_role, (unsigned long)GetLastError());
    emit(tree_producer, "READY role=%c pid=%lu", tree_role, (unsigned long)GetCurrentProcessId());
    for (;;) {
        LONG seq, cmd, a, b, c;
        LARGE_INTEGER t0, t1;
        BOOL ok, ok2;
        DWORD err;

        if (WaitForSingleObject(ev, 120000) != WAIT_OBJECT_0) {
            emit(tree_producer, "tree-timeout role=%c", tree_role);
            return 0;
        }
        seq = InterlockedCompareExchange(&slot->seq, 0, 0);
        if (seq == last)
            continue;
        last = seq;
        cmd = slot->cmd;
        a = slot->a;
        b = slot->b;
        c = slot->c;
        emit(tree_producer, "done role=%c seq=%ld cmd=%ld", tree_role, (long)seq, (long)cmd);
        QueryPerformanceCounter(&t0);
        switch (cmd) {
        case TC_EXIT:
            emit(tree_producer, "exiting role=%c code=%ld t=%lld", tree_role, (long)a, t0.QuadPart);
            ExitProcess((UINT)a);
            break;
        case TC_DETACH:
            ok = FreeConsole();
            err = ok ? 0 : GetLastError();
            QueryPerformanceCounter(&t1);
            emit(tree_producer, "detached role=%c ok=%d err=%lu t0=%lld t1=%lld", tree_role, ok, (unsigned long)err,
                 t0.QuadPart, t1.QuadPart);
            break;
        case TC_MEMBERS:
            tree_members();
            break;
        case TC_GEN:
            ok = GenerateConsoleCtrlEvent((DWORD)a, (DWORD)b);
            err = ok ? 0 : GetLastError();
            QueryPerformanceCounter(&t1);
            emit(tree_producer, "gen role=%c type=%ld target=%c ok=%d err=%lu t0=%lld t1=%lld", tree_role, (long)a,
                 c ? (char)c : '0', ok, (unsigned long)err, t0.QuadPart, t1.QuadPart);
            break;
        case TC_REATTACH:
            ok = FreeConsole();
            ok2 = AttachConsole(b ? (DWORD)b : ATTACH_PARENT_PROCESS);
            err = ok2 ? 0 : GetLastError();
            if (ok2)
                open_console();
            if (a)
                SetConsoleCtrlHandler(tree_ctrl, TRUE);
            QueryPerformanceCounter(&t1);
            emit(tree_producer, "reattached role=%c free_ok=%d ok=%d err=%lu reinstalled=%ld t0=%lld t1=%lld",
                 tree_role, ok, ok2, (unsigned long)err, (long)a, t0.QuadPart, t1.QuadPart);
            break;
        case TC_MARK: {
            char m[48];
            DWORD wr = 0;
            snprintf(m, sizeof m, "<<M-%c-%ld>>", tree_role, (long)a);
            ok = WriteFile(con_out, m, (DWORD)strlen(m), &wr, NULL);
            err = ok ? 0 : GetLastError();
            QueryPerformanceCounter(&t1);
            emit(tree_producer, "mark role=%c n=%ld ok=%d written=%lu err=%lu t0=%lld t1=%lld", tree_role, (long)a, ok,
                 (unsigned long)wr, (unsigned long)err, t0.QuadPart, t1.QuadPart);
            break;
        }
        case TC_SPAWN:
            tree_spawn((char)a, cmdmap, "");
            break;
        default:
            emit(tree_producer, "unknown-cmd role=%c cmd=%ld", tree_role, (long)cmd);
        }
    }
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    const char *die;

    nargs = argc;
    args = argv;
    /* "-" means none: the leak probe's children have no ring and no events */
    if (strcmp(arg("ring", "-"), "-") != 0 && !ring_attach(arg("ring", "")))
        fprintf(stderr, "conchild: no ring\n");
    if (strcmp(arg("ev", "-"), "-") != 0)
        snprintf(ev_base, sizeof ev_base, "%s", arg("ev", ""));
    die = arg("die", NULL);
    if (die && strchr(die, ':')) {
        static char point[32];
        snprintf(point, sizeof point, "%.*s", (int)(strchr(die, ':') - die), die);
        die_point = point;
        die_at = atol(strchr(die, ':') + 1);
    }
    emit(1, "start pid=%lu mode=%s", (unsigned long)GetCurrentProcessId(), mode);
    if (strcmp(mode, "shmtest") == 0) {
        int i, n = atoi(arg("n", "5"));
        for (i = 1; i <= n; i++)
            emit(1, "shmtest %d", i);
        return 0;
    }
    if (strcmp(mode, "stdio") == 0)
        return mode_stdio();
    if (strcmp(mode, "inject") == 0)
        return mode_inject();
    open_console();
    if (strcmp(mode, "tree") == 0)
        return mode_tree();
    if (strcmp(mode, "load") == 0)
        return mode_load();
    if (strcmp(mode, "legacy") == 0)
        return mode_legacy();
    if (strcmp(mode, "reflow") == 0)
        return mode_reflow();
    if (strcmp(mode, "envcheck") == 0)
        return mode_envcheck();
    if (strcmp(mode, "short") == 0) {
        out_logged("SHORT-MARKER", "SHORT-MARKER\r\n");
        return 0;
    }
    if (strcmp(mode, "linger") == 0) {
        int ms = atoi(arg("ms", "0"));
        out_logged("QUICK-MARKER", "QUICK-MARKER\r\n");
        if (ms > 0)
            Sleep((DWORD)ms);
        return 0;
    }
    if (strcmp(mode, "payload") == 0)
        return mode_payload(atoi(arg("lines", "20")));
    if (strcmp(mode, "item") == 0)
        return mode_item(atoi(arg("k", "1")));
    if (strcmp(mode, "vtitem") == 0)
        return mode_vtitem(arg("name", ""));
    if (strcmp(mode, "emit") == 0)
        return mode_emit();
    if (strcmp(mode, "scroll") == 0)
        return mode_scroll();
    if (strcmp(mode, "idle") == 0) { /* idle [hold=MS] [mark=1] [fill=LINES]: exit code 4 means the hold ran out */
        int fill = atoi(arg("fill", "0")), fl;
        SetConsoleCtrlHandler(on_ctrl, TRUE);
        if (fill > 0) { /* a screen with text on it: LINES lines of 78 characters, written before READY */
            char line[81];
            DWORD wr = 0, total = 0;
            BOOL ok = TRUE;
            for (fl = 0; fl < fill && fl < 200 && ok; fl++) {
                int c;
                for (c = 0; c < 78; c++)
                    line[c] = (char)('A' + (fl + c) % 26);
                line[78] = '\r';
                line[79] = '\n';
                ok = WriteFile(con_out, line, 80, &wr, NULL);
                total += wr;
            }
            emit(1, "idle-fill lines=%d ok=%d written=%lu err=%lu", fl, ok, (unsigned long)total,
                 (unsigned long)(ok ? 0 : GetLastError()));
        }
        emit(1, "READY idle");
        if (strcmp(arg("mark", "0"), "1") == 0) {
            /* which console is this: a marker written to it, its process list and window */
            static const char mk[] = "<<IDLE-MARK>>";
            DWORD wr = 0, plist[16], np;
            BOOL ok = WriteFile(con_out, mk, sizeof mk - 1, &wr, NULL);
            DWORD werr = ok ? 0 : GetLastError();
            np = GetConsoleProcessList(plist, 16);
            emit(1, "idle-mark ok=%d written=%lu err=%lu procs=%lu procs_err=%lu window=%d", ok, (unsigned long)wr,
                 (unsigned long)werr, (unsigned long)np, (unsigned long)(np ? 0 : GetLastError()),
                 GetConsoleWindow() != NULL);
        }
        Sleep((DWORD)atoi(arg("hold", "60000")));
        return 4;
    }
    if (strcmp(mode, "stdin") == 0)
        return mode_stdin(strcmp(arg("api", "readfile"), "readconsole") == 0);
    if (strcmp(mode, "ctrl") == 0) {
        SetConsoleCtrlHandler(on_ctrl, TRUE);
        emit(1, "READY");
        Sleep(10000);
        emit(1, "timeout");
        return 5;
    }
    if (strcmp(mode, "alive") == 0) {
        int i;
        SetConsoleCtrlHandler(on_ctrl, TRUE);
        emit(1, "READY");
        for (i = 0; i < 600; i++) {
            emit(1, "tick");
            Sleep(100);
        }
        return 6;
    }
    if (strcmp(mode, "watch") == 0)
        return mode_watch();
    if (strcmp(mode, "read") == 0)
        return mode_read();
    if (strcmp(mode, "wake") == 0)
        return mode_wake();
    if (strcmp(mode, "flood") == 0)
        return mode_flood();
    if (strcmp(mode, "handler") == 0) {
        SetConsoleCtrlHandler(on_close_marker, TRUE);
        emit(1, "READY handler");
        Sleep(60000);
        return 4;
    }
    emit(1, "unknown-mode");
    return 2;
}
