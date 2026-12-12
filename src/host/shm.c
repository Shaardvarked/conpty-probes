/* shm: the host side of the record ring (see src/common/ring.h). */
#include "common.h"

#include <stdarg.h>

int ring_create(ring_host *rh)
{
    WCHAR w[160];

    memset(rh, 0, sizeof *rh);
    unique_name(rh->name, sizeof rh->name, "ring");
    MultiByteToWideChar(CP_UTF8, 0, rh->name, -1, w, 160);
    rh->map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(ring_header), w);
    if (!rh->map)
        return 0;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(rh->map);
        rh->map = NULL;
        return 0;
    }
    rh->r = (ring_header *)MapViewOfFile(rh->map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(ring_header));
    if (!rh->r) {
        CloseHandle(rh->map);
        rh->map = NULL;
        return 0;
    }
    /* the mapping is zeroed: every sequence word is already 0, never valid */
    rh->r->capacity = RING_CAPACITY;
    rh->r->slot_size = (LONG)sizeof(ring_slot);
    rh->r->qpf = g_qpf.QuadPart;
    rh->r->version = RING_VERSION;
    InterlockedExchange(&rh->r->magic, RING_MAGIC); /* last, with a barrier */
    return 1;
}

/* Copies slot i (0-based) if published; returns 1 for a record, 0 for a hole or unpublished,
 * -1 for a torn read. */
static int read_slot(ring_host *rh, LONG64 i, ring_slot *out)
{
    ring_slot *s = &rh->r->slots[i];
    LONG64 seq = InterlockedCompareExchange64(&s->seq, 0, 0);

    if (seq != i + 1)
        return seq == 0 ? 0 : -1;
    memcpy(out, s, sizeof *out);
    MemoryBarrier();
    return InterlockedCompareExchange64(&s->seq, 0, 0) == seq ? 1 : -1;
}

LONG64 ring_wait(ring_host *rh, const char *prefix, LONG64 from, DWORD timeout_ms)
{
    LONG64 end = ticks() + (LONG64)timeout_ms * g_qpf.QuadPart / 1000, i;
    size_t k = strlen(prefix);
    ring_slot s;

    if (!rh->r)
        return 0;
    for (;;) {
        LONG64 top = InterlockedCompareExchange64(&rh->r->reserve, 0, 0);
        if (top > rh->r->capacity)
            top = rh->r->capacity;
        for (i = from > 1 ? from - 1 : 0; i < top; i++)
            if (read_slot(rh, i, &s) == 1 && (size_t)s.len >= k && memcmp(s.data, prefix, k) == 0)
                return i + 1;
        if (ticks() >= end)
            return 0;
        Sleep(2);
    }
}

LONG64 ring_find_last(ring_host *rh, const char *prefix, char *out, size_t n)
{
    LONG64 top, i, found = 0;
    size_t k = strlen(prefix);
    ring_slot s;

    if (!rh->r)
        return 0;
    top = InterlockedCompareExchange64(&rh->r->reserve, 0, 0);
    if (top > rh->r->capacity)
        top = rh->r->capacity;
    for (i = 0; i < top; i++)
        if (read_slot(rh, i, &s) == 1 && (size_t)s.len >= k && memcmp(s.data, prefix, k) == 0) {
            found = i + 1;
            if (out && n) {
                size_t m = (size_t)s.len < n - 1 ? (size_t)s.len : n - 1;
                memcpy(out, s.data, m);
                out[m] = 0;
            }
        }
    return found;
}

void ring_export(ring_host *rh)
{
    LONG64 top, i;
    long long holes = 0, torn = 0, records = 0;
    ring_slot s;

    if (!rh->r) {
        rec_begin("ring");
        rec_bool("created", 0);
        rec_end();
        return;
    }
    top = InterlockedCompareExchange64(&rh->r->reserve, 0, 0);
    for (i = 0; i < top && i < rh->r->capacity; i++) {
        int got = read_slot(rh, i, &s);
        if (got == 1) {
            records++;
            rec_begin("child");
            rec_int("seq", i + 1);
            rec_int("t", s.ticks);
            rec_int("producer", s.producer);
            rec_int("pseq", s.pseq);
            {
                char text[RING_DATA + 1];
                int len = s.len < 0 ? 0 : s.len >= RING_DATA ? RING_DATA - 1 : s.len;
                memcpy(text, s.data, (size_t)len);
                text[len] = 0;
                rec_str("e", text);
            }
            rec_end();
        } else {
            if (got == 0)
                holes++;
            else
                torn++;
            rec_begin("child-hole");
            rec_int("seq", i + 1);
            rec_bool("torn", got < 0);
            rec_end();
        }
    }
    rec_begin("ring");
    rec_bool("created", 1);
    rec_int("reserved", top);
    rec_int("records", records);
    rec_int("holes", holes);
    rec_int("torn", torn);
    rec_bool("overflow", rh->r->overflow != 0);
    rec_int("dropped", rh->r->dropped);
    rec_end();
}

void ring_destroy(ring_host *rh)
{
    WCHAR w[160];
    HANDLE again;

    if (rh->r)
        UnmapViewOfFile(rh->r);
    if (rh->map)
        CloseHandle(rh->map);
    rh->r = NULL;
    rh->map = NULL;
    if (rh->name[0]) {
        MultiByteToWideChar(CP_UTF8, 0, rh->name, -1, w, 160);
        again = OpenFileMappingW(FILE_MAP_READ, FALSE, w);
        rec_begin("cleanup-ring");
        rec_bool("reopenable_after_teardown", again != NULL);
        rec_end();
        if (again)
            CloseHandle(again);
    }
}

int ring_attach_writer(ring_host *rh, const char *name)
{
    WCHAR w[160];

    memset(rh, 0, sizeof *rh);
    snprintf(rh->name, sizeof rh->name, "%s", name); /* children started from here are given this name */
    MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 160);
    rh->map = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, w);
    if (!rh->map)
        return 0;
    rh->r = (ring_header *)MapViewOfFile(rh->map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(ring_header));
    if (!rh->r || rh->r->magic != RING_MAGIC) {
        if (rh->r)
            UnmapViewOfFile(rh->r);
        CloseHandle(rh->map);
        memset(rh, 0, sizeof *rh);
        return 0;
    }
    return 1;
}

/* The producer protocol of ring.h, for host-side helper processes. */
void ring_emit(ring_host *rh, int producer, const char *fmt, ...)
{
    static volatile LONG pseq;
    LONG64 idx;
    ring_slot *slot;
    LARGE_INTEGER t;
    va_list ap;
    int n;

    QueryPerformanceCounter(&t);
    if (!rh->r)
        return;
    idx = InterlockedIncrement64(&rh->r->reserve);
    if (idx > rh->r->capacity) {
        InterlockedExchange(&rh->r->overflow, 1);
        InterlockedIncrement64(&rh->r->dropped);
        return;
    }
    slot = &rh->r->slots[idx - 1];
    slot->ticks = t.QuadPart;
    slot->producer = producer;
    slot->pseq = InterlockedIncrement(&pseq);
    slot->kind = RK_TEXT;
    va_start(ap, fmt);
    n = vsnprintf(slot->data, RING_DATA, fmt, ap);
    va_end(ap);
    slot->len = n < 0 ? 0 : n < RING_DATA ? n : RING_DATA - 1;
    InterlockedExchange64(&slot->seq, idx);
}
