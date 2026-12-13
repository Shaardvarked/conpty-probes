/* The vtout catalogue: escape sequences a child writes with ENABLE_VIRTUAL_TERMINAL_PROCESSING on, one per
 * session (probe vtout, child mode vtitem name=NAME). Every sequence is built from the macros below and
 * separate literals, so no hex escape can swallow a following character ("\x1b" "c", never "\x1bc").
 *
 * The child clears the screen, writes <<ITEM NAME>> on row 1, and the item starts on row 2, column 1 (1-based), so
 * EDIT0's row1abcdefghij is row 3 and RECT0 fills rows 2-5 (EDITP and RECTP likewise). Items that touch row 1 overwrite the marker after it
 * was painted (cur-up-at-top, scroll-ri, the erases and line-decaln).
 *
 * split:   the item is written in two WriteFile calls, the first `split` bytes, then the rest 50 ms later.
 * gen:     1 = an OSC 0 title of 8,000 'x' (built at run time).
 * recover: written after <<AFTER>> and before <<END>>, for items that would otherwise swallow <<END>> (an
 *          unterminated string: CAN aborts it without effect; synchronized output left on: ?2026l).
 * outmode: console output mode bits set before the item (DISABLE_NEWLINE_AUTO_RETURN 0x8 for LNM). */
#ifndef CONCHILD_VTITEMS_H
#define CONCHILD_VTITEMS_H

#define ESC "\x1b"
#define CSI ESC "["
#define OSC ESC "]"
#define DCS ESC "P"
#define ST ESC "\\"
#define BEL "\x07"
#define W10 "wwwwwwwwww"
#define W130 W10 W10 W10 W10 W10 W10 W10 W10 W10 W10 W10 W10 W10

typedef struct {
    const char *name;
    const char *b;
    int n;
    int split;
    int gen;
    const char *recover;
    unsigned long outmode;
} vtitem_t;

#define V(name, s) {name, s, (int)sizeof(s) - 1, 0, 0, NULL, 0}
#define VS(name, s, at) {name, s, (int)sizeof(s) - 1, at, 0, NULL, 0}
#define VR(name, s, rec) {name, s, (int)sizeof(s) - 1, 0, 0, rec, 0}
#define VM(name, s, mode) {name, s, (int)sizeof(s) - 1, 0, 0, NULL, mode}

/* rows for the edit and scroll items */
#define ROWS6 "l1\r\nl2\r\nl3\r\nl4\r\nl5\r\nl6"
#define EDIT0 "row0\r\nrow1abcdefghij\r\nrow2\r\nrow3" CSI "3;5H"
#define RECT0 "0123456789\r\n0123456789\r\n0123456789\r\n0123456789\r\n"
/* the same with protected characters (DECSCA): abcde of row 3, and 1234 of row 2 */
#define EDITP "row0\r\nrow1" CSI "1\"q" "abcde" CSI "0\"q" "fghij\r\nrow2\r\nrow3" CSI "3;5H"
#define RECTP "0" CSI "1\"q" "1234" CSI "0\"q" "56789\r\n0123456789\r\n0123456789\r\n0123456789\r\n"
/* ten columns, so left and right margins inside them show; columns 3-8 differ by row, so a scroll inside them
 * shows as moved text, not as an erase */
#define ROWS4W "a1aaaaaa89\r\nb1bbbbbb89\r\nc1cccccc89\r\nd1dddddd89"

