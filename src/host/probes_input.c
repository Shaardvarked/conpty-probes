/* Input direction: what a child's read returns for each kind of terminal input, by read API and
 * console mode, with the read pending when the bytes arrive or the bytes queued before the read.
 *
 * Arms: API.MODE-REGIME-GROUP
 *   API     rf (ReadFile) | rc (ReadConsoleW) | ri (ReadConsoleInputW)
 *   MODE    raw | vt | proc | cooked (rf, rc); rec | recmw | recvt (ri)
 *   REGIME  pend (the read is entered before the write) | queue (written before the read)
 *   GROUP   diag | lines | cat | cancelseq | cancelhang (four cancellations, a line end 8 s later,
 *           then lines) | cancelsync (cancelhang, the reader starting its next read only after the
 *           cancelling call returned) | m-NAME (one mechanism item, then a follow-up item) |
 *           big-paste64k | big-burst1m | split | split-primed (after one win32-input-mode key) |
 *           bound (a sequence across byte 4,095, 4,096 or 4,097 of one write) |
 *           conv-cpN[-ocpN]-capN (input and output code page, read capacity) |
 *           mfp (mouse, focus and paste reports) | mfpreq (the same after the child's own requests) |
 *           mode-REQ-ITEMS (the items group mo-ITEMS, or mfp, after the child's request REQ of mode_reqs;
 *           REQ none is the baseline) |
 *           esc (ESC with a control character, an intermediate byte or a sequence introducer, each followed by
 *           plain keys) | alt (ESC with each other printable character) | keys2 (function keys 13 to 20, more
 *           modified keys, Alt as an ESC prefix on named keys, keypad keys, kitty reports)
 * Each item: the host writes its parts (with any delay between them), then waits for the reads
 * it causes (the first within 1.5 s, then until 250 ms pass without one). The child records
 * every read with its entry and return times; reads are attributed to items by time. Reads are
 * never cancelled except in cancelseq: a cancelled console read can consume later input. */
#include "common.h"

typedef struct {
    const char *b;
    int n;
    int delay_ms; /* before this part */
} part_t;

typedef struct {
    const char *name;
    const char *group; /* diag, lines, cat, mand */
    part_t p[4];
} item_t;

#define P(s) {s, (int)sizeof(s) - 1, 0}
#define PD(s, d) {s, (int)sizeof(s) - 1, d}
#define CSI "\x1b["

