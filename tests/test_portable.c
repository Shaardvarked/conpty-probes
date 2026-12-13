/* Unit tests for the parts with no Windows dependency: the record format (fmt) and the
 * terminal responder. Built and run on every runner before any probe, and anywhere else with
 * any C compiler: cc -Isrc/common -Isrc/host tests/test_portable.c src/common/fmt.c src/host/responder.c */
#include "fmt.h"
#include "responder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, ...)                                                                                           \
    do {                                                                                                           \
        checks++;                                                                                                  \
        if (!(cond)) {                                                                                             \
            failures++;                                                                                            \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                            \
            printf(__VA_ARGS__);                                                                                   \
            printf("\n");                                                                                          \
        }                                                                                                          \
    } while (0)

/* ---------- fmt ---------- */

static void test_base64_roundtrip(void)
{
    unsigned char all[256], back[300];
    size_t n;

    for (n = 0; n < 256; n++)
        all[n] = (unsigned char)n;
    for (n = 0; n <= 256; n++) {
        sbuf b;
        long got;
        sb_init(&b);
        sb_base64(&b, all, n);
        got = base64_decode(b.p ? b.p : "", b.len, back, sizeof back);
        CHECK(got == (long)n && memcmp(all, back, n) == 0, "base64 round trip of %u bytes", (unsigned)n);
        sb_free(&b);
    }
    CHECK(base64_decode("abc", 3, back, sizeof back) == -1, "bad length rejected");
    CHECK(base64_decode("a=bc", 4, back, sizeof back) == -1, "padding in the middle rejected");
}

static void test_json_str(void)
{
    sbuf b;
    const char tricky[] = "a\"b\\c\x01\x7f\\x1b\xc3\xa9\xff\xe2\x82";

    sb_init(&b);
    sb_json_str(&b, tricky, sizeof tricky - 1);
    /* quote and backslash escaped; controls and invalid UTF-8 as \u00XX; valid UTF-8 kept; the
     * literal four characters \x1b stay distinguishable (as \\x1b) */
    CHECK(strcmp(b.p, "\"a\\\"b\\\\c\\u0001\\u007f\\\\x1b\xc3\xa9\\u00ff\\u00e2\\u0082\"") == 0, "json escaping: %s", b.p);
    sb_free(&b);

    sb_init(&b);
    {
        const unsigned char raw[] = {0x00, 'A', 0x1b, '\\', 0xc3};
        sb_json_display(&b, raw, sizeof raw, 100);
        CHECK(strcmp(b.p, "\"\\u0000A\\u001b\\\\\\u00c3\"") == 0, "display escaping: %s", b.p);
    }
    sb_free(&b);

    sb_init(&b);
    sb_printf(&b, "%s-%d", "x", 42);
    {
        int i;
        char big[1000];
        for (i = 0; i < 999; i++)
            big[i] = 'z';
        big[999] = 0;
        sb_printf(&b, "%s", big);
    }
    CHECK(b.len == 4 + 999 && !b.failed, "printf past the small buffer: %u", (unsigned)b.len);
    sb_free(&b);
}

/* ---------- responder ---------- */

static struct responder_s R;

static void setup(int rows, int cols, int cpr, int da1, const char *da1_reply)
{
    responder_init(&R, rows, cols);
    R.policy[0].cpr = R.policy[1].cpr = cpr;
    R.policy[0].da1 = R.policy[1].da1 = da1;
    snprintf(R.policy[0].da1_reply, sizeof R.policy[0].da1_reply, "%s", da1_reply ? da1_reply : "");
    snprintf(R.policy[1].da1_reply, sizeof R.policy[1].da1_reply, "%s", da1_reply ? da1_reply : "");
}

static void feed(const char *s) { responder_feed(&R, (const unsigned char *)s, strlen(s)); }

static int count_kind(int kind)
{
    int i, n = 0;
    for (i = 0; i < R.nactions; i++)
        n += R.actions[i].kind == kind;
    return n;
}

