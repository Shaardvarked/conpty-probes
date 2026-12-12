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
 *      [tail=1]
 * A reader thread records every read (rd, with rx or ev detail). In regime pend it re-enters the
 * read as soon as one returns, so a read is always pending when the host writes; in regime queue
 * it does one read per BASE-go. BASE-challenge cancels the pending read with CancelSynchronousIo
 * (only the cancellation arms use it); BASE-stop records the totals and exits. vtout=1 sets UTF-8
 * output with VT processing. On each BASE-snapshot the child records its cursor, writes the qhex
 * bytes (if any) to its output, checks the write and records the cursor again. detail limits the
 * rx and ev records; after quiet reads only every 64th read is recorded (the totals stay exact). */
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

static int inject_item(HANDLE conin, const char *item, int i)
{
    INPUT_RECORD r[2];
    DWORD n = 0, w = 0;
    LARGE_INTEGER t0, t1;
    BOOL ok;

    memset(r, 0, sizeof r);
    if (strcmp(item, "M1") == 0 || strcmp(item, "M0") == 0 || strcmp(item, "MV") == 0) {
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
 * released at 10,5), MV (a move to 12,6), F1 or F0 (focus in or out). */
static int mode_inject(void)
{
    DWORD pid = (DWORD)atoi(arg("pid", "0")), list[64], n;
    char plan[512], *items[64], *tok;
    int burst = atoi(arg("burst", "0")), attached = 0, i = 0, nitems = 0, k;
    HANDLE ev[3], conin = INVALID_HANDLE_VALUE;

    snprintf(plan, sizeof plan, "%s", arg("plan", ""));
    for (tok = strtok(plan, ","); tok && nitems < 64; tok = strtok(NULL, ","))
        items[nitems++] = tok;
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
            int has_child = 0, has_self = 0;
            n = a ? GetConsoleProcessList(list, 64) : 0;
            for (k = 0; k < (int)n && k < 64; k++) {
                has_child |= list[k] == pid;
                has_self |= list[k] == GetCurrentProcessId();
            }
            if (a) {
                conin = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                    OPEN_EXISTING, 0, NULL);
                ce = conin == INVALID_HANDLE_VALUE ? GetLastError() : 0;
            }
            attached = a;
            emit(5, "H attached ok=%d err=%lu members=%lu has_child=%d has_self=%d conin=%d conin_err=%lu", a,
                 (unsigned long)e, (unsigned long)n, has_child, has_self, conin != INVALID_HANDLE_VALUE,
                 (unsigned long)ce);
            continue;
        }
        do {
            if (i < nitems)
                inject_item(conin, items[i], i + 1);
            i++;
        } while (burst && i < nitems);
    }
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
    if (strcmp(mode, "emit") == 0)
        return mode_emit();
    if (strcmp(mode, "scroll") == 0)
        return mode_scroll();
    if (strcmp(mode, "idle") == 0) { /* idle [hold=MS] [mark=1]: exit code 4 means the hold ran out */
        SetConsoleCtrlHandler(on_ctrl, TRUE);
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
