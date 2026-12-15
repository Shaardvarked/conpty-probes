/* Shared declarations for the conprobe host. */
#ifndef CONPROBE_COMMON_H
#define CONPROBE_COMMON_H

#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "../common/fmt.h"
#include "../common/ring.h"
#include "responder.h"

#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 0x00020016
#endif
#define FLAG_INHERIT_CURSOR 0x1
/* Creation flags that probe "flagged" adds to every pseudoconsole its inner probe creates (0 otherwise). */
extern DWORD g_extra_flags;

/* ---------- arguments and globals (main.c) ---------- */

const char *arg(const char *key, const char *dflt);
int arg_int(const char *key, int dflt);
extern LARGE_INTEGER g_qpf;
extern WCHAR g_self_exe[MAX_PATH], g_child_exe[MAX_PATH];
LONG64 ticks(void);
void unique_name(char *out, size_t n, const char *tag); /* arm-unique object name */

/* ---------- records (records.c) ---------- */

void rec_set_output(FILE *f);
void rec_set_context(const char *row, const char *probe, const char *arm);
void rec_begin(const char *type);
void rec_str(const char *k, const char *v);
void rec_wstr(const char *k, const WCHAR *v);
void rec_int(const char *k, long long v);
void rec_hex(const char *k, unsigned long long v);
void rec_bool(const char *k, int v);
void rec_null(const char *k);
void rec_bytes(const char *k, const unsigned char *s, size_t n); /* k_b64, k_len, k_disp */
void rec_raw(const char *k, const char *json);
void rec_end(void);
int rec_failed(void);

/* ---------- the pseudoconsole API (api.c) ---------- */

typedef void *PCON;
typedef HRESULT(WINAPI *create_fn)(COORD, HANDLE, HANDLE, DWORD, PCON *);
typedef void(WINAPI *close_fn)(PCON);
typedef HRESULT(WINAPI *release_fn)(PCON);
typedef HRESULT(WINAPI *resize_fn)(PCON, COORD);
typedef HRESULT(WINAPI *clear_fn)(PCON, BOOL);
typedef HRESULT(WINAPI *showhide_BOOL_fn)(PCON, BOOL);
typedef HRESULT(WINAPI *showhide_bool_fn)(PCON, bool);
typedef HRESULT(WINAPI *reparent_fn)(PCON, HWND);
typedef HRESULT(WINAPI *pack_fn)(HANDLE, HANDLE, HANDLE, PCON *);
typedef HRESULT(WINAPI *asuser_fn)(HANDLE, COORD, HANDLE, HANDLE, DWORD, PCON *);

enum { ABI_NONE = 0, ABI_BOOL, ABI_CBOOL, ABI_UNKNOWN };

typedef struct {
    int from_dll;
    WCHAR dll_path[MAX_PATH];
    HMODULE dll;
    DWORD load_err;
    create_fn create;
    close_fn close;
    release_fn release;
    resize_fn resize;
    clear_fn clear;
    void *showhide;
    int showhide_abi;
    reparent_fn reparent;
    pack_fn pack;
    asuser_fn asuser;
} api_t;

extern api_t g_api;
int api_load(void);
int api_has_showhide(void);
HRESULT api_showhide(PCON pc, int show);
const char *abi_name(int abi);
void file_version(const WCHAR *path, char *out, size_t n);
int file_sha256(const WCHAR *path, char *hex, size_t n);

/* ---------- processes (proc.c) ---------- */

enum { PS_UNOBSERVED = 0, PS_LIVE, PS_EXITED, PS_INACCESSIBLE, PS_WAIT_FAILED };

typedef struct {
    DWORD pid;
    HANDLE h;
    DWORD open_err;
    WCHAR image[MAX_PATH];
} proc_t;

const char *ps_name(int s);
int proc_open(proc_t *p, DWORD pid);
void proc_adopt(proc_t *p, HANDLE h, DWORD pid);
void proc_close(proc_t *p);
/* State now (timeout 0) or after waiting up to timeout_ms; *code is the exit code when exited. */
int proc_state(proc_t *p, DWORD timeout_ms, DWORD *code);
int host_children(DWORD parent, DWORD *pids, int max);
DWORD new_host(DWORD parent, const DWORD *old, int nold, DWORD timeout_ms);
void rec_proc(const char *prefix, proc_t *p, DWORD timeout_ms);

/* ---------- the shared-memory ring, host side (shm.c) ---------- */

typedef struct {
    HANDLE map;
    ring_header *r;
    char name[160];
} ring_host;

int ring_create(ring_host *rh);
/* Index (from 1) of the first published record at or after from whose text starts with prefix,
 * waiting up to timeout_ms; 0 if none. */