static const item_t items[] = {
    /* diagnostic: one of each kind */
    {"print", "diag", {P("a")}},
    {"utf8-2", "diag", {P("\xc3\xa9")}},
    {"utf8-3", "diag", {P("\xe4\xb8\xad")}},
    {"utf8-4", "diag", {P("\xf0\x9f\x98\x80")}},
    {"enter", "diag", {P("\r")}},
    {"esc", "diag", {P("\x1b")}},
    {"after-esc", "diag", {P("x")}},
    {"up", "diag", {P(CSI "A")}},
    {"w32-a", "diag", {P(CSI "65;30;97;1;0;1_" CSI "65;30;97;0;0;1_")}},
    {"sgr-press", "diag", {P(CSI "<0;10;5M")}},
    {"sgr-release", "diag", {P(CSI "<0;10;5m")}},
    /* cooked line input: every item ends in CR */
    {"l-abc", "lines", {P("abc\r")}},
    {"l-empty", "lines", {P("\r")}},
    {"l-utf8-2", "lines", {P("\xc3\xa9\r")}},
    {"l-utf8-3", "lines", {P("\xe4\xb8\xad\r")}},
    {"l-utf8-4", "lines", {P("\xf0\x9f\x98\x80\r")}},
    {"l-tab", "lines", {P("a\tb\r")}},
    {"l-bs-08", "lines", {P("ab\x08" "c\r")}},
    {"l-bs-7f", "lines", {P("ab\x7f" "c\r")}},
    {"l-up", "lines", {P("a" CSI "A" "b\r")}},
    {"l-esc", "lines", {P("a\x1b" "b\r")}},
    {"l-lf", "lines", {P("abc\n")}},
    {"l-crlf", "lines", {P("abc\r\n")}},
    {"l-w32-a", "lines", {P(CSI "65;30;97;1;0;1_" CSI "65;30;97;0;0;1_" "\r")}},
    {"l-paste", "lines", {P(CSI "200~" "pasted" CSI "201~" "\r")}},
    /* mechanism items (each in its own session, then the follow-up) */
    {"ctrlz", "mand", {P("\x1a")}},
    {"ctrlz-cr", "mand", {P("\x1a\r")}},
    {"ctrlz-lead", "mand", {P("\x1a" "ab\r")}},
    {"ctrlz-embed", "mand", {P("ab\x1a" "cd\r")}},
    {"ctrlc", "mand", {P("\x03")}},
    {"ctrls", "mand", {P("\x13")}},
    {"ctrls-ctrlq", "mand", {P("\x13"), PD("\x11", 300)}},
    {"follow", "follow", {P("x")}},
    /* conversion: by input code page and read capacity (convl: each ending in CR, for line input) */
    {"c-a", "conv", {P("a")}},
    {"c-e-acute", "conv", {P("\xc3\xa9")}},
    {"c-euro", "conv", {P("\xe2\x82\xac")}},
    {"c-cjk", "conv", {P("\xe4\xb8\xad")}},
    {"c-emoji", "conv", {P("\xf0\x9f\x98\x80")}},
    {"c-combining", "conv", {P("e\xcc\x81")}},
    {"c-mixed", "conv", {P("a\xc3\xa9\xe4\xb8\xad\xf0\x9f\x98\x80z")}},
    {"c-after", "conv", {P("z")}},
    {"cl-e-acute", "convl", {P("\xc3\xa9\r")}},
    {"cl-euro", "convl", {P("\xe2\x82\xac\r")}},
    {"cl-cjk", "convl", {P("\xe4\xb8\xad\r")}},
    {"cl-emoji", "convl", {P("\xf0\x9f\x98\x80\r")}},
    {"cl-combining", "convl", {P("e\xcc\x81\r")}},
    {"cl-mixed", "convl", {P("a\xc3\xa9\xe4\xb8\xad\xf0\x9f\x98\x80z\r")}},
    /* mouse, focus, paste: forced (mfp) or after the child's own mode requests (mfpreq) */
    {"m-sgr-press", "mfp", {P(CSI "<0;10;5M")}},
    {"m-sgr-release", "mfp", {P(CSI "<0;10;5m")}},
    {"m-sgr-move", "mfp", {P(CSI "<35;12;6M")}},
    {"m-sgr-drag", "mfp", {P(CSI "<32;13;6M")}},
    {"m-sgr-wheel-up", "mfp", {P(CSI "<64;10;5M")}},
    {"m-sgr-wheel-right", "mfp", {P(CSI "<67;10;5M")}},
    {"m-sgr-ctrl-press", "mfp", {P(CSI "<16;10;5M")}},
    {"m-two-buttons", "mfp", {P(CSI "<0;10;5M" CSI "<2;10;5M" CSI "<2;10;5m" CSI "<0;10;5m")}},
    {"m-x10-press", "mfp", {P(CSI "M +&")}},
    {"m-urxvt-press", "mfp", {P(CSI "32;10;5M")}},
    {"m-batch4", "mfp", {P(CSI "<35;1;1M" CSI "<35;2;1M" CSI "<35;3;1M" CSI "<35;4;1M")}},
    {"m-batch4-parts", "mfp", {P(CSI "<35;5;1M"), P(CSI "<35;6;1M"), P(CSI "<35;7;1M"), P(CSI "<35;8;1M")}},
    {"m-click-gap100", "mfp", {P(CSI "<0;20;5M" CSI "<0;20;5m"), PD(CSI "<0;20;5M" CSI "<0;20;5m", 100)}},
    {"m-click-gap700", "mfp", {P(CSI "<0;30;5M" CSI "<0;30;5m"), PD(CSI "<0;30;5M" CSI "<0;30;5m", 700)}},
    {"m-focus-in", "mfp", {P(CSI "I")}},
    {"m-focus-out", "mfp", {P(CSI "O")}},
    {"m-paste", "mfp", {P(CSI "200~hello" CSI "201~")}},
    {"m-paste-esc", "mfp", {P(CSI "200~a\x1b" "b" CSI "201~")}},
    {"m-after", "mfp", {P("z")}},
    /* cancellation: CancelSynchronousIo on the pending read between plain keys */
    {"c-a", "cancelseq", {P("a")}},
    {"cancel", "cancelseq", {{NULL, 0, 0}}},
    {"c-b", "cancelseq", {P("b")}},
    {"c-c", "cancelseq", {P("c")}},
    {"cancel", "cancelseq", {{NULL, 0, 0}}},
    {"cancel", "cancelseq", {{NULL, 0, 0}}},
    {"c-d", "cancelseq", {P("d")}},
    {"c-e", "cancelseq", {P("e")}},
    {"c-f", "cancelseq", {P("f")}},
    {"c-g", "cancelseq", {P("g")}},
    {"follow-cr", "follow", {P("x\r")}},
    /* follow-up: four cancellations in a row, then a line end 8 s later, then two more lines */
    {"h-a", "cancelhang", {P("a")}},
    {"cancel", "cancelhang", {{NULL, 0, 0}}},
    {"cancel", "cancelhang", {{NULL, 0, 0}}},
    {"cancel", "cancelhang", {{NULL, 0, 0}}},
    {"cancel", "cancelhang", {{NULL, 0, 0}}},
    {"h-cr-late", "cancelhang", {PD("\r", 8000)}},
    {"h-b", "cancelhang", {P("b\r")}},
    {"h-c", "cancelhang", {P("c\r")}},
    /* the catalogue */
    {"ascii", "cat", {P(" !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~")}},
    {"utf8-2s", "cat", {P("\xce\xb1\xce\xb2")}},
    {"utf8-3s", "cat", {P("\xe4\xb8\xad\xe6\x96\x87")}},
    {"utf8-4s", "cat", {P("\xf0\x9f\x98\x80\xf0\x9f\x91\x8d")}},
    {"utf8-split", "cat", {P("\xe4\xb8"), PD("\xad", 50)}},
    {"cr", "cat", {P("\r")}},
    {"lf", "cat", {P("\n")}},
    {"crlf", "cat", {P("\r\n")}},
    {"bs-7f", "cat", {P("\x7f")}},
    {"bs-08", "cat", {P("\x08")}},
    {"tab", "cat", {P("\t")}},
    {"esc", "cat", {P("\x1b")}},
    {"after-esc", "cat", {P("x")}},
    {"nul", "cat", {{"\0", 1, 0}}},
    {"ctrl-a", "cat", {P("\x01")}},
    {"ctrl-b", "cat", {P("\x02")}},
    {"ctrl-c", "cat", {P("\x03")}},
    {"ctrl-d", "cat", {P("\x04")}},
    {"ctrl-e", "cat", {P("\x05")}},
    {"ctrl-f", "cat", {P("\x06")}},
    {"ctrl-g", "cat", {P("\x07")}},
    {"ctrl-h", "cat", {P("\x08")}},
    {"ctrl-i", "cat", {P("\x09")}},
    {"ctrl-j", "cat", {P("\x0a")}},
    {"ctrl-k", "cat", {P("\x0b")}},
    {"ctrl-l", "cat", {P("\x0c")}},
    {"ctrl-m", "cat", {P("\x0d")}},
    {"ctrl-n", "cat", {P("\x0e")}},
    {"ctrl-o", "cat", {P("\x0f")}},
    {"ctrl-p", "cat", {P("\x10")}},
    {"ctrl-q", "cat", {P("\x11")}},
    {"ctrl-r", "cat", {P("\x12")}},
    {"ctrl-t", "cat", {P("\x14")}},
    {"ctrl-u", "cat", {P("\x15")}},
    {"ctrl-v", "cat", {P("\x16")}},
    {"ctrl-w", "cat", {P("\x17")}},
    {"ctrl-x", "cat", {P("\x18")}},
    {"ctrl-y", "cat", {P("\x19")}},
    {"ctrl-z", "cat", {P("\x1a")}},
    {"ctrl-backslash", "cat", {P("\x1c")}},
    {"ctrl-rbracket", "cat", {P("\x1d")}},
    {"ctrl-caret", "cat", {P("\x1e")}},
    {"ctrl-underscore", "cat", {P("\x1f")}},
    {"alt-x", "cat", {P("\x1bx")}},
    {"alt-shift-x", "cat", {P("\x1bX")}},
    {"up", "cat", {P(CSI "A")}},
    {"down", "cat", {P(CSI "B")}},
    {"right", "cat", {P(CSI "C")}},
    {"left", "cat", {P(CSI "D")}},
    {"ss3-up", "cat", {P("\x1bOA")}},
    {"ss3-down", "cat", {P("\x1bOB")}},
    {"ss3-right", "cat", {P("\x1bOC")}},
    {"ss3-left", "cat", {P("\x1bOD")}},
    {"home-h", "cat", {P(CSI "H")}},
    {"end-f", "cat", {P(CSI "F")}},
    {"home-1", "cat", {P(CSI "1~")}},
    {"end-4", "cat", {P(CSI "4~")}},
    {"ss3-home", "cat", {P("\x1bOH")}},
    {"ss3-end", "cat", {P("\x1bOF")}},
    {"insert", "cat", {P(CSI "2~")}},
    {"delete", "cat", {P(CSI "3~")}},
    {"pgup", "cat", {P(CSI "5~")}},
    {"pgdn", "cat", {P(CSI "6~")}},
    {"f1", "cat", {P("\x1bOP")}},
    {"f2", "cat", {P("\x1bOQ")}},
    {"f3", "cat", {P("\x1bOR")}},
    {"f4", "cat", {P("\x1bOS")}},
    {"f1-csi", "cat", {P(CSI "11~")}},
    {"f5", "cat", {P(CSI "15~")}},
    {"f6", "cat", {P(CSI "17~")}},
    {"f7", "cat", {P(CSI "18~")}},
    {"f8", "cat", {P(CSI "19~")}},
    {"f9", "cat", {P(CSI "20~")}},
    {"f10", "cat", {P(CSI "21~")}},
    {"f11", "cat", {P(CSI "23~")}},
    {"f12", "cat", {P(CSI "24~")}},
    {"shift-f1", "cat", {P(CSI "1;2P")}},
    {"ctrl-f5", "cat", {P(CSI "15;5~")}},
    {"shift-up", "cat", {P(CSI "1;2A")}},
    {"alt-up", "cat", {P(CSI "1;3A")}},
    {"ctrl-up", "cat", {P(CSI "1;5A")}},
    {"ctrl-shift-right", "cat", {P(CSI "1;6C")}},
    {"shift-tab", "cat", {P(CSI "Z")}},
    {"kp-0", "cat", {P("\x1bOp")}},
    {"kp-enter", "cat", {P("\x1bOM")}},
    {"kp-plus", "cat", {P("\x1bOk")}},
    {"w32-press", "cat", {P(CSI "65;30;97;1;0;1_")}},
    {"w32-release", "cat", {P(CSI "65;30;97;0;0;1_")}},
    {"w32-repeat", "cat", {P(CSI "66;48;98;1;0;3_")}},
    {"w32-shift", "cat", {P(CSI "16;42;0;1;16;1_" CSI "16;42;0;0;0;1_")}},
    {"w32-ctrl-c", "cat", {P(CSI "17;29;0;1;8;1_" CSI "67;46;3;1;8;1_" CSI "67;46;3;0;8;1_" CSI "17;29;0;0;0;1_")}},
    {"w32-up", "cat", {P(CSI "38;72;0;1;256;1_" CSI "38;72;0;0;256;1_")}},
    {"w32-euro", "cat", {P(CSI "0;0;8364;1;0;1_" CSI "0;0;8364;0;0;1_")}},
    {"sgr-press", "cat", {P(CSI "<0;10;5M")}},
    {"sgr-release", "cat", {P(CSI "<0;10;5m")}},
    {"sgr-move", "cat", {P(CSI "<35;12;6M")}},
    {"sgr-drag", "cat", {P(CSI "<0;10;5M" CSI "<32;11;5M" CSI "<0;11;5m")}},
    {"sgr-wheel-up", "cat", {P(CSI "<64;10;5M")}},
    {"sgr-wheel-down", "cat", {P(CSI "<65;10;5M")}},
    {"sgr-wheel-left", "cat", {P(CSI "<66;10;5M")}},
    {"sgr-wheel-right", "cat", {P(CSI "<67;10;5M")}},
    {"sgr-ctrl-press", "cat", {P(CSI "<16;10;5M" CSI "<16;10;5m")}},
    {"sgr-two-buttons", "cat", {P(CSI "<0;10;5M" CSI "<2;10;5M" CSI "<2;10;5m" CSI "<0;10;5m")}},
    {"x10-press", "cat", {P(CSI "M *%" CSI "M#*%")}},
    {"urxvt-press", "cat", {P(CSI "32;10;5M" CSI "35;10;5M")}},
    {"focus-in", "cat", {P(CSI "I")}},
    {"focus-out", "cat", {P(CSI "O")}},
    {"paste", "cat", {P(CSI "200~" "hello world" CSI "201~")}},
    {"paste-esc", "cat", {P(CSI "200~" "a\x1b[Ab" CSI "201~")}},
    {"paste-crlf", "cat", {P(CSI "200~" "l1\r\nl2" CSI "201~")}},
    {"kitty-a", "cat", {P(CSI "97u")}},
    {"kitty-ctrl-a", "cat", {P(CSI "97;5u")}},
    {"kitty-esc", "cat", {P(CSI "27u")}},
    {"mok-ctrl-a", "cat", {P(CSI "27;5;97~")}},
    {"mok-ctrl-enter", "cat", {P(CSI "27;5;13~")}},
    {"bad-utf8-lead", "cat", {P("\xc3(")}},
    {"bad-utf8-ff", "cat", {P("\xff")}},
    {"bad-utf8-surrogate", "cat", {P("\xed\xa0\x80")}},
    {"bad-utf8-overlong", "cat", {P("\xc0\xaf")}},
    {"bad-utf8-trunc", "cat", {P("\xf0\x9f\x98")}},
    {"after-bad", "cat", {P("x")}},
    {"csi-unknown", "cat", {P(CSI "99z")}},
    {"csi-truncated", "cat", {P(CSI "1;")}},
    {"after-truncated", "cat", {P("x")}},
    {"osc-in-input", "cat", {P("\x1b]0;t\x07")}},
    {"dcs-in-input", "cat", {P("\x1bPq\x1b\\")}},
    {"da1-reply-in-input", "cat", {P(CSI "?1;0c")}},
    {"cpr-in-input", "cat", {P(CSI "5;7R")}},
    /* task 9, group esc: ESC and a control character in one write (Alt with a control key), then ESC and
     * each intermediate byte, then ESC and each sequence introducer. After every item a plain x and, 300 ms
     * later, a plain y show what the item left behind; ESC \ follows the string introducers. */
    {"plain-x", "esc", {P("x")}},
    {"alt-enter", "esc", {P("\x1b" "\015")}},
    {"after-alt-enter", "esc", {P("x"), PD("y", 300)}},
    {"alt-lf", "esc", {P("\x1b" "\012")}},
    {"after-alt-lf", "esc", {P("x"), PD("y", 300)}},
    {"alt-tab", "esc", {P("\x1b" "\011")}},
    {"after-alt-tab", "esc", {P("x"), PD("y", 300)}},
    {"alt-bs-7f", "esc", {P("\x1b" "\177")}},
    {"after-alt-bs-7f", "esc", {P("x"), PD("y", 300)}},
    {"alt-bs-08", "esc", {P("\x1b" "\010")}},
    {"after-alt-bs-08", "esc", {P("x"), PD("y", 300)}},
    {"alt-esc", "esc", {P("\x1b" "\x1b")}},
    {"after-alt-esc", "esc", {P("x"), PD("y", 300)}},
    {"ctrl-alt-a", "esc", {P("\x1b" "\001")}},
    {"after-ctrl-alt-a", "esc", {P("x"), PD("y", 300)}},
    {"ctrl-alt-d", "esc", {P("\x1b" "\004")}},
    {"after-ctrl-alt-d", "esc", {P("x"), PD("y", 300)}},
    {"ctrl-alt-z", "esc", {P("\x1b" "\032")}},
    {"after-ctrl-alt-z", "esc", {P("x"), PD("y", 300)}},
    {"ctrl-alt-space", "esc", {P("\x1b" "\000")}},
    {"after-ctrl-alt-space", "esc", {P("x"), PD("y", 300)}},
    {"ctrl-alt-backslash", "esc", {P("\x1b" "\034")}},
    {"after-ctrl-alt-backslash", "esc", {P("x"), PD("y", 300)}},
    {"ctrl-alt-rbracket", "esc", {P("\x1b" "\035")}},
    {"after-ctrl-alt-rbracket", "esc", {P("x"), PD("y", 300)}},
    {"ctrl-alt-caret", "esc", {P("\x1b" "\036")}},
    {"after-ctrl-alt-caret", "esc", {P("x"), PD("y", 300)}},
    {"ctrl-alt-underscore", "esc", {P("\x1b" "\037")}},
    {"after-ctrl-alt-underscore", "esc", {P("x"), PD("y", 300)}},
    {"ctrl-alt-c", "esc", {P("\x1b" "\003")}},
    {"after-ctrl-alt-c", "esc", {P("x"), PD("y", 300)}},
    {"ctrl-alt-x", "esc", {P("\x1b" "\030")}},
    {"after-ctrl-alt-x", "esc", {P("x"), PD("y", 300)}},
    {"ctrl-alt-q", "esc", {P("\x1b" "\021")}},
    {"after-ctrl-alt-q", "esc", {P("x"), PD("y", 300)}},
    {"ctrl-alt-s", "esc", {P("\x1b" "\023")}},
    {"after-ctrl-alt-s", "esc", {P("x"), PD("y", 300)}},
    {"alt-20", "esc", {P("\x1b" " ")}},
    {"after-alt-20", "esc", {P("x"), PD("y", 300)}},
    {"alt-21", "esc", {P("\x1b" "!")}},
    {"after-alt-21", "esc", {P("x"), PD("y", 300)}},
    {"alt-22", "esc", {P("\x1b" "\"")}},
    {"after-alt-22", "esc", {P("x"), PD("y", 300)}},
    {"alt-23", "esc", {P("\x1b" "#")}},
    {"after-alt-23", "esc", {P("x"), PD("y", 300)}},
    {"alt-24", "esc", {P("\x1b" "$")}},
    {"after-alt-24", "esc", {P("x"), PD("y", 300)}},
    {"alt-25", "esc", {P("\x1b" "%")}},
    {"after-alt-25", "esc", {P("x"), PD("y", 300)}},
    {"alt-26", "esc", {P("\x1b" "&")}},
    {"after-alt-26", "esc", {P("x"), PD("y", 300)}},
    {"alt-27", "esc", {P("\x1b" "'")}},
    {"after-alt-27", "esc", {P("x"), PD("y", 300)}},
    {"alt-28", "esc", {P("\x1b" "(")}},
    {"after-alt-28", "esc", {P("x"), PD("y", 300)}},
    {"alt-29", "esc", {P("\x1b" ")")}},
    {"after-alt-29", "esc", {P("x"), PD("y", 300)}},
    {"alt-2a", "esc", {P("\x1b" "*")}},
    {"after-alt-2a", "esc", {P("x"), PD("y", 300)}},
    {"alt-2b", "esc", {P("\x1b" "+")}},
    {"after-alt-2b", "esc", {P("x"), PD("y", 300)}},
    {"alt-2c", "esc", {P("\x1b" ",")}},
    {"after-alt-2c", "esc", {P("x"), PD("y", 300)}},
    {"alt-2d", "esc", {P("\x1b" "-")}},
    {"after-alt-2d", "esc", {P("x"), PD("y", 300)}},
    {"alt-2e", "esc", {P("\x1b" ".")}},
    {"after-alt-2e", "esc", {P("x"), PD("y", 300)}},
    {"alt-2f", "esc", {P("\x1b" "/")}},
    {"after-alt-2f", "esc", {P("x"), PD("y", 300)}},
    {"alt-lbracket", "esc", {P("\x1b" "[")}},
    {"after-alt-lbracket", "esc", {P("x"), PD("y", 300)}},
    {"alt-shift-o", "esc", {P("\x1b" "O")}},
    {"after-alt-shift-o", "esc", {P("x"), PD("y", 300)}},
    {"alt-shift-n", "esc", {P("\x1b" "N")}},
    {"after-alt-shift-n", "esc", {P("x"), PD("y", 300)}},
    {"alt-backslash", "esc", {P("\x1b" "\\")}},
    {"after-alt-backslash", "esc", {P("x"), PD("y", 300)}},
    {"alt-rbracket", "esc", {P("\x1b" "]")}},
    {"after-alt-rbracket", "esc", {P("x"), PD("y", 300)}},
    {"st-alt-rbracket", "esc", {P("\x1b" "\\")}},
    {"after-st-alt-rbracket", "esc", {P("z")}},
    {"alt-shift-p", "esc", {P("\x1b" "P")}},
    {"after-alt-shift-p", "esc", {P("x"), PD("y", 300)}},
    {"st-alt-shift-p", "esc", {P("\x1b" "\\")}},
    {"after-st-alt-shift-p", "esc", {P("z")}},
    {"alt-underscore", "esc", {P("\x1b" "_")}},
    {"after-alt-underscore", "esc", {P("x"), PD("y", 300)}},
    {"st-alt-underscore", "esc", {P("\x1b" "\\")}},
    {"after-st-alt-underscore", "esc", {P("z")}},
    {"alt-caret", "esc", {P("\x1b" "^")}},
    {"after-alt-caret", "esc", {P("x"), PD("y", 300)}},
    {"st-alt-caret", "esc", {P("\x1b" "\\")}},
    {"after-st-alt-caret", "esc", {P("z")}},
    {"alt-shift-x", "esc", {P("\x1b" "X")}},
    {"after-alt-shift-x", "esc", {P("x"), PD("y", 300)}},
    {"st-alt-shift-x", "esc", {P("\x1b" "\\")}},
    {"after-st-alt-shift-x", "esc", {P("z")}},
    /* task 9, group alt: ESC and each other printable character, one item each */
    {"alt-30", "alt", {P("\x1b" "0")}},
    {"alt-31", "alt", {P("\x1b" "1")}},
    {"alt-32", "alt", {P("\x1b" "2")}},
    {"alt-33", "alt", {P("\x1b" "3")}},
    {"alt-34", "alt", {P("\x1b" "4")}},
    {"alt-35", "alt", {P("\x1b" "5")}},
    {"alt-36", "alt", {P("\x1b" "6")}},
    {"alt-37", "alt", {P("\x1b" "7")}},
    {"alt-38", "alt", {P("\x1b" "8")}},
    {"alt-39", "alt", {P("\x1b" "9")}},
    {"alt-3a", "alt", {P("\x1b" ":")}},
    {"alt-3b", "alt", {P("\x1b" ";")}},
    {"alt-3c", "alt", {P("\x1b" "<")}},
    {"alt-3d", "alt", {P("\x1b" "=")}},
    {"alt-3e", "alt", {P("\x1b" ">")}},
    {"alt-3f", "alt", {P("\x1b" "?")}},
    {"alt-40", "alt", {P("\x1b" "@")}},
    {"alt-41", "alt", {P("\x1b" "A")}},
    {"alt-42", "alt", {P("\x1b" "B")}},
    {"alt-43", "alt", {P("\x1b" "C")}},
    {"alt-44", "alt", {P("\x1b" "D")}},
    {"alt-45", "alt", {P("\x1b" "E")}},
    {"alt-46", "alt", {P("\x1b" "F")}},
    {"alt-47", "alt", {P("\x1b" "G")}},
    {"alt-48", "alt", {P("\x1b" "H")}},
    {"alt-49", "alt", {P("\x1b" "I")}},
    {"alt-4a", "alt", {P("\x1b" "J")}},
    {"alt-4b", "alt", {P("\x1b" "K")}},
    {"alt-4c", "alt", {P("\x1b" "L")}},
    {"alt-4d", "alt", {P("\x1b" "M")}},
    {"alt-51", "alt", {P("\x1b" "Q")}},
    {"alt-52", "alt", {P("\x1b" "R")}},
    {"alt-53", "alt", {P("\x1b" "S")}},
    {"alt-54", "alt", {P("\x1b" "T")}},
    {"alt-55", "alt", {P("\x1b" "U")}},
    {"alt-56", "alt", {P("\x1b" "V")}},
    {"alt-57", "alt", {P("\x1b" "W")}},
    {"alt-59", "alt", {P("\x1b" "Y")}},
    {"alt-5a", "alt", {P("\x1b" "Z")}},
    {"alt-60", "alt", {P("\x1b" "`")}},
    {"alt-61", "alt", {P("\x1b" "a")}},
    {"alt-62", "alt", {P("\x1b" "b")}},
    {"alt-63", "alt", {P("\x1b" "c")}},
    {"alt-64", "alt", {P("\x1b" "d")}},
    {"alt-65", "alt", {P("\x1b" "e")}},
    {"alt-66", "alt", {P("\x1b" "f")}},
    {"alt-67", "alt", {P("\x1b" "g")}},
    {"alt-68", "alt", {P("\x1b" "h")}},
    {"alt-69", "alt", {P("\x1b" "i")}},
    {"alt-6a", "alt", {P("\x1b" "j")}},
    {"alt-6b", "alt", {P("\x1b" "k")}},
    {"alt-6c", "alt", {P("\x1b" "l")}},
    {"alt-6d", "alt", {P("\x1b" "m")}},
    {"alt-6e", "alt", {P("\x1b" "n")}},
    {"alt-6f", "alt", {P("\x1b" "o")}},
    {"alt-70", "alt", {P("\x1b" "p")}},
    {"alt-71", "alt", {P("\x1b" "q")}},
    {"alt-72", "alt", {P("\x1b" "r")}},
    {"alt-73", "alt", {P("\x1b" "s")}},
    {"alt-74", "alt", {P("\x1b" "t")}},
    {"alt-75", "alt", {P("\x1b" "u")}},
    {"alt-76", "alt", {P("\x1b" "v")}},
    {"alt-77", "alt", {P("\x1b" "w")}},
    {"alt-78", "alt", {P("\x1b" "x")}},
    {"alt-79", "alt", {P("\x1b" "y")}},
    {"alt-7a", "alt", {P("\x1b" "z")}},
    {"alt-7b", "alt", {P("\x1b" "{")}},
    {"alt-7c", "alt", {P("\x1b" "|")}},
    {"alt-7d", "alt", {P("\x1b" "}")}},
    {"alt-7e", "alt", {P("\x1b" "~")}},
    {"after-alt", "alt", {P("x")}},
    /* task 9, group keys2: function keys 13 to 20, modified function and editing keys, every modifier on an
     * arrow, Alt as an ESC prefix on named keys, more keypad keys, and kitty reports with sub-parameters */
    {"f13", "keys2", {P("\x1b" "[25~")}},
    {"f14", "keys2", {P("\x1b" "[26~")}},
    {"f15", "keys2", {P("\x1b" "[28~")}},
    {"f16", "keys2", {P("\x1b" "[29~")}},
    {"f17", "keys2", {P("\x1b" "[31~")}},
    {"f18", "keys2", {P("\x1b" "[32~")}},
    {"f19", "keys2", {P("\x1b" "[33~")}},
    {"f20", "keys2", {P("\x1b" "[34~")}},
    {"shift-f5", "keys2", {P("\x1b" "[15;2~")}},
    {"alt-f5", "keys2", {P("\x1b" "[15;3~")}},
    {"ctrl-shift-f5", "keys2", {P("\x1b" "[15;6~")}},
    {"ctrl-alt-f5", "keys2", {P("\x1b" "[15;7~")}},
    {"ctrl-f1", "keys2", {P("\x1b" "[1;5P")}},
    {"alt-f1", "keys2", {P("\x1b" "[1;3P")}},
    {"shift-f12", "keys2", {P("\x1b" "[24;2~")}},
    {"shift-f13", "keys2", {P("\x1b" "[25;2~")}},
    {"ctrl-f13", "keys2", {P("\x1b" "[25;5~")}},
    {"shift-home", "keys2", {P("\x1b" "[1;2H")}},
    {"ctrl-home", "keys2", {P("\x1b" "[1;5H")}},
    {"shift-end", "keys2", {P("\x1b" "[1;2F")}},
    {"ctrl-end", "keys2", {P("\x1b" "[1;5F")}},
    {"ctrl-home-1", "keys2", {P("\x1b" "[1;5~")}},
    {"ctrl-end-4", "keys2", {P("\x1b" "[4;5~")}},
    {"shift-insert", "keys2", {P("\x1b" "[2;2~")}},
    {"ctrl-insert", "keys2", {P("\x1b" "[2;5~")}},
    {"shift-delete", "keys2", {P("\x1b" "[3;2~")}},
    {"ctrl-delete", "keys2", {P("\x1b" "[3;5~")}},
    {"alt-delete", "keys2", {P("\x1b" "[3;3~")}},
    {"shift-pgup", "keys2", {P("\x1b" "[5;2~")}},
    {"ctrl-pgup", "keys2", {P("\x1b" "[5;5~")}},
    {"alt-pgdn", "keys2", {P("\x1b" "[6;3~")}},
    {"ctrl-pgdn", "keys2", {P("\x1b" "[6;5~")}},
    {"alt-shift-up", "keys2", {P("\x1b" "[1;4A")}},
    {"ctrl-shift-up", "keys2", {P("\x1b" "[1;6A")}},
    {"ctrl-alt-up", "keys2", {P("\x1b" "[1;7A")}},
    {"ctrl-alt-shift-up", "keys2", {P("\x1b" "[1;8A")}},
    {"super-up", "keys2", {P("\x1b" "[1;9A")}},
    {"shift-down", "keys2", {P("\x1b" "[1;2B")}},
    {"shift-right", "keys2", {P("\x1b" "[1;2C")}},
    {"shift-left", "keys2", {P("\x1b" "[1;2D")}},
    {"alt-right", "keys2", {P("\x1b" "[1;3C")}},
    {"alt-left", "keys2", {P("\x1b" "[1;3D")}},
    {"ctrl-right", "keys2", {P("\x1b" "[1;5C")}},
    {"ctrl-left", "keys2", {P("\x1b" "[1;5D")}},
    {"begin", "keys2", {P("\x1b" "[E")}},
    {"ctrl-begin", "keys2", {P("\x1b" "[1;5E")}},
    {"esc-up", "keys2", {P("\x1b" "\x1b" "[A")}},
    {"after-esc-up", "keys2", {P("x"), PD("y", 300)}},
    {"esc-shift-tab", "keys2", {P("\x1b" "\x1b" "[Z")}},
    {"after-esc-shift-tab", "keys2", {P("x"), PD("y", 300)}},
    {"esc-f1", "keys2", {P("\x1b" "\x1b" "OP")}},
    {"after-esc-f1", "keys2", {P("x"), PD("y", 300)}},
    {"esc-delete", "keys2", {P("\x1b" "\x1b" "[3~")}},
    {"after-esc-delete", "keys2", {P("x"), PD("y", 300)}},
    {"esc-f5", "keys2", {P("\x1b" "\x1b" "[15~")}},
    {"after-esc-f5", "keys2", {P("x"), PD("y", 300)}},
    {"kp-1", "keys2", {P("\x1b" "Oq")}},
    {"kp-5", "keys2", {P("\x1b" "Ou")}},
    {"kp-9", "keys2", {P("\x1b" "Oy")}},
    {"kp-minus", "keys2", {P("\x1b" "Om")}},
    {"kp-star", "keys2", {P("\x1b" "Oj")}},
    {"kp-slash", "keys2", {P("\x1b" "Oo")}},
    {"kp-dot", "keys2", {P("\x1b" "On")}},
    {"kp-comma", "keys2", {P("\x1b" "Ol")}},
    {"kp-equal", "keys2", {P("\x1b" "OX")}},
    {"kitty-release", "keys2", {P("\x1b" "[97;1:3u")}},
    {"kitty-repeat", "keys2", {P("\x1b" "[97;1:2u")}},
    {"kitty-shift-enter", "keys2", {P("\x1b" "[13;2u")}},
    {"kitty-ctrl-c", "keys2", {P("\x1b" "[99;5u")}},
    {"kitty-super-a", "keys2", {P("\x1b" "[97;9u")}},
    {"kitty-lshift", "keys2", {P("\x1b" "[57441;2u")}},
    {"kitty-f13", "keys2", {P("\x1b" "[57376u")}},
    {"kitty-text", "keys2", {P("\x1b" "[97;;97u")}},
    {"kitty-up-release", "keys2", {P("\x1b" "[1;1:3A")}},
    {"after-keys2", "keys2", {P("x")}},
    /* the modes group: what a reader gets after the child's own mode request (mode-REQ-ITEMS) */
    {"up", "mo-keys", {P(CSI "A")}},
    {"ss3-up", "mo-keys", {P("\x1bOA")}},
    {"home-h", "mo-keys", {P(CSI "H")}},
    {"home-1", "mo-keys", {P(CSI "1~")}},
    {"ss3-home", "mo-keys", {P("\x1bOH")}},
    {"end-f", "mo-keys", {P(CSI "F")}},
    {"ss3-end", "mo-keys", {P("\x1bOF")}},
    {"shift-up", "mo-keys", {P(CSI "1;2A")}},
    {"ctrl-right", "mo-keys", {P(CSI "1;5C")}},
    /* win32-input-mode events last in each group: with VT input on, ConPTY passes the VT forms above through
     * unchanged, and only key events go through the console's own encoder, which the modes set */
    {"w32-up", "mo-keys", {P(CSI "38;72;0;1;256;1_" CSI "38;72;0;0;256;1_")}},
    {"w32-home", "mo-keys", {P(CSI "36;71;0;1;256;1_" CSI "36;71;0;0;256;1_")}},
    {"w32-end", "mo-keys", {P(CSI "35;79;0;1;256;1_" CSI "35;79;0;0;256;1_")}},
    {"kp-0", "mo-keypad", {P("\x1bOp")}},
    {"kp-5", "mo-keypad", {P("\x1bOu")}},
    {"kp-enter", "mo-keypad", {P("\x1bOM")}},
    {"kp-plus", "mo-keypad", {P("\x1bOk")}},
    {"kp-minus", "mo-keypad", {P("\x1bOm")}},
    {"digit-5", "mo-keypad", {P("5")}},
    {"plus", "mo-keypad", {P("+")}},
    {"w32-kp-0", "mo-keypad", {P(CSI "96;82;48;1;32;1_" CSI "96;82;48;0;32;1_")}},
    {"w32-kp-5", "mo-keypad", {P(CSI "101;76;53;1;32;1_" CSI "101;76;53;0;32;1_")}},
    {"w32-kp-plus", "mo-keypad", {P(CSI "107;78;43;1;32;1_" CSI "107;78;43;0;32;1_")}},
    {"w32-kp-minus", "mo-keypad", {P(CSI "109;74;45;1;32;1_" CSI "109;74;45;0;32;1_")}},
    {"w32-kp-enter", "mo-keypad", {P(CSI "13;28;13;1;288;1_" CSI "13;28;13;0;288;1_")}},
    {"bs-08", "mo-bs", {P("\x08")}},
    {"bs-7f", "mo-bs", {P("\x7f")}},
    {"alt-bs", "mo-bs", {P("\x1b" "\x7f")}},
    {"after-bs", "mo-bs", {P("x")}},
    {"w32-bs", "mo-bs", {P(CSI "8;14;8;1;0;1_" CSI "8;14;8;0;0;1_")}},
    {"w32-after-bs", "mo-bs", {P(CSI "88;45;120;1;0;1_" CSI "88;45;120;0;0;1_")}},
    {"kitty-a", "mo-kitty", {P(CSI "97u")}},
    {"kitty-shift-a", "mo-kitty", {P(CSI "97;2u")}},
    {"kitty-ctrl-a", "mo-kitty", {P(CSI "97;5u")}},
    {"kitty-esc", "mo-kitty", {P(CSI "27u")}},
    {"kitty-enter", "mo-kitty", {P(CSI "13u")}},
    {"kitty-release", "mo-kitty", {P(CSI "97;1:3u")}},
    {"plain-a", "mo-kitty", {P("a")}},
    {"w32-a", "mo-kitty", {P(CSI "65;30;97;1;0;1_" CSI "65;30;97;0;0;1_")}},
    {"w32-esc", "mo-kitty", {P(CSI "27;1;27;1;0;1_" CSI "27;1;27;0;0;1_")}},
    {"w32-enter", "mo-kitty", {P(CSI "13;28;13;1;0;1_" CSI "13;28;13;0;0;1_")}},
    {"w32-ctrl-a", "mo-kitty", {P(CSI "17;29;0;1;8;1_" CSI "65;30;1;1;8;1_" CSI "65;30;1;0;8;1_" CSI "17;29;0;0;0;1_")}},
    {"mok-ctrl-a", "mo-mok", {P(CSI "27;5;97~")}},
    {"mok-ctrl-enter", "mo-mok", {P(CSI "27;5;13~")}},
    {"mok-shift-tab", "mo-mok", {P(CSI "27;2;9~")}},
    {"ctrl-a", "mo-mok", {P("\x01")}},
    {"w32-ctrl-a", "mo-mok", {P(CSI "17;29;0;1;8;1_" CSI "65;30;1;1;8;1_" CSI "65;30;1;0;8;1_" CSI "17;29;0;0;0;1_")}},
    {"w32-ctrl-enter", "mo-mok", {P(CSI "17;29;0;1;8;1_" CSI "13;28;10;1;8;1_" CSI "13;28;10;0;8;1_" CSI "17;29;0;0;0;1_")}},
    {"w32-shift-tab", "mo-mok", {P(CSI "16;42;0;1;16;1_" CSI "9;15;9;1;16;1_" CSI "9;15;9;0;16;1_" CSI "16;42;0;0;0;1_")}},
    {"w32-press", "mo-w32", {P(CSI "65;30;97;1;0;1_")}},
    {"w32-release", "mo-w32", {P(CSI "65;30;97;0;0;1_")}},
    {"w32-up", "mo-w32", {P(CSI "38;72;0;1;256;1_" CSI "38;72;0;0;256;1_")}},
    {"w32-ctrl-c", "mo-w32", {P(CSI "17;29;0;1;8;1_" CSI "67;46;3;1;8;1_" CSI "67;46;3;0;8;1_" CSI "17;29;0;0;0;1_")}},
    {"plain-a", "mo-w32", {P("a")}},
};

