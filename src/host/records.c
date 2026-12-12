/* records: schema 2 JSON lines. Every record carries schema, rec (its type), row, probe, arm and n.
 * Byte data is base64 with an explicit length, plus a lossy display string. */
#include "common.h"

static FILE *out;
static sbuf line;
static char ctx_row[64] = "-", ctx_probe[32] = "-", ctx_arm[96] = "-";
static int any_failed;
static long long rec_n; /* 1, 2, ... per output file: gaps and duplicates are detectable */
static CRITICAL_SECTION rlock;
static int rlock_init;

void rec_set_output(FILE *f)
{
    out = f;
    rec_n = 0;
    if (!rlock_init) {
        InitializeCriticalSection(&rlock);
        rlock_init = 1;
    }
}

void rec_set_context(const char *row, const char *probe, const char *arm)
{
    snprintf(ctx_row, sizeof ctx_row, "%s", row ? row : "-");
    snprintf(ctx_probe, sizeof ctx_probe, "%s", probe ? probe : "-");
    snprintf(ctx_arm, sizeof ctx_arm, "%s", arm ? arm : "-");
}

static void header_key(const char *k)
{
    sb_puts(&line, ",");
    sb_json_str(&line, k, strlen(k));
    sb_puts(&line, ":");
}

/* A field named like a header key would make the line invalid for strict readers: such a record
 * marks the file incomplete (records_complete false in arm-end). */
static void key(const char *k)
{
    static const char *reserved[] = {"schema", "rec", "row", "probe", "arm", "n"};
    size_t i;
    for (i = 0; i < sizeof reserved / sizeof *reserved; i++)
        if (strcmp(k, reserved[i]) == 0)
            any_failed = 1;
    header_key(k);
}

void rec_begin(const char *type)
{
    if (rlock_init)
        EnterCriticalSection(&rlock);
    sb_init(&line);
    sb_puts(&line, "{\"schema\":2,\"rec\":");
    sb_json_str(&line, type, strlen(type));
    header_key("row");
    sb_json_str(&line, ctx_row, strlen(ctx_row));
    header_key("probe");
    sb_json_str(&line, ctx_probe, strlen(ctx_probe));
    header_key("arm");
    sb_json_str(&line, ctx_arm, strlen(ctx_arm));
    header_key("n");
    sb_printf(&line, "%lld", ++rec_n);
}

void rec_str(const char *k, const char *v)
{
    key(k);
    if (v)
        sb_json_str(&line, v, strlen(v));
    else
        sb_puts(&line, "null");
}

void rec_wstr(const char *k, const WCHAR *v)
{
    char u[MAX_PATH * 3];
    if (!v || !WideCharToMultiByte(CP_UTF8, 0, v, -1, u, sizeof u, NULL, NULL))
        u[0] = 0;
    rec_str(k, u);
}

void rec_int(const char *k, long long v)
{
    key(k);
    sb_printf(&line, "%lld", v);
}

void rec_hex(const char *k, unsigned long long v)
{
    key(k);
    sb_printf(&line, "\"0x%08llx\"", v);
}

void rec_bool(const char *k, int v)
{
    key(k);
    sb_puts(&line, v ? "true" : "false");
}

void rec_null(const char *k)
{
    key(k);
    sb_puts(&line, "null");
}

void rec_bytes(const char *k, const unsigned char *s, size_t n)
{
    char kk[64];

    snprintf(kk, sizeof kk, "%s_b64", k);
    key(kk);
    sb_puts(&line, "\"");
    sb_base64(&line, s, n);
    sb_puts(&line, "\"");
    snprintf(kk, sizeof kk, "%s_len", k);
    rec_int(kk, (long long)n);
    snprintf(kk, sizeof kk, "%s_disp", k);
    key(kk);
    sb_json_display(&line, s, n, 4096);
}

void rec_raw(const char *k, const char *json)
{
    key(k);
    sb_puts(&line, json);
}

void rec_end(void)
{
    sb_puts(&line, "}\n");
    if (line.failed) {
        any_failed = 1;
    } else if (out) {
        if (fwrite(line.p, 1, line.len, out) != line.len)
            any_failed = 1;
        fflush(out);
    }
    sb_free(&line);
    if (rlock_init)
        LeaveCriticalSection(&rlock);
}

int rec_failed(void) { return any_failed; }
