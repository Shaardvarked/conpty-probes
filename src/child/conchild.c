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
 *        [cp=N|keep] [cap=N] [first=ms] [drain=ms]
 *                      READY, then on each BASE-go read one item's input with timed, cancellable
 *                      reads and record every read (see mode_read); exit 0 on BASE-stop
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
    int api;
    DWORD cap;
    HANDLE start, done, thread;
    unsigned char *buf;
    DWORD n, err;
    BOOL ok;
    LARGE_INTEGER t0, t1;
} reader_t;

static DWORD WINAPI reader_thread(LPVOID p)
{
    reader_t *r = p;

    for (;;) {
        WaitForSingleObject(r->start, INFINITE);
        r->n = 0;
        QueryPerformanceCounter(&r->t0);
        if (r->api == API_READFILE)
            r->ok = ReadFile(con_in, r->buf, r->cap, &r->n, NULL);
        else if (r->api == API_READCONSOLE)
            r->ok = ReadConsoleW(con_in, r->buf, r->cap, &r->n, NULL);
        else
            r->ok = ReadConsoleInputW(con_in, (INPUT_RECORD *)r->buf, r->cap, &r->n);
        QueryPerformanceCounter(&r->t1);
        r->err = r->ok ? 0 : GetLastError();
        SetEvent(r->done);
    }
}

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

/* The data of one read, in records: the first 64 bytes (32 UTF-16 units) in the rd record, the
 * rest in rx records of 96 bytes each. UTF-16 units appear little-endian in the hex. */
static void emit_data(int g, int k, const unsigned char *b, size_t nbytes, const char *head)
{
    char hx[200];
    size_t first = nbytes < 64 ? nbytes : 64, off;

    hexs(hx, sizeof hx, b, first);
    emit(1, "%s x=%s", head, hx);
    for (off = first; off < nbytes; off += 96) {
        size_t m = nbytes - off < 96 ? nbytes - off : 96;
        hexs(hx, sizeof hx, b + off, m);
        emit(1, "rx g=%d k=%d o=%lu x=%s", g, k, (unsigned long)off, hx);
    }
}

static void emit_record(int g, int k, int i, const INPUT_RECORD *r)
{
    switch (r->EventType) {
    case KEY_EVENT:
        emit(1, "ev g=%d k=%d i=%d key d=%d r=%u vk=0x%x sc=0x%x ch=0x%x cks=0x%lx", g, k, i, r->Event.KeyEvent.bKeyDown,
             r->Event.KeyEvent.wRepeatCount, r->Event.KeyEvent.wVirtualKeyCode, r->Event.KeyEvent.wVirtualScanCode,
             r->Event.KeyEvent.uChar.UnicodeChar, (unsigned long)r->Event.KeyEvent.dwControlKeyState);
        break;
    case MOUSE_EVENT:
        emit(1, "ev g=%d k=%d i=%d mouse x=%d y=%d b=0x%lx cks=0x%lx f=0x%lx", g, k, i,
             r->Event.MouseEvent.dwMousePosition.X, r->Event.MouseEvent.dwMousePosition.Y,
             (unsigned long)r->Event.MouseEvent.dwButtonState, (unsigned long)r->Event.MouseEvent.dwControlKeyState,
             (unsigned long)r->Event.MouseEvent.dwEventFlags);
        break;
    case WINDOW_BUFFER_SIZE_EVENT:
        emit(1, "ev g=%d k=%d i=%d size %dx%d", g, k, i, r->Event.WindowBufferSizeEvent.dwSize.X,
             r->Event.WindowBufferSizeEvent.dwSize.Y);
        break;
    case FOCUS_EVENT:
        emit(1, "ev g=%d k=%d i=%d focus %d", g, k, i, r->Event.FocusEvent.bSetFocus);
        break;
    case MENU_EVENT:
        emit(1, "ev g=%d k=%d i=%d menu %u", g, k, i, r->Event.MenuEvent.dwCommandId);
        break;
    default:
        emit(1, "ev g=%d k=%d i=%d type=%u", g, k, i, r->EventType);
    }
}

/* What a record contributes to the item's hash: the fields that carry input. */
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

/* read api=readfile|readconsole|readinput mode=raw|vt|proc|cooked|rec|recmw|recvt
 *      [regime=pend|queue] [cp=65001|keep] [cap=N] [first=ms] [drain=ms]
 * Each go event starts one item. In regime pend the child announces "enter g=N " and enters a
 * read before the host writes; in regime queue the host has written before the go. The item's
 * first read times out after first= ms, later ones after drain= ms; a read that times out is
 * cancelled (CancelSynchronousIo) and the item ends ("drained g=N "). A read that cannot be
 * cancelled retires the session. */