static void test_cpr_basic(void)
{
    setup(25, 80, CPR_TRACKED, DA1_ANSWER, "\x1b[?61;4c");
    feed("abc\x1b[6n");
    CHECK(R.nactions == 1 && R.actions[0].kind == REQ_CPR, "one CPR");
    CHECK(R.actions[0].offset == 6, "offset of the final byte: %llu", R.actions[0].offset);
    CHECK(strcmp(R.actions[0].reply, "\x1b[1;4R") == 0, "tracked reply 1;4");
}

static void test_split_anywhere(void)
{
    const char *seq = "xy\x1b[5;10H\x1b[6n\x1b[c";
    size_t n = strlen(seq), cut;

    for (cut = 0; cut <= n; cut++) {
        setup(25, 80, CPR_TRACKED, DA1_ANSWER, "\x1b[?61;4c");
        responder_feed(&R, (const unsigned char *)seq, cut);
        responder_feed(&R, (const unsigned char *)seq + cut, n - cut);
        CHECK(R.nactions == 2 && R.actions[0].kind == REQ_CPR && R.actions[1].kind == REQ_DA1, "split at %u",
              (unsigned)cut);
        CHECK(R.nactions >= 1 && strcmp(R.actions[0].reply, "\x1b[5;10R") == 0, "split at %u: CPR 5;10",
              (unsigned)cut);
    }
}