#define NITEMS ((int)(sizeof items / sizeof items[0]))

/* The child's mode requests for the modes group (mode-REQ-ITEMS); "none" is the baseline. */
static const struct {
    const char *name, *bytes;
} mode_reqs[] = {
    {"none", ""},
    {"deckm", CSI "?1h"},
    {"deckmoff", CSI "?1h" CSI "?1l"},
    {"kpam", "\x1b="},
    {"kpnm", "\x1b=" "\x1b>"},
    {"bkm", CSI "?67h"},
    {"bkmoff", CSI "?67h" CSI "?67l"},
    {"kitty1", CSI ">1u"},
    {"kitty31", CSI ">31u"},
    {"kittypop", CSI ">1u" CSI "<u"},
    {"mok1", CSI ">4;1m"},
    {"mok2", CSI ">4;2m"},
    {"w32", CSI "?9001h"},
    {"mfpoff", CSI "?1000h" CSI "?1003h" CSI "?1006h" CSI "?1004h" CSI "?2004h" CSI "?1000l" CSI "?1003l" CSI "?1006l"
               CSI "?1004l" CSI "?2004l"},
};
#define NMODEREQS ((int)(sizeof mode_reqs / sizeof mode_reqs[0]))

static void hex_into(char *out, const char *b, size_t n)
{
    static const char d[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        out[2 * i] = d[(unsigned char)b[i] >> 4];
        out[2 * i + 1] = d[(unsigned char)b[i] & 15];
    }
    out[2 * n] = 0;
}

