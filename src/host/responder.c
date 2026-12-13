#include "responder.h"

#include <stdio.h>
#include <string.h>

enum {
    S_GROUND = 0,
    S_ESC,
    S_ESC_INTER,
    S_CSI,
    S_CSI_IGNORE,
    S_DCS_HEAD,
    S_STR,
    S_STR_ESC
};

const char *req_name(int kind)
{
    switch (kind) {
    case REQ_CPR: return "cpr";
    case REQ_DA1: return "da1";
    case REQ_DA2: return "da2";
    case REQ_DA3: return "da3";
    case REQ_DSR: return "dsr";
    case REQ_DECRQM: return "decrqm";
    case REQ_XTVERSION: return "xtversion";
    case REQ_KITTY: return "kitty";
    case REQ_OSC_COLOR: return "osc-color";
    case REQ_DECRQSS: return "decrqss";
    case REQ_XTGETTCAP: return "xtgettcap";
    case REQ_DECXCPR: return "decxcpr";
    case REQ_WINOPS: return "winops";
    case REQ_DECRQPSR: return "decrqpsr";
    case REQ_OSC_PALETTE: return "osc-palette";
    case REQ_DSR_PRIVATE: return "dsr-private";
    }
    return "unknown";
}

const char *decision_name(int d)
{
    switch (d) {
    case DEC_SILENT: return "silent";
    case DEC_ANSWERED: return "answered";
    case DEC_HELD: return "held";
    case DEC_FALLBACK: return "fallback";
    case DEC_FALLBACK_SILENT: return "fallback-silent";
    }
    return "unknown";
}

void responder_init(struct responder_s *r, int rows, int cols)
{
    memset(r, 0, sizeof *r);
    r->rows = rows > 0 ? rows : 1;
    r->cols = cols > 0 ? cols : 1;
    r->valid = 1;
}

static void invalidate(struct responder_s *r, const char *why)
{
    if (!r->valid)
        return;
    r->valid = 0;
    snprintf(r->invalid_reason, sizeof r->invalid_reason, "%s", why);
}

void responder_resize(struct responder_s *r, int rows, int cols)
{
    if (rows > 0)
        r->rows = rows;
    if (cols > 0)
        r->cols = cols;
    if (r->x > r->cols - 1)
        r->x = r->cols - 1;
    if (r->y > r->rows - 1)
        r->y = r->rows - 1;
}

void responder_set_phase(struct responder_s *r, int phase) { r->phase = phase ? 1 : 0; }

static resp_action *new_action(struct responder_s *r, int kind)
{
    resp_action *a;

    if (r->nactions >= RESP_MAX_ACTIONS) {
        r->dropped_actions++;
        return NULL;
    }
    a = &r->actions[r->nactions++];
    memset(a, 0, sizeof *a);
    a->kind = kind;
    a->offset = r->offset;
    a->phase = r->phase;
    a->model_valid = r->valid;
    if (kind >= 0 && kind < REQ_KINDS)
        a->nth = ++r->count[kind];
    return a;
}

static void set_reply(resp_action *a, const char *s)
{
    size_t n = strlen(s);
    if (n >= sizeof a->reply)
        n = sizeof a->reply - 1;
    memcpy(a->reply, s, n);
    a->reply[n] = 0;
    a->reply_len = (int)n;
}

static void cpr_reply(resp_action *a, int row, int col)
{
    char s[32];
    snprintf(s, sizeof s, "\x1b[%d;%dR", row, col);
    a->row = row;
    a->col = col;
    set_reply(a, s);
}

static int eq_nocase(const char *a, const char *b) /* folds A-Z only */
{
    for (; *a && *b; a++, b++) {
        unsigned char x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z')
            x += 32;
        if (y >= 'A' && y <= 'Z')
            y += 32;
        if (x != y)
            return 0;
    }
    return *a == *b;
}

