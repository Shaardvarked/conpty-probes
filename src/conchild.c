/* conchild: the program conprobe runs inside a pseudoconsole.
 *
 * Usage: conchild MODE [SIDE_LOG] [OPTION]
 *
 * Every mode that takes SIDE_LOG appends lines "<ms> <event>" to it, where <ms> is
 * QueryPerformanceCounter time in milliseconds. The counter is system-wide, so conprobe
 * can put these events on its own timeline. The side log is a plain file, so it records
 * what the child saw even when the pseudoconsole's output never reaches the host.
 *
 * Every mode but marker writes to and reads from its console: the standard handles when
 * they are console handles, otherwise CONOUT$ and CONIN$ (logged as "using ...").
 *
 * Modes:
 *   short             write SHORT-MARKER and a newline, exit 0
 *   linger N          write QUICK-MARKER and a newline, wait N ms, exit 0
 *   marker [LOG]      write ESCAPE-MARKER-42 and a newline to the standard output handle as
 *                     received, and log what the standard handles are; exit 0
 *   item N            write catalogue item N (1 to 17) between markers, exit 7
 *   emit              write the escape-sequence catalogue twice (console mode as found,
 *                     then with virtual terminal processing on), exit 7
 *   stdin LOG [readconsole]
 *                     log READY, then read standard input until end of input or an error,
 *                     with ReadFile (default) or ReadConsoleW; exit 0 on end of input,
 *                     3 on an error
 *   ctrl LOG          log READY, then wait 10 s for console control events; exit 5
 *   alive LOG         log READY, then log "tick" every 100 ms for 60 s; exit 6
 *   watch LOG         write five lines, log READY, then for 20 s log every change of the window
 *                     and buffer size, cursor, first two rows, console window visibility, owner
 *                     and parent, and every console input event; exit 8
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static LARGE_INTEGER qpf;
static HANDLE side = INVALID_HANDLE_VALUE;
static HANDLE con_in, con_out;
static const char *in_src = "std", *out_src = "std";

static double qpc_ms(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)qpf.QuadPart;
}

static void side_log(const char *fmt, ...)
{
    char line[512];
    int n;
    DWORD w;
    va_list ap;

    if (side == INVALID_HANDLE_VALUE)
        return;
    n = snprintf(line, sizeof line, "%.3f ", qpc_ms());
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof line - (size_t)n - 2, fmt, ap);
    va_end(ap);
    line[n++] = '\n';
    WriteFile(side, line, (DWORD)n, &w, NULL);
}

static BOOL WINAPI on_ctrl(DWORD type)
{
    side_log("ctrl %lu", (unsigned long)type);
    return TRUE;
}

/* The console's input and output: the standard handles when they are console handles,
 * otherwise CONIN$ and CONOUT$, so that the child reaches its console however it was
 * started. Which was used is logged. */
static void open_console(void)
{
    DWORD m;

    con_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleMode(con_out, &m)) {
        con_out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_EXISTING, 0, NULL);
        out_src = "CONOUT$";
    }
    con_in = GetStdHandle(STD_INPUT_HANDLE);
    if (!GetConsoleMode(con_in, &m)) {
        con_in = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                             OPEN_EXISTING, 0, NULL);
        in_src = "CONIN$";
    }
}

static void out_bytes(const char *s, size_t n)
{
    DWORD w;
    WriteFile(con_out, s, (DWORD)n, &w, NULL);
}

static void out(const char *s)
{
    out_bytes(s, strlen(s));
}

/* Whether the standard handles are console handles, their types, and the console handles
 * actually used with their modes. */
static void log_modes(void)
{
    DWORD in_mode = 0, out_mode = 0;
    HANDLE si = GetStdHandle(STD_INPUT_HANDLE), so = GetStdHandle(STD_OUTPUT_HANDLE);
    BOOL in_ok = GetConsoleMode(si, &in_mode);
    BOOL out_ok = GetConsoleMode(so, &out_mode);

    side_log("std in_console=%d in_type=%lu out_console=%d out_type=%lu", in_ok, (unsigned long)GetFileType(si),
             out_ok, (unsigned long)GetFileType(so));
    in_ok = GetConsoleMode(con_in, &in_mode);
    out_ok = GetConsoleMode(con_out, &out_mode);
    side_log("using in=%s ok=%d mode=0x%lx out=%s ok=%d mode=0x%lx", in_src, in_ok, (unsigned long)in_mode, out_src,
             out_ok, (unsigned long)out_mode);
}