static unsigned long fnv_bytes(unsigned long h, const void *p, size_t n)
{
    const unsigned char *b = p;
    while (n--)
        h = ((h ^ *b++) * 16777619UL) & 0xffffffffUL;
    return h;
}

typedef struct {
    arm_t *a;
    int pend;
    LONG64 cursor; /* ring index after the last read record attributed to an item */
} feed_t;

/* Writes one item (or, for "cancel", cancels the child's pending read), then waits for the reads
 * it causes: the first within first_ms, each further one within quiet_ms of the previous. The
 * reads seen are recorded by ring index; the analysis attributes reads to items by time. */
static void feed(feed_t *f, int g, const char *name, const part_t *parts, int nparts, DWORD first_ms, DWORD quiet_ms)
{
    arm_t *a = f->a;
    LONG64 t0, t1, tw, first, last = 0, idx;
    unsigned long h = 2166136261UL;
    size_t total = 0;
    int i, n = 0, cancel = nparts == 0 && strcmp(name, "cancel") == 0;
    unsigned char small[256];
    size_t nsmall = 0;

    t0 = ticks();
    if (cancel)
        SetEvent(a->ev.challenge);
    for (i = 0; i < nparts; i++) {
        if (parts[i].delay_ms)
            Sleep((DWORD)parts[i].delay_ms);
        sess_write(&a->s, parts[i].b, (size_t)parts[i].n, "item", 1);
        h = fnv_bytes(h, parts[i].b, (size_t)parts[i].n);
        if (nsmall + (size_t)parts[i].n <= sizeof small) {
            memcpy(small + nsmall, parts[i].b, (size_t)parts[i].n);
            nsmall += (size_t)parts[i].n;
        }
        total += (size_t)parts[i].n;
    }
    t1 = ticks();
    if (!f->pend && !cancel) {
        Sleep(100);
        SetEvent(a->ev.go);
    }
    tw = ticks();
    first = ring_wait(&a->rh, "rd ", f->cursor, first_ms);
    if (first) {
        n = 1;
        last = first;
        while ((idx = ring_wait(&a->rh, "rd ", last + 1, quiet_ms)) != 0) {
            n++;
            last = idx;
        }
        f->cursor = last + 1;
    }
    rec_begin("item");
    rec_str("name", name);
    rec_int("g", g);
    rec_int("parts", nparts);
    rec_int("t_w0", t0);
    rec_int("t_w1", t1);
    rec_int("len", (long long)total);
    rec_hex("h", h);
    if (total <= sizeof small)
        rec_bytes("bytes", small, nsmall);
    rec_int("reads", n);
    rec_int("first_seq", first);
    rec_int("last_seq", last);
    rec_int("wait_ms", (ticks() - tw) * 1000 / g_qpf.QuadPart);
    rec_end();
}