static void test_negative_and_recovery(void)
{
    /* printable [6n inside a valid OSC must not be answered */
    setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x1b]0;title[6n\x07");
    CHECK(count_kind(REQ_CPR) == 0, "printable [6n inside OSC is not a request");

    /* a literal ESC inside OSC ends the string and starts a real CSI (recovery, not a negative) */
    setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x1b]0;ab\x1b[6n");
    CHECK(count_kind(REQ_CPR) == 1, "ESC inside OSC starts a new sequence");

    /* ST split across reads */
    setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x1b]0;t\x1b");
    feed("\\\x1b[6n");
    CHECK(count_kind(REQ_CPR) == 1, "ST split across reads");

    /* CAN aborts a CSI; the n that follows is printed */
    setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x1b[6\x18n\x1b[6n");
    CHECK(count_kind(REQ_CPR) == 1 && R.actions[0].col == 2, "CAN aborts; the following n is printable");

    /* SUB inside DCS aborts it */
    setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x1bP$q\x1a" "m\x1b\\");
    CHECK(count_kind(REQ_DECRQSS) == 0, "SUB aborts DCS");

    /* C1 off: 0x9b is not CSI in a UTF-8 stream */
    setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x9b" "6n");
    CHECK(count_kind(REQ_CPR) == 0, "C1 CSI ignored when c1 is off");
    setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
    R.c1 = 1;
    feed("\x9b" "6n");
    CHECK(count_kind(REQ_CPR) == 1, "C1 CSI recognised when c1 is on");
}

static void test_requests(void)
{
    setup(25, 80, CPR_SILENT, DA1_SILENT, NULL);
    feed("\x1b[c\x1b[0c\x1b[>c\x1b[=c\x1b[5n\x1b[?2026$p\x1b[>q\x1b[?u\x1b]11;?\x07\x1bP$qm\x1b\\\x1bP+q544e\x1b\\");
    CHECK(count_kind(REQ_DA1) == 2, "two DA1");
    CHECK(count_kind(REQ_DA2) == 1 && count_kind(REQ_DA3) == 1, "DA2 and DA3");
    CHECK(count_kind(REQ_DSR) == 1 && count_kind(REQ_DECRQM) == 1, "DSR and DECRQM");
    CHECK(count_kind(REQ_XTVERSION) == 1 && count_kind(REQ_KITTY) == 1, "XTVERSION and kitty");
    CHECK(count_kind(REQ_OSC_COLOR) == 1, "OSC 11 query");
    CHECK(count_kind(REQ_DECRQSS) == 1 && count_kind(REQ_XTGETTCAP) == 1, "DECRQSS and XTGETTCAP");
    CHECK(R.actions[0].decision == DEC_SILENT, "silent policy");
    /* task 6 queries */
    setup(25, 80, CPR_SILENT, DA1_SILENT, NULL);
    feed("\x1b[?6n\x1b[14t\x1b[16t\x1b[18t\x1b[19t\x1b[1$w\x1b[2$w\x1b]4;1;?\x1b\\\x1b[?996n\x1b]12;?\x07");
    CHECK(count_kind(REQ_DECXCPR) == 1 && count_kind(REQ_CPR) == 0, "DECXCPR is not CPR");
    CHECK(count_kind(REQ_WINOPS) == 4 && count_kind(REQ_DECRQPSR) == 2, "window reports and DECRQPSR");
    CHECK(count_kind(REQ_OSC_PALETTE) == 1 && count_kind(REQ_DSR_PRIVATE) == 1, "OSC 4 query and DSR ?996");
    CHECK(count_kind(REQ_OSC_COLOR) == 1, "OSC 12 query");
    setup(25, 80, CPR_SILENT, DA1_SILENT, NULL);
    feed("\x1b[8;30;100t\x1b[22;0t\x1b]4;1;rgb:12/34/56\x07\x1b[?5n\x1b[3$w");
    CHECK(R.nactions == 0, "resize, title push, OSC 4 set, DSR ?5 and DECRQPSR 3 are not requests");
    /* replies follow what was asked */
    setup(25, 80, CPR_SILENT, DA1_SILENT, NULL);
    R.policy[0].other = 1;
    feed("\x1bP$qr\x1b\\\x1bP$q q\x1b\\\x1bP$q\"q\x1b\\\x1bP$qs\x1b\\\x1bP$qm\x1b\\");
    CHECK(R.nactions == 5 && strcmp(R.actions[0].reply, "\x1bP1$r1;24r\x1b\\") == 0, "DECRQSS DECSTBM");
    CHECK(strcmp(R.actions[1].reply, "\x1bP1$r2 q\x1b\\") == 0, "DECRQSS DECSCUSR");
    CHECK(strcmp(R.actions[2].reply, "\x1bP1$r2\"q\x1b\\") == 0, "DECRQSS DECSCA (not the local 0)");
    CHECK(strcmp(R.actions[3].reply, "\x1bP1$r1;79s\x1b\\") == 0, "DECRQSS DECSLRM (not the local 1;80)");
    CHECK(strcmp(R.actions[4].reply, "\x1bP1$r0;4m\x1b\\") == 0, "DECRQSS SGR unchanged");
    setup(25, 80, CPR_SILENT, DA1_SILENT, NULL);
    R.policy[0].other = 2;
    feed("\x1bP+q436f\x1b\\\x1bP+q524742\x1b\\\x1bP+q544e\x1b\\\x1b]4;12;?\x07\x1b[18t\x1b[2$w");
    CHECK(R.nactions == 6 && strcmp(R.actions[0].reply, "\x1bP1+r436f=3838\x1b\\") == 0, "XTGETTCAP Co");
    CHECK(strcmp(R.actions[1].reply, "\x1bP1+r524742=382f382f38\x1b\\") == 0, "XTGETTCAP RGB");
    CHECK(strcmp(R.actions[2].reply, "\x1bP1+r544e=70726f62652d62\x1b\\") == 0, "XTGETTCAP TN unchanged");
    CHECK(strcmp(R.actions[3].reply, "\x1b]4;12;rgb:1234/5678/9abc\x1b\\") == 0, "OSC 4 index echoed");
    CHECK(strcmp(R.actions[4].reply, "\x1b[8;33;103t") == 0, "CSI 18 t");
    CHECK(strcmp(R.actions[5].reply, "\x1bP2$u5/13\x1b\\") == 0, "DECTABSR");
    setup(25, 80, CPR_SILENT, DA1_SILENT, NULL);
    R.policy[0].other = 1;
    feed("\x1b[16t\x1bP+q436F\x1b\\\x1b]04;7;?\x07");
    CHECK(R.nactions == 3 && strcmp(R.actions[0].reply, "\x1b[6;18;9t") == 0, "CSI 16 t (not the local 6;20;10)");
    CHECK(strcmp(R.actions[1].reply, "\x1bP1+r436f=323536\x1b\\") == 0, "XTGETTCAP name in upper case");
    CHECK(strcmp(R.actions[2].reply, "\x1b]4;7;rgb:ffff/0000/0000\x1b\\") == 0, "OSC 04: %s", R.actions[2].reply + 1);
    /* a control byte is not a folded digit: \x14 is not '4' */
    setup(25, 80, CPR_SILENT, DA1_SILENT, NULL);
    R.policy[0].other = 1;
    feed("\x1bP+q\x14" "36f\x1b\\");
    CHECK(R.nactions == 1 && strcmp(R.actions[0].reply, "\x1bP1+r544e=70726f62652d61\x1b\\") == 0,
          "XTGETTCAP with a control byte gets the default answer");
    /* near misses */
    setup(25, 80, CPR_SILENT, DA1_SILENT, NULL);
    feed("\x1b]4;foo;?\x07\x1b]4;1;2;?\x07\x1b[1$$w");
    CHECK(R.nactions == 0, "OSC 4 with a non-numeric or second index, DECRQPSR with two intermediates");
    /* an empty DECRQSS after a longer string must not match the old string */
    setup(25, 80, CPR_SILENT, DA1_SILENT, NULL);
    R.policy[0].other = 1;
    feed("\x1bP$qr\x1b\\\x1bP$q\x1b\\");
    CHECK(R.nactions == 2 && strcmp(R.actions[1].reply, "\x1bP1$r0;4m\x1b\\") == 0, "empty DECRQSS: %s",
          R.actions[1].reply + 1);
    /* OSC 0 with a ? title is not a colour query */
    setup(25, 80, CPR_SILENT, DA1_SILENT, NULL);
    feed("\x1b]0;?\x07\x1b]110;?\x07");
    CHECK(count_kind(REQ_OSC_COLOR) == 0, "OSC 0 and OSC 110 are not colour queries");
}

static void test_cursor_model(void)
{
    /* the scroll path: DECSC, home, insert lines, DECRC */
    setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x1b[3;3H\x1b" "7\x1b[H\x1b[2L\x1b" "8\x1b[6n");
    CHECK(R.nactions == 1 && strcmp(R.actions[0].reply, "\x1b[3;3R") == 0, "save/restore around the scroll path");

    /* the same with SCOSC/SCORC */
    setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x1b[4;9H\x1b[s\x1b[H\x1b[u\x1b[6n");
    CHECK(strcmp(R.actions[0].reply, "\x1b[4;9R") == 0, "CSI s / CSI u");

    /* LF at the bottom stays on the bottom row; CR and BS */
    setup(5, 80, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x1b[5;1Hab\n\rxyz\b\x1b[6n");
    CHECK(strcmp(R.actions[0].reply, "\x1b[5;3R") == 0, "LF at the bottom, CR, BS: %s", R.actions[0].reply + 1);

    /* relative moves clamp */
    setup(10, 20, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x1b[99B\x1b[99C\x1b[2A\x1b[3D\x1b[6n");
    CHECK(strcmp(R.actions[0].reply, "\x1b[8;17R") == 0, "clamped moves: %s", R.actions[0].reply + 1);

    /* HT to the next multiple of 8 */
    setup(10, 20, CPR_TRACKED, DA1_SILENT, NULL);
    feed("a\t\x1b[6n");
    CHECK(strcmp(R.actions[0].reply, "\x1b[1;9R") == 0, "tab");

    /* SGR, EL, ED, cursor visibility do not invalidate */
    setup(10, 20, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x1b[31mab\x1b[0m\x1b[K\x1b[2J\x1b[?25l\x1b[?25h\x1b[6n");
    CHECK(R.valid && strcmp(R.actions[0].reply, "\x1b[1;3R") == 0, "non-moving sequences keep the model valid");
}

static void test_invalidation(void)
{
    static const char *cases[][2] = {
        {"\x1b[?1049h", "alternate screen"},
        {"\x1b[2;10r", "scroll margins"},
        {"\x1b[?6h", "origin mode"},
        {"\xc3\xa9", "non-ASCII character"},
        {"\x1bH", "tab stops"},
        {"\x1b[3g", "tab stops"},
        {"\x1b[5b", "unrecognised CSI"},
    };
    size_t i;

    for (i = 0; i < sizeof cases / sizeof *cases; i++) {
        setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
        feed(cases[i][0]);
        feed("\x1b[6n");
        CHECK(!R.valid && strcmp(R.invalid_reason, cases[i][1]) == 0, "case %u invalidates (%s)", (unsigned)i,
              R.invalid_reason);
        CHECK(R.actions[0].decision == DEC_FALLBACK_SILENT && R.actions[0].reply_len == 0,
              "case %u: silent fallback", (unsigned)i);
    }

    /* delayed autowrap: printing into the last column */
    setup(5, 10, CPR_TRACKED, DA1_SILENT, NULL);
    feed("123456789");
    CHECK(R.valid && R.x == 9, "nine characters reach the last column");
    feed("0");
    CHECK(!R.valid && strcmp(R.invalid_reason, "delayed autowrap") == 0, "the tenth enters delayed wrap");

    /* fallback to a fixed position */
    setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
    R.policy[0].cpr_fallback = CPR_FIXED;
    R.policy[0].cpr_row = 7;
    R.policy[0].cpr_col = 3;
    feed("\x1b[?1049h\x1b[6n");
    CHECK(R.actions[0].decision == DEC_FALLBACK && strcmp(R.actions[0].reply, "\x1b[7;3R") == 0, "fixed fallback");

    /* RIS makes the model valid again, at home */
    setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x1b[?1049h\x1b" "c\x1b[6n");
    CHECK(R.valid && strcmp(R.actions[0].reply, "\x1b[1;1R") == 0, "RIS");
}

static void test_policies(void)
{
    /* fixed CPR */
    setup(25, 80, CPR_FIXED, DA1_SILENT, NULL);
    R.policy[0].cpr_row = 7;
    R.policy[0].cpr_col = 7;
    feed("\x1b[6n");
    CHECK(strcmp(R.actions[0].reply, "\x1b[7;7R") == 0, "fixed CPR");

    /* phases: silent DA1 at start-up, answered in the application phase */
    setup(25, 80, CPR_SILENT, DA1_SILENT, NULL);
    R.policy[1].da1 = DA1_ANSWER;
    snprintf(R.policy[1].da1_reply, sizeof R.policy[1].da1_reply, "\x1b[?61;4;28c");
    feed("\x1b[c");
    responder_set_phase(&R, 1);
    feed("\x1b[c");
    CHECK(R.nactions == 2 && R.actions[0].decision == DEC_SILENT && R.actions[1].decision == DEC_ANSWERED,
          "per-phase DA1 policy");
    CHECK(R.actions[1].phase == 1 && R.actions[1].nth == 2 && strcmp(R.actions[1].reply, "\x1b[?61;4;28c") == 0,
          "application-phase reply");

    /* held DA1, released later */
    setup(25, 80, CPR_SILENT, DA1_HOLD, "\x1b[?61;4c");
    feed("\x1b[c");
    CHECK(R.nactions == 1 && R.actions[0].decision == DEC_HELD, "held");
    responder_release_held(&R);
    CHECK(R.nactions == 2 && R.actions[1].decision == DEC_ANSWERED && R.actions[1].nth == 0 &&
              strcmp(R.actions[1].reply, "\x1b[?61;4c") == 0,
          "released");

    /* resize clamps the model */
    setup(25, 80, CPR_TRACKED, DA1_SILENT, NULL);
    feed("\x1b[20;70H");
    responder_resize(&R, 10, 40);
    feed("\x1b[6n");
    CHECK(strcmp(R.actions[0].reply, "\x1b[10;40R") == 0, "resize clamps");
}

static void test_replies(void)
{
    static const struct {
        const char *q, *a, *b;
    } t[] = {
        {"\x1b[>c", "\x1b[>1;95;0c", "\x1b[>41;380;0c"},
        {"\x1b[=c", "\x1bP!|00000000\x1b\\", "\x1bP!|7E565445\x1b\\"},
        {"\x1b[5n", "\x1b[0n", "\x1b[3n"},
        {"\x1b[?25$p", "\x1b[?25;1$y", "\x1b[?25;2$y"},
        {"\x1b[4$p", "\x1b[4;1$y", "\x1b[4;2$y"},
        {"\x1b[>q", "\x1bP>|probe-a(1)\x1b\\", "\x1bP>|probe-b(2)\x1b\\"},
        {"\x1b[?u", "\x1b[?0u", "\x1b[?1u"},
        {"\x1b]11;?\x1b\\", "\x1b]11;rgb:ffff/ffff/ffff\x1b\\", "\x1b]11;rgb:1234/5678/9abc\x1b\\"},
        {"\x1b]10;?\x07", "\x1b]10;rgb:ffff/ffff/ffff\x1b\\", "\x1b]10;rgb:1234/5678/9abc\x1b\\"},
        {"\x1bP$qm\x1b\\", "\x1bP1$r0;4m\x1b\\", "\x1bP1$r0;1m\x1b\\"},
        {"\x1bP+q544e\x1b\\", "\x1bP1+r544e=70726f62652d61\x1b\\", "\x1bP1+r544e=70726f62652d62\x1b\\"},
    };
    size_t i;
    int v;

    for (i = 0; i < sizeof t / sizeof t[0]; i++)
        for (v = 0; v <= 2; v++) {
            setup(25, 80, CPR_SILENT, DA1_SILENT, NULL);
            R.policy[0].other = v;
            feed(t[i].q);
            CHECK(R.nactions == 1, "one request");
            if (v == 0)
                CHECK(R.actions[0].decision == DEC_SILENT && R.actions[0].reply_len == 0, "silent");
            else
                CHECK(R.actions[0].decision == DEC_ANSWERED &&
                          strcmp(R.actions[0].reply, v == 1 ? t[i].a : t[i].b) == 0,
                      "reply to %s", t[i].q + 1);
        }

    /* numbered CPR answers, duplicates, held CPR */
    setup(25, 80, CPR_FIXED, DA1_SILENT, NULL);
    R.policy[0].cpr_row = 3;
    R.policy[0].cpr_col = 4;
    R.policy[0].cpr_step = 2;
    R.policy[0].twice = 1;
    feed("\x1b[6n\x1b[6n");
    CHECK(strcmp(R.actions[0].reply, "\x1b[3;4R") == 0 && strcmp(R.actions[1].reply, "\x1b[5;4R") == 0,
          "numbered CPR");
    CHECK(R.actions[0].twice && R.actions[1].twice, "twice");
    setup(25, 80, CPR_HOLD, DA1_HOLD, "\x1b[?61;4c");
    R.policy[0].cpr_row = 9;
    R.policy[0].cpr_col = 9;
    feed("\x1b[c\x1b[6n");
    CHECK(R.nactions == 2 && R.actions[0].decision == DEC_HELD && R.actions[1].decision == DEC_HELD, "both held");
    responder_release_held(&R);
    CHECK(R.nactions == 4 && strcmp(R.actions[2].reply, "\x1b[?61;4c") == 0 &&
              strcmp(R.actions[3].reply, "\x1b[9;9R") == 0 && R.actions[3].nth == 0,
          "both released");
}

int main(void)
{
    test_base64_roundtrip();
    test_json_str();
    test_cpr_basic();
    test_split_anywhere();
    test_negative_and_recovery();
    test_requests();
    test_cursor_model();
    test_invalidation();
    test_policies();
    test_replies();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
