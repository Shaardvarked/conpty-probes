/* Input direction: what a child's read returns for each kind of terminal input, by read API and
 * console mode, with the read pending when the bytes arrive or the bytes queued before the read.
 *
 * Arms: API.MODE-REGIME-GROUP
 *   API     rf (ReadFile) | rc (ReadConsoleW) | ri (ReadConsoleInputW)
 *   MODE    raw | vt | proc | cooked (rf, rc); rec | recmw | recvt (ri)
 *   REGIME  pend (the read is entered before the write) | queue (written before the read)
 *   GROUP   diag | lines | cat | cancelseq | m-NAME (one mechanism item, then a follow-up item) |
 *           big-paste64k | big-burst1m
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
};

#define NITEMS ((int)(sizeof items / sizeof items[0]))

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

static void feed_item(feed_t *f, int g, const item_t *it)
{
    feed(f, g, it->name, it->p, nparts_of(it), 1500, 250);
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
    char api[8] = "", mode[12] = "", regime[8] = "", group[48] = "", args[200];
    const char *apin;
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
    snprintf(args, sizeof args, "read api=%s mode=%s regime=%s%s", apin, mode, regime,
             !big ? "" : strcmp(api, "ri") == 0 ? " cap=512 detail=300 quiet=64" : " cap=4096 detail=300 quiet=64");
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
    } else {
        for (i = 0; i < NITEMS; i++)
            if (strcmp(items[i].group, group) == 0)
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