static const item_t *find_item(const char *name, const char *group)
{
    int i;
    for (i = 0; i < NITEMS; i++)
        if (strcmp(items[i].name, name) == 0 && (!group || strcmp(items[i].group, group) == 0))
            return &items[i];
    return NULL;
}

static int nparts_of(const item_t *it)
{
    int n = 0;
    while (n < 4 && it->p[n].b)
        n++;
    return n;
}

/* The ring index after any reads already recorded (for instance replies to the child's own
 * requests), so that they are not taken as the first item's. */
static LONG64 settle_cursor(arm_t *a, LONG64 from)
{
    LONG64 idx, last = 0;
    while ((idx = ring_wait(&a->rh, "rd ", last ? last + 1 : from, 300)) != 0)
        last = idx;
    return last ? last + 1 : from;
}

static void feed_item(feed_t *f, int g, const item_t *it)
{
    feed(f, g, it->name, it->p, nparts_of(it), 1500, 250);
}

/* Parser state: each sequence whole, split at its significant points (50 ms between the parts),
 * split with 600 ms between the parts at its first and last point, and twice in one write. */
typedef struct {
    const char *name, *b;
    int n;
} seq_t;
#define SEQ(nm, str) {nm, str, (int)sizeof(str) - 1}

static const seq_t split_seqs[] = {
    SEQ("up", CSI "A"),
    SEQ("ss3-up", "\x1bOA"),
    SEQ("alt-x", "\x1bx"),
    SEQ("f5", CSI "15~"),
    SEQ("sgr", CSI "<0;10;5M"),
    SEQ("w32-a", CSI "65;30;97;1;0;1_" CSI "65;30;97;0;0;1_"),
    SEQ("utf8-4", "\xf0\x9f\x98\x80"),
    SEQ("paste", CSI "200~hi" CSI "201~"),
};

