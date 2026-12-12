/* fmt: a growable string buffer, JSON string escaping and base64, with no Windows dependency,
 * so the record format can be unit-tested anywhere. */
#ifndef CONPROBE_FMT_H
#define CONPROBE_FMT_H

#include <stddef.h>

typedef struct {
    char *p;
    size_t len, cap;
    int failed; /* an allocation failed; the content is incomplete */
} sbuf;

void sb_init(sbuf *b);
void sb_free(sbuf *b);
void sb_putn(sbuf *b, const char *s, size_t n);
void sb_puts(sbuf *b, const char *s);
void sb_printf(sbuf *b, const char *fmt, ...);

/* A JSON string literal (with quotes) for text that is valid UTF-8 or ASCII. Control characters and
 * bytes >= 0x80 that are not part of valid UTF-8 are written as \u00XX. */
void sb_json_str(sbuf *b, const char *s, size_t n);

/* A display-only rendering of arbitrary bytes: printable ASCII as is, everything else as \u00XX
 * escapes inside a JSON string. Lossy by design (not decodable); base64 is the authority. */
void sb_json_display(sbuf *b, const unsigned char *s, size_t n, size_t max);

/* Base64 (RFC 4648, with padding) of arbitrary bytes, without quotes. */
void sb_base64(sbuf *b, const unsigned char *s, size_t n);

/* Decodes base64; returns the number of bytes written to out (at most cap), or -1 on bad input. */
long base64_decode(const char *s, size_t n, unsigned char *out, size_t cap);

#endif