LONG64 ring_wait(ring_host *rh, const char *prefix, LONG64 from, DWORD timeout_ms);
LONG64 ring_find_last(ring_host *rh, const char *prefix, char *out, size_t n);
void ring_export(ring_host *rh);
void ring_destroy(ring_host *rh);
/* For a helper process (owner, attach helper): map an existing ring and write records to it. */
int ring_attach_writer(ring_host *rh, const char *name);
void ring_emit(ring_host *rh, int producer, const char *fmt, ...);



/* ---------- sessions (session.c) ---------- */

typedef struct {
    size_t off, len;
    LONG64 t;
} chunk_t;

typedef struct {
    DWORD req, got;               /* bytes asked for, bytes returned */
    LONG64 t_sleep, t_start, t_end; /* sleep began (0: none), read began, read returned */
} rlog_t;

typedef struct {
    LONG64 t_queued, t_start, t_end;
    size_t n, written;
    BOOL ok;
    DWORD err;
    char tag[24];
    int is_close;
} wlog_t;

typedef struct {
    resp_action a;
    LONG64 t;
} alog_t;

typedef struct wq_item_s {
    struct wq_item_s *next;
    int is_close;
    char tag[24];
    size_t n;
    LONG64 t_queued;
    HANDLE done; /* set when the item has been processed, if not NULL */
    unsigned char data[1];
} wq_item;

typedef struct {
    /* creation */
    COORD size;
    DWORD flags;
    HRESULT create_hr;
    DWORD create_err;
    LONG64 t_create_start, t_create_end;
    PCON pc;
    HANDLE in_w, out_r;
    int handles_open; /* the ownership ledger: handles this session holds */

    /* reader */
    HANDLE reader;
    CRITICAL_SECTION lock;
    int lock_ok;
    unsigned char *buf;
    size_t len, cap, cap_limit;
    unsigned long long overflow_bytes;
    chunk_t *chunks;
    size_t nchunks, chunk_cap;
    int eof;
    LONG64 eof_t;
    DWORD eof_err;
    unsigned long zero_reads;
    struct responder_s resp;
    alog_t *alog;
    size_t nalog, alog_cap;

    /* writer */
    HANDLE writer, wq_event;
    wq_item *wq_head, *wq_tail;
    volatile LONG writer_stop;
    wlog_t *wlog;
    size_t nwlog, wlog_cap;
    int input_closed;

    /* child and host */
    PROCESS_INFORMATION pi;
    int spawned;
    DWORD spawn_err;
    LONG64 t_spawn;
    proc_t child, host;

    /* export: at most export_cap action, write and chunk entries (0: all) */
    size_t export_cap;

    /* reader pause (sess_pause_reader); the child executable override (NULL: conchild) */
    volatile LONG reader_pause, reader_parked;
    const WCHAR *exe;
    DWORD spawn_flags; /* added to sess_spawn's creation flags; with CREATE_SUSPENDED, pi.hThread is kept */

    /* reader schedule (sess_opts): reads of read_cap bytes, each after a read_sleep_ms sleep; with
     * either set, every read is logged (rlog) */
    DWORD read_cap, read_sleep_ms;
    rlog_t *rlog;
    size_t nrlog, rlog_cap;
    /* sess_export: when nonzero and the output is longer, only its first and last
     * export_bytes_cap / 2 bytes are exported (bytes, tail), with bytes_total */
    size_t export_bytes_cap;

    /* close */
    int closed;
    LONG64 t_close_start, t_close_end;
    int close_timed_out;
    HANDLE close_thread;
} session;

typedef struct {
    int cols, rows;
    DWORD flags;
    phase_policy start, app;
    int use_asuser;
    HANDLE token;
    DWORD read_cap, read_sleep_ms; /* the reader schedule (0, 0: 16 KiB reads, no sleep, no log) */
} sess_opts;

void sess_default_opts(sess_opts *o);
int sess_open(session *s, const sess_opts *o);
/* Starts conchild.exe with mode_args (plus ring= and ev= when given). null_std: STARTF_USESTDHANDLES
 * with NULL handles; inherit: bInheritHandles. */
int sess_spawn(session *s, const char *mode_args, const ring_host *rh, const char *ev_base, int null_std,
               BOOL inherit);
/* Starts exe (NULL: conchild) with args as a client of pc; flags are added to
 * EXTENDED_STARTUPINFO_PRESENT. Returns 1 with *pi filled (both handles open), or 0 with *err. */
int pc_spawn(PCON pc, const WCHAR *exe, const char *args, DWORD flags, int null_std, BOOL inherit,
             PROCESS_INFORMATION *pi, DWORD *err);