static void feed_split(feed_t *f, int *g)
{
    static unsigned char twice[128];
    char name[64];
    size_t si;

    for (si = 0; si < sizeof split_seqs / sizeof split_seqs[0]; si++) {
        const seq_t *q = &split_seqs[si];
        int pts[16], np = 0, i, j;
        part_t parts[2];

        parts[0].b = q->b;
        parts[0].n = q->n;
        parts[0].delay_ms = 0;
        snprintf(name, sizeof name, "%s/whole", q->name);
        feed(f, ++*g, name, parts, 1, 1500, 250);
        if (q->n <= 7) {
            for (i = 1; i < q->n; i++)
                pts[np++] = i;
        } else {
            int cand[] = {1, 2, 3, q->n / 2, q->n - 2, q->n - 1};
            for (i = 0; i < 6; i++) {
                for (j = 0; j < np && pts[j] != cand[i]; j++)
                    ;
                if (j == np)
                    pts[np++] = cand[i];
            }
        }
        for (i = 0; i < np; i++) {
            int delays[2] = {50, 600}, d;
            for (d = 0; d < 2; d++) {
                if (d == 1 && i != 0 && i != np - 1)
                    continue;
                parts[0].b = q->b;
                parts[0].n = pts[i];
                parts[0].delay_ms = 0;
                parts[1].b = q->b + pts[i];
                parts[1].n = q->n - pts[i];
                parts[1].delay_ms = delays[d];
                snprintf(name, sizeof name, "%s/%d@%d", q->name, pts[i], delays[d]);
                feed(f, ++*g, name, parts, 2, 1500, 250);
            }
        }
        memcpy(twice, q->b, (size_t)q->n);
        memcpy(twice + q->n, q->b, (size_t)q->n);
        parts[0].b = (const char *)twice;
        parts[0].n = 2 * q->n;
        parts[0].delay_ms = 0;
        snprintf(name, sizeof name, "%s/x2", q->name);
        feed(f, ++*g, name, parts, 1, 1500, 250);
    }
}