static int all_digits(const char *s, int n)
{
    int i;
    for (i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return 0;
    return n > 0;
}

/* Two distinct valid replies, A (v 1) and B (v 2), for the requests other than CPR and DA1. Called
 * while the request's parameters (CSI) or string (OSC, DCS) are still in the parser. DECRQSS and
 * XTGETTCAP replies answer the setting or capability asked for (SGR, DECSTBM, DECSCUSR, DECSCA, DECSLRM;
 * TN, Co, RGB). Neither reply
 * equals a host's own local answer (the inbox conhost answers DA2 >0;10;1c and DECRQSS 0m). */
static void other_reply(struct responder_s *r, resp_action *a, int kind, int v)
{
    char s[64];
    int ps = 0, i;

    s[0] = 0;
    switch (kind) {
    case REQ_DA2:
        snprintf(s, sizeof s, "%s", v == 1 ? "\x1b[>1;95;0c" : "\x1b[>41;380;0c");
        break;
    case REQ_DA3:
        snprintf(s, sizeof s, "%s", v == 1 ? "\x1bP!|00000000\x1b\\" : "\x1bP!|7E565445\x1b\\");
        break;
    case REQ_DSR:
        snprintf(s, sizeof s, "%s", v == 1 ? "\x1b[0n" : "\x1b[3n");
        break;
    case REQ_DECRQM:
        snprintf(s, sizeof s, "\x1b[%s%d;%d$y", r->priv == '?' ? "?" : "", r->nparams ? r->params[0] : 0, v == 1 ? 1 : 2);
        break;
    case REQ_XTVERSION:
        snprintf(s, sizeof s, "%s", v == 1 ? "\x1bP>|probe-a(1)\x1b\\" : "\x1bP>|probe-b(2)\x1b\\");
        break;
    case REQ_KITTY:
        snprintf(s, sizeof s, "%s", v == 1 ? "\x1b[?0u" : "\x1b[?1u");
        break;
    case REQ_OSC_COLOR:
        for (i = 0; i < r->nstr && r->str[i] >= '0' && r->str[i] <= '9'; i++)
            ps = ps * 10 + (r->str[i] - '0');
        snprintf(s, sizeof s, "\x1b]%d;rgb:%s\x1b\\", ps, v == 1 ? "ffff/ffff/ffff" : "1234/5678/9abc");
        break;
    case REQ_DECRQSS: /* by the setting asked for */
        if (strcmp(r->str, "r") == 0)
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1bP1$r1;24r\x1b\\" : "\x1bP1$r2;20r\x1b\\");
        else if (strcmp(r->str, " q") == 0)
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1bP1$r2 q\x1b\\" : "\x1bP1$r4 q\x1b\\");
        else if (strcmp(r->str, "\"q") == 0)
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1bP1$r2\"q\x1b\\" : "\x1bP1$r1\"q\x1b\\");
        else if (strcmp(r->str, "s") == 0)
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1bP1$r1;79s\x1b\\" : "\x1bP1$r2;70s\x1b\\");
        else
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1bP1$r0;4m\x1b\\" : "\x1bP1$r0;1m\x1b\\");
        break;
    case REQ_XTGETTCAP: /* by the capability asked for (hex) */
        if (eq_nocase(r->str, "436f"))
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1bP1+r436f=323536\x1b\\" : "\x1bP1+r436f=3838\x1b\\");
        else if (eq_nocase(r->str, "524742"))
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1bP1+r524742=38\x1b\\" : "\x1bP1+r524742=382f382f38\x1b\\");
        else
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1bP1+r544e=70726f62652d61\x1b\\" : "\x1bP1+r544e=70726f62652d62\x1b\\");
        break;
    case REQ_DECXCPR:
        snprintf(s, sizeof s, "%s", v == 1 ? "\x1b[?17;33;1R" : "\x1b[?19;37;1R");
        break;
    case REQ_WINOPS:
        ps = r->nparams ? r->params[0] : 0;
        if (ps == 14)
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1b[4;600;960t" : "\x1b[4;700;1120t");
        else if (ps == 16)
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1b[6;18;9t" : "\x1b[6;24;12t");
        else if (ps == 18)
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1b[8;31;101t" : "\x1b[8;33;103t");
        else
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1b[9;61;201t" : "\x1b[9;63;203t");
        break;
    case REQ_DECRQPSR:
        if (r->nparams && r->params[0] == 2)
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1bP2$u9/17/25\x1b\\" : "\x1bP2$u5/13\x1b\\");
        else
            snprintf(s, sizeof s, "%s", v == 1 ? "\x1bP1$u7;9;1;@;@;@;0;2;@;BBBB\x1b\\"
                                               : "\x1bP1$u8;10;1;@;@;@;0;2;@;BBBB\x1b\\");
        break;
    case REQ_OSC_PALETTE: /* OSC 4 ; Pc ; ? : the index is between the first two semicolons */
        for (i = 0; i < r->nstr && r->str[i] != ';'; i++)
            ;
        for (i++; i < r->nstr && r->str[i] >= '0' && r->str[i] <= '9'; i++)
            ps = ps * 10 + (r->str[i] - '0');
        snprintf(s, sizeof s, "\x1b]4;%d;rgb:%s\x1b\\", ps, v == 1 ? "ffff/0000/0000" : "1234/5678/9abc");
        break;
    case REQ_DSR_PRIVATE:
        snprintf(s, sizeof s, "%s", v == 1 ? "\x1b[?997;1n" : "\x1b[?997;2n");
        break;
    default:
        return;
    }
    a->decision = DEC_ANSWERED;
    set_reply(a, s);
}

static void request(struct responder_s *r, int kind)
{
    const phase_policy *p = &r->policy[r->phase];
    resp_action *a = new_action(r, kind);

    if (!a)
        return;
    a->twice = p->twice;
    if (kind == REQ_CPR) {
        if (p->cpr == CPR_FIXED) {
            a->decision = DEC_ANSWERED;
            cpr_reply(a, p->cpr_row + (a->nth - 1) * p->cpr_step, p->cpr_col);
        } else if (p->cpr == CPR_TRACKED) {
            if (r->valid) {
                a->decision = DEC_ANSWERED;
                cpr_reply(a, r->y + 1, r->x + 1);
            } else if (p->cpr_fallback == CPR_FIXED) {
                a->decision = DEC_FALLBACK;
                cpr_reply(a, p->cpr_row, p->cpr_col);
            } else {
                a->decision = DEC_FALLBACK_SILENT;
            }
        } else if (p->cpr == CPR_HOLD) {
            a->decision = DEC_HELD;
            r->held_cpr++;
        } else {
            a->decision = DEC_SILENT;
        }
    } else if (kind == REQ_DA1) {
        if (p->da1 == DA1_ANSWER) {
            a->decision = DEC_ANSWERED;
            set_reply(a, p->da1_reply);
        } else if (p->da1 == DA1_HOLD) {
            a->decision = DEC_HELD;
            r->held_da1++;
        } else {
            a->decision = DEC_SILENT;
        }
    } else if (p->other) {
        other_reply(r, a, kind, p->other);
    } else {
        a->decision = DEC_SILENT;
    }
}

void responder_release_held(struct responder_s *r)
{
    while (r->held_da1 > 0) {
        resp_action *a = new_action(r, REQ_DA1);
        r->held_da1--;
        if (!a)
            continue;
        a->decision = DEC_ANSWERED;
        a->nth = 0; /* a release, not a new request */
        r->count[REQ_DA1]--;
        a->twice = r->policy[0].twice;
        set_reply(a, r->policy[0].da1_reply);
    }
    while (r->held_cpr > 0) {
        resp_action *a = new_action(r, REQ_CPR);
        r->held_cpr--;
        if (!a)
            continue;
        a->decision = DEC_ANSWERED;
        a->nth = 0;
        r->count[REQ_CPR]--;
        a->twice = r->policy[0].twice;
        cpr_reply(a, r->policy[0].cpr_row, r->policy[0].cpr_col);
    }
}

/* ---------- cursor model ---------- */

static void line_feed(struct responder_s *r)
{
    if (r->y < r->rows - 1)
        r->y++;
}

static void print_char(struct responder_s *r)
{
    if (!r->valid)
        return;
    if (r->x >= r->cols - 1) {
        invalidate(r, "delayed autowrap");
        return;
    }
    r->x++;
}

static void execute_c0(struct responder_s *r, unsigned char c)
{
    switch (c) {
    case '\r': r->x = 0; break;
    case '\n': case 0x0b: case 0x0c: line_feed(r); break;
    case 0x08: if (r->x > 0) r->x--; break;
    case '\t': {
        int nx = (r->x / 8 + 1) * 8;
        r->x = nx < r->cols - 1 ? nx : r->cols - 1;
        break;
    }
    default: break; /* BEL and the rest do not move the cursor */
    }
}

static int param(struct responder_s *r, int i, int dflt)
{
    if (i >= r->nparams || r->params[i] <= 0)
        return dflt;
    return r->params[i];
}

static void clamp(struct responder_s *r)
{
    if (r->x < 0) r->x = 0;
    if (r->y < 0) r->y = 0;
    if (r->x > r->cols - 1) r->x = r->cols - 1;
    if (r->y > r->rows - 1) r->y = r->rows - 1;
}

static void save_cursor(struct responder_s *r)
{
    r->sx = r->x;
    r->sy = r->y;
    r->saved = 1;
}

static void restore_cursor(struct responder_s *r)
{
    if (r->saved) {
        r->x = r->sx;
        r->y = r->sy;
    } else {
        r->x = r->y = 0;
    }
}

static int has_param(struct responder_s *r, int v)
{
    int i;
    for (i = 0; i < r->nparams; i++)
        if (r->params[i] == v)
            return 1;
    return 0;
}

static void csi_dispatch(struct responder_s *r, unsigned char f)
{
    char pv = r->priv, in = r->inter;
    int n = param(r, 0, 1);

    /* requests */
    if (f == 'n' && !pv && !in) {
        int p0 = r->nparams ? r->params[0] : 0;
        if (p0 == 6)
            request(r, REQ_CPR);
        else if (p0 == 5)
            request(r, REQ_DSR);
        return;
    }
    if (f == 'n' && pv == '?' && !in) {
        int p0 = r->nparams ? r->params[0] : 0;
        if (p0 == 6)
            request(r, REQ_DECXCPR);
        else if (p0 == 996)
            request(r, REQ_DSR_PRIVATE);
        return;
    }
    if (f == 't' && !pv && !in && r->nparams == 1 &&
        (r->params[0] == 14 || r->params[0] == 16 || r->params[0] == 18 || r->params[0] == 19)) {
        request(r, REQ_WINOPS);
        return;
    }
    if (f == 'w' && !pv && in == '$' && r->ninter == 1 && r->nparams == 1 && (r->params[0] == 1 || r->params[0] == 2)) {
        request(r, REQ_DECRQPSR);
        return;
    }
    if (f == 'c' && !in) {
        if (!pv && (r->nparams == 0 || r->params[0] == 0))
            request(r, REQ_DA1);
        else if (pv == '>')
            request(r, REQ_DA2);
        else if (pv == '=')
            request(r, REQ_DA3);
        return;
    }
    if (f == 'p' && in == '$') {
        request(r, REQ_DECRQM);
        return;
    }
    if (f == 'q' && pv == '>' && !in) {
        request(r, REQ_XTVERSION);
        return;
    }
    if (f == 'u' && pv == '?' && !in) {
        request(r, REQ_KITTY);
        return;
    }
    if (f == 'q' && in == ' ')
        return; /* cursor style */

    /* modes */
    if ((f == 'h' || f == 'l') && !in) {
        if (pv == '?') {
            if (has_param(r, 1049) || has_param(r, 1047) || has_param(r, 47))
                invalidate(r, "alternate screen");
            else if (has_param(r, 6))
                invalidate(r, "origin mode");
            else if (has_param(r, 69))
                invalidate(r, "left/right margins");
            else if (has_param(r, 7) && f == 'l')
                invalidate(r, "autowrap off");
        }
        return;
    }

    if (pv || in) {
        /* private or intermediate forms that do not move the cursor in the grammar */
        if (f == 'm' || f == 'J' || f == 'K' || f == 'p' || f == 't' || f == 'x' || f == 'v' || f == 'z' || f == '{')
            return;
        invalidate(r, "unrecognised private CSI");
        r->unknown_sequences++;
        return;
    }

    switch (f) {
    case 'H': case 'f':
        r->y = param(r, 0, 1) - 1;
        r->x = param(r, 1, 1) - 1;
        clamp(r);
        break;
    case 'A': r->y -= n; clamp(r); break;
    case 'B': r->y += n; clamp(r); break;
    case 'C': r->x += n; clamp(r); break;
    case 'D': r->x -= n; clamp(r); break;
    case 'E': r->y += n; r->x = 0; clamp(r); break;
    case 'F': r->y -= n; r->x = 0; clamp(r); break;
    case 'G': case '`': r->x = n - 1; clamp(r); break;
    case 'a': r->x += n; clamp(r); break;
    case 'd': r->y = n - 1; clamp(r); break;
    case 'e': r->y += n; clamp(r); break;
    case 'L': case 'M': r->x = 0; break;
    case 's':
        if (r->nparams == 0)
            save_cursor(r);
        else
            invalidate(r, "left/right margins");
        break;
    case 'u': restore_cursor(r); break;
    case 'm': case 'J': case 'K': case 'X': case 'P': case '@': case 'S': case 'T': case 't': case 'i':
        break;
    case 'r': invalidate(r, "scroll margins"); break;
    case 'g': invalidate(r, "tab stops"); break;
    default:
        invalidate(r, "unrecognised CSI");
        r->unknown_sequences++;
        break;
    }
}

static void esc_dispatch(struct responder_s *r, unsigned char f)
{
    switch (f) {
    case '7': save_cursor(r); break;
    case '8': restore_cursor(r); break;
    case 'D': line_feed(r); break;
    case 'E': r->x = 0; line_feed(r); break;
    case 'M': if (r->y > 0) r->y--; break;
    case 'c':
        r->x = r->y = 0;
        r->saved = 0;
        r->valid = 1;
        r->invalid_reason[0] = 0;
        break;
    case 'H': invalidate(r, "tab stops"); break;
    default: break;
    }
}

static int atoi_n(const char *s, int n)
{
    int v = 0, i;
    for (i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        v = v * 10 + (s[i] - '0');
    }
    return n ? v : -1;
}

static void str_dispatch(struct responder_s *r)
{
    if (r->str_kind == 1) {
        /* OSC Ps ; Pt */
        const char *semi = memchr(r->str, ';', (size_t)r->nstr);
        if (semi) {
            int ps = atoi_n(r->str, (int)(semi - r->str));
            int ptlen = r->nstr - (int)(semi - r->str) - 1;
            if ((ps == 10 || ps == 11 || ps == 12) && ptlen == 1 && semi[1] == '?')
                request(r, REQ_OSC_COLOR);
            else if (ps == 4 && ptlen >= 3 && semi[ptlen] == '?' && semi[ptlen - 1] == ';' &&
                     all_digits(semi + 1, ptlen - 2))
                request(r, REQ_OSC_PALETTE);
        }
    } else if (r->str_kind == 2) {
        if (r->dcs_inter == '$' && r->dcs_final == 'q')
            request(r, REQ_DECRQSS);
        else if (r->dcs_inter == '+' && r->dcs_final == 'q')
            request(r, REQ_XTGETTCAP);
    }
}

static void start_csi(struct responder_s *r)
{
    r->state = S_CSI;
    r->nparams = 0;
    r->param_started = 0;
    r->priv = 0;
    r->inter = 0;
    r->ninter = 0;
    memset(r->params, 0, sizeof r->params);
}

static void start_str(struct responder_s *r, int kind)
{
    r->state = S_STR;
    r->str_kind = kind;
    r->nstr = 0;
    r->str[0] = 0; /* an empty string must not match the last one */
}

static void start_dcs(struct responder_s *r)
{
    r->state = S_DCS_HEAD;
    r->dcs_inter = 0;
    r->dcs_final = 0;
}

static void esc_byte(struct responder_s *r, unsigned char c)
{
    switch (c) {
    case '[': start_csi(r); return;
    case ']': start_str(r, 1); return;
    case 'P': start_dcs(r); return;
    case 'X': case '^': case '_': start_str(r, 3); return;
    }
    if (c >= 0x20 && c <= 0x2f) {
        r->state = S_ESC_INTER;
        return;
    }
    r->state = S_GROUND;
    if (c >= 0x30 && c <= 0x7e)
        esc_dispatch(r, c);
}

static void ground_byte(struct responder_s *r, unsigned char c)
{
    if (c < 0x20) {
        execute_c0(r, c);
    } else if (c < 0x7f) {
        print_char(r);
    } else if (c == 0x7f) {
        /* DEL: ignored */
    } else if (c >= 0xc2 && c <= 0xf4) {
        invalidate(r, "non-ASCII character");
    }
    /* continuation and other high bytes: nothing */
}

static int c1_byte(struct responder_s *r, unsigned char c)
{
    if (!r->c1 || c < 0x80 || c > 0x9f)
        return 0;
    switch (c) {
    case 0x9b: start_csi(r); break;
    case 0x9d: start_str(r, 1); break;
    case 0x90: start_dcs(r); break;
    case 0x98: case 0x9e: case 0x9f: start_str(r, 3); break;
    case 0x9c: if (r->state == S_STR) str_dispatch(r); r->state = S_GROUND; break;
    case 0x84: line_feed(r); r->state = S_GROUND; break;
    case 0x85: r->x = 0; line_feed(r); r->state = S_GROUND; break;
    case 0x8d: if (r->y > 0) r->y--; r->state = S_GROUND; break;
    default: r->state = S_GROUND; break;
    }
    return 1;
}

void responder_feed(struct responder_s *r, const unsigned char *s, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++, r->offset++) {
        unsigned char c = s[i];

        if (c == 0x18 || c == 0x1a) { /* CAN, SUB: abort any sequence */
            r->state = S_GROUND;
            continue;
        }
        if (c == 0x1b) {
            if (r->state == S_STR)
                r->state = S_STR_ESC;
            else if (r->state == S_STR_ESC)
                r->state = S_ESC; /* string abandoned; this ESC starts a sequence */
            else
                r->state = S_ESC;
            continue;
        }
        if (r->state != S_STR && r->state != S_STR_ESC && c1_byte(r, c))
            continue;

        switch (r->state) {
        case S_GROUND:
            ground_byte(r, c);
            break;
        case S_ESC:
            esc_byte(r, c);
            break;
        case S_ESC_INTER:
            if (c >= 0x30 && c <= 0x7e)
                r->state = S_GROUND;
            else if (c < 0x20)
                execute_c0(r, c);
            break;
        case S_CSI:
        case S_CSI_IGNORE:
            if (c < 0x20) {
                execute_c0(r, c);
            } else if (c >= 0x40 && c <= 0x7e) {
                if (r->state == S_CSI)
                    csi_dispatch(r, c);
                r->state = S_GROUND;
            } else if (r->state == S_CSI_IGNORE) {
                /* skip */
            } else if (c >= '0' && c <= '9') {
                if (r->ninter) {
                    r->state = S_CSI_IGNORE;
                } else {
                    if (!r->param_started) {
                        if (r->nparams < 16)
                            r->nparams++;
                        r->param_started = 1;
                    }
                    if (r->nparams <= 16) {
                        int *p = &r->params[r->nparams - 1];
                        if (*p < 100000)
                            *p = *p * 10 + (c - '0');
                    }
                }
            } else if (c == ';' || c == ':') {
                if (r->ninter) {
                    r->state = S_CSI_IGNORE;
                } else {
                    if (!r->param_started && r->nparams < 16)
                        r->nparams++; /* an empty parameter */
                    r->param_started = 0;
                }
            } else if (c >= 0x3c && c <= 0x3f) {
                if (r->nparams == 0 && !r->param_started && !r->priv && !r->ninter)
                    r->priv = (char)c;
                else
                    r->state = S_CSI_IGNORE;
            } else if (c >= 0x20 && c <= 0x2f) {
                if (!r->ninter)
                    r->inter = (char)c;
                r->ninter++;
            } else {
                r->state = S_CSI_IGNORE;
            }
            break;
        case S_DCS_HEAD:
            if (c >= 0x20 && c <= 0x2f) {
                if (!r->dcs_inter)
                    r->dcs_inter = (char)c;
            } else if (c >= 0x40 && c <= 0x7e) {
                r->dcs_final = (char)c;
                start_str(r, 2);
            }
            /* parameters and private markers: not needed */
            break;
        case S_STR:
            if (r->str_kind == 1 && c == 0x07) { /* BEL ends OSC */
                str_dispatch(r);
                r->state = S_GROUND;
            } else if (r->nstr < (int)sizeof r->str - 1) {
                r->str[r->nstr++] = (char)c;
                r->str[r->nstr] = 0;
            }
            break;
        case S_STR_ESC:
            if (c == '\\') {
                str_dispatch(r);
                r->state = S_GROUND;
            } else {
                /* the string ends without ST; the ESC starts a new sequence */
                r->state = S_ESC;
                esc_byte(r, c);
            }
            break;
        }
    }
}