/* The catalogue: item k (1 to 17) of the output whose rendering is measured. */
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

/* The whole catalogue, each item after a plain-text marker. */
static void catalogue(char seg)
{
    char m[16];
    int k;

    for (k = 1; k <= 17; k++) {
        snprintf(m, sizeof m, "<<%c%02d>>", seg, k);
        out(m);
        item(k);
    }
}

/* One item between markers, with UTF-8 output and virtual terminal processing on; exit 7. */
static int mode_item(int k)
{
    char line[96];
    DWORD mode = 0;
    BOOL cp = SetConsoleOutputCP(65001);
    BOOL got = GetConsoleMode(con_out, &mode);
    BOOL set = SetConsoleMode(con_out, mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);

    snprintf(line, sizeof line, "<<MODE src=%s cp_ok=%d mode_ok=%d out=0x%lx vt_ok=%d>>\r\n", out_src, cp, got,
             (unsigned long)mode, set);
    out(line);
    snprintf(line, sizeof line, "<<ITEM %02d>>", k);
    out(line);
    item(k);
    out("<<END>>\r\n");
    Sleep(200);
    return 7;
}

static int mode_emit(void)
{
    char line[96];
    DWORD mode = 0;
    HANDLE o = con_out;
    BOOL cp = SetConsoleOutputCP(65001);
    BOOL got = GetConsoleMode(o, &mode);
    BOOL set;

    snprintf(line, sizeof line, "<<MODE src=%s cp_ok=%d mode_ok=%d out=0x%lx>>\r\n", out_src, cp, got,
             (unsigned long)mode);
    out(line);
    catalogue('A');
    set = SetConsoleMode(o, mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    snprintf(line, sizeof line, "<<VT set_ok=%d>>\r\n", set);
    out(line);
    catalogue('B');
    out("<<END>>\r\n");
    Sleep(200);
    return 7;
}

static int mode_stdin(int use_console)
{
    HANDLE in = con_in;
    char buf[256];
    WCHAR wbuf[256];
    DWORD n = 0;
    BOOL ok;

    log_modes();
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    side_log("READY %s", use_console ? "readconsole" : "readfile");
    for (;;) {
        if (use_console)
            ok = ReadConsoleW(in, wbuf, 256, &n, NULL);
        else
            ok = ReadFile(in, buf, sizeof buf, &n, NULL);
        if (!ok) {
            side_log("read-error %lu", (unsigned long)GetLastError());
            return 3;
        }
        if (n == 0) {
            side_log("read-eof");
            return 0;
        }
        side_log("read %lu", (unsigned long)n);
    }
}

static int mode_ctrl(void)
{
    log_modes();
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    side_log("READY");
    Sleep(10000);
    side_log("timeout");
    return 5;
}

static DWORD WINAPI watch_input(LPVOID unused)
{
    INPUT_RECORD rec[16];
    DWORD n, i;

    for (;;) {
        if (!ReadConsoleInputW(con_in, rec, 16, &n)) {
            side_log("input-error %lu", (unsigned long)GetLastError());
            return 0;
        }
        for (i = 0; i < n; i++) {
            switch (rec[i].EventType) {
            case WINDOW_BUFFER_SIZE_EVENT:
                side_log("event winsize %dx%d", rec[i].Event.WindowBufferSizeEvent.dwSize.X,
                         rec[i].Event.WindowBufferSizeEvent.dwSize.Y);
                break;
            case FOCUS_EVENT:
                side_log("event focus %d", rec[i].Event.FocusEvent.bSetFocus);
                break;
            case MENU_EVENT:
                side_log("event menu %u", rec[i].Event.MenuEvent.dwCommandId);
                break;
            case KEY_EVENT:
                side_log("event key down=%d vk=0x%x char=0x%x", rec[i].Event.KeyEvent.bKeyDown,
                         rec[i].Event.KeyEvent.wVirtualKeyCode, rec[i].Event.KeyEvent.uChar.UnicodeChar);
                break;
            case MOUSE_EVENT:
                side_log("event mouse");
                break;
            default:
                side_log("event type=%u", rec[i].EventType);
            }
        }
    }
}

static void row_text(SHORT row, char *out, size_t n)
{
    WCHAR w[41];
    DWORD got = 0;
    COORD at;
    int i;

    at.X = 0;
    at.Y = row;
    if (!ReadConsoleOutputCharacterW(con_out, w, 40, at, &got))
        got = 0;
    w[got] = 0;
    for (i = (int)got - 1; i >= 0 && w[i] == L' '; i--)
        w[i] = 0;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n, NULL, NULL);
}