/* Read boundaries: one write in which a sequence straddles byte 4,095, 4,096 or 4,097 (filler x
 * before it). */
static void feed_bound(feed_t *f, int *g)
{
    static const int bounds[3] = {4095, 4096, 4097};
    static const int which[4] = {0, 4, 5, 6}; /* up, sgr, w32-a, utf8-4 */
    static char buf[4200];
    char name[64];
    int bi, wi, ki;

    for (bi = 0; bi < 3; bi++)
        for (wi = 0; wi < 4; wi++) {
            const seq_t *q = &split_seqs[which[wi]];
            int ks[3] = {1, q->n / 2, q->n - 1};
            for (ki = 0; ki < 3; ki++) {
                part_t p;
                int k = ks[ki], fill = bounds[bi] - k;
                if (ki > 0 && ks[ki] == ks[ki - 1])
                    continue;
                memset(buf, 'x', (size_t)fill);
                memcpy(buf + fill, q->b, (size_t)q->n);
                p.b = buf;
                p.n = fill + q->n;
                p.delay_ms = 0;
                snprintf(name, sizeof name, "b%d/%s/%d", bounds[bi], q->name, k);
                feed(f, ++*g, name, &p, 1, 1500, 250);
            }
        }
}

/* A large item: a 64 KiB bracketed paste or a 1 MiB burst of printable bytes. */
static void feed_big(feed_t *f, int g, const char *which)
{
    int paste = strcmp(which, "paste64k") == 0;
    size_t body = paste ? 65536 : 1048576, n = body + (paste ? 12 : 0), i;
    unsigned char *b = malloc(n);
    part_t p;

    if (!b)
        return;
    i = 0;
    if (paste) {
        memcpy(b, CSI "200~", 6);
        i = 6;
    }
    for (size_t k = 0; k < body; k++)
        b[i + k] = (unsigned char)('!' + (k * 7 + k / 89) % 94);
    if (paste)
        memcpy(b + 6 + body, CSI "201~", 6);
    p.b = (const char *)b;
    p.n = (int)n;
    p.delay_ms = 0;
    feed(f, g, paste ? "paste64k" : "burst1m", &p, 1, 60000, 2000);
    free(b);
}