void sess_write(session *s, const void *data, size_t n, const char *tag, int wait_done);
void sess_close_input(session *s, int wait_done);
HRESULT sess_resize(session *s, int cols, int rows, LONG64 *t0, LONG64 *t1);
/* Parks the output reader before its next read; returns whether it parked within timeout_ms. */
int sess_pause_reader(session *s, DWORD timeout_ms);
int sess_park_reader(session *s, DWORD timeout_ms);
void sess_resume_reader(session *s);
/* Bytes waiting in the output pipe (-1 if unknown); only while the reader is parked. */
long sess_backlog(session *s);
/* Closes the host's read end of the output pipe while the reader is parked. */
int sess_break_output(session *s);
/* ClosePseudoConsole on its own thread; returns 1 if it returned within timeout_ms. */
int sess_close(session *s, DWORD timeout_ms);
int sess_wait_eof(session *s, DWORD timeout_ms);
void sess_set_phase(session *s, int phase);
void sess_release_held(session *s);
int sess_output_has(session *s, const char *needle, size_t *offset, LONG64 *t);
void sess_export(session *s, const char *what); /* output chunks, responder actions, writes, eof */
void sess_rec_create(session *s);
/* Tears everything down; records the cleanup ledger; returns 1 if nothing was left open. */
int sess_end(session *s);
int sess_host_find(session *s, const DWORD *old, int nold);

/* ---------- small helpers ---------- */

typedef struct {
    HANDLE go, challenge, snapshot, stop;
    char base[128];
} child_events;

int events_create(child_events *e);
void events_destroy(child_events *e);
void sleep_ms(DWORD ms);
void rec_sample(const char *label, session *s);
HWND owner_window_start(void);
void owner_window_stop(void);

/* ---------- arms (probes_core.c) ---------- */

enum { ST_OK = 0, ST_UNSUPPORTED = 1, ST_SETUP_FAILED = 2, ST_CLEANUP_FAILED = 3 };

typedef struct {
    session s;
    ring_host rh;
    child_events ev;
    int opened, ring_ok, ev_ok;
} arm_t;

/* Creates the ring and events, opens the pseudoconsole and starts conchild with mode_args. */
int arm_start(arm_t *a, const sess_opts *o, const char *mode_args, int null_std, BOOL inherit);
/* Waits for the child's READY record; records it; returns its ring index or 0. */
LONG64 arm_wait_ready(arm_t *a, DWORD timeout_ms);
/* From t0, waits independently for child exit, host exit and output EOF, each up to deadline_ms
 * after t0 (polling every 1 ms when poll1ms), and records when each was observed. */
void arm_wait3(arm_t *a, LONG64 t0, DWORD deadline_ms, int poll1ms, const char *label);
/* Waits up to timeout_ms for the child to exit, then records child exit, host exit and EOF as seen
 * within extra_ms more (for probes that only need the child's run, not the host's end). */
void arm_wait_child(arm_t *a, DWORD timeout_ms, DWORD extra_ms, const char *label);
/* Exports the session and the ring, tears everything down; returns ST_OK or ST_CLEANUP_FAILED. */
int arm_finish(arm_t *a);
void rec_op(const char *name, int available, HRESULT hr, LONG64 t0, LONG64 t1, const char *note);

/* ---------- probes ---------- */

int probe_env(void);
int probe_precond(void);
int probe_eof(const char *arm);
int probe_closeinput(const char *arm);
int probe_inputclose(const char *arm);
int probe_ctrl(const char *arm);
int probe_quickexit(const char *arm);
int probe_asuser(const char *arm);
int probe_stdio(const char *arm);
int probe_leak(const char *arm);
int probe_ownerdeath(const char *arm);
int probe_shmtest(const char *arm);
int probe_render(const char *arm);
int probe_vtout(const char *arm);
int probe_ops(const char *arm);
int probe_signals(const char *arm);
int probe_clearcompat(const char *arm);
int probe_pack(const char *arm);
int probe_hpcon(const char *arm);
int probe_input(const char *arm);
int probe_wake(const char *arm);
int probe_query(const char *arm);
int probe_shutdown(const char *arm);
int probe_order(const char *arm);
int probe_duplex(const char *arm);
int probe_tree(const char *arm);
int probe_nest(const char *arm);
int probe_load(const char *arm);
int probe_legacy(const char *arm);
int probe_resize(const char *arm);
int probe_ident(const char *arm);
int probe_restrict(const char *arm);
int run_owner(void);
int run_jobworker(void);
int run_relay(void);
int run_stdio_inner(void);
int run_attach_helper(void);

#endif
