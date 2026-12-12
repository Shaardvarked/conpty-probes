/* ring: the shared-memory record ring a host creates and its child writes to.
 *
 * The host creates the mapping (page-file backed, so it starts zeroed), fills the header, and
 * leaves every slot's sequence word at 0, which is never a valid sequence. A producer:
 *   1. reserves: idx = InterlockedIncrement64(&reserve); valid sequences start at 1;
 *      if idx > capacity, it sets overflow, counts a dropped record and stops (no overwrite);
 *   2. writes the payload of slot idx-1 (ticks, producer, per-producer sequence, kind, data);
 *   3. publishes: InterlockedExchange64(&slot.seq, idx), a full barrier, last.
 * The host reads slot i (sequence i+1) with an interlocked load, copies the payload, and loads
 * the sequence again; a match is a record, 0 below the reservation index is a hole (a producer
 * that died after reserving and before publishing), anything else is corruption.
 */
#ifndef CONPROBE_RING_H
#define CONPROBE_RING_H

#include <windows.h>

#define RING_MAGIC 0x524e4f43L /* "CONR" */
#define RING_VERSION 1
#define RING_DATA 224
#define RING_CAPACITY 8192

enum ring_kind { RK_TEXT = 1 };

typedef struct {
    volatile LONG64 seq;
    LONG64 ticks;
    LONG producer;
    LONG pseq;
    LONG kind;
    LONG len;
    char data[RING_DATA];
} ring_slot;

typedef struct {
    LONG magic;
    LONG version;
    LONG capacity;
    LONG slot_size;
    volatile LONG64 reserve;
    volatile LONG overflow;
    LONG pad;
    volatile LONG64 dropped;
    LONG64 qpf;
    ring_slot slots[RING_CAPACITY];
} ring_header;

#endif