int probe_input(const char *arm)
{
    char api[8] = "", mode[12] = "", regime[8] = "", group[48] = "", args[400], extra[300], mode_items[24] = "";
    const char *apin, *mode_req = NULL;
    arm_t a;
    sess_opts o;
    feed_t f;
    int g = 0, i, big;

    if (sscanf(arm, "%7[a-z].%11[a-z]-%7[a-z]-%47s", api, mode, regime, group) != 4) {
        rec_begin("unsupported");
        rec_str("why", "bad arm");
        rec_end();
        return ST_UNSUPPORTED;
    }
    apin = strcmp(api, "rf") == 0 ? "readfile" : strcmp(api, "rc") == 0 ? "readconsole" : "readinput";
    big = strncmp(group, "big-", 4) == 0;
    extra[0] = 0;
    if (strncmp(group, "conv-", 5) == 0) {
        int cp = 0, ocp = 0, cap = 0;
        if (sscanf(group, "conv-cp%d-ocp%d-cap%d", &cp, &ocp, &cap) != 3) {
            ocp = 0;
            if (sscanf(group, "conv-cp%d-cap%d", &cp, &cap) != 2) {
                rec_begin("unsupported");
                rec_str("why", "bad arm");
                rec_end();
                return ST_UNSUPPORTED;
            }
        }
        if (ocp)
            snprintf(extra, sizeof extra, " cp=%d ocp=%d cap=%d", cp, ocp, cap);
        else
            snprintf(extra, sizeof extra, " cp=%d cap=%d", cp, cap);
    } else if (strncmp(group, "mode-", 5) == 0) {
        char req[16] = "", its[16] = "", hx[260];
        int ri;
        if (sscanf(group, "mode-%15[a-z0-9]-%15[a-z0-9]", req, its) != 2)
            ri = NMODEREQS;
        else
            for (ri = 0; ri < NMODEREQS && strcmp(mode_reqs[ri].name, req) != 0; ri++)
                ;
        if (ri == NMODEREQS) {
            rec_begin("unsupported");
            rec_str("why", "bad arm");
            rec_end();
            return ST_UNSUPPORTED;
        }
        mode_req = mode_reqs[ri].bytes;
        snprintf(mode_items, sizeof mode_items, strcmp(its, "mfp") == 0 ? "mfp" : "mo-%s", its);
        for (i = 0; i < NITEMS && strcmp(items[i].group, mode_items) != 0; i++)
            ;
        if (i == NITEMS) {
            rec_begin("unsupported");
            rec_str("why", "bad arm");
            rec_end();
            return ST_UNSUPPORTED;
        }
        /* the baseline (none) has the same output mode and the same snapshot step, with nothing written */
        hex_into(hx, mode_req, strlen(mode_req));
        snprintf(extra, sizeof extra, " vtout=1 qhex=%s", hx);
    } else if (strcmp(group, "mfpreq") == 0) {
        /* ESC[?1000h ESC[?1003h ESC[?1006h ESC[?1004h ESC[?2004h */
        snprintf(extra, sizeof extra, " vtout=1 qhex=1b5b3f3130303068" "1b5b3f3130303368" "1b5b3f3130303668"
                                      "1b5b3f3130303468" "1b5b3f3230303468");
    } else if (strcmp(group, "bound") == 0) {
        snprintf(extra, sizeof extra, " cap=8192 tail=1");
    } else if (strcmp(group, "cancelsync") == 0) {
        snprintf(extra, sizeof extra, " sync=1");
    } else if (big) {
        snprintf(extra, sizeof extra, "%s", strcmp(api, "ri") == 0 ? " cap=512 detail=300 quiet=64"
                                                                   : " cap=4096 detail=300 quiet=64");
    }
    snprintf(args, sizeof args, "read api=%s mode=%s regime=%s%s", apin, mode, regime, extra);
    sess_default_opts(&o);
    if (!arm_start(&a, &o, args, 1, FALSE)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    if (!arm_wait_ready(&a, 10000)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    sess_set_phase(&a.s, 1);
    Sleep(100);
    f.a = &a;
    f.pend = strcmp(regime, "pend") == 0;
    f.cursor = 1;
    rec_begin("input-arm");
    rec_str("api", apin);
    rec_str("mode", mode);
    rec_str("regime", regime);
    rec_str("group", group);
    rec_end();
    if (big) {
        feed_big(&f, ++g, group + 4);
    } else if (strncmp(group, "m-", 2) == 0) {
        const item_t *it = find_item(group + 2, "mand");
        if (!it) {
            rec_begin("unsupported");
            rec_str("why", "no such item");
            rec_end();
            arm_finish(&a);
            return ST_UNSUPPORTED;
        }
        feed_item(&f, ++g, it);
        feed_item(&f, ++g, find_item(strcmp(mode, "cooked") == 0 ? "follow-cr" : "follow", "follow"));
    } else if (strncmp(group, "split", 5) == 0) {
        if (strcmp(group, "split-primed") == 0)
            feed_item(&f, ++g, find_item("w32-a", "diag"));
        feed_split(&f, &g);
    } else if (strcmp(group, "bound") == 0) {
        feed_bound(&f, &g);
    } else {
        const char *items_group = strncmp(group, "conv-", 5) == 0 ? (strcmp(mode, "cooked") == 0 ? "convl" : "conv")
                                  : mode_req != NULL              ? mode_items
                                  : strcmp(group, "mfpreq") == 0  ? "mfp"
                                  : strcmp(group, "cancelsync") == 0 ? "cancelhang"
                                                                  : group;
        if (strcmp(group, "mfpreq") == 0 || mode_req) { /* the child's mode requests first */
            SetEvent(a.ev.snapshot);
            rec_begin("mode-request");
            rec_bool("done", ring_wait(&a.rh, "cursor after", 1, 3000) != 0);
            rec_int("t", ticks());
            rec_end();
            Sleep(300);
            f.cursor = settle_cursor(&a, f.cursor);
        }
        for (i = 0; i < NITEMS; i++)
            if (strcmp(items[i].group, items_group) == 0)
                feed_item(&f, ++g, &items[i]);
    }
    Sleep(300); /* late reads */
    rec_begin("input-end");
    rec_int("items", g);
    rec_end();
    SetEvent(a.ev.stop);
    arm_wait_child(&a, 10000, 500, "child-run");
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}