static const vtitem_t vtitems[] = {
    /* SGR: the attribute on X, then a reset */
    V("sgr-bold", CSI "1mX" CSI "m"),
    V("sgr-faint", CSI "2mX" CSI "m"),
    V("sgr-italic", CSI "3mX" CSI "m"),
    V("sgr-underline", CSI "4mX" CSI "m"),
    V("sgr-dunderline", CSI "21mX" CSI "m"),
    V("sgr-ucurly", CSI "4:3mX" CSI "m"),
    V("sgr-udotted", CSI "4:4mX" CSI "m"),
    V("sgr-udashed", CSI "4:5mX" CSI "m"),
    V("sgr-ucolor256", CSI "4;58:5:196mX" CSI "m"),
    V("sgr-ucolorrgb", CSI "4;58:2::255:0:0mX" CSI "m"),
    V("sgr-blink", CSI "5mX" CSI "m"),
    V("sgr-rapidblink", CSI "6mX" CSI "m"),
    V("sgr-reverse", CSI "7mX" CSI "m"),
    V("sgr-conceal", CSI "8mX" CSI "m"),
    V("sgr-strike", CSI "9mX" CSI "m"),
    V("sgr-overline", CSI "53mX" CSI "m"),
    V("sgr-fg16", CSI "91mX" CSI "m"),
    V("sgr-bg16", CSI "101mX" CSI "m"),
    V("sgr-fg256", CSI "38;5;196mX" CSI "m"),
    V("sgr-fg256colon", CSI "38:5:196mX" CSI "m"),
    V("sgr-fgrgb", CSI "38;2;255;128;0mX" CSI "m"),
    V("sgr-fgrgbcolon", CSI "38:2::255:128:0mX" CSI "m"),
    V("sgr-bg256", CSI "48;5;21mX" CSI "m"),
    V("sgr-bgrgb", CSI "48;2;0;0;255mX" CSI "m"),
    V("sgr-bg256colon", CSI "48:5:21mX" CSI "m"),
    V("sgr-bgrgbcolon", CSI "48:2::0:0:255mX" CSI "m"),
    V("sgr-default", CSI "31;41mX" CSI "39;49mY" CSI "m"),
    V("sgr-partial", CSI "1;3;4;7;9mX" CSI "22;23;24;27;29mY" CSI "m"),
    V("sgr-empty", CSI "31mX" CSI "mY"),
    V("sgr-many", CSI "1;2;3;4;5;7;8;9;21;22;23;24;25;27;28;29;31;32;33;34;35;36;37;39;41;42;43;44;45;46;47;49;"
                  "53;55;90;91;92;93;94;95;96;97mX" CSI "m"),

    /* cursor */
    V("cur-cuu", CSI "5;5Ha" CSI "2AX"),
    V("cur-cud", CSI "5;5Ha" CSI "2BX"),
    V("cur-cuf", CSI "5;5Ha" CSI "2CX"),
    V("cur-cub", CSI "5;5Habc" CSI "2DX"),
    V("cur-cnl", CSI "5;5Ha" CSI "2EX"),
    V("cur-cpl", CSI "5;5Ha" CSI "2FX"),
    V("cur-cha", CSI "5;5Ha" CSI "10GX"),
    V("cur-hpa", CSI "5;5Ha" CSI "10`X"),
    V("cur-vpa", CSI "5;5Ha" CSI "7dX"),
    V("cur-hvp", CSI "3;4fX"),
    V("cur-decsc", CSI "3;3H" ESC "7" CSI "10;10Ha" ESC "8" "X"),
    V("cur-scosc", CSI "3;3H" CSI "s" CSI "10;10Ha" CSI "u" "X"),
    V("cur-past-edge", CSI "999;999HX"),
    V("cur-up-at-top", CSI "1;5H" CSI "5AX"),
    V("cur-decscusr0", CSI "0 qX"),
    V("cur-decscusr1", CSI "1 qX"),
    V("cur-decscusr2", CSI "2 qX"),
    V("cur-decscusr3", CSI "3 qX"),
    V("cur-decscusr4", CSI "4 qX"),
    V("cur-decscusr5", CSI "5 qX"),
    V("cur-decscusr6", CSI "6 qX"),
    V("cur-blink-off", CSI "?12lX"),
    V("cur-hide", CSI "?25lX"),

    /* erase and edit: the cursor is on the 'a' of row1abcdefghij (row 3, column 5) */
    V("ed-0", EDIT0 CSI "JX"),
    V("ed-1", EDIT0 CSI "1JX"),
    V("ed-2", EDIT0 CSI "2JX"),
    V("ed-3", EDIT0 CSI "3JX"),
    V("el-0", EDIT0 CSI "KX"),
    V("el-1", EDIT0 CSI "1KX"),
    V("el-2", EDIT0 CSI "2KX"),
    V("ech", EDIT0 CSI "3XX"),
    V("ich", EDIT0 CSI "2@X"),
    V("dch", EDIT0 CSI "2PX"),
    V("il", EDIT0 CSI "2LX"),
    V("dl", EDIT0 CSI "2MX"),
    V("rep", EDIT0 "a" CSI "5bX"),
    V("decsed", EDIT0 CSI "?JX"),
    V("decsel", EDIT0 CSI "?KX"),
    V("ed-0-protected", EDITP CSI "JX"),
    V("decsed-protected", EDITP CSI "?JX"),
    V("decsel-protected", EDITP CSI "?KX"),

    /* scrolling and margins */
    V("scroll-su", ROWS6 CSI "2SX"),
    V("scroll-sd", ROWS6 CSI "2TX"),
    V("scroll-ind", ROWS6 CSI "50;1H" ESC "D" "X"),
    V("scroll-ri", ROWS6 CSI "1;1H" ESC "M" "X"),
    V("scroll-nel", "ab" ESC "E" "X"),
    V("scroll-decstbm", ROWS6 CSI "2;4r" CSI "4;1H\n\nX" CSI "r"),
    V("scroll-decstbm-keep", ROWS6 CSI "2;4r" CSI "4;1H\n\nX"),
    V("scroll-decslrm", ROWS4W CSI "?69h" CSI "3;8s" CSI "2;5r" CSI "2;3H" CSI "2SX" CSI "r" CSI "s" CSI "?69l"),
    V("scroll-decom", CSI "3;6r" CSI "?6h" CSI "1;1HX" CSI "?6l" CSI "r"),

    /* modes (the effects on input are the input probe's modes group) */
    V("mode-decawm-off", CSI "?7l" W130 CSI "?7h"),
    V("mode-decawm-off-keep", CSI "?7l" W130),
    V("mode-decawm-on", CSI "?7h" W130),
    V("mode-irm", "abc" CSI "2;1H" CSI "4hX" CSI "4l"),
    V("mode-lnm", "a\nb" CSI "20lc\nd" CSI "20he\nf"),
    VM("mode-lnm-dnar", "a\nb" CSI "20hc\nd" CSI "20le\nf", 0x0008),
    V("mode-decscnm", CSI "?5hX"),
    V("mode-alt47", "main" CSI "?47hinalt" CSI "?47lafter"),
    V("mode-alt1047", "main" CSI "?1047hinalt" CSI "?1047lafter"),
    V("mode-alt1049-keep", "main" CSI "?1049hinalt"),
    V("mode-sync2026", CSI "?2026habc" CSI "?2026l"),
    VR("mode-sync2026-open", CSI "?2026habc", CSI "?2026l"),
    V("mode-mouse1000", CSI "?1000hX"),
    V("mode-mouse1002", CSI "?1002hX"),
    V("mode-mouse1003", CSI "?1003hX"),
    V("mode-mouse1005", CSI "?1005hX"),
    V("mode-mouse1006", CSI "?1006hX"),
    V("mode-mouse1015", CSI "?1015hX"),
    V("mode-paste2004", CSI "?2004hX"),
    V("mode-w32-9001", CSI "?9001hX"),
    V("mode-w32-9001-off", CSI "?9001lX"),
    V("mode-focus-off", CSI "?1004lX"),
    V("mode-deckm", CSI "?1hX"),
    V("mode-deckpam", ESC "=" "X"),
    V("mode-deckpnm", ESC "=" ESC ">" "X"),
    V("mode-decbkm", CSI "?67hX"),
    V("mode-kitty-push", CSI ">1uX"),
    V("mode-kitty-pop", CSI ">1u" CSI "<uX"),
    V("mode-mok", CSI ">4;2mX"),
    V("mode-unknown", CSI "?31337hX" CSI "?31337l"),

    /* character sets */
    V("cs-decsg", ESC "(0" "lqqk" ESC "(B" "x"),
    V("cs-g1-so-si", ESC ")0" "\x0e" "lqqk" "\x0f" "x"),
    V("cs-utf8", ESC "%G" "\xc3\xa9"),
    V("cs-nrcs-uk", ESC "(A" "#" ESC "(B" "#"),

    /* tabs */
    V("tab-ht", "a\tb"),
    V("tab-hts", CSI "3;5H" ESC "H" CSI "3;1H\tX"),
    V("tab-tbc0", CSI "3;9H" CSI "g" CSI "3;1H\tX"),
    V("tab-tbc3", CSI "3g" CSI "3;1H\tX"),
    V("tab-cht", CSI "2IX"),
    V("tab-cbt", CSI "3;20H" CSI "ZX"),

    /* OSC (titles 0 and the 8 hyperlink and 1337 are in the render catalogue) */
    V("osc-title1", OSC "1;icon" BEL "X"),
    V("osc-title2", OSC "2;win" BEL "X"),
    V("osc-title2-st", OSC "2;win" ST "X"),
    V("osc-title-stack", OSC "2;first" BEL CSI "22;0t" OSC "2;pushed" BEL CSI "23;0tX"),
    V("osc4-set", OSC "4;1;rgb:12/34/56" ST "X"),
    V("osc4-set-bel", OSC "4;1;rgb:12/34/56" BEL "X"),
    V("osc104", OSC "4;1;rgb:12/34/56" ST OSC "104" ST "X"),
    V("osc10-set", OSC "10;rgb:ff/00/00" ST "X"),
    V("osc10-set-bel", OSC "10;rgb:ff/00/00" BEL "X"),
    V("osc11-set", OSC "11;#000080" ST "X"),
    V("osc12-set", OSC "12;rgb:00/ff/00" ST "X"),
    V("osc110", OSC "10;rgb:ff/00/00" ST OSC "110" ST "X"),
    V("osc111", OSC "11;#000080" ST OSC "111" ST "X"),
    V("osc112", OSC "12;rgb:00/ff/00" ST OSC "112" ST "X"),
    V("osc7", OSC "7;file://example.invalid/C:/tmp" ST "X"),
    V("osc9", OSC "9;hello" BEL "X"),
    V("osc9-4", OSC "9;4;1;50" BEL "X"),
    V("osc52-set", OSC "52;c;aGVsbG8=" BEL "X"),
    V("osc52-set-st", OSC "52;c;aGVsbG8=" ST "X"),
    V("osc52-query", OSC "52;c;?" BEL "X"),
    V("osc133", OSC "133;A" ST "$ " OSC "133;B" ST "cmd" OSC "133;C" ST "\r\nout\r\n" OSC "133;D;0" ST "X"),
    V("osc633", OSC "633;A" ST "X"),
    V("osc777", OSC "777;notify;title;body" ST "X"),
    {"osc-big", "", 0, 0, 1, NULL, 0},
    VR("osc-unterminated", OSC "0;abc" "X", "\x18"),

    /* DCS and other strings */
    V("dcs-sixel", DCS "q" "#0;2;100;0;0#0~~~~~~" ST "X"),
    V("dcs-decdld", DCS "1;1;1;0;0;2;0;0{ @???~^^^~?/??AAA@?" ST "X"),
    V("dcs-tmux", DCS "tmux;" ESC ESC "[31mT" ESC ESC "[m" ST "X"),
    V("str-apc", ESC "_hello" ST "X"),
    V("str-pm", ESC "^hello" ST "X"),
    V("str-sos", ESC "Xhello" ST "X"),
    VR("dcs-unterminated", DCS "zabc" "X", "\x18"), /* z: no DCS function, so not a query */

    /* rectangles (DECCRA is measured by the legacy probe's scroll arms) */
    V("rect-decera", RECT0 CSI "2;2;3;5$zX"),
    V("rect-decfra", RECT0 CSI "42;2;2;3;5$xX"),
    V("rect-decsera", RECT0 CSI "2;2;3;5${X"),
    V("rect-decsera-protected", RECTP CSI "2;2;3;5${X"),
    V("rect-deccara", RECT0 CSI "2;2;3;5;1$rX"),
    V("rect-decrara", RECT0 CSI "2;2;3;5;7$tX"),
    V("rect-decsace", RECT0 CSI "2*x" CSI "2;2;3;5;1$rX"),

    /* line attributes and the alignment test */
    V("line-dhl-top", ESC "#3" "X" CSI "80GY"),
    V("line-dhl-bottom", ESC "#4" "X" CSI "80GY"),
    V("line-dwl", ESC "#6" "X" CSI "80GY"),
    V("line-swl", ESC "#6" ESC "#5" "X"),
    V("line-decaln", ESC "#8"),

    /* resets and window operations */
    V("reset-decstr", CSI "31m" CSI "!pX"),
    V("reset-ris", "before" ESC "c" "X"),
    V("win-resize", CSI "8;30;100tX"),
    V("win-iconify", CSI "2tX"),
    V("win-deiconify", CSI "1tX"),
    V("win-move", CSI "3;10;10tX"),
    V("win-pixels", CSI "4;400;600tX"),
    V("win-maximize", CSI "9;1tX"),
    V("win-fullscreen", CSI "10;1tX"),

    /* malformed sequences, C1 and splits */
    V("bad-c1-raw", "\x9b" "31mX" CSI "m"),
    V("bad-c1-utf8", "\xc2\x9b" "31mX" CSI "m"),
    V("bad-can", CSI "3" "\x18" "1mX" CSI "m"),
    V("bad-sub", CSI "3" "\x1a" "1mX" CSI "m"),
    V("bad-esc-in-csi", CSI "3" ESC "[1mX" CSI "m"),
    V("bad-33-params", CSI "1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;1;31mX" CSI "m"),
    V("bad-big-param", CSI "5;5H" CSI "65537AX"), /* wrapping at 16 bits moves up 1; clamping, to row 1 */
    V("bad-huge-param", CSI "5;5H" CSI "99999999AX"),
    VS("split-sgr", CSI "31mX" CSI "m", 3),
    VS("split-osc", OSC "2;title" BEL "X", 5),
    VS("split-utf8", "\xe4\xb8\xad" "X", 2),
};
#define NVTITEMS ((int)(sizeof vtitems / sizeof vtitems[0]))

#undef ESC
#undef CSI
#undef OSC
#undef DCS
#undef ST
#undef BEL
#undef W10
#undef W130
#undef V
#undef VS
#undef ROWS6
#undef EDIT0
#undef RECT0
#undef EDITP
#undef RECTP
#undef ROWS4W
#undef VR
#undef VM

#endif
