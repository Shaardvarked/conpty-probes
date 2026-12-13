/* responder: plays the terminal's part for requests the pseudoconsole host writes to its output.
 *
 * An incremental VT parser runs over the host's output bytes, split anywhere. It recognises
 * requests (CPR, DA1/DA2/DA3, DSR 5, DECRQM, XTVERSION, OSC 10/11/12 queries, kitty keyboard
 * query, DECRQSS, XTGETTCAP, DECXCPR, window reports CSI 14/16/18/19 t, DECRQPSR, OSC 4 queries,
 * DSR ?996) and decides, by policy, whether and how to answer each one.
 *
 * Policies are set separately for the start-up phase and the application phase; the caller
 * moves the responder to the application phase at its negotiation checkpoint.
 *
 * CPR answers come from a fixed position or from a cursor model. The model covers a deliberately
 * small grammar (printable ASCII, CR, LF, BS, HT, CUP/HVP, CUU/CUD/CUF/CUB, CNL/CPL, CHA/HPA,
 * VPA, DECSC/DECRC, IL/DL) and becomes invalid, for good, on anything that could move the cursor
 * in a way it does not follow: the alternate screen, scroll margins, origin mode, delayed
 * autowrap (printing into the last column), characters outside ASCII, tab-stop changes, and any
 * unrecognised CSI final. When the model is invalid, CPR is answered by the declared fallback.
 *
 * No Windows dependency, so it is unit-tested anywhere (tests/test_responder.c).
 */
#ifndef CONPROBE_RESPONDER_H
#define CONPROBE_RESPONDER_H

#include <stddef.h>

enum req_kind {
    REQ_CPR = 1,  /* CSI 6 n */
    REQ_DA1,      /* CSI c, CSI 0 c */
    REQ_DA2,      /* CSI > c */
    REQ_DA3,      /* CSI = c */
    REQ_DSR,      /* CSI 5 n */
    REQ_DECRQM,   /* CSI ? Ps $ p, CSI Ps $ p */
    REQ_XTVERSION, /* CSI > q, CSI > 0 q */
    REQ_KITTY,    /* CSI ? u */
    REQ_OSC_COLOR, /* OSC 10/11/12 ; ? */
    REQ_DECRQSS,  /* DCS $ q ... ST */
    REQ_XTGETTCAP, /* DCS + q ... ST */
    REQ_DECXCPR,  /* CSI ? 6 n */
    REQ_WINOPS,   /* CSI 14 t, CSI 16 t, CSI 18 t, CSI 19 t */
    REQ_DECRQPSR, /* CSI 1 $ w, CSI 2 $ w */
    REQ_OSC_PALETTE, /* OSC 4 ; Pc ; ? */
    REQ_DSR_PRIVATE /* CSI ? 996 n */
};
#define REQ_KINDS 24 /* above the largest enum req_kind */

enum cpr_policy { CPR_SILENT = 0, CPR_FIXED, CPR_TRACKED, CPR_HOLD };
enum da1_policy { DA1_SILENT = 0, DA1_ANSWER, DA1_HOLD };

typedef struct {
    int cpr;              /* enum cpr_policy */
    int cpr_row, cpr_col; /* CPR_FIXED: the position answered (1-based) */
    int cpr_fallback;     /* CPR_TRACKED with an invalid model: CPR_SILENT or CPR_FIXED (cpr_row/col) */
    int cpr_step;         /* CPR_FIXED: the nth answer's row is cpr_row + (nth - 1) * cpr_step */
    int da1;              /* enum da1_policy; DA1_HOLD answers when responder_release_held is called */
    char da1_reply[48];   /* e.g. "\x1b[?61;4c" */
    int other;            /* the other requests: 0 silent, 1 reply A, 2 reply B (see other_reply) */
    int twice;            /* every answer is sent twice */
} phase_policy;

enum decision { DEC_SILENT = 0, DEC_ANSWERED, DEC_HELD, DEC_FALLBACK, DEC_FALLBACK_SILENT };

typedef struct {
    int kind;                /* enum req_kind */
    unsigned long long offset; /* stream offset of the request's final byte */
    int phase;               /* 0 start-up, 1 application */
    int decision;            /* enum decision */
    int model_valid;         /* for CPR: whether the cursor model was valid */
    int row, col;            /* for CPR: the position answered (1-based), when answered */
    int nth;                 /* 1 for the first request of this kind, 2 for the second, ... */
    char reply[64];
    int reply_len;
    int twice; /* send the reply twice */
} resp_action;

#define RESP_MAX_ACTIONS 64

struct responder_s {
    /* configuration */
    phase_policy policy[2];
    int c1; /* treat 8-bit C1 controls (0x80-0x9f) as controls; off for UTF-8 streams */

    /* parser */
    int state;
    unsigned long long offset;
    int params[16];
    int nparams;
    int param_started;
    char priv;   /* '?', '>', '=', '<' or 0 */
    char inter;  /* first intermediate byte or 0 */
    int ninter;
    char str[64]; /* the start of an OSC or DCS string */
    int nstr;
    int str_kind; /* 1 OSC, 2 DCS, 3 SOS/PM/APC */
    char dcs_inter;
    char dcs_final;

    /* cursor model */
    int rows, cols;
    int x, y; /* 0-based */
    int sx, sy, saved;
    int valid;
    char invalid_reason[48];

    /* requests */
    int phase;
    int count[REQ_KINDS];
    int held_da1; /* number of DA1 requests held */
    int held_cpr; /* number of CPR requests held (CPR_HOLD; answered at the fixed position) */

    /* actions produced by the last feed (drained by the caller) */
    resp_action actions[RESP_MAX_ACTIONS];
    int nactions;
    int dropped_actions;
    unsigned long long unknown_sequences;
};

typedef struct responder_s responder;

void responder_init(struct responder_s *r, int rows, int cols);
/* Feeds output bytes. New actions are appended to r->actions (r->nactions); the caller drains
 * them and resets nactions to 0. */
void responder_feed(struct responder_s *r, const unsigned char *s, size_t n);
void responder_resize(struct responder_s *r, int rows, int cols);
void responder_set_phase(struct responder_s *r, int phase);
/* Answers DA1 and CPR requests held under DA1_HOLD and CPR_HOLD, as actions. */
void responder_release_held(struct responder_s *r);
const char *req_name(int kind);
const char *decision_name(int decision);

#endif
