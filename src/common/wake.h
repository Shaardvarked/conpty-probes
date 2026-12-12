/* wake: the shared table through which conchild's wake mode reports each read to the host.
 *
 * The host creates the mapping (zeroed) and passes its name. Before each read the child stores
 * the read's number in armed_r with its time and sets the "armed" event; after the read returns
 * it fills reads[r % WAKE_SLOTS] completely, then publishes r in last_r (interlocked) and sets the
 * "done" event. The host consumes reads in order up to last_r; a gap of more than WAKE_SLOTS
 * unconsumed reads is an overrun, which the host records. */
#ifndef CONPROBE_WAKE_H
#define CONPROBE_WAKE_H

#include <windows.h>

#define WAKE_MAGIC 0x454b4157L /* "WAKE" */
#define WAKE_SLOTS 64
#define WAKE_DATA 48

typedef struct {
    LONG64 r;
    LONG64 t_armed, t_enter, t_return;
    LONG ok, err, n, len;
    unsigned char data[WAKE_DATA]; /* bytes; UTF-16 units; or per record: type, down, char lo, hi */
} wake_read;

typedef struct {
    LONG magic;
    LONG api;
    volatile LONG64 armed_r;
    volatile LONG64 t_armed;
    volatile LONG64 last_r;
    wake_read reads[WAKE_SLOTS];
} wake_ctl;

/* flood: the child's output writes, for the shutdown probe. k_begun and t_begun are stored before
 * each WriteFile, k_done, t_done, last_ok and last_err after it; a write is outstanding while
 * k_begun > k_done. */
#define FLOOD_MAGIC 0x444f4c46L /* "FLOD" */

typedef struct {
    LONG magic;
    volatile LONG last_ok, last_err;
    volatile LONG64 k_begun, t_begun, k_done, t_done;
} flood_ctl;

#endif