static int mode_read(void)
{
    const char *apis = arg("api", "readfile"), *mode = arg("mode", "raw"), *regime = arg("regime", "pend");
    const char *cps = arg("cp", "65001");
    DWORD first_ms = (DWORD)atoi(arg("first", "1500")), drain_ms = (DWORD)atoi(arg("drain", "200"));
    DWORD dflt = 0, want, after = 0, unit;
    UINT cp0 = GetConsoleCP(), ocp0 = GetConsoleOutputCP();
    BOOL got, set, cpset = TRUE;
    reader_t r;
    HANDLE ev[2];
    int g, pend = strcmp(regime, "pend") == 0;

    memset(&r, 0, sizeof r);
    r.api = strcmp(apis, "readconsole") == 0 ? API_READCONSOLE
            : strcmp(apis, "readinput") == 0 ? API_READINPUT
                                             : API_READFILE;
    unit = r.api == API_READFILE ? 1 : r.api == API_READCONSOLE ? sizeof(WCHAR) : sizeof(INPUT_RECORD);
    r.cap = (DWORD)atoi(arg("cap", r.api == API_READINPUT ? "64" : "256"));
    r.buf = calloc(r.cap ? r.cap : 1, unit);
    r.start = CreateEventW(NULL, FALSE, FALSE, NULL);
    r.done = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (strcmp(cps, "keep") != 0)
        cpset = SetConsoleCP((UINT)atoi(cps));
    got = GetConsoleMode(con_in, &dflt);
    want = read_mode_bits(mode, dflt);
    set = SetConsoleMode(con_in, want);
    GetConsoleMode(con_in, &after);
    emit(1, "inmode api=%s mode=%s regime=%s get_ok=%d default=0x%lx want=0x%lx set_ok=%d err=%lu after=0x%lx", apis,
         mode, regime, got, (unsigned long)dflt, (unsigned long)want, set, (unsigned long)(set ? 0 : GetLastError()),
         (unsigned long)after);
    emit(1, "cp default=%u out_default=%u set=%s set_ok=%d now=%u cap=%lu first=%lu drain=%lu", cp0, ocp0, cps, cpset,
         GetConsoleCP(), (unsigned long)r.cap, (unsigned long)first_ms, (unsigned long)drain_ms);
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    r.thread = CreateThread(NULL, 0, reader_thread, &r, 0, NULL);
    ev[0] = open_ev("go");
    ev[1] = open_ev("stop");
    if (!r.buf || !r.start || !r.done || !r.thread || !ev[0] || !ev[1]) {
        emit(1, "read-setup-failed err=%lu", (unsigned long)GetLastError());
        return 11;
    }
    emit(1, "READY read");
    for (g = 1;; g++) {
        DWORD w = WaitForMultipleObjects(2, ev, FALSE, 120000);
        unsigned long h = 2166136261UL;
        unsigned long long total = 0;
        int k, reads = 0, zero = 0, errors = 0, late = 0, cancelled = 0, details = 0;
        LONG64 tf = 0, tl = 0;

        if (w != WAIT_OBJECT_0) {
            emit(1, w == WAIT_OBJECT_0 + 1 ? "stop" : "timeout");
            return w == WAIT_OBJECT_0 + 1 ? 0 : 12;
        }
        if (pend)
            emit(1, "enter g=%d ", g);
        for (k = 1;; k++) {
            DWORD wd;
            int is_late = 0;
            char head[160];

            SetEvent(r.start);
            wd = WaitForSingleObject(r.done, k == 1 ? first_ms : drain_ms);
            if (wd == WAIT_TIMEOUT) {
                BOOL c = CancelSynchronousIo(r.thread);
                DWORD cerr = c ? 0 : GetLastError(), w2 = WaitForSingleObject(r.done, 2000);
                if (w2 != WAIT_OBJECT_0) {
                    emit(1, "unresolved g=%d k=%d cancel_ok=%d cancel_err=%lu", g, k, c, (unsigned long)cerr);
                    emit(1, "drained g=%d reads=%d n=%llu h=%08lx zero=%d errors=%d late=%d unresolved=1 ", g, reads,
                         total, h, zero, errors, late);
                    emit(1, "retired");
                    WaitForSingleObject(ev[1], 120000);
                    return 10;
                }
                cancelled = 1;
                if (!(r.ok && r.n > 0)) {
                    emit(1, "cancel g=%d k=%d cancel_ok=%d cancel_err=%lu read_ok=%d read_err=%lu n=%lu t0=%lld t1=%lld",
                         g, k, c, (unsigned long)cerr, r.ok, (unsigned long)r.err, (unsigned long)r.n, r.t0.QuadPart,
                         r.t1.QuadPart);
                    break;
                }
                is_late = 1; /* completed with data after the cancellation was requested */
                late++;
            }
            reads++;
            if (!tf)
                tf = r.t1.QuadPart;
            tl = r.t1.QuadPart;
            if (!r.ok)
                errors++;
            else if (r.n == 0)
                zero++;
            if (r.ok && r.api != API_READINPUT) {
                h = fnv(h, r.buf, (size_t)r.n * unit);
                total += r.n;
            } else if (r.ok) {
                DWORD i;
                for (i = 0; i < r.n; i++)
                    h = record_hash(h, (INPUT_RECORD *)r.buf + i);
                total += r.n;
            }
            if (details < 48) {
                details++;
                snprintf(head, sizeof head, "rd g=%d k=%d ok=%d n=%lu err=%lu late=%d t0=%lld t1=%lld", g, k, r.ok,
                         (unsigned long)r.n, (unsigned long)r.err, is_late, r.t0.QuadPart, r.t1.QuadPart);
                if (r.ok && r.api != API_READINPUT) {
                    emit_data(g, k, r.buf, (size_t)r.n * unit, head);
                } else {
                    DWORD i;
                    emit(1, "%s", head);
                    for (i = 0; r.ok && i < r.n && i < 128; i++)
                        emit_record(g, k, (int)i, (INPUT_RECORD *)r.buf + i);
                }
            }
            if (is_late || (!r.ok && errors >= 3))
                break;
        }
        emit(1, "drained g=%d reads=%d n=%llu h=%08lx zero=%d errors=%d late=%d cancelled=%d tf=%lld tl=%lld ", g,
             reads, total, h, zero, errors, late, cancelled, tf, tl);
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
    open_console();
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
    if (strcmp(mode, "idle") == 0) {
        SetConsoleCtrlHandler(on_ctrl, TRUE);
        emit(1, "READY idle");
        Sleep(60000);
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
    emit(1, "unknown-mode");
    return 2;
}