static int mode_watch(void)
{
    char last[512] = "", now[512], r0[96], r1[96];
    DWORD in_mode = 0;
    int i;

    GetConsoleMode(con_in, &in_mode);
    SetConsoleMode(con_in, (in_mode | ENABLE_WINDOW_INPUT) & ~(DWORD)ENABLE_QUICK_EDIT_MODE);
    for (i = 1; i <= 5; i++) {
        char line[16];
        snprintf(line, sizeof line, "line%d\r\n", i);
        out(line);
    }
    CreateThread(NULL, 0, watch_input, NULL, 0, NULL);
    side_log("READY");
    for (i = 0; i < 800; i++) {
        CONSOLE_SCREEN_BUFFER_INFO bi;
        HWND w = GetConsoleWindow();

        memset(&bi, 0, sizeof bi);
        GetConsoleScreenBufferInfo(con_out, &bi);
        row_text(0, r0, sizeof r0);
        row_text(1, r1, sizeof r1);
        snprintf(now, sizeof now,
                 "state window=%dx%d buffer=%dx%d cursor=%d,%d hwnd=%p visible=%d owner=%p parent=%p row0='%s' row1='%s'",
                 bi.srWindow.Right - bi.srWindow.Left + 1, bi.srWindow.Bottom - bi.srWindow.Top + 1, bi.dwSize.X,
                 bi.dwSize.Y, bi.dwCursorPosition.X, bi.dwCursorPosition.Y, (void *)w, w ? IsWindowVisible(w) : -1,
                 w ? (void *)GetWindow(w, GW_OWNER) : NULL, w ? (void *)GetAncestor(w, GA_PARENT) : NULL, r0, r1);
        if (strcmp(now, last) != 0) {
            side_log("%s", now);
            strcpy(last, now);
        }
        Sleep(25);
    }
    return 8;
}

static int mode_alive(void)
{
    int i;

    SetConsoleCtrlHandler(on_ctrl, TRUE);
    side_log("READY");
    for (i = 0; i < 600; i++) {
        side_log("tick");
        Sleep(100);
    }
    return 6;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";

    QueryPerformanceFrequency(&qpf);
    if (argc > 2 && strcmp(mode, "item") != 0 && strcmp(mode, "linger") != 0)
        side = CreateFileA(argv[2], FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    side_log("start pid=%lu mode=%s", (unsigned long)GetCurrentProcessId(), mode);
    if (strcmp(mode, "marker") == 0) {
        DWORD w;
        /* Through the standard handle as the child received it: that is the test. */
        con_in = GetStdHandle(STD_INPUT_HANDLE);
        con_out = GetStdHandle(STD_OUTPUT_HANDLE);
        log_modes();
        WriteFile(con_out, "ESCAPE-MARKER-42\r\n", 18, &w, NULL);
        return 0;
    }
    open_console();
    if (strcmp(mode, "linger") == 0 && argc > 2) {
        out("QUICK-MARKER\r\n");
        if (atoi(argv[2]) > 0)
            Sleep((DWORD)atoi(argv[2]));
        return 0;
    }
    if (strcmp(mode, "short") == 0) {
        out("SHORT-MARKER\r\n");
        return 0;
    }
    if (strcmp(mode, "emit") == 0)
        return mode_emit();
    if (strcmp(mode, "item") == 0 && argc > 2)
        return mode_item(atoi(argv[2]));
    if (strcmp(mode, "stdin") == 0)
        return mode_stdin(argc > 3 && strcmp(argv[3], "readconsole") == 0);
    if (strcmp(mode, "ctrl") == 0)
        return mode_ctrl();
    if (strcmp(mode, "alive") == 0)
        return mode_alive();
    if (strcmp(mode, "watch") == 0)
        return mode_watch();
    fprintf(stderr, "conchild: unknown mode '%s'\n", mode);
    return 2;
}
